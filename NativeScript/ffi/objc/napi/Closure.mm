#include "Closure.h"
#include "AutoreleasePool.h"
#include "CallbackThreading.h"
#include "Metadata.h"
#include "MetadataReader.h"
#include "ObjCBridge.h"
#include "TypeConv.h"
#include "Util.h"
#include "runtime/apple/NativeScriptException.h"
#include "js_native_api.h"
#include "js_native_api_types.h"
#ifdef ENABLE_JS_RUNTIME
#include "jsr.h"
#endif
#include "node_api_util.h"
#include "objc/message.h"

#include <CoreFoundation/CFRunLoop.h>
#include <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <cassert>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace nativescript {

namespace {

thread_local std::vector<NapiNativeCallbackExceptionCapture*>
    gNativeCallbackExceptionCaptureStack;

inline void deleteClosureOnOwningThread(Closure* closure) {
  if (closure == nullptr) {
    return;
  }

#ifdef ENABLE_JS_RUNTIME
  CFRunLoopRef runloop = closure->jsRunLoop;
  if (runloop == nullptr) {
    runloop = CFRunLoopGetMain();
  }

  if (closure->jsThreadId == std::this_thread::get_id()) {
    delete closure;
    return;
  }

  if (runloop != nullptr) {
    CFRetain(runloop);
    CFRunLoopPerformBlock(runloop, kCFRunLoopCommonModes, ^{
      delete closure;
      CFRelease(runloop);
    });
    CFRunLoopWakeUp(runloop);
    return;
  }

#endif  // ENABLE_JS_RUNTIME

  delete closure;
}

}  // namespace

NapiNativeCallbackExceptionCapture::~NapiNativeCallbackExceptionCapture() {
  clear();
}

void NapiNativeCallbackExceptionCapture::clear() {
  if (env != nullptr && errorRef != nullptr) {
    napi_delete_reference(env, errorRef);
  }
  env = nullptr;
  errorRef = nullptr;
}

ScopedNapiNativeCallbackExceptionCapture::
    ScopedNapiNativeCallbackExceptionCapture(
        NapiNativeCallbackExceptionCapture* capture)
    : capture_(capture) {
  gNativeCallbackExceptionCaptureStack.push_back(capture_);
}

ScopedNapiNativeCallbackExceptionCapture::
    ~ScopedNapiNativeCallbackExceptionCapture() {
  if (!gNativeCallbackExceptionCaptureStack.empty() &&
      gNativeCallbackExceptionCaptureStack.back() == capture_) {
    gNativeCallbackExceptionCaptureStack.pop_back();
  }
}

bool recordNapiNativeCallbackException(napi_env env, napi_value error) {
  if (env == nullptr || error == nullptr ||
      gNativeCallbackExceptionCaptureStack.empty()) {
    return false;
  }

  auto* capture = gNativeCallbackExceptionCaptureStack.back();
  if (capture == nullptr || capture->errorRef != nullptr) {
    return capture != nullptr;
  }

  capture->env = env;
  return napi_create_reference(env, error, 1, &capture->errorRef) == napi_ok;
}

bool rethrowNapiNativeCallbackException(
    napi_env env, NapiNativeCallbackExceptionCapture& capture) {
  if (env == nullptr || capture.errorRef == nullptr) {
    return false;
  }

  napi_value error = nullptr;
  napi_ref errorRef = capture.errorRef;
  capture.errorRef = nullptr;
  napi_get_reference_value(env, errorRef, &error);
  napi_delete_reference(env, errorRef);
  capture.env = nullptr;

  if (error != nullptr) {
    NativeScriptException nativeScriptException(
        env, error, "JS implemented closure threw an exception");
    nativeScriptException.ReThrowToJS(env);
  } else {
    NativeScriptException nativeScriptException(
        "Unable to obtain the error thrown by the JS implemented closure");
    nativeScriptException.ReThrowToJS(env);
  }
  return true;
}

void reportNativeCallbackError(napi_env env, napi_value error) {
  if (!recordNapiNativeCallbackException(env, error)) {
    NativeScriptException::OnUncaughtError(env, error);
  }
}

