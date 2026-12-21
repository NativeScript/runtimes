//
// Created by Ammar Ahmed on 01/12/2024.
//

#ifndef TEST_APP_JSR_H
#define TEST_APP_JSR_H
#include "jsr_common.h"
#include "napi_env_quickjs.h"
#include "mutex"
#include <map>
#include "ConcurrentMap.h"

class JSR {
public:
    JSR();
    JsEnvLock js_mutex;
    // Depth of nested JS scopes entered from the host (see NapiScope). We drain
    // the pending-job (microtask) queue once this returns to 0, i.e. when the
    // native call stack has fully unwound back out of JS.
    int jsEnterState = 0;
    void lock() {
        js_mutex.lock();
    }
    void unlock() {
        js_mutex.unlock();
    }

    static tns::ConcurrentMap<napi_env, JSR *> env_to_jsr_cache;
};

class NapiScope {
public:
    explicit NapiScope(napi_env env, bool open_handle = true)
            : env_(env)
    {
        js_lock_env(env_);
        // TODO: UPDATE STACK TOP HERE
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
        // Drain the microtask queue only when the outermost JS scope unwinds so
        // that promise continuations (async/await) run — mirroring how a JS
        // engine empties its job queue once control returns to the host.
        // Draining at a nested depth would run continuations while JS is still
        // on the stack. A throwing job must never escape a destructor.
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
    explicit NapiUnlockScope(napi_env env) {
        if (!js_releases_lock_in_native_calls()) return;
        jsr_ = JSR::env_to_jsr_cache.Get(env);
        if (jsr_ == nullptr) return;
        depth_ = jsr_->js_mutex.heldDepth();
        for (int i = 0; i < depth_; i++) jsr_->unlock();
    }

    ~NapiUnlockScope() {
        for (int i = 0; i < depth_; i++) jsr_->lock();
    }

    NapiUnlockScope(const NapiUnlockScope&) = delete;
    NapiUnlockScope& operator=(const NapiUnlockScope&) = delete;

private:
    JSR* jsr_ = nullptr;
    int depth_ = 0;
};

#define JSEnterScope

#endif //TEST_APP_JSR_H
