#ifndef CLOSURE_H
#define CLOSURE_H

#include <CoreFoundation/CFRunLoop.h>

#include <atomic>
#include <string>
#include <thread>

#include "MetadataReader.h"
#include "TypeConv.h"
#include "ffi.h"
#include "node_api_util.h"
#include "objc/runtime.h"

namespace nativescript {

class ObjCBridgeState;

struct NapiNativeCallbackExceptionCapture {
  napi_env env = nullptr;
  napi_ref errorRef = nullptr;

  ~NapiNativeCallbackExceptionCapture();
  void clear();
};

class ScopedNapiNativeCallbackExceptionCapture {
 public:
  explicit ScopedNapiNativeCallbackExceptionCapture(
      NapiNativeCallbackExceptionCapture* capture);
  ~ScopedNapiNativeCallbackExceptionCapture();

  ScopedNapiNativeCallbackExceptionCapture(
      const ScopedNapiNativeCallbackExceptionCapture&) = delete;
  ScopedNapiNativeCallbackExceptionCapture& operator=(
      const ScopedNapiNativeCallbackExceptionCapture&) = delete;

 private:
  NapiNativeCallbackExceptionCapture* capture_ = nullptr;
};

bool recordNapiNativeCallbackException(napi_env env, napi_value error);
bool rethrowNapiNativeCallbackException(
    napi_env env, NapiNativeCallbackExceptionCapture& capture);

#ifndef ENABLE_JS_RUNTIME
// Must run on the JS thread before any closure can be invoked from another one.
void initForeignThreadCallbacks(napi_env env);
#endif

class Closure;

// Reads the interop.nonBlocking marker on func into closure->nonBlocking, and
// throws a TypeError when the closure returns a value.
void applyClosureCallbackPolicy(napi_env env, Closure* closure, napi_value func);

class Closure {
 public:
  static void callBlockFromMainThread(napi_env env, napi_value js_cb,
                                      void* context, void* data);
  static void destroyOnOwningThread(Closure* closure);

  Closure(napi_env env, std::string typeEncoding, bool isBlock, bool isMethod = false);
  Closure(napi_env env, MDMetadataReader* reader, MDSectionOffset offset,
          bool isBlock = false, std::string* encoding = nullptr,
          bool isMethod = false, bool isGetter = false, bool isSetter = false);

  ~Closure();
  void releaseFunction();
  void retain();
  void release();

  napi_env env = nullptr;
  ObjCBridgeState* bridgeState = nullptr;
  uint64_t bridgeStateToken = 0;
  napi_ref thisConstructor;
  napi_ref func = nullptr;
  bool isFunctionPointer = false;
  bool releaseAfterCall = false;
  bool isGetter = false;
  bool isSetter = false;
  std::string propertyName;
  SEL selector = nullptr;

  // interop.nonBlocking: called off the JS thread, the call is queued to it
  // and the native caller returns without waiting.
  bool nonBlocking = false;

  std::thread::id jsThreadId = std::this_thread::get_id();
  CFRunLoopRef jsRunLoop = CFRunLoopGetCurrent();
  std::atomic<int> retainCount{1};

  ffi_cif cif;
  ffi_closure* closure;
  void* fnptr;
  ffi_type** atypes = nullptr;  // Track malloc'd atypes array

  std::shared_ptr<TypeConv> returnType;
  std::vector<std::shared_ptr<TypeConv>> argTypes;
};

}  // namespace nativescript

#endif /* CLOSURE_H */