void Closure::destroyOnOwningThread(Closure* closure) {
  if (closure != nullptr) {
    closure->release();
  }
}

inline bool selectorEndsWithErrorParam(SEL selector) {
  if (selector == nullptr) {
    return false;
  }

  const char* selectorName = sel_getName(selector);
  if (selectorName == nullptr) {
    return false;
  }

  size_t selectorLength = strlen(selectorName);
  const char* suffix = "error:";
  size_t suffixLength = strlen(suffix);
  if (selectorLength < suffixLength) {
    return false;
  }

  return strcmp(selectorName + selectorLength - suffixLength, suffix) == 0;
}

inline bool isNSErrorMethodCallback(Closure* closure, ffi_cif* cif) {
  if (closure == nullptr || cif == nullptr || cif->nargs < 3 || closure->returnType == nullptr) {
    return false;
  }

  if (closure->returnType->kind != mdTypeBool) {
    return false;
  }

  if (closure->argTypes.size() != cif->nargs) {
    return false;
  }

  auto lastArgType = closure->argTypes[cif->nargs - 1];
  if (lastArgType == nullptr || lastArgType->kind != mdTypePointer) {
    return false;
  }

  return selectorEndsWithErrorParam(closure->selector);
}

// Takes the exception a failed call left behind. Returns false when there is
// none because the env is tearing down (e.g. a terminated worker) and can no
// longer run JS.
inline bool takeCallbackException(napi_env env, napi_status status, napi_value* exception) {
  bool pending = false;
  napi_is_exception_pending(env, &pending);
  napi_get_and_clear_last_exception(env, exception);
  return !(status == napi_cannot_run_js || (status == napi_pending_exception && !pending));
}

inline void zeroReturnValue(ffi_cif* cif, void* ret) {
  if (ret != nullptr && cif->rtype->type != FFI_TYPE_VOID) {
    memset(ret, 0, cif->rtype->size);
  }
}

inline void JSCallbackInner(Closure* closure, napi_value func, napi_value thisArg, napi_value* argv,
                            size_t argc, bool* done, void* ret) {
  napi_env env = closure->env;

  napi_value result;

  napi_get_and_clear_last_exception(env, &result);

  napi_status status = napi_call_function(env, thisArg, func, argc, argv, &result);

  if (done != nullptr) {
    *done = true;
  }

  // If the call failed, we need to create an error object and throw it in native
  // Likely it will circle back to JS. We have try/catch around all native calls from JS,
  // so those are likely to catch it.
  if (status != napi_ok) {
    if (!takeCallbackException(env, status, &result)) {
      zeroReturnValue(&closure->cif, ret);
      return;
    }
    napi_valuetype resultType;
    napi_typeof(env, result, &resultType);

    if (resultType != napi_object) {
      napi_value code, msg;
      napi_create_string_utf8(env, "NativeScriptException", NAPI_AUTO_LENGTH, &code);
      napi_create_string_utf8(env,
                              "Unable to obtain the error thrown by the JS implemented closure",
                              NAPI_AUTO_LENGTH, &msg);
      napi_create_error(env, code, msg, &result);
    }

    reportNativeCallbackError(env, result);
    napi_get_undefined(env, &result);
  }

  // Even if call was failed and result is just undefined, let's still try to
  // fill the return value memory with something so that it doesn't crash.
  bool shouldFree;
  closure->returnType->toNative(env, result, ret, &shouldFree, &shouldFree);
  ConsumeNapiArgumentConversionFailure(env);
}

