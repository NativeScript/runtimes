//
// Created by Ammar Ahmed on 01/12/2024.
//

#ifndef TEST_APP_JSR_H
#define TEST_APP_JSR_H
#include "js_native_api.h"
#include "jsr_common.h"
#include "quicks-runtime.h"
#include "mutex"
#include <map>
#include "ConcurrentMap.h"

class JSR {
 public:
  JSR();
  JsEnvLock js_mutex;
  // Drain the pending-job queue once the outermost host scope unwinds.
  int jsEnterState = 0;
  void lock() { js_mutex.lock(); }
  void unlock() { js_mutex.unlock(); }

  static tns::ConcurrentMap<napi_env, JSR*> env_to_jsr_cache;
};

class NapiScope {
 public:
  explicit NapiScope(napi_env env, bool open_handle = true) : env_(env) {
    js_lock_env(env_);
    qjs_update_stack_top(env);
    jsr_ = JSR::env_to_jsr_cache.Get(env_);
    if (jsr_) {
      jsr_->jsEnterState++;
    }
    if (open_handle) {
      napi_open_handle_scope(env_, &napiHandleScope_);
    } else {
      napiHandleScope_ = nullptr;
    }
  }

  ~NapiScope() {
    if (jsr_ && --jsr_->jsEnterState <= 0) {
      jsr_->jsEnterState = 0;
      try {
        js_execute_pending_jobs(env_);
      } catch (...) {
      }
    }
    if (napiHandleScope_) {
      napi_close_handle_scope(env_, napiHandleScope_);
    }
    js_unlock_env(env_);
  }

 private:
  napi_env env_;
  napi_handle_scope napiHandleScope_;
  JSR* jsr_ = nullptr;
};

// Releases every level of the env lock this thread holds, so other threads
// can enter JS while this one runs native code. Multithreaded mode only.
class NapiUnlockScope {
 public:
  explicit NapiUnlockScope(napi_env env) : env_(env) {
    if (!js_releases_lock_in_native_calls()) return;
    jsr_ = JSR::env_to_jsr_cache.Get(env_);
    if (jsr_ == nullptr) return;
    depth_ = jsr_->js_mutex.heldDepth();
    for (int i = 0; i < depth_; i++) jsr_->unlock();
  }

  ~NapiUnlockScope() {
    if (depth_ == 0) return;
    for (int i = 0; i < depth_; i++) jsr_->lock();
    qjs_update_stack_top(env_);
  }

  NapiUnlockScope(const NapiUnlockScope&) = delete;
  NapiUnlockScope& operator=(const NapiUnlockScope&) = delete;

 private:
  napi_env env_;
  JSR* jsr_ = nullptr;
  int depth_ = 0;
};

#define JSEnterScope

#endif //TEST_APP_JSR_H
