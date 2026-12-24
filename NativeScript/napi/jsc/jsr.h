//
// Created by Ammar Ahmed on 01/12/2024.
//

#ifndef TEST_APP_JSR_H
#define TEST_APP_JSR_H

#include "jsc-api.h"
#include "jsr_common.h"

class NapiScope {
 public:
  explicit NapiScope(napi_env env, bool openHandle = true) : env_(env) {
    // Serialize this host->JS entry against all other threads
    // (background-thread JNI callbacks, timers, workers). The lock is a per-env
    // recursive mutex, so a nested NapiScope on the same thread re-enters
    // rather than deadlocking. JSC drains its own microtask queue when the
    // outermost API call returns, so unlike QuickJS we don't drain jobs here.
    js_lock_env(env_);
    //        napi_open_handle_scope(env_, &napiHandleScope_);
  }

  ~NapiScope() {
    //        napi_close_handle_scope(env_, napiHandleScope_);
    js_unlock_env(env_);
  }

 private:
  napi_env env_;
  napi_handle_scope napiHandleScope_;
};

int js_env_lock_depth(napi_env env);

// Releases every level of the env lock this thread holds, so other threads
// can enter JS while this one runs native code. Multithreaded mode only.
class NapiUnlockScope {
 public:
  explicit NapiUnlockScope(napi_env env) : env_(env) {
    if (!js_releases_lock_in_native_calls()) return;
    depth_ = js_env_lock_depth(env_);
    for (int i = 0; i < depth_; i++) js_unlock_env(env_);
  }

  ~NapiUnlockScope() {
    for (int i = 0; i < depth_; i++) js_lock_env(env_);
  }

  NapiUnlockScope(const NapiUnlockScope&) = delete;
  NapiUnlockScope& operator=(const NapiUnlockScope&) = delete;

 private:
  napi_env env_;
  int depth_ = 0;
};

#define JSEnterScope

#endif  // TEST_APP_JSR_H