// Bridge calls from Objective-C to JavaScript.
// Opposite of what native_call.cc does - but a lot of type conversion logic
// is reused, just in reverse.
void invokeJSMethodCallback(ffi_cif* cif, void* ret, void* args[], void* data) {
  Closure* closure = (Closure*)data;
  napi_env env = closure->env;

#ifdef ENABLE_JS_RUNTIME
  NativeCallbackScope scope(env);
#endif

  auto bridgeState = ObjCBridgeState::InstanceData(env);

  napi_value constructor = get_ref_value(env, closure->thisConstructor);

  id self = *(id*)args[0];
  napi_value thisArg = bridgeState->getObject(env, self, constructor);
  if (thisArg == nil) {
    NSLog(@"ObjC->JS: thisArg is nil, the JS object was probably garbage "
          @"collected");
  }

  napi_value func;
  if (closure->func != nullptr) {
    func = get_ref_value(env, closure->func);
  } else {
    napi_get_named_property(env, thisArg, closure->propertyName.c_str(), &func);
  }

  napi_valuetype funcType;
  napi_typeof(env, func, &funcType);
  if (funcType != napi_function) {
    std::string errmsg = "Property " + closure->propertyName + " is not a function, cannot call it";
    napi_throw_error(env, nullptr, errmsg.c_str());
    return;
  }

  napi_value argv[cif->nargs - 2];
  for (int i = 2; i < cif->nargs; i++) {
    argv[i - 2] = closure->argTypes[i]->toJS(env, args[i], 0);
  }

  napi_value result;
  napi_get_and_clear_last_exception(env, &result);

  napi_status status = napi_call_function(env, thisArg, func, cif->nargs - 2, argv, &result);
  if (status != napi_ok) {
    if (!takeCallbackException(env, status, &result)) {
      zeroReturnValue(cif, ret);
      return;
    }

    if (isNSErrorMethodCallback(closure, cif)) {
      if (ret != nullptr && cif->rtype != nullptr && cif->rtype->size > 0) {
        memset(ret, 0, cif->rtype->size);
      }

      void* outArgValue = args[cif->nargs - 1];
      NSError** outError = outArgValue != nullptr ? *((NSError***)outArgValue) : nullptr;
      if (outError != nullptr) {
        std::string message = "JS error";
        napi_valuetype resultType = napi_undefined;
        if (result != nullptr && napi_typeof(env, result, &resultType) == napi_ok) {
          if (resultType == napi_object) {
            napi_value messageValue = nullptr;
            bool hasMessage = false;
            if (napi_has_named_property(env, result, "message", &hasMessage) == napi_ok &&
                hasMessage &&
                napi_get_named_property(env, result, "message", &messageValue) == napi_ok) {
              napi_valuetype messageType = napi_undefined;
              if (napi_typeof(env, messageValue, &messageType) == napi_ok &&
                  messageType == napi_string) {
                size_t messageLength = 0;
                napi_get_value_string_utf8(env, messageValue, nullptr, 0, &messageLength);
                std::vector<char> messageBuffer(messageLength + 1);
                napi_get_value_string_utf8(env, messageValue, messageBuffer.data(),
                                           messageBuffer.size(), &messageLength);
                message.assign(messageBuffer.data(), messageLength);
              }
            }
          } else if (resultType == napi_string) {
            size_t messageLength = 0;
            napi_get_value_string_utf8(env, result, nullptr, 0, &messageLength);
            std::vector<char> messageBuffer(messageLength + 1);
            napi_get_value_string_utf8(env, result, messageBuffer.data(), messageBuffer.size(),
                                       &messageLength);
            message.assign(messageBuffer.data(), messageLength);
          }
        }

        NSString* nsMessage = [NSString stringWithUTF8String:message.c_str()];
        NSDictionary* userInfo = nsMessage != nil ? @{NSLocalizedDescriptionKey : nsMessage} : nil;
        *outError = [NSError errorWithDomain:@"TNSErrorDomain" code:1 userInfo:userInfo];
      }

      return;
    }

    napi_valuetype resultType = napi_undefined;
    napi_typeof(env, result, &resultType);

    if (resultType != napi_object) {
      napi_value code, msg;
      napi_create_string_utf8(env, "NativeScriptException", NAPI_AUTO_LENGTH, &code);
      napi_create_string_utf8(env,
                              "Unable to obtain the error thrown by the JS implemented closure",
                              NAPI_AUTO_LENGTH, &msg);
      napi_create_error(env, code, msg, &result);
    }

    reportNativeCallbackError(env, result);
    napi_get_undefined(env, &result);
  }

  bool shouldFree;
  closure->returnType->toNative(env, result, ret, &shouldFree, &shouldFree);
  ConsumeNapiArgumentConversionFailure(env);
}

