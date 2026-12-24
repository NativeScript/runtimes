//
// Created by Ammar Ahmed on 17/01/2025.
//

#ifndef TEST_APP_JSR_COMMON_H
#define TEST_APP_JSR_COMMON_H

#include "js_native_api.h"

#include <atomic>
#include <mutex>
#include <thread>

typedef struct jsr_ns_runtime__ *jsr_ns_runtime;

napi_status js_create_runtime(jsr_ns_runtime* runtime);
napi_status js_create_napi_env(napi_env* env, jsr_ns_runtime runtime);
napi_status js_set_runtime_flags(const char* flags);
napi_status js_lock_env(napi_env env);
napi_status js_unlock_env(napi_env env);

// Multithreaded mode (the app's enableMultithreadedJavascript setting): native
// code may enter JS from any thread under the env lock, and each engine's
// NapiUnlockScope releases that lock while the runtime's own thread runs
// native code. Callbacks from other threads keep the lock until they return,
// so a nested entry always unwinds before the runtime thread resumes; engines
// with a single interpreter stack per runtime rely on that order.
inline std::atomic<bool>& js_multithreaded_flag() {
  static std::atomic<bool> flag{false};
  return flag;
}
inline void js_set_multithreaded(bool enabled) {
  js_multithreaded_flag().store(enabled, std::memory_order_relaxed);
}
inline bool js_is_multithreaded() {
  return js_multithreaded_flag().load(std::memory_order_relaxed);
}
inline bool& js_runtime_thread_flag() {
  static thread_local bool isRuntimeThread = false;
  return isRuntimeThread;
}
inline void js_mark_runtime_thread() { js_runtime_thread_flag() = true; }
inline bool js_releases_lock_in_native_calls() {
  return js_runtime_thread_flag() && js_is_multithreaded();
}

// Recursive env lock that knows how many levels the calling thread holds.
class JsEnvLock {
 public:
  void lock() {
    mutex_.lock();
    if (depth_++ == 0) {
      owner_.store(std::this_thread::get_id(), std::memory_order_relaxed);
    }
  }
  void unlock() {
    if (--depth_ == 0) {
      owner_.store(std::thread::id(), std::memory_order_relaxed);
    }
    mutex_.unlock();
  }
  int heldDepth() const {
    return owner_.load(std::memory_order_relaxed) == std::this_thread::get_id()
               ? depth_
               : 0;
  }

 private:
  std::recursive_mutex mutex_;
  std::atomic<std::thread::id> owner_{};
  int depth_ = 0;
};

napi_status js_free_napi_env(napi_env env);
napi_status js_free_runtime(jsr_ns_runtime runtime);
napi_status js_execute_script(napi_env env,
                              napi_value script,
                              const char *file,
                              napi_value *result);

napi_status js_execute_pending_jobs(napi_env env);

napi_status js_get_engine_ptr(napi_env env, int64_t *engine_ptr);
napi_status js_adjust_external_memory(napi_env env, int64_t changeInBytes, int64_t* externalMemory);

// Copies the leading elements of a packed numeric JS array into `out`. Returns a failure
// status when an element is not a number, and the caller falls back to per-element reads.
napi_status js_get_array_doubles(napi_env env, napi_value array, double* out, uint32_t capacity,
                                 uint32_t* length);
napi_status js_cache_script(napi_env env, const char *source, const char *file);
napi_status js_run_cached_script(napi_env env, const char * file, napi_value script, void* cache, napi_value *result);

/**
 * Compile-time bytecode fast path. The runtime calls this BEFORE reading a
 * module's source, so a precompiled module is never read/compiled as text.
 *
 * `file` is the module's source URL (e.g. "file:///.../app/foo.js"). If it holds
 * precompiled bytecode for this engine, load + run it and set *result to the
 * module wrapper function (mirroring js_execute_script for the equivalent source).
 *
 * The bytecode-loading implementation lives entirely in each engine's jsr.cpp;
 * this is just the thin entry point the module loader calls.
 *
 * Returns:
 *   - napi_ok            : `file` was bytecode; it ran; *result is set.
 *   - napi_cannot_run_js : `file` is NOT bytecode (caller compiles source).
 *                          Detection only peeks the header — no full read — and
 *                          engines without bytecode support always return this.
 *   - other              : `file` was bytecode but failed/threw (do NOT fall back).
 */
napi_status js_run_bytecode_file(napi_env env, const char *file, napi_value *result);

napi_status js_get_runtime_version(napi_env env, napi_value* version);

// Invoked by engine-specific env teardown to execute registered node-api
// cleanup hooks for the environment before it is released.
using js_env_cleanup_hook = void (*)(void*);
napi_status js_add_env_cleanup_hook(napi_env env, js_env_cleanup_hook hook,
                                    void* data);
napi_status js_remove_env_cleanup_hook(napi_env env, js_env_cleanup_hook hook,
                                       void* data);
void js_run_env_cleanup_hooks(napi_env env);

#endif //TEST_APP_JSR_COMMON_H