void invokeJSFunctionCallback(ffi_cif* cif, void* ret, void* args[], void* data) {
  Closure* closure = (Closure*)data;
  napi_env env = closure->env;

#ifdef ENABLE_JS_RUNTIME
  NativeCallbackScope scope(env);
#endif

  struct SingleCallGuard {
    Closure* closure;
    ~SingleCallGuard() {
      if (closure->releaseAfterCall) {
        closure->releaseFunction();
        closure->release();
      }
    }
  } singleCallGuard{closure};

  napi_value func = get_ref_value(env, closure->func);

  napi_valuetype funcType = napi_undefined;
  napi_typeof(env, func, &funcType);
  if (funcType != napi_function) {
    napi_throw_error(env, nullptr, "Function reference is not callable");
    return;
  }

  napi_value thisArg;
  napi_get_global(env, &thisArg);

  napi_value argv[cif->nargs];
  for (int i = 0; i < cif->nargs; i++) {
    argv[i] = closure->argTypes[i]->toJS(env, args[i], 0);
  }

  JSCallbackInner(closure, func, thisArg, argv, cif->nargs, nullptr, ret);
}

using ClosureInvoker = void (*)(ffi_cif* cif, void* ret, void* args[], void* data);

// Arguments of a queued interop.nonBlocking call, owned so the native caller
// can return before JS runs: objects are retained, blocks copied and C strings
// duplicated. Other values, raw pointers included, are copied as they are.
class QueuedClosureArguments final {
 public:
  QueuedClosureArguments(Closure* closure, ffi_cif* cif, void* args[], bool isBlock) {
    std::vector<size_t> offsets(cif->nargs);
    size_t size = 0;
    for (unsigned i = 0; i < cif->nargs; i++) {
      size_t align = std::max<size_t>(cif->arg_types[i]->alignment, 1);
      size = (size + align - 1) / align * align;
      offsets[i] = size;
      size += cif->arg_types[i]->size;
    }
    storage_.resize((size + sizeof(max_align_t) - 1) / sizeof(max_align_t));
    auto* bytes = reinterpret_cast<uint8_t*>(storage_.data());
    values_.resize(cif->nargs);
    for (unsigned i = 0; i < cif->nargs; i++) {
      values_[i] = bytes + offsets[i];
      memcpy(values_[i], args[i], cif->arg_types[i]->size);
    }

    size_t first = isBlock ? 1 : 0;
    for (size_t i = 0; i < closure->argTypes.size() && i + first < cif->nargs; i++) {
      void* slot = values_[i + first];
      switch (closure->argTypes[i]->kind) {
        case mdTypeAnyObject:
        case mdTypeProtocolObject:
        case mdTypeClassObject:
        case mdTypeInstanceObject:
        case mdTypeNSStringObject:
        case mdTypeNSMutableStringObject:
          if (id object = *static_cast<id*>(slot)) {
            objects_.push_back([object retain]);
          }
          break;
        case mdTypeBlock:
          if (id block = *static_cast<id*>(slot)) {
            *static_cast<id*>(slot) = [block copy];
            objects_.push_back(*static_cast<id*>(slot));
          }
          break;
        case mdTypeString:
          if (const char* string = *static_cast<const char**>(slot)) {
            *static_cast<char**>(slot) = strdup(string);
            strings_.push_back(*static_cast<char**>(slot));
          }
          break;
        default:
          break;
      }
    }
  }

  ~QueuedClosureArguments() {
    for (id object : objects_) [object release];
    for (char* string : strings_) free(string);
  }

  QueuedClosureArguments(const QueuedClosureArguments&) = delete;
  QueuedClosureArguments& operator=(const QueuedClosureArguments&) = delete;

  void** values() { return values_.data(); }

 private:
  std::vector<max_align_t> storage_;
  std::vector<void*> values_;
  std::vector<id> objects_;
  std::vector<char*> strings_;
};

// A closure call that runs on the JS thread. A waiting call holds the native
// caller's arguments and return slot; a queued call owns copies and has none.
struct ForeignThreadCall {
  ClosureInvoker invoke = nullptr;
  ffi_cif* cif = nullptr;
  void* ret = nullptr;
  void** args = nullptr;
  Closure* closure = nullptr;

  std::unique_ptr<QueuedClosureArguments> queued;
  dispatch_semaphore_t done = nullptr;
  NSException* exception = nil;

  ~ForeignThreadCall() {
    if (done != nullptr) dispatch_release(done);
  }
};

void runForeignThreadCall(ForeignThreadCall* call, bool canRun) {
  bool ran = false;
  if (canRun) {
    @autoreleasepool {
      @try {
        uint64_t queuedReturn[4] = {};
        call->invoke(call->cif, call->queued ? queuedReturn : call->ret,
                     call->queued ? call->queued->values() : call->args, call->closure);
        ran = true;
      } @catch (NSException* exception) {
        if (call->queued) {
          NSLog(@"NativeScript: interop.nonBlocking callback threw %@", exception);
        } else {
          call->exception = [exception retain];
        }
      }
    }
  }

  if (call->queued) {
    call->closure->release();
    delete call;
    return;
  }
  if (!ran) {
    zeroReturnValue(call->cif, call->ret);
  }
  dispatch_semaphore_signal(call->done);
}

#ifdef ENABLE_JS_RUNTIME
bool postForeignThreadCall(ForeignThreadCall* call) {
  CFRunLoopRef runloop = call->closure->jsRunLoop;
  if (runloop == nullptr) {
    runloop = CFRunLoopGetMain();
  }
  CFRunLoopPerformBlock(runloop, kCFRunLoopCommonModes, ^{
    runForeignThreadCall(call, true);
  });
  CFRunLoopWakeUp(runloop);
  return true;
}
#else
struct ClosureInvocation {
  ClosureInvoker invoke;
  ffi_cif* cif;
  void* ret;
  void** args;
  void* data;
};

void runClosureInvocation(void* data) {
  auto invocation = static_cast<ClosureInvocation*>(data);
  invocation->invoke(invocation->cif, invocation->ret, invocation->args, invocation->data);
}

void invokeInNativeCallbackScope(napi_env env, ClosureInvoker invoke, ffi_cif* cif, void* ret,
                                 void* args[], void* data) {
  ClosureInvocation invocation{invoke, cif, ret, args, data};
  if (!NativeCallbackScope::run(env, runClosureInvocation, &invocation)) {
    zeroReturnValue(cif, ret);
  }
}

std::mutex gForeignThreadDispatchersMutex;
std::unordered_map<napi_env, napi_threadsafe_function> gForeignThreadDispatchers;

// One threadsafe function per env forwards calls to the JS thread. env is
// null when the env is torn down with calls still pending.
void runForeignThreadCallFromTsfn(napi_env env, napi_value /*jsCallback*/, void* /*context*/,
                                  void* data) {
  runForeignThreadCall(static_cast<ForeignThreadCall*>(data), env != nullptr);
}

void finalizeForeignThreadDispatcher(napi_env /*env*/, void* finalizeData, void* /*hint*/) {
  std::lock_guard<std::mutex> lock(gForeignThreadDispatchersMutex);
  gForeignThreadDispatchers.erase(static_cast<napi_env>(finalizeData));
}

bool postForeignThreadCall(ForeignThreadCall* call) {
  std::lock_guard<std::mutex> dispatchersLock(gForeignThreadDispatchersMutex);
  auto it = gForeignThreadDispatchers.find(call->closure->env);
  return it != gForeignThreadDispatchers.end() &&
         napi_call_threadsafe_function(it->second, call, napi_tsfn_blocking) == napi_ok;
}
#endif  // ENABLE_JS_RUNTIME

void runOnJSThread(ClosureInvoker invoke, ffi_cif* cif, void* ret, void* args[],
                   Closure* closure) {
#ifdef ENABLE_JS_RUNTIME
  invoke(cif, ret, args, closure);
#else
  invokeInNativeCallbackScope(closure->env, invoke, cif, ret, args, closure);
#endif
}

void queueOnJSThread(ClosureInvoker invoke, ffi_cif* cif, void* args[], Closure* closure,
                     bool isBlock) {
  auto call = new ForeignThreadCall();
  call->invoke = invoke;
  call->cif = cif;
  call->closure = closure;
  call->queued = std::make_unique<QueuedClosureArguments>(closure, cif, args, isBlock);
  closure->retain();
  if (!postForeignThreadCall(call)) {
    closure->release();
    delete call;
  }
}

void waitOnJSThread(ClosureInvoker invoke, ffi_cif* cif, void* ret, void* args[],
                    Closure* closure) {
  ForeignThreadCall call;
  call.invoke = invoke;
  call.cif = cif;
  call.ret = ret;
  call.args = args;
  call.closure = closure;
  call.done = dispatch_semaphore_create(0);
  if (!postForeignThreadCall(&call)) {
    zeroReturnValue(cif, ret);
    return;
  }
  dispatch_semaphore_wait(call.done, DISPATCH_TIME_FOREVER);
  if (call.exception != nil) {
    @throw [call.exception autorelease];
  }
}

// Runs a closure called from native code: directly on the JS thread; from
// another thread queued for interop.nonBlocking closures, on that thread under
// the env lock in multithreaded mode, and otherwise on the JS thread while the
// caller waits.
void dispatchClosureCall(ClosureInvoker invoke, ffi_cif* cif, void* ret, void* args[],
                         Closure* closure, bool isBlock) {
  if (std::this_thread::get_id() == closure->jsThreadId) {
    runOnJSThread(invoke, cif, ret, args, closure);
    return;
  }

  closure->retain();
  struct ClosureRetainGuard {
    Closure* closure;
    ~ClosureRetainGuard() { closure->release(); }
  } retainGuard{closure};

  if (closure->nonBlocking) {
    queueOnJSThread(invoke, cif, args, closure, isBlock);
  } else if (shouldInvokeCallbackOnNativeCallerThread()) {
#ifdef ENABLE_JS_RUNTIME
    detail::native_caller_thread_callback_depth += 1;
    struct DepthGuard {
      ~DepthGuard() { detail::native_caller_thread_callback_depth -= 1; }
    } depthGuard;
    invoke(cif, ret, args, closure);
#endif
  } else {
    waitOnJSThread(invoke, cif, ret, args, closure);
  }
}

void JSMethodCallback(ffi_cif* cif, void* ret, void* args[], void* data) {
  dispatchClosureCall(invokeJSMethodCallback, cif, ret, args, (Closure*)data, false);
}

void JSFunctionCallback(ffi_cif* cif, void* ret, void* args[], void* data) {
  Closure* closure = (Closure*)data;
  if (IsBridgeStateClosing(closure->bridgeState, closure->bridgeStateToken)) {
    zeroReturnValue(cif, ret);
    return;
  }
  dispatchClosureCall(invokeJSFunctionCallback, cif, ret, args, closure, false);
}

struct JSBlockCallContext {
  ffi_cif* cif;
  void* ret;
  void** args;
};

void Closure::callBlockFromMainThread(napi_env env, napi_value js_cb, void* context, void* data) {
  auto closure = (Closure*)context;
  auto ctx = (JSBlockCallContext*)data;

  napi_value func = js_cb;
  if (func == nullptr && closure->func != nullptr) {
    func = get_ref_value(env, closure->func);
  }

  napi_value thisArg;
  napi_get_global(env, &thisArg);

  napi_value argv[ctx->cif->nargs - 1];
  for (int i = 0; i < ctx->cif->nargs - 1; i++) {
    argv[i] = closure->argTypes[i]->toJS(env, ctx->args[i + 1], 0);
  }

  JSCallbackInner(closure, func, thisArg, argv, ctx->cif->nargs - 1, nullptr, ctx->ret);
#ifdef TARGET_ENGINE_HERMES
  if (!isNativeCallerThreadCallbackActive()) {
    js_execute_pending_jobs(env);
  }
#endif
}

void invokeJSBlockCallback(ffi_cif* cif, void* ret, void* args[], void* data) {
  Closure* closure = (Closure*)data;
#ifdef ENABLE_JS_RUNTIME
  NativeCallbackScope scope(closure->env);
#endif
  JSBlockCallContext ctx{cif, ret, args};
  Closure::callBlockFromMainThread(closure->env, get_ref_value(closure->env, closure->func),
                                   closure, &ctx);
}

void JSBlockCallback(ffi_cif* cif, void* ret, void* args[], void* data) {
  dispatchClosureCall(invokeJSBlockCallback, cif, ret, args, (Closure*)data, true);
}

Closure::Closure(napi_env env, std::string encoding, bool isBlock, bool isMethod) {
  this->env = env;
  this->bridgeState = ObjCBridgeState::InstanceData(env);
  this->bridgeStateToken = this->bridgeState != nullptr ? this->bridgeState->lifetimeToken : 0;
  auto signature = [NSMethodSignature signatureWithObjCTypes:encoding.c_str()];
  size_t argc = signature.numberOfArguments;

  const char* rtypeEncoding = signature.methodReturnType;
  returnType = TypeConv::Make(env, &rtypeEncoding);

  int skipArgs = isBlock ? 1 : 0;

  ffi_type* rtype = this->returnType->type;
  this->atypes = (ffi_type**)malloc(sizeof(ffi_type*) * (argc + skipArgs));

  if (isBlock) {
    this->atypes[0] = &ffi_type_pointer;
  }

  for (int i = 0; i < argc; i++) {
    const char* argenc = [signature getArgumentTypeAtIndex:i];
    auto argTypeInfo = TypeConv::Make(env, &argenc);
    this->atypes[i + skipArgs] = argTypeInfo->ffiTypeForArgument();
    this->argTypes.push_back(argTypeInfo);
  }

  ffi_status status =
      ffi_prep_cif(&cif, FFI_DEFAULT_ABI, (int)argc + skipArgs, rtype, this->atypes);

  if (status != FFI_OK) {
    std::cout << "ffi_prep_cif failed" << std::endl;
    return;
  }

  closure = (ffi_closure*)ffi_closure_alloc(sizeof(ffi_closure), &fnptr);

  ffi_prep_closure_loc(
      closure, &cif, isBlock ? JSBlockCallback : (isMethod ? JSMethodCallback : JSFunctionCallback),
      this, fnptr);
  isFunctionPointer = !isBlock && !isMethod;
}

Closure::Closure(napi_env env, MDMetadataReader* reader, MDSectionOffset offset, bool isBlock,
                 std::string* encoding, bool isMethod, bool isGetter, bool isSetter) {
  this->env = env;
  this->bridgeState = ObjCBridgeState::InstanceData(env);
  this->bridgeStateToken = this->bridgeState != nullptr ? this->bridgeState->lifetimeToken : 0;
  this->isGetter = isGetter;
  this->isSetter = isSetter;

  auto returnTypeKind = reader->getTypeKind(offset);
  bool next = ((MDTypeFlag)returnTypeKind & mdTypeFlagNext) != 0;

  returnType = TypeConv::Make(env, reader, &offset);

  if (encoding != nullptr) returnType->encode(encoding);

  ffi_type* rtype = returnType->type;

  if (isMethod && encoding != nullptr) {
    const char* argenc = "@";
    *encoding += argenc;
    argTypes.push_back(TypeConv::Make(env, &argenc));
    argenc = ":";
    *encoding += argenc;
    argTypes.push_back(TypeConv::Make(env, &argenc));
  }

  while (next) {
    auto argTypeKind = reader->getTypeKind(offset);
    next = ((MDTypeFlag)argTypeKind & mdTypeFlagNext) != 0;
    auto argTypeInfo = TypeConv::Make(env, reader, &offset);
    if (encoding != nullptr) argTypeInfo->encode(encoding);
    argTypes.push_back(argTypeInfo);
  }

  auto skipArgs = isBlock ? 1 : 0;

  if (!argTypes.empty() || isBlock) {
    this->atypes = (ffi_type**)malloc(sizeof(ffi_type*) * (argTypes.size() + skipArgs));
    if (isBlock) {
      this->atypes[0] = &ffi_type_pointer;
    }
    for (int i = 0; i < argTypes.size(); i++) {
      this->atypes[i + skipArgs] = argTypes[i]->ffiTypeForArgument();
    }
  }

  ffi_status status =
      ffi_prep_cif(&cif, FFI_DEFAULT_ABI,
                   static_cast<unsigned int>(argTypes.size() + skipArgs), rtype,
                   this->atypes);

  if (status != FFI_OK) {
    std::cout << "Failed to prepare CIF, libffi returned error:" << status << std::endl;
  }

  closure = (ffi_closure*)ffi_closure_alloc(sizeof(ffi_closure), &fnptr);

  ffi_prep_closure_loc(
      closure, &cif, isBlock ? JSBlockCallback : (isMethod ? JSMethodCallback : JSFunctionCallback),
      this, fnptr);
  isFunctionPointer = !isBlock && !isMethod;
}

void Closure::releaseFunction() {
  if (func != nullptr) {
    if (env != nullptr &&
        (bridgeState == nullptr || IsBridgeStateLive(bridgeState, bridgeStateToken))) {
#ifdef ENABLE_JS_RUNTIME
      ReleaseAndDeleteReferenceOnOwningThread(env, bridgeState, bridgeStateToken, func);
#else
      DeleteReferenceOnOwningThread(env, bridgeState, bridgeStateToken, func);
#endif
    }
    func = nullptr;
  }
}

Closure::~Closure() {
  releaseFunction();
  bridgeState = nullptr;
  bridgeStateToken = 0;
  if (atypes != nullptr) {
    free(atypes);
  }
  ffi_closure_free(closure);
}

void applyClosureCallbackPolicy(napi_env env, Closure* closure, napi_value func) {
  bool hasPolicy = false;
  if (closure == nullptr || func == nullptr ||
      napi_has_named_property(env, func, "__nativeScriptCallbackThread", &hasPolicy) != napi_ok ||
      !hasPolicy) {
    return;
  }
  napi_value policy = nullptr;
  char value[16] = {};
  size_t length = 0;
  if (napi_get_named_property(env, func, "__nativeScriptCallbackThread", &policy) != napi_ok ||
      napi_get_value_string_utf8(env, policy, value, sizeof(value), &length) != napi_ok ||
      strcmp(value, "nonBlocking") != 0) {
    return;
  }
  if (closure->cif.rtype->type != FFI_TYPE_VOID) {
    napi_throw_type_error(env, nullptr,
                          "interop.nonBlocking can only wrap callbacks that return void.");
    return;
  }
  closure->nonBlocking = true;
}

void Closure::retain() { retainCount.fetch_add(1, std::memory_order_relaxed); }

void Closure::release() {
  int previous = retainCount.fetch_sub(1, std::memory_order_acq_rel);
  if (previous == 1) {
    // Native code can keep a C function pointer past its env and has no way to
    // retain it, so it stays callable and returns zero.
    if (isFunctionPointer && IsBridgeStateClosing(bridgeState, bridgeStateToken)) {
      releaseFunction();
      return;
    }
    deleteClosureOnOwningThread(this);
  }
}

#ifndef ENABLE_JS_RUNTIME
void initForeignThreadCallbacks(napi_env env) {
  auto bridgeState = ObjCBridgeState::InstanceData(env);
  if (bridgeState == nullptr || !napiSupportsThreadsafeFunctions(bridgeState->self_dl)) {
    return;
  }

  napi_value name = nullptr;
  napi_threadsafe_function tsfn = nullptr;
  napi_create_string_utf8(env, "NativeScriptForeignThreadCallback", NAPI_AUTO_LENGTH, &name);
  if (napi_create_threadsafe_function(env, nullptr, nullptr, name, 0, 1, env,
                                      finalizeForeignThreadDispatcher, nullptr,
                                      runForeignThreadCallFromTsfn, &tsfn) != napi_ok) {
    return;
  }
  napi_unref_threadsafe_function(env, tsfn);

  std::lock_guard<std::mutex> lock(gForeignThreadDispatchersMutex);
  gForeignThreadDispatchers[env] = tsfn;
}
#endif  // ENABLE_JS_RUNTIME

}  // namespace nativescript
