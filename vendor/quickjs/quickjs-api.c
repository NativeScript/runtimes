#include <assert.h>
#include <limits.h>
#include <quickjs.h>
#include <stdatomic.h>
#include <stddef.h>
#include <sys/queue.h>

#include "js_native_api.h"
#include "quicks-runtime.h"

#ifndef __QJS_NG__
#include "cutils.h"
#endif

#ifdef __ANDROID__

#include <android/log.h>

#endif

#ifdef USE_MIMALLOC

#include "mimalloc.h"

#else

// mimalloc was dropped; these map the mi_* call sites onto the platform
// allocator. There is no portable spelling of malloc_usable_size, hence the
// per-platform split.
#include <stdlib.h>

#if defined(__APPLE__)
#include <malloc/malloc.h>
#define mi_malloc_usable_size(ptr) malloc_size(ptr)
#else
#include <malloc.h>
#define mi_malloc_usable_size(ptr) malloc_usable_size(ptr)
#endif

#define mi_malloc(size) malloc(size)

#define mi_calloc(count, size) calloc(count, size)

#define mi_zalloc(size) calloc(1, size)

#define mi_free(ptr) free(ptr)

#define mi_realloc(ptr, size) realloc(ptr, size)

#endif

#ifdef USE_MIMALLOC

#ifdef __QJS_NG__
static void* js_mi_calloc(void* opaque, size_t count, size_t size) {
  return mi_heap_calloc((mi_heap_t*)opaque, count, size);
}

static void* js_mi_malloc(void* opaque, size_t size) {
  return mi_heap_malloc((mi_heap_t*)opaque, size);
}

static void js_mi_free(void* opaque, void* ptr) {
  if (!ptr) return;
  mi_free(ptr);
}

static void* js_mi_realloc(void* opaque, void* ptr, size_t size) {
  return mi_heap_realloc((mi_heap_t*)opaque, ptr, size);
}

static const JSMallocFunctions mi_mf = {js_mi_calloc, js_mi_malloc, js_mi_free,
                                        js_mi_realloc, mi_malloc_usable_size};
#endif

#ifndef __QJS_NG__

#if defined(__APPLE__)
#define MALLOC_OVERHEAD 0
#else
#define MALLOC_OVERHEAD 8
#endif

static void* js_def_malloc(JSMallocState* s, size_t size) {
  void* ptr;

  /* Do not allocate zero bytes: behavior is platform dependent */
  assert(size != 0);

  if (unlikely(s->malloc_size + size > s->malloc_limit)) return NULL;

  ptr = mi_malloc(size);
  if (!ptr) return NULL;

  s->malloc_count++;
  s->malloc_size += mi_malloc_usable_size(ptr) + MALLOC_OVERHEAD;
  return ptr;
}

static void js_def_free(JSMallocState* s, void* ptr) {
  if (!ptr) return;

  s->malloc_count--;
  s->malloc_size -= mi_malloc_usable_size(ptr) + MALLOC_OVERHEAD;
  mi_free(ptr);
}

static void* js_def_realloc(JSMallocState* s, void* ptr, size_t size) {
  size_t old_size;

  if (!ptr) {
    if (size == 0) return NULL;
    return js_def_malloc(s, size);
  }
  old_size = mi_malloc_usable_size(ptr);
  if (size == 0) {
    s->malloc_count--;
    s->malloc_size -= old_size + MALLOC_OVERHEAD;
    mi_free(ptr);
    return NULL;
  }
  if (s->malloc_size + size - old_size > s->malloc_limit) return NULL;

  ptr = mi_realloc(ptr, size);
  if (!ptr) return NULL;

  s->malloc_size += mi_malloc_usable_size(ptr) - old_size;
  return ptr;
}

static const JSMallocFunctions mi_mf = {
    js_def_malloc,
    js_def_free,
    js_def_realloc,
    mi_malloc_usable_size,
};

#endif

#endif

/**
 * --------------------------------------
 *      SAFE LIST TRANSVERSAL MACROS
 * --------------------------------------
 */

#ifndef SLIST_FOREACH_SAFE
#define SLIST_FOREACH_SAFE(var, head, field, tvar) \
  for ((var) = SLIST_FIRST((head));                \
       (var) && ((tvar) = SLIST_NEXT((var), field), 1); (var) = (tvar))
#endif

#ifndef LIST_FOREACH_SAFE
#define LIST_FOREACH_SAFE(var, head, field, tvar) \
  for ((var) = LIST_FIRST((head));                \
       (var) && ((tvar) = LIST_NEXT((var), field), 1); (var) = (tvar))
#endif

/**
 * --------------------------------------
 *         NAPI UNDEFINED AND NULL
 * --------------------------------------
 */
static JSValueConst JSUndefined = JS_UNDEFINED;
static JSValueConst JSNull = JS_NULL;

/**
 * --------------------------------------
 *         NAPI DATA STRUCTURES
 * --------------------------------------
 */

typedef enum { HANDLE_STACK_ALLOCATED, HANDLE_HEAP_ALLOCATED } HandleType;

typedef struct Handle {
  JSValue value;  // size_t * 2
  SLIST_ENTRY(Handle)
  node;  // size_t

  HandleType type;
} Handle;

typedef struct napi_handle_scope__ {
  LIST_ENTRY(napi_handle_scope__)
  node;  // size_t
  SLIST_HEAD(, Handle)
  handleList;  // size_t
  bool escapeCalled;
  Handle stackHandles[8];
  int handleCount;
  HandleType type;
} napi_handle_scope__;

typedef struct napi_ref__ {
  JSValue value;  // size_t * 2
  LIST_ENTRY(napi_ref__)
  node;                    // size_t * 2
  uint8_t referenceCount;  // 8
} napi_ref__;

typedef struct napi_deferred__ {
  napi_value resolve;
  napi_value reject;
} napi_deferred__;

typedef struct ExternalInfo {
  void* data;                      // size_t
  void* finalizeHint;              // size_t
  napi_finalize finalizeCallback;  // size_t
} ExternalInfo;

#ifdef USE_HOST_OBJECT
typedef struct NapiHostObjectInfo {
  void* data;
  napi_finalize finalize_cb;
  napi_host_object_methods methods;
} NapiHostObjectInfo;
#endif

typedef struct JsAtoms {
  JSAtom napi_external;
  JSAtom registerFinalizer;
  JSAtom constructor;
  JSAtom prototype;
  JSAtom napi_buffer;
  JSAtom NAPISymbolFor;
  JSAtom object;
  JSAtom freeze;
  JSAtom seal;
  JSAtom Symbol;
  JSAtom length;
  JSAtom is;
  JSAtom byteLength;
  JSAtom buffer;
  JSAtom byteOffset;
  JSAtom name;
  JSAtom napi_typetag;
  JSAtom weakref;
} JsAtoms;

typedef struct napi_env__ {
  JSValue referenceSymbolValue;  // size_t * 2
  napi_runtime runtime;          // size_t
  JSContext* context;            // size_t
  LIST_HEAD(, napi_handle_scope__)
  handleScopeList;  // size_t
  LIST_HEAD(, napi_ref__)
  referencesList;  // size_t
  bool isThrowNull;
  ExternalInfo* instanceData;
  JSValue finalizationRegistry;
  napi_extended_error_info last_error;
  JsAtoms atoms;
  ExternalInfo* gcBefore;
  ExternalInfo* gcAfter;
  int64_t usedMemory;
} napi_env__;

typedef struct napi_runtime__ {
  JSRuntime* runtime;            // size_t
  JSClassID constructorClassId;  // uint32_t
  JSClassID functionClassId;     // uint32_t
  JSClassID externalClassId;     // uint32_t
  JSClassID napiHostObjectClassId;
} napi_runtime__;

typedef struct napi_callback_info__ {
  JSValueConst newTarget;  // size_t * 2
  JSValueConst thisArg;    // size_t * 2
  JSValueConst* argv;      // size_t * 2
  void* data;              // size_t
  int argc;
} napi_callback_info__;

typedef struct FunctionInfo {
  void* data;              // size_t
  napi_callback callback;  // size_t
} FunctionInfo;

typedef struct ExternalBufferInfo {
  void* hint;
  napi_finalize finalize_cb;
} ExternalBufferInfo;

/**
 * MICROTASK HANDLING
 *
 * The microtask queue is drained by NapiScope (see quickjs/jsr.h) once the
 * native call stack fully unwinds back out of JS — the same scope-depth model
 * used by the Hermes and PrimJS engines. qjs_execute_pending_jobs below is the
 * pump it calls; there is no longer any per-napi-call js_enter/js_exit here.
 */

/**
 * --------------------------------------
 *       NAPI DATA FINALIZERS
 * --------------------------------------
 */

static void function_finalizer(JSRuntime* rt, JSValue val) {
  napi_env env = (napi_env)JS_GetRuntimeOpaque(rt);
  FunctionInfo* functionInfo =
      (FunctionInfo*)JS_GetOpaque(val, env->runtime->functionClassId);
  mi_free(functionInfo);
}

static void external_finalizer(JSRuntime* rt, JSValue val) {
  napi_env env = (napi_env)JS_GetRuntimeOpaque(rt);
  ExternalInfo* externalInfo = JS_GetOpaque(val, env->runtime->externalClassId);
  if (externalInfo == NULL) {
    return;
  }
  if (externalInfo->finalizeCallback != NULL) {
    externalInfo->finalizeCallback(env, externalInfo->data,
                                   externalInfo->finalizeHint);
  }
  mi_free(externalInfo);
}

static void buffer_finalizer(JSRuntime* rt, void* opaque, void* data) {
  napi_env env = (napi_env)JS_GetRuntimeOpaque(rt);
  ExternalBufferInfo* external_buffer_info = opaque;
  if (external_buffer_info->finalize_cb) {
    external_buffer_info->finalize_cb(env, data, external_buffer_info->hint);
  }
  mi_free(external_buffer_info);
}

/**
 * -------------------------------------
 *      NAPI ERROR MANAGEMENT
 * -------------------------------------
 */

static inline napi_status napi_set_last_error(napi_env env,
                                              napi_status error_code,
                                              const char* error_message,
                                              uint32_t engine_error_code,
                                              void* engine_reserved) {
  if (error_code == napi_ok && env->last_error.error_code == napi_ok)
    return napi_ok;

  env->last_error.error_code = error_code;
  env->last_error.engine_error_code = engine_error_code || 0;
  env->last_error.engine_reserved = engine_reserved;
  env->last_error.error_message = error_message;

  return error_code;
}

static inline napi_status napi_clear_last_error(napi_env env) {
  if (env->last_error.error_code == napi_ok) return napi_ok;
  return napi_set_last_error(env, napi_ok, NULL, 0, NULL);
}

/**
 * --------------------------------------
 *              NAPI MACROS
 * --------------------------------------
 */

#define TRUTHY(expr) __builtin_expect(expr, false)

#define RETURN_STATUS_IF_FALSE(condition, status)           \
  if (__builtin_expect(!(condition), false)) {              \
    return napi_set_last_error(env, status, NULL, 0, NULL); \
  }

#define CHECK_NAPI(expr)                                      \
  {                                                           \
    napi_status status = expr;                                \
    if (__builtin_expect(status != napi_ok, false)) {         \
      return napi_set_last_error(env, status, NULL, 0, NULL); \
    }                                                         \
  }

#define CHECK_ARG(arg)                                                \
  if (__builtin_expect(!(arg), false)) {                              \
    return napi_set_last_error(env, napi_invalid_arg, NULL, 0, NULL); \
  }

#define NAPI_PREAMBLE(env)                                                    \
  {                                                                           \
    CHECK_ARG(env)                                                            \
    JSValue exceptionValue = JS_GetException((env)->context);                 \
    if (__builtin_expect(JS_IsException(exceptionValue), false)) {            \
      print_exception(env, exceptionValue);                                   \
      return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL); \
    }                                                                         \
    RETURN_STATUS_IF_FALSE(!(env)->isThrowNull, napi_pending_exception)       \
  }

#ifndef NDEBUG
static const char* const FUNCTION_CLASS_ID_ZERO =
    "functionClassId must not be 0.";
#endif

/**
 * --------------------------------------
 *        NAPI HANDLE SCOPES
 * --------------------------------------
 */

static inline napi_status CreateJSValueHandle(napi_env env, JSValue value,
                                              struct Handle** result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  RETURN_STATUS_IF_FALSE(!LIST_EMPTY(&env->handleScopeList),
                         napi_handle_scope_mismatch)

  napi_handle_scope handleScope = LIST_FIRST(&env->handleScopeList);

  if (handleScope->handleCount < 8) {
    Handle* handle = &handleScope->stackHandles[handleScope->handleCount];
    handle->type = HANDLE_STACK_ALLOCATED;
    *result = handle;
    handleScope->handleCount++;
  } else {
    *result = (Handle*)mi_malloc(sizeof(Handle));
    (*result)->type = HANDLE_HEAP_ALLOCATED;
  }

  (*result)->value = value;
  SLIST_INSERT_HEAD(&handleScope->handleList, *result, node);

  return napi_clear_last_error(env);
}

static inline napi_status CreateScopedResult(napi_env env, JSValue value,
                                             napi_value* result) {
  struct Handle* jsValueHandle;
  napi_status status = CreateJSValueHandle(env, value, &jsValueHandle);
  if (status != napi_ok) {
    JS_FreeValue(env->context, value);
    return napi_set_last_error(env, status, NULL, 0, NULL);
  }
  *result = (napi_value)&jsValueHandle->value;
  return napi_clear_last_error(env);
}

#define NAPI_OPEN_HANDLE_SCOPE               \
  napi_handle_scope__ handleScope;           \
  handleScope.type = HANDLE_STACK_ALLOCATED; \
  handleScope.handleCount = 0;               \
  handleScope.escapeCalled = false;          \
  SLIST_INIT(&handleScope.handleList);       \
  LIST_INSERT_HEAD(&env->handleScopeList, &handleScope, node);

#define NAPI_CLOSE_HANDLE_SCOPE                                           \
  Handle *handle, *tempHandle;                                            \
  SLIST_FOREACH_SAFE(handle, &handleScope.handleList, node, tempHandle) { \
    JS_FreeValue(env->context, handle->value);                            \
    handle->value = JSUndefined;                                          \
    SLIST_REMOVE(&handleScope.handleList, handle, Handle, node);          \
    mi_free(handle);                                                      \
  }                                                                       \
  LIST_REMOVE(&handleScope, node);

napi_status napi_open_handle_scope(napi_env env, napi_handle_scope* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  napi_handle_scope__* handleScope =
      (napi_handle_scope__*)mi_malloc(sizeof(napi_handle_scope__));

  RETURN_STATUS_IF_FALSE(handleScope, napi_handle_scope_mismatch)
  handleScope->type = HANDLE_HEAP_ALLOCATED;
  handleScope->handleCount = 0;
  handleScope->escapeCalled = false;
  *result = handleScope;
  SLIST_INIT(&(*result)->handleList);

  LIST_INSERT_HEAD(&env->handleScopeList, *result, node);

  return napi_clear_last_error(env);
}

napi_status napi_close_handle_scope(napi_env env, napi_handle_scope scope) {
  CHECK_ARG(env)
  CHECK_ARG(scope)

  assert(LIST_FIRST(&env->handleScopeList) == scope &&
         "napi_close_handle_scope() or napi_close_escapable_handle_scope() "
         "should follow FILO rule.");

  Handle *handle, *tempHandle;
  SLIST_FOREACH_SAFE(handle, &scope->handleList, node, tempHandle) {
    JS_FreeValue(env->context, handle->value);
    handle->value = JSUndefined;

    // Instead of freeing, return the handle to the pool for reuse
    SLIST_REMOVE(&scope->handleList, handle, Handle, node);
    if (handle->type == HANDLE_HEAP_ALLOCATED) {
      mi_free(handle);
    }
  }

  LIST_REMOVE(scope, node);
  mi_free(scope);

  return napi_clear_last_error(env);
}

napi_status napi_open_escapable_handle_scope(
    napi_env env, napi_escapable_handle_scope* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  napi_handle_scope__* handleScope =
      (napi_handle_scope__*)mi_malloc(sizeof(napi_handle_scope__));
  handleScope->type = HANDLE_HEAP_ALLOCATED;
  handleScope->handleCount = 0;
  RETURN_STATUS_IF_FALSE(handleScope, napi_handle_scope_mismatch)
  SLIST_INIT(&handleScope->handleList);
  handleScope->escapeCalled = false;
  LIST_INSERT_HEAD(&env->handleScopeList, handleScope, node);

  *result = (napi_escapable_handle_scope)handleScope;

  return napi_clear_last_error(env);
}

napi_status napi_close_escapable_handle_scope(
    napi_env env, napi_escapable_handle_scope escapableScope) {
  CHECK_ARG(env)
  CHECK_ARG(escapableScope)

  // Escapable scopes share the napi_handle_scope__ representation; the public
  // type is opaque and distinct, so cast to operate on the members.
  napi_handle_scope__* scope = (napi_handle_scope__*)escapableScope;

  assert(LIST_FIRST(&env->handleScopeList) == scope &&
         "napi_close_handle_scope() or napi_close_escapable_handle_scope() "
         "should follow FILO rule.");

  Handle *handle, *tempHandle;
  SLIST_FOREACH_SAFE(handle, &scope->handleList, node, tempHandle) {
    JS_FreeValue(env->context, handle->value);
    handle->value = JSUndefined;

    // Instead of freeing, return the handle to the pool for reuse
    SLIST_REMOVE(&scope->handleList, handle, Handle, node);
    if (handle->type == HANDLE_HEAP_ALLOCATED) {
      mi_free(handle);
    }
  }

  LIST_REMOVE(scope, node);
  mi_free(scope);

  return napi_clear_last_error(env);
}

napi_status napi_escape_handle(napi_env env, napi_escapable_handle_scope scope,
                               napi_value escapee, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(scope)
  CHECK_ARG(escapee)

  // Escapable scopes share the napi_handle_scope__ representation; the public
  // type is opaque and distinct, so cast to operate on the members.
  napi_handle_scope__* hs = (napi_handle_scope__*)scope;

  RETURN_STATUS_IF_FALSE(!hs->escapeCalled, napi_escape_called_twice)
  // Get the outer handle scope
  napi_handle_scope handleScope = LIST_NEXT(hs, node);
  RETURN_STATUS_IF_FALSE(handleScope, napi_handle_scope_mismatch)

  Handle* handle = (Handle*)mi_malloc(sizeof(Handle));

  RETURN_STATUS_IF_FALSE(handle, napi_handle_scope_mismatch)

  hs->escapeCalled = true;
  handle->value = JS_DupValue(env->context, *((JSValue*)escapee));
  SLIST_INSERT_HEAD(&handleScope->handleList, handle, node);

  if (result != NULL) {
    *result = (napi_value)&handle->value;
  }

  return napi_clear_last_error(env);
}

/**
 * --------------------------------------
 *              EXCEPTIONS
 * --------------------------------------
 */

napi_status napi_throw(napi_env env, napi_value error) {
  CHECK_ARG(env)
  CHECK_ARG(error)

  JS_Throw(env->context, JS_IsNull((*(JSValue*)error))
                             ? JSNull
                             : JS_DupValue(env->context, *((JSValue*)error)));

  return napi_clear_last_error(env);
}

// JS_NewError only makes plain errors, which fail an instanceof check.
static JSValue NewErrorOfType(JSContext* context, const char* type) {
  JSValue global = JS_GetGlobalObject(context);
  JSValue constructor = JS_GetPropertyStr(context, global, type);
  JSValue error = JS_CallConstructor(context, constructor, 0, NULL);
  JS_FreeValue(context, constructor);
  JS_FreeValue(context, global);
  if (JS_IsException(error)) {
    JS_FreeValue(context, JS_GetException(context));
    return JS_NewError(context);
  }
  return error;
}

napi_status napi_throw_error(napi_env env, const char* code, const char* msg) {
  CHECK_ARG(env)
  CHECK_ARG(msg)
  if (JS_HasException(env->context)) {
    return napi_pending_exception;
  }

  JSValue error = JS_NewError(env->context);
  JS_SetPropertyStr(env->context, error, "message",
                    JS_NewString(env->context, msg));

  if (code != NULL) {
    JS_SetPropertyStr(env->context, error, "code",
                      JS_NewString(env->context, code));
  }

  JS_Throw(env->context, error);

  return napi_clear_last_error(env);
}

napi_status napi_throw_range_error(napi_env env, const char* code,
                                   const char* msg) {
  CHECK_ARG(env)
  CHECK_ARG(msg)

  if (JS_HasException(env->context)) {
    return napi_pending_exception;
  }

  JSValue error = NewErrorOfType(env->context, "RangeError");
  JS_SetPropertyStr(env->context, error, "message",
                    JS_NewString(env->context, msg));

  if (code != NULL) {
    JS_SetPropertyStr(env->context, error, "code",
                      JS_NewString(env->context, code));
  }

  JS_Throw(env->context, error);

  return napi_clear_last_error(env);
}

napi_status napi_throw_type_error(napi_env env, const char* code,
                                  const char* msg) {
  CHECK_ARG(env)
  CHECK_ARG(msg)

  if (JS_HasException(env->context)) {
    return napi_pending_exception;
  }

  JSValue error = NewErrorOfType(env->context, "TypeError");
  JS_SetPropertyStr(env->context, error, "message",
                    JS_NewString(env->context, msg));

  if (code != NULL) {
    JS_SetPropertyStr(env->context, error, "code",
                      JS_NewString(env->context, code));
  }

  JS_Throw(env->context, error);

  return napi_clear_last_error(env);
}

napi_status napi_is_exception_pending(napi_env env, bool* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  *result = JS_HasException(env->context);

  return napi_clear_last_error(env);
}

napi_status napi_get_and_clear_last_exception(napi_env env,
                                              napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)
  CHECK_ARG(env->context)

  JSValue exceptionValue = JS_GetException(env->context);

  if (JS_IsUninitialized(exceptionValue) || JS_IsNull(exceptionValue)) {
    *result = (napi_value)&JSUndefined;
    return napi_clear_last_error(env);
  }

  return CreateScopedResult(env, exceptionValue, result);
}

napi_status napi_get_last_error_info(napi_env env,
                                     const napi_extended_error_info** result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  *result = env->last_error.error_code == napi_ok ? NULL : &env->last_error;

  return napi_clear_last_error(env);
}

napi_status napi_create_error(napi_env env, napi_value code, napi_value msg,
                              napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(msg);
  CHECK_ARG(result)

  JSValue error = JS_NewError(env->context);
  JS_SetPropertyStr(env->context, error, "message",
                    JS_DupValue(env->context, *((JSValue*)msg)));

  if (code != NULL) {
    JS_SetPropertyStr(env->context, error, "code",
                      JS_DupValue(env->context, *((JSValue*)code)));
  }

  return CreateScopedResult(env, error, result);
}

napi_status napi_create_type_error(napi_env env, napi_value code,
                                   napi_value msg, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  JSValue error = NewErrorOfType(env->context, "TypeError");
  JS_SetPropertyStr(env->context, error, "message",
                    JS_DupValue(env->context, *((JSValue*)msg)));

  if (code != NULL) {
    JS_SetPropertyStr(env->context, error, "code",
                      JS_DupValue(env->context, *((JSValue*)code)));
  }

  return CreateScopedResult(env, error, result);
}

napi_status napi_create_range_error(napi_env env, napi_value code,
                                    napi_value msg, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  JSValue error = NewErrorOfType(env->context, "RangeError");
  JS_SetPropertyStr(env->context, error, "message",
                    JS_DupValue(env->context, *((JSValue*)msg)));

  if (code != NULL) {
    JS_SetPropertyStr(env->context, error, "code",
                      JS_DupValue(env->context, *((JSValue*)code)));
  }

  return CreateScopedResult(env, error, result);
}

napi_status napi_create_syntax_error(napi_env env, napi_value code,
                                     napi_value msg, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  JSValue error = NewErrorOfType(env->context, "SyntaxError");
  JS_SetPropertyStr(env->context, error, "message",
                    JS_DupValue(env->context, *((JSValue*)msg)));

  if (code != NULL) {
    JS_SetPropertyStr(env->context, error, "code",
                      JS_DupValue(env->context, *((JSValue*)code)));
  }

  return CreateScopedResult(env, error, result);
}

/**
 * --------------------------------------
 *        REFERENCE MANAGEMENT
 * --------------------------------------
 */

napi_status napi_create_reference(napi_env env, napi_value value,
                                  uint32_t initialRefCount, napi_ref* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  *result = (napi_ref__*)mi_malloc(sizeof(napi_ref__));
  RETURN_STATUS_IF_FALSE(*result, napi_generic_failure)

  JSValue jsValue = *((JSValue*)value);

  if (JS_IsUndefined(jsValue)) {
    (*result)->value = JS_UNDEFINED;
    (*result)->referenceCount = 0;
    LIST_INSERT_HEAD(&env->referencesList, *result, node);
    return napi_clear_last_error(env);
  }

  if (initialRefCount == 0) {
    JSValue global = JS_GetGlobalObject(env->context);
    JSValue JS_WeakRef_Ctor =
        JS_GetProperty(env->context, global, env->atoms.weakref);
    JSValue args[1] = {jsValue};
    JSValue weak_ref =
        JS_CallConstructor(env->context, JS_WeakRef_Ctor, 1, args);

    JS_FreeValue(env->context, global);
    JS_FreeValue(env->context, JS_WeakRef_Ctor);
    (*result)->referenceCount = 0;
    (*result)->value = weak_ref;
  } else {
    (*result)->referenceCount = initialRefCount;
    (*result)->value = JS_DupValue(env->context, jsValue);
  }

  LIST_INSERT_HEAD(&env->referencesList, *result, node);

  return napi_clear_last_error(env);
}

napi_status napi_reference_ref(napi_env env, napi_ref ref, uint32_t* result) {
  CHECK_ARG(env)
  CHECK_ARG(ref)

  if (!ref->referenceCount) {
    JSValue value = JS_WeakRef_Deref(env->context, ref->value);
    JS_FreeValue(env->context, ref->value);
    ref->value = value;
  }

  uint8_t count = ++ref->referenceCount;
  if (result) {
    *result = count;
  }

  return napi_clear_last_error(env);
}

napi_status napi_reference_unref(napi_env env, napi_ref ref, uint32_t* result) {
  CHECK_ARG(env)
  CHECK_ARG(ref)

  RETURN_STATUS_IF_FALSE(ref->referenceCount, napi_generic_failure)

  if (ref->referenceCount == 1) {
    JSValue global = JS_GetGlobalObject(env->context);
    JSValue JS_WeakRef_Ctor =
        JS_GetProperty(env->context, global, env->atoms.weakref);

    JSValue args[1] = {ref->value};
    JSValue weak_ref =
        JS_CallConstructor(env->context, JS_WeakRef_Ctor, 1, args);
    JS_FreeValue(env->context, global);
    JS_FreeValue(env->context, JS_WeakRef_Ctor);
    JS_FreeValue(env->context, ref->value);
    ref->value = weak_ref;
  }

  uint8_t count = --ref->referenceCount;
  if (result) {
    *result = count;
  }

  return napi_clear_last_error(env);
}

napi_status napi_get_reference_value(napi_env env, napi_ref ref,
                                     napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(ref)
  CHECK_ARG(result)

  *result = NULL;

  if (!ref->referenceCount && JS_IsUndefined(ref->value)) {
    return napi_clear_last_error(env);
  }

  JSValue value;
  if (ref->referenceCount > 0) {
    value = JS_DupValue(env->context, ref->value);
  } else {
    value = JS_WeakRef_Deref(env->context, ref->value);
    if (JS_IsUndefined(value)) {
      return napi_clear_last_error(env);
    }
  }

  return CreateScopedResult(env, value, result);
}

napi_status napi_delete_reference(napi_env env, napi_ref ref) {
  CHECK_ARG(env)
  CHECK_ARG(ref)

  if (!JS_IsUndefined(ref->value)) {
    JS_FreeValue(env->context, ref->value);
    ref->value = JSUndefined;
  }

  LIST_REMOVE(ref, node);

  mi_free(ref);

  return napi_clear_last_error(env);
}

/**
 * --------------------------------------
 *      NATIVE TO JS VALUE CONVERSION
 * --------------------------------------
 */

napi_status napi_create_string_latin1(napi_env env, const char* str,
                                      size_t length, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)
  CHECK_ARG(str)

  JSValue value = JS_NewStringLen(
      env->context, str, (length == NAPI_AUTO_LENGTH) ? strlen(str) : length);
  return CreateScopedResult(env, value, result);
}

size_t char16_t_length(const char16_t* str) {
  size_t length = 0;

  while (str[length] != 0) {
    ++length;
  }

  return length;
}

napi_status napi_create_string_utf16(napi_env env, const char16_t* str,
                                     size_t length, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)
  CHECK_ARG(str)

  JSValue value = JS_NewString16(
      env->context, (uint16_t*)str,
      length == NAPI_AUTO_LENGTH ? (int)char16_t_length(str) : (int)length);

  return CreateScopedResult(env, value, result);
}

napi_status napi_create_string_utf8(napi_env env, const char* str,
                                    size_t length, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)
  CHECK_ARG(str)

  JSValue value = JS_NewStringLen(
      env->context, str, (length == NAPI_AUTO_LENGTH) ? strlen(str) : length);

  return CreateScopedResult(env, value, result);
}

napi_status napi_create_int32(napi_env env, int32_t value, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  JSValue jsValue = JS_NewInt32(env->context, value);

  return CreateScopedResult(env, jsValue, result);
}

napi_status napi_create_uint32(napi_env env, uint32_t value,
                               napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  JSValue jsValue = JS_NewInt64(env->context, value);
  return CreateScopedResult(env, jsValue, result);
}

napi_status napi_create_int64(napi_env env, int64_t value, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  JSValue jsValue = JS_NewInt64(env->context, value);
  return CreateScopedResult(env, jsValue, result);
}

napi_status napi_create_uint64(napi_env env, uint64_t value,
                               napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  JSValue jsValue = JS_NewInt64(env->context, value);
  return CreateScopedResult(env, jsValue, result);
}

napi_status napi_create_double(napi_env env, double value, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  JSValue jsValue = JS_NewFloat64(env->context, value);
  return CreateScopedResult(env, jsValue, result);
}

JSValue JS_CreateBigIntWords(JSContext* context, int signBit, size_t wordCount,
                             const uint64_t* words) {
  JSValue thisVar = JS_UNDEFINED;
  const size_t Count = 20;
  const size_t Two = 2;
  if (wordCount <= 0 || wordCount > Count || words == NULL) {
    return JS_EXCEPTION;
  }

  JSValue signValue = JS_NewInt32(context, (signBit % Two));
  if (JS_IsException(signValue)) {
    return JS_EXCEPTION;
  }

  JSValue wordsValue = JS_NewArray(context);
  if (JS_IsException(wordsValue)) {
    return JS_EXCEPTION;
  }

  for (size_t i = 0; i < wordCount; i++) {
    // shift 32 bits right to get high bit
    JSValue idxValueHigh = JS_NewUint32(context, (uint32_t)(words[i] >> 32));
    // gets lower 32 bits
    JSValue idxValueLow =
        JS_NewUint32(context, (uint32_t)(words[i] & 0xFFFFFFFF));
    if (!(JS_IsException(idxValueHigh)) && !(JS_IsException(idxValueLow))) {
      JS_SetPropertyUint32(context, wordsValue, (i * Two), idxValueHigh);
      JS_SetPropertyUint32(context, wordsValue, (i * Two + 1), idxValueLow);
    }
  }

  JSValue argv[2] = {signValue, wordsValue};
  JSValue global = JS_GetGlobalObject(context);
  JSValue CreateBigIntWords =
      JS_GetPropertyStr(context, global, "CreateBigIntWords");

  JSValue ret =
      JS_Call(context, CreateBigIntWords, thisVar, 2, (JSValue*)&argv);
  JS_FreeValue(context, global);
  JS_FreeValue(context, CreateBigIntWords);
  JS_FreeValue(context, signValue);
  JS_FreeValue(context, wordsValue);
  return ret;
}

bool ParseBigIntWordsInternal(JSContext* context, JSValue value, int* signBit,
                              size_t* wordCount, uint64_t* words) {
  int cntValue = 0;
  if (wordCount == NULL) {
    return false;
  }

  JSValue jsValue = JS_GetPropertyStr(context, value, "count");
  if (!JS_IsException(jsValue)) {
    JS_ToInt32(context, &cntValue, jsValue);
    JS_FreeValue(context, jsValue);
  } else {
    return false;
  }

  if (signBit == NULL && words == NULL) {
    *wordCount = cntValue;
    return true;
  } else if (signBit != NULL && words != NULL) {
    cntValue = (cntValue > *wordCount) ? *wordCount : cntValue;
    jsValue = JS_GetPropertyStr(context, value, "sign");
    if (!JS_IsException(jsValue)) {
      int sigValue = 0;
      JS_ToInt32(context, &sigValue, jsValue);
      *signBit = sigValue;
      JS_FreeValue(context, jsValue);
    }

    jsValue = JS_GetPropertyStr(context, value, "words");
    if (!JS_IsException(jsValue)) {
      JSValue element;
      int64_t cValue = 0;
      for (uint32_t i = 0; i < (uint32_t)cntValue; i++) {
        element = JS_GetPropertyUint32(context, jsValue, i);
        JS_ToInt64Ext(context, &cValue, element);
        JS_FreeValue(context, element);
        words[i] = (uint64_t)cValue;
      }
      JS_FreeValue(context, jsValue);
      *wordCount = cntValue;
      return true;
    }
  }
  return false;
}

bool JS_GetBigIntWords(JSContext* context, JSValue value, int* signBit,
                       size_t* wordCount, uint64_t* words) {
  bool rev = false;
  JSValue thisVar = JS_UNDEFINED;
  if (wordCount == NULL) {
    return false;
  }

  JSValue global = JS_GetGlobalObject(context);
  JSValue GetBigIntWords = JS_GetPropertyStr(context, global, "GetBigIntWords");
  JSValue bigObj = JS_Call(context, GetBigIntWords, JS_UNDEFINED, 1, &value);

  if (!JS_IsException(bigObj)) {
    if (JS_IsObject(bigObj)) {
      rev =
          ParseBigIntWordsInternal(context, bigObj, signBit, wordCount, words);
    }
  }

  JS_FreeValue(context, global);
  JS_FreeValue(context, GetBigIntWords);
  JS_FreeValue(context, bigObj);
  return rev;
}

// typedef struct JS_BigFloatExt {
//     JSRefCountHeader header;
//     bf_t num;
// } JS_BigFloatExt;
//
// bool JS_ToInt64WithBigInt(JSContext *context, JSValueConst value, int64_t
// *pres, bool *lossless) {
//     if (pres == NULL || lossless == NULL) {
//         return 0;
//     }
//
//     bool rev = false;
//     JSValue val = JS_DupValue(context, value);
//     JS_BigFloatExt *p = (JS_BigFloatExt *) JS_VALUE_GET_PTR(val);
//     if (p) {
//         int opFlag = bf_get_int64(pres, &p->num, 0);
//         if (lossless != NULL) {
//             *lossless = (opFlag == 0);
//         }
//         rev = true;
//     }
//     JS_FreeValue(context, val);
//     return rev;
// }
//
// bool JS_ToUInt64WithBigInt(JSContext *context, JSValueConst value, uint64_t
// *pres, bool *lossless) {
//     if (pres == NULL || lossless == NULL) {
//         return false;
//     }
//
//     bool rev = false;
//     JSValue val = JS_DupValue(context, value);
//     JS_BigFloatExt *p = (JS_BigFloatExt *) JS_VALUE_GET_PTR(val);
//     if (p) {
//         int opFlag = bf_get_uint64(pres, &p->num);
//         if (lossless != NULL) {
//             *lossless = (opFlag == 0);
//         }
//         rev = true;
//     }
//     JS_FreeValue(context, val);
//     return rev;
// }

napi_status napi_create_bigint_int64(napi_env env, int64_t value,
                                     napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  JSValue jsValue = JS_NewBigInt64(env->context, value);
  return CreateScopedResult(env, jsValue, result);
}

napi_status napi_create_bigint_uint64(napi_env env, uint64_t value,
                                      napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  JSValue jsValue = JS_NewBigUint64(env->context, value);
  return CreateScopedResult(env, jsValue, result);
}

napi_status napi_create_bigint_words(napi_env env, int sign_bit,
                                     size_t word_count, const uint64_t* words,
                                     napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  JSValue value =
      JS_CreateBigIntWords(env->context, sign_bit, word_count, words);
  return CreateScopedResult(env, value, result);
}

/**
 * --------------------------------------
 *            OBJECT CREATION
 * --------------------------------------
 */

napi_status napi_create_object(napi_env env, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  JSValue value = JS_NewObject(env->context);

  return CreateScopedResult(env, value, result);
}

napi_status napi_create_array(napi_env env, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  JSValue value = JS_NewArray(env->context);

  return CreateScopedResult(env, value, result);
}

napi_status napi_create_array_with_length(napi_env env, size_t length,
                                          napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  JSValue value = JS_NewArray(env->context);

  // Set array length
  if (length != 0) {
    JSValue jsLength = JS_NewInt32(env->context, (int32_t)length);
    JS_SetPropertyStr(env->context, value, "length", jsLength);
    JS_FreeValue(env->context, jsLength);
  }

  return CreateScopedResult(env, value, result);
}

napi_status napi_create_external(napi_env env, void* data,
                                 napi_finalize finalize_cb, void* finalize_hint,
                                 napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  ExternalInfo* externalInfo = mi_malloc(sizeof(ExternalInfo));

  externalInfo->data = data;
  externalInfo->finalizeHint = finalize_hint;
  externalInfo->finalizeCallback = NULL;

  JSValue object =
      JS_NewObjectClass(env->context, (int)env->runtime->externalClassId);

  if (JS_IsException(object)) {
    mi_free(externalInfo);
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }

  JS_SetOpaque(object, externalInfo);

  // On failure CreateScopedResult frees `object`, which runs the external
  // finalizer and frees `externalInfo`; do not touch it afterwards.
  CHECK_NAPI(CreateScopedResult(env, object, result));

  externalInfo->finalizeCallback = finalize_cb;

  return napi_clear_last_error(env);
}

napi_status napi_create_arraybuffer(napi_env env, size_t byte_length,
                                    void** data, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  size_t size = 0;
  JSValue value = JS_NewArrayBufferCopy(env->context, NULL, byte_length);

  if (data) {
    *data = JS_GetArrayBuffer(env->context, &size, value);
  }

  return CreateScopedResult(env, value, result);
}

#define MARK_AS_NAPI_BUFFER                                   \
  JS_SetProperty(env->context, value, env->atoms.napi_buffer, \
                 JS_NewBool(env->context, true));

napi_status napi_create_buffer(napi_env env, size_t size, void** data,
                               napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  size_t buf_size = 0;
  JSValue value = JS_NewArrayBufferCopy(env->context, NULL, size);

  if (data) {
    *data = JS_GetArrayBuffer(env->context, &size, value);
  }

  MARK_AS_NAPI_BUFFER

  return CreateScopedResult(env, value, result);
}

static size_t napi_sizeof_typedarray_type(napi_typedarray_type type) {
  switch (type) {
    case napi_int8_array:
    case napi_uint8_array:
    case napi_uint8_clamped_array:
      return sizeof(int8_t);
    case napi_int16_array:
    case napi_uint16_array:
      return sizeof(int16_t);
    case napi_int32_array:
    case napi_uint32_array:
    case napi_float32_array:
      return sizeof(int32_t);
    case napi_float64_array:
      return sizeof(double);
    case napi_bigint64_array:
    case napi_biguint64_array:
      return sizeof(int64_t);
    default:
      // Handle other cases or return an error value
      return 0;
  }
}

const char* typedArrayClassNames[] = {
    "Int8Array",    "Uint8Array",    "Uint8ClampedArray", "Int16Array",
    "Uint16Array",  "Int32Array",    "Uint32Array",       "Float32Array",
    "Float64Array", "BigInt64Array", "BigUint64Array",
};

napi_status napi_create_typedarray(napi_env env, napi_typedarray_type type,
                                   size_t length, napi_value arraybuffer,
                                   size_t byte_offset, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)
  CHECK_ARG(arraybuffer)

  // Ensure type is within bounds
  if (type < 0 ||
      type >= sizeof(typedArrayClassNames) / sizeof(typedArrayClassNames[0])) {
    return napi_set_last_error(env, napi_invalid_arg, NULL, 0, NULL);
  }

  if (!JS_IsArrayBuffer2(env->context, *(JSValue*)arraybuffer)) {
    return napi_set_last_error(env, napi_arraybuffer_expected, NULL, 0, NULL);
  }

  size_t size_of_element = napi_sizeof_typedarray_type(type);

  size_t bufferSize = 0;
  void* buffer =
      JS_GetArrayBuffer(env->context, &bufferSize, *((JSValue*)arraybuffer));

  // It's required that (length * size_of_element) + byte_offset
  // should be <= the size in bytes of the array passed in.
  // If not, a RangeError exception is raised.
  size_t total_size = (length * size_of_element) + byte_offset;
  if (total_size > bufferSize) {
    return napi_throw_range_error(env, "napi_generic_failure",
                                  "Invalid typed array length");
  }

  JSValue global = JS_GetGlobalObject(env->context);
  JSValue typedArrayConstructor =
      JS_GetPropertyStr(env->context, global, typedArrayClassNames[type]);
  JS_FreeValue(env->context, global);

  if (JS_IsException(typedArrayConstructor)) {
    return napi_set_last_error(env, napi_generic_failure, NULL, 0, NULL);
  }

  JSValue params[] = {
      *((JSValue*)arraybuffer),
      JS_NewInt64(env->context, byte_offset),
      JS_NewInt64(env->context, length),
  };

  JSValue value =
      JS_CallConstructor(env->context, typedArrayConstructor, 3, params);
  JS_FreeValue(env->context, typedArrayConstructor);

  return CreateScopedResult(env, value, result);
}

napi_status napi_create_dataview(napi_env env, size_t byte_length,
                                 napi_value arraybuffer, size_t byte_offset,
                                 napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)
  CHECK_ARG(arraybuffer)

  if (!JS_IsArrayBuffer2(env->context, *(JSValue*)arraybuffer)) {
    return napi_set_last_error(env, napi_invalid_arg, NULL, 0, NULL);
  }

  size_t bufferSize = 0;
  void* buffer =
      JS_GetArrayBuffer(env->context, &bufferSize, *((JSValue*)arraybuffer));

  // It is required that byte_length + byte_offset is less
  // than or equal to the size in bytes of the array passed in.
  // If not, a RangeError exception is raised.
  if (byte_length + byte_offset > bufferSize) {
    return napi_throw_range_error(env, "napi_generic_failure",
                                  "Invalid DataView length");
  }

  JSValue global = JS_GetGlobalObject(env->context);
  JSValue dataView = JS_GetPropertyStr(env->context, global, "DataView");

  JSValue param[] = {
      *((JSValue*)arraybuffer),
      JS_NewInt64(env->context, byte_offset),
      JS_NewInt64(env->context, byte_length),
  };

  JSValue value = JS_CallConstructor(env->context, dataView, 3, param);

  JS_FreeValue(env->context, dataView);
  JS_FreeValue(env->context, global);

  return CreateScopedResult(env, value, result);
}

napi_status napi_create_buffer_copy(napi_env env, size_t length,
                                    const void* data, void** result_data,
                                    napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)
  CHECK_ARG(data)

  size_t size = 0;

  JSValue value = JS_NewArrayBufferCopy(env->context, (uint8_t*)data, length);

  MARK_AS_NAPI_BUFFER

  if (result_data) {
    *result_data = JS_GetArrayBuffer(env->context, &size, value);
  }

  return CreateScopedResult(env, value, result);
}

napi_status napi_create_external_arraybuffer(napi_env env, void* external_data,
                                             size_t byte_length,
                                             napi_finalize finalize_cb,
                                             void* finalize_hint,
                                             napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(external_data)
  CHECK_ARG(byte_length)
  CHECK_ARG(result)

  JSValue value;
  if (finalize_cb) {
    ExternalBufferInfo* external_arraybuffer_info =
        (ExternalBufferInfo*)mi_malloc(sizeof(ExternalBufferInfo));
    external_arraybuffer_info->finalize_cb = finalize_cb;
    external_arraybuffer_info->hint = finalize_hint;

    value =
        JS_NewArrayBuffer(env->context, (uint8_t*)external_data, byte_length,
                          buffer_finalizer, external_arraybuffer_info, false);
  } else {
    value = JS_NewArrayBuffer(env->context, (uint8_t*)external_data,
                              byte_length, NULL, NULL, false);
  }

  return CreateScopedResult(env, value, result);
}

napi_status napi_create_external_buffer(napi_env env, size_t length, void* data,
                                        napi_finalize finalize_cb,
                                        void* finalize_hint,
                                        napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(data)
  CHECK_ARG(length)
  CHECK_ARG(result)

  JSValue value;
  if (finalize_cb) {
    struct ExternalBufferInfo* external_arraybuffer_info =
        mi_malloc(sizeof(struct ExternalBufferInfo));
    external_arraybuffer_info->finalize_cb = finalize_cb;
    external_arraybuffer_info->hint = finalize_hint;
    value =
        JS_NewArrayBuffer(env->context, (uint8_t*)data, length,
                          buffer_finalizer, external_arraybuffer_info, false);
  } else {
    value = JS_NewArrayBuffer(env->context, (uint8_t*)data, length, NULL, NULL,
                              false);
  }

  MARK_AS_NAPI_BUFFER;

  return CreateScopedResult(env, value, result);
}

napi_status napi_create_date(napi_env env, double time, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  JSValue value = JS_NewDate(env->context, time);

  return CreateScopedResult(env, value, result);
}

napi_status napi_create_symbol(napi_env env, napi_value description,
                               napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  JSValue symbol = {0};

  JSValue global = JS_GetGlobalObject(env->context);
  JSValue symbolCotr = JS_GetPropertyStr(env->context, global, "Symbol");

  JSValue jsValue = description ? *((JSValue*)description) : JS_UNDEFINED;

  symbol = JS_Call(env->context, symbolCotr, global, 1, &jsValue);

  JS_FreeValue(env->context, symbolCotr);
  JS_FreeValue(env->context, global);

  return CreateScopedResult(env, symbol, result);
}

napi_status node_api_symbol_for(napi_env env, const char* utf8description,
                                size_t length, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)
  CHECK_ARG(utf8description);

  JSValue global = JS_GetGlobalObject(env->context);
  JSValue description = JS_NewString(env->context, utf8description);
  JSValue symbol = JS_Invoke(env->context, global, env->atoms.NAPISymbolFor, 1,
                             &description);
  JS_FreeValue(env->context, global);
  JS_FreeValue(env->context, description);

  return CreateScopedResult(env, symbol, result);
}

/**
 * --------------------------------------
 *     NODE-API TO C TYPES CONVERSION
 * --------------------------------------
 */

napi_status napi_get_array_length(napi_env env, napi_value value,
                                  uint32_t* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)value);

#ifdef __QJS_NG__
  if (!JS_IsArray(jsValue))
#else
  if (!JS_IsArray(env->context, jsValue))
#endif
    return napi_set_last_error(env, napi_array_expected, NULL, 0, NULL);

  int64_t length = 0;
  JS_GetLength(env->context, jsValue, &length);

  *result = (uint32_t)length;

  return napi_clear_last_error(env);
}

napi_status napi_get_arraybuffer_info(napi_env env, napi_value arraybuffer,
                                      void** data, size_t* byte_length) {
  CHECK_ARG(env)
  CHECK_ARG(arraybuffer)
  CHECK_ARG(byte_length)

  size_t size = 0;
  JSValue value = *((JSValue*)arraybuffer);

  if (!JS_IsArrayBuffer2(env->context, value))
    return napi_set_last_error(env, napi_arraybuffer_expected, NULL, 0, NULL);

  if (JS_HasProperty(env->context, value, env->atoms.napi_buffer))
    return napi_set_last_error(env, napi_invalid_arg, NULL, 0, NULL);
  ;

  if (data) {
    *data = JS_GetArrayBuffer(env->context, &size, value);
    if (byte_length) *byte_length = size;
  } else {
    JS_GetArrayBuffer(env->context, &size, value);
    if (byte_length) *byte_length = size;
  }

  return napi_clear_last_error(env);
}

napi_status napi_get_buffer_info(napi_env env, napi_value buffer, void** data,
                                 size_t* length) {
  CHECK_ARG(env)
  CHECK_ARG(buffer)
  CHECK_ARG(data)
  CHECK_ARG(length)

  size_t size = 0;
  JSValue value = *((JSValue*)buffer);

  if (!JS_IsArrayBuffer2(env->context, value))
    return napi_set_last_error(env, napi_arraybuffer_expected, NULL, 0, NULL);

  if (!JS_HasProperty(env->context, value, env->atoms.napi_buffer))
    return napi_set_last_error(env, napi_invalid_arg, NULL, 0, NULL);

  if (data) *data = JS_GetArrayBuffer(env->context, &size, value);

  if (length) *length = size;

  return napi_clear_last_error(env);
}

napi_status napi_get_prototype(napi_env env, napi_value object,
                               napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(object)
  CHECK_ARG(result)

  JSValue value = *((JSValue*)object);

  if (!JS_IsObject(value))
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);

  JSValue prototype = JS_GetPrototype(env->context, value);

  return CreateScopedResult(env, prototype, result);
}

int findIndex(const char* array[], int size, const char* target) {
  for (int i = 0; i < size; ++i) {
    if (strcmp(array[i], target) == 0) {
      return i;  // Return the index if the target is found
    }
  }

  // Return -1 if the target is not found in the array
  return -1;
}

static inline int napi_get_typedarray_type(napi_env env,
                                           napi_value typedarray) {
  CHECK_ARG(env)
  CHECK_ARG(typedarray)

  JSValue value = *((JSValue*)typedarray);

  if (!JS_IsObject(value)) {
    return -1;
  }

  napi_typedarray_type typedArrayType = 0;

  int type = JS_GetTypedArrayType(value);
  switch (type) {
    case JS_TYPED_ARRAY_INT8:
      typedArrayType = napi_int8_array;
      break;
    case JS_TYPED_ARRAY_UINT8:
      typedArrayType = napi_uint8_array;
      break;
    case JS_TYPED_ARRAY_UINT8C:
      typedArrayType = napi_uint8_clamped_array;
      break;
    case JS_TYPED_ARRAY_INT16:
      typedArrayType = napi_int16_array;
      break;
    case JS_TYPED_ARRAY_UINT16:
      typedArrayType = napi_uint16_array;
      break;
    case JS_TYPED_ARRAY_INT32:
      typedArrayType = napi_int32_array;
      break;
    case JS_TYPED_ARRAY_UINT32:
      typedArrayType = napi_uint32_array;
      break;
    case JS_TYPED_ARRAY_FLOAT32:
      typedArrayType = napi_float32_array;
      break;
    case JS_TYPED_ARRAY_FLOAT64:
      typedArrayType = napi_float64_array;
      break;
    case JS_TYPED_ARRAY_BIG_INT64:
      typedArrayType = napi_bigint64_array;
      break;
    case JS_TYPED_ARRAY_BIG_UINT64:
      typedArrayType = napi_biguint64_array;
      break;
    default:
      typedArrayType = -1;
  }

  return typedArrayType;
}

napi_status napi_get_typedarray_info(napi_env env, napi_value typedarray,
                                     napi_typedarray_type* type, size_t* length,
                                     void** data, napi_value* arraybuffer,
                                     size_t* byte_offset) {
  CHECK_ARG(env)
  CHECK_ARG(typedarray)

  int typedArrayType = napi_get_typedarray_type(env, typedarray);
  if (typedArrayType == -1)
    return napi_set_last_error(env, napi_invalid_arg, NULL, 0, NULL);

  JSValue value = *((JSValue*)typedarray);

  if (type) {
    *type = (napi_typedarray_type)typedArrayType;
  }

  if (length) {
    JSValue len = JS_GetPropertyStr(env->context, value, "length");
    *length = JS_VALUE_GET_INT(len);
    JS_FreeValue(env->context, len);
  }

  if (data || arraybuffer) {
    JSValue jsArrayBuffer = JS_GetPropertyStr(env->context, value, "buffer");
    if (data) {
      size_t bufferSize;
      uint8_t* base = JS_GetArrayBuffer(env->context, &bufferSize, jsArrayBuffer);
      uint32_t viewOffset = 0;
      JSValue offsetValue = JS_GetPropertyStr(env->context, value, "byteOffset");
      JS_ToUint32(env->context, &viewOffset, offsetValue);
      JS_FreeValue(env->context, offsetValue);
      *data = base != NULL ? base + viewOffset : NULL;
    }

    if (arraybuffer) {
      CHECK_NAPI(CreateScopedResult(env, jsArrayBuffer, arraybuffer));
    } else {
      JS_FreeValue(env->context, jsArrayBuffer);
    }
  }

  if (byte_offset) {
    JSValue byteOffset = JS_GetPropertyStr(env->context, value, "byteOffset");
    uint32_t cValue = 0;
    JS_ToUint32(env->context, &cValue, byteOffset);
    JS_FreeValue(env->context, byteOffset);
    *byte_offset = cValue;
  }

  return napi_clear_last_error(env);
}

napi_status napi_get_dataview_info(napi_env env, napi_value dataview,
                                   size_t* byte_length, void** data,
                                   napi_value* arraybuffer,
                                   size_t* byte_offset) {
  CHECK_ARG(env)
  CHECK_ARG(dataview)

  JSValue value = *((JSValue*)dataview);

  if (!JS_IsDataView(value)) {
    return napi_set_last_error(env, napi_invalid_arg, NULL, 0, NULL);
  }

  if (byte_length) {
    JSValue byteLength = JS_GetPropertyStr(env->context, value, "byteLength");
    *byte_length = JS_VALUE_GET_INT(byteLength);
    JS_FreeValue(env->context, byteLength);
  }

  if (data || arraybuffer) {
    JSValue jsArrayBuffer = JS_GetPropertyStr(env->context, value, "buffer");
    if (data) {
      size_t bufferSize;
      uint8_t* base = JS_GetArrayBuffer(env->context, &bufferSize, jsArrayBuffer);
      uint32_t viewOffset = 0;
      JSValue offsetValue = JS_GetPropertyStr(env->context, value, "byteOffset");
      JS_ToUint32(env->context, &viewOffset, offsetValue);
      JS_FreeValue(env->context, offsetValue);
      *data = base != NULL ? base + viewOffset : NULL;
    }

    if (arraybuffer) {
      CHECK_NAPI(CreateScopedResult(env, jsArrayBuffer, arraybuffer));
    } else {
      JS_FreeValue(env->context, jsArrayBuffer);
    }
  }

  if (byte_offset) {
    JSValue byteOffset = JS_GetPropertyStr(env->context, value, "byteOffset");
    uint32_t cValue = 0;
    JS_ToUint32(env->context, &cValue, byteOffset);
    JS_FreeValue(env->context, byteOffset);
    *byte_offset = cValue;
  }

  return napi_clear_last_error(env);
}

napi_status napi_get_date_value(napi_env env, napi_value value,
                                double* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)value);

  if (JS_GetClassID(jsValue) != 10) {
    return napi_set_last_error(env, napi_date_expected, NULL, 0, NULL);
  }

  JSValue timeValue = JS_GetPropertyStr(env->context, jsValue, "getTime");
  JSValue time = JS_Call(env->context, timeValue, jsValue, 0, NULL);
  JS_ToFloat64(env->context, result, time);

  JS_FreeValue(env->context, timeValue);
  JS_FreeValue(env->context, time);

  return napi_clear_last_error(env);
}

napi_status napi_get_value_bool(napi_env env, napi_value value, bool* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)value);

  if (!JS_IsBool(jsValue)) {
    return napi_set_last_error(env, napi_boolean_expected, NULL, 0, NULL);
  }

  *result = JS_VALUE_GET_BOOL(jsValue);

  return napi_clear_last_error(env);
}

napi_status napi_get_value_double(napi_env env, napi_value value,
                                  double* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)value);

  int tag = JS_VALUE_GET_TAG(jsValue);

  if (tag == JS_TAG_INT) {
    *result = JS_VALUE_GET_INT(jsValue);
  } else if (JS_TAG_IS_FLOAT64(tag)) {
    *result = JS_VALUE_GET_FLOAT64(jsValue);
  } else {
    return napi_set_last_error(env, napi_number_expected, NULL, 0, NULL);
  }

  return napi_clear_last_error(env);
}

napi_status napi_get_value_bigint_int64(napi_env env, napi_value value,
                                        int64_t* result, bool* lossless) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  if (!JS_IsBigInt(
#ifndef __QJS_NG__
          env->context,
#endif
          *(JSValue*)value)) {
    return napi_set_last_error(env, napi_bigint_expected, NULL, 0, NULL);
  }

  JS_ToBigInt64(env->context, result, *(JSValue*)value);

  return napi_clear_last_error(env);
}

napi_status napi_get_value_bigint_uint64(napi_env env, napi_value value,
                                         uint64_t* result, bool* lossless) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  if (!JS_IsBigInt(
#ifndef __QJS_NG__
          env->context,
#endif
          *(JSValue*)value)) {
    return napi_set_last_error(env, napi_bigint_expected, NULL, 0, NULL);
  }

  JS_ToBigUint64(env->context, result, *(JSValue*)value);

  return napi_clear_last_error(env);
}

napi_status napi_get_value_bigint_words(napi_env env, napi_value value,
                                        int* sign_bit, size_t* word_count,
                                        uint64_t* words) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(sign_bit)
  CHECK_ARG(word_count)
  CHECK_ARG(words)

  JSValue jsValue = *(JSValue*)value;

  if (!JS_IsBigInt(
#ifndef __QJS_NG__
          env->context,
#endif
          jsValue)) {
    return napi_set_last_error(env, napi_bigint_expected, NULL, 0, NULL);
  }

  JS_GetBigIntWords(env->context, jsValue, sign_bit, word_count, words);

  return napi_clear_last_error(env);
}

napi_status napi_get_value_external(napi_env env, napi_value value,
                                    void** result) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)value);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  ExternalInfo* external =
      (ExternalInfo*)JS_GetOpaque(jsValue, env->runtime->externalClassId);

  *result = external ? external->data : NULL;

  return napi_clear_last_error(env);
}

napi_status napi_get_value_int32(napi_env env, napi_value value,
                                 int32_t* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)value);

  if (!JS_IsNumber(jsValue)) {
    return napi_set_last_error(env, napi_number_expected, NULL, 0, NULL);
  }

  JS_ToInt32(env->context, result, jsValue);

  return napi_clear_last_error(env);
}

napi_status napi_get_value_int64(napi_env env, napi_value value,
                                 int64_t* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)value);

  if (!JS_IsNumber(jsValue)) {
    return napi_set_last_error(env, napi_number_expected, NULL, 0, NULL);
  }

  JS_ToInt64(env->context, result, jsValue);

  return napi_clear_last_error(env);
}

napi_status napi_get_value_string_latin1(napi_env env, napi_value value,
                                         char* str, size_t length,
                                         size_t* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)

  if (!JS_IsString(*((JSValue*)value))) {
    return napi_set_last_error(env, napi_string_expected, NULL, 0, NULL);
  }

  size_t cstr_len = 0;
  const char* cstr =
      JS_ToCStringLen(env->context, &cstr_len, *((JSValue*)value));

  if (str == NULL) {
    CHECK_ARG(result)
    *result = cstr_len;
  } else if (length != 0) {
    // Respect the destination buffer size (length includes the null
    // terminator) and report the number of bytes written, excluding the
    // null — matching the Node-API contract.
    size_t to_copy = cstr_len < length - 1 ? cstr_len : length - 1;
    memcpy(str, cstr, to_copy);
    str[to_copy] = '\0';
    if (result != NULL) {
      *result = to_copy;
    }
  } else if (result != NULL) {
    *result = 0;
  }

  JS_FreeCString(env->context, cstr);
  return napi_clear_last_error(env);
}

napi_status napi_get_value_string_utf8(napi_env env, napi_value value,
                                       char* str, size_t length,
                                       size_t* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)

  if (!JS_IsString(*((JSValue*)value))) {
    return napi_set_last_error(env, napi_string_expected, NULL, 0, NULL);
  }

  size_t cstr_len = 0;
  const char* cstr =
      JS_ToCStringLen(env->context, &cstr_len, *((JSValue*)value));

  if (str == NULL) {
    CHECK_ARG(result)
    *result = cstr_len;
  } else if (length != 0) {
    // Respect the destination buffer size (length includes the null
    // terminator) and report the number of bytes written, excluding the
    // null — matching the Node-API contract.
    size_t to_copy = cstr_len < length - 1 ? cstr_len : length - 1;
    memcpy(str, cstr, to_copy);
    str[to_copy] = '\0';
    if (result != NULL) {
      *result = to_copy;
    }
  } else if (result != NULL) {
    *result = 0;
  }

  JS_FreeCString(env->context, cstr);
  return napi_clear_last_error(env);
}

size_t Utf8CodePointLen(uint8_t ch) {
  const uint8_t offset = 3;
  return ((0xe5000000 >> ((ch >> offset) & 0x1e)) & offset) + 1;
}

void Utf8ShiftAndMask(uint32_t* codePoint, const uint8_t byte) {
  *codePoint <<= 6;
  *codePoint |= 0x3F & byte;
}

uint32_t Utf8ToUtf32CodePoint(const char* src, size_t length) {
  uint32_t unicode = 0;
  const size_t lengthSizeOne = 1;
  const size_t lengthSizeTwo = 2;
  const size_t lengthSizeThree = 3;
  const size_t lengthSizeFour = 4;
  const size_t offsetZero = 0;
  const size_t offsetOne = 1;
  const size_t offsetTwo = 2;
  const size_t offsetThree = 3;
  switch (length) {
    case lengthSizeOne:
      return src[offsetZero];
    case lengthSizeTwo:
      unicode = src[offsetZero] & 0x1f;
      Utf8ShiftAndMask(&unicode, src[offsetOne]);
      return unicode;
    case lengthSizeThree:
      unicode = src[offsetZero] & 0x0f;
      Utf8ShiftAndMask(&unicode, src[offsetOne]);
      Utf8ShiftAndMask(&unicode, src[offsetTwo]);
      return unicode;
    case lengthSizeFour:
      unicode = src[offsetZero] & 0x07;
      Utf8ShiftAndMask(&unicode, src[offsetOne]);
      Utf8ShiftAndMask(&unicode, src[offsetTwo]);
      Utf8ShiftAndMask(&unicode, src[offsetThree]);
      return unicode;
    default:
      return 0xffff;
  }
}

char16_t* Utf8ToUtf16(const char* utf8Str, size_t u8len, char16_t* u16str,
                      size_t u16len) {
  if (u16len == 0) {
    return u16str;
  }
  const char* u8end = utf8Str + u8len;
  const char* u8cur = utf8Str;
  const char16_t* u16end = u16str + u16len - 1;
  const uint8_t offset = 10;
  char16_t* u16cur = u16str;

  while ((u8cur < u8end) && (u16cur < u16end)) {
    size_t len = Utf8CodePointLen(*u8cur);
    uint32_t codepoint = Utf8ToUtf32CodePoint(u8cur, len);
    // Convert the UTF32 codepoint to one or more UTF16 codepoints
    if (codepoint <= 0xFFFF) {
      // Single UTF16 character
      *u16cur++ = (char16_t)codepoint;
    } else {
      // Multiple UTF16 characters with surrogates
      codepoint = codepoint - 0x10000;
      *u16cur++ = (char16_t)((codepoint >> offset) + 0xD800);
      if (u16cur >= u16end) {
        // Ooops...  not enough room for this surrogate pair.
        return u16cur - 1;
      }
      *u16cur++ = (char16_t)((codepoint & 0x3FF) + 0xDC00);
    }

    u8cur += len;
  }
  return u16cur;
}

int Utf8ToUtf16Length(const char* str8, size_t str8Len) {
  const char* str8end = str8 + str8Len;
  int utf16len = 0;
  while (str8 < str8end) {
    utf16len++;
    size_t u8charlen = Utf8CodePointLen(*str8);
    if (str8 + u8charlen - 1 >= str8end) {
      return -1;
    }
    uint32_t codepoint = Utf8ToUtf32CodePoint(str8, u8charlen);
    if (codepoint > 0xFFFF) {
      utf16len++;  // this will be a surrogate pair in utf16
    }
    str8 += u8charlen;
  }
  if (str8 != str8end) {
    return -1;
  }
  return utf16len;
}

napi_status napi_get_value_string_utf16(napi_env env, napi_value value,
                                        char16_t* buf, size_t bufsize,
                                        size_t* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)

  size_t l = 0;
  const char* str = JS_ToCStringLen(env->context, &l, *((JSValue*)value));

  if (str == NULL) {
    return napi_set_last_error(env, napi_string_expected, NULL, 0, NULL);
  }

  int ret = Utf8ToUtf16Length(str, strlen(str));
  if (ret == -1) {
    JS_FreeCString(env->context, str);
    return napi_set_last_error(env, napi_generic_failure, NULL, 0, NULL);
  }

  if (result) {
    *result = ret;
  }

  if (buf != NULL) {
    memset(buf, 0, sizeof(char16_t) * bufsize);
    Utf8ToUtf16(str, strlen(str), buf, bufsize);
  }

  JS_FreeCString(env->context, str);
  return napi_clear_last_error(env);
}

napi_status napi_get_value_uint32(napi_env env, napi_value value,
                                  uint32_t* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)value);

  if (!JS_IsNumber(jsValue)) {
    return napi_set_last_error(env, napi_number_expected, NULL, 0, NULL);
  }

  JS_ToUint32(env->context, result, jsValue);

  return napi_clear_last_error(env);
}

/**
 * --------------------------------------
 *          GLOBAL INSTANCES
 * --------------------------------------
 */

/**
 * Functions to get global instances
 * https://nodejs.org/api/n-api.html#functions-to-get-global-instances
 */

static JSValue JSTrueValue = JS_TRUE;
static JSValue JSFalseValue = JS_FALSE;

napi_status napi_get_boolean(napi_env env, bool value, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  JSValue val = value ? JSTrueValue : JSFalseValue;
  return CreateScopedResult(env, val, result);
}

napi_status napi_get_global(napi_env env, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)
  JSValue globalValue = JS_GetGlobalObject(env->context);
  return CreateScopedResult(env, globalValue, result);
}

napi_status napi_get_null(napi_env env, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  return CreateScopedResult(env, JS_NULL, result);
}

napi_status napi_get_undefined(napi_env env, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(result)

  return CreateScopedResult(env, JS_UNDEFINED, result);
}

/**
 * --------------------------------------
 *         WORKING WITH JS VALUES
 * --------------------------------------
 */

napi_status napi_coerce_to_bool(napi_env env, napi_value value,
                                napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)value);
  int boolValue = JS_ToBool(env->context, jsValue);
  RETURN_STATUS_IF_FALSE(boolValue != -1, napi_pending_exception)

  return CreateScopedResult(env, JS_NewBool(env->context, boolValue), result);
}

napi_status napi_coerce_to_number(napi_env env, napi_value value,
                                  napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)value);

  double number;
  if (JS_ToFloat64(env->context, &number, jsValue) < 0) {
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }

  return CreateScopedResult(env, JS_NewFloat64(env->context, number), result);
}

napi_status napi_coerce_to_object(napi_env env, napi_value value,
                                  napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  return napi_clear_last_error(env);
}

napi_status napi_coerce_to_string(napi_env env, napi_value value,
                                  napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)value);
  // ToString abstract operation. Per spec (and matching the V8 N-API) this
  // throws a TypeError for a Symbol; callers that want a symbol's textual form
  // must handle it before coercing (see Console::buildStringFromArg).
  // JS_ToString returns a value with an owned reference, which
  // CreateScopedResult takes over.
  JSValue jsResult = JS_ToString(env->context, jsValue);

  if (JS_IsException(jsResult)) {
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }

  return CreateScopedResult(env, jsResult, result);
}

napi_status napi_typeof(napi_env env, napi_value value,
                        napi_valuetype* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)value);
  if (JS_IsUndefined(jsValue)) {
    *result = napi_undefined;
  } else if (JS_IsNull(jsValue)) {
    *result = napi_null;
  } else if (JS_IsNumber(jsValue)) {
    *result = napi_number;
  } else if (JS_IsBool(jsValue)) {
    *result = napi_boolean;
  } else if (JS_IsString(jsValue)) {
    *result = napi_string;
  } else if (JS_IsSymbol(jsValue)) {
    *result = napi_symbol;
  } else if (JS_IsBigInt(
#ifndef __QJS_NG__
                 env->context,
#endif
                 jsValue)) {
    *result = napi_bigint;
  } else if (JS_IsFunction(env->context, jsValue)) {
    *result = napi_function;
  } else if (JS_GetOpaque(jsValue, env->runtime->externalClassId)) {
    *result = napi_external;
  } else if (JS_IsObject(jsValue)) {
    *result = napi_object;
  } else {
    return napi_set_last_error(env, napi_invalid_arg, NULL, 0, NULL);
  }

  return napi_clear_last_error(env);
}

napi_status napi_instanceof(napi_env env, napi_value object,
                            napi_value constructor, bool* result) {
  CHECK_ARG(env)
  CHECK_ARG(object)
  CHECK_ARG(constructor)
  CHECK_ARG(result)

  int status = JS_IsInstanceOf(env->context, *((JSValue*)object),
                               *((JSValue*)constructor));
  RETURN_STATUS_IF_FALSE(status != -1, napi_pending_exception);

  *result = status;

  return napi_clear_last_error(env);
}

napi_status napi_is_float(napi_env env, napi_value value, bool* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)

  JSValue jsValue = *((JSValue*)value);

  RETURN_STATUS_IF_FALSE(JS_IsNumber(jsValue), napi_number_expected)

  *result = JS_VALUE_GET_TAG(jsValue) == JS_TAG_FLOAT64;

  return napi_clear_last_error(env);
}

napi_status napi_is_array(napi_env env, napi_value value, bool* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)value);
  int status = JS_IsArray(
#ifndef __QJS_NG__
      env->context,
#endif
      jsValue);
  RETURN_STATUS_IF_FALSE(status != -1, napi_pending_exception);
  *result = status;

  return napi_clear_last_error(env);
}

napi_status napi_is_arraybuffer(napi_env env, napi_value value, bool* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)value);
  int status = JS_IsArrayBuffer2(env->context, jsValue);
  RETURN_STATUS_IF_FALSE(status != -1, napi_pending_exception);

  if (status && JS_HasProperty(env->context, jsValue, env->atoms.napi_buffer)) {
    *result = false;
    return napi_clear_last_error(env);
  }

  *result = status;

  return napi_clear_last_error(env);
}

napi_status napi_is_buffer(napi_env env, napi_value value, bool* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)value);
  int status = JS_IsArrayBuffer2(env->context, jsValue);
  RETURN_STATUS_IF_FALSE(status != -1, napi_pending_exception);

  if (status &&
      !JS_HasProperty(env->context, jsValue, env->atoms.napi_buffer)) {
    *result = false;
    return napi_clear_last_error(env);
  }

  *result = status;

  return napi_clear_last_error(env);
}

napi_status napi_is_date(napi_env env, napi_value value, bool* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)value);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  bool status = JS_GetClassID(jsValue) == 10;
  *result = status;

  return napi_clear_last_error(env);
}

napi_status napi_is_error(napi_env env, napi_value value, bool* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  int status = JS_IsError(
#ifndef __QJS_NG__
      env->context,
#endif
      *((JSValue*)value));
  *result = status;
  return napi_clear_last_error(env);
}

napi_status napi_is_typedarray(napi_env env, napi_value value, bool* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  int status = napi_get_typedarray_type(env, value);
  *result = status == -1 ? 0 : 1;

  return napi_clear_last_error(env);
}

napi_status napi_is_dataview(napi_env env, napi_value value, bool* result) {
  CHECK_ARG(env)
  CHECK_ARG(value)
  CHECK_ARG(result)

  int status = JS_IsDataView(*((JSValue*)value));
  *result = status;

  return napi_clear_last_error(env);
}

napi_status napi_strict_equals(napi_env env, napi_value lhs, napi_value rhs,
                               bool* result) {
  CHECK_ARG(env);
  CHECK_ARG(lhs);
  CHECK_ARG(rhs);
  CHECK_ARG(result);

  *result = JS_IsStrictEqual(env->context, *(JSValue*)lhs, *(JSValue*)rhs);

  return napi_clear_last_error(env);
}

napi_status napi_detach_arraybuffer(napi_env env, napi_value arraybuffer) {
  CHECK_ARG(env)
  CHECK_ARG(arraybuffer)

  JSValue jsValue = *((JSValue*)arraybuffer);

  if (!JS_IsArrayBuffer2(env->context, jsValue)) {
    return napi_set_last_error(env, napi_arraybuffer_expected, NULL, 0, NULL);
  }

  JS_DetachArrayBuffer(env->context, jsValue);

  return napi_clear_last_error(env);
}

napi_status napi_is_detached_arraybuffer(napi_env env, napi_value arraybuffer,
                                         bool* result) {
  CHECK_ARG(env)
  CHECK_ARG(arraybuffer)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)arraybuffer);

  if (!JS_IsArrayBuffer2(env->context, jsValue)) {
    return napi_set_last_error(env, napi_arraybuffer_expected, NULL, 0, NULL);
  }

  void* buffer = NULL;
  size_t bufferSize = 0;
  buffer = JS_GetArrayBuffer(env->context, &bufferSize, jsValue);
  *result = buffer == NULL;

  return napi_clear_last_error(env);
}

/**
 * --------------------------------------
 *          OBJECT PROPERTIES
 * --------------------------------------
 */
napi_status napi_get_all_property_names(napi_env env, napi_value object,
                                        napi_key_collection_mode key_mode,
                                        napi_key_filter key_filter,
                                        napi_key_conversion key_conversion,
                                        napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(object)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)object);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  int get_filter = JS_GPN_STRING_MASK;
  if (key_filter == napi_key_all_properties) {
    get_filter = JS_GPN_STRING_MASK | JS_GPN_SYMBOL_MASK | JS_GPN_ENUM_ONLY;
  } else {
    if (key_filter & napi_key_skip_strings) {
      get_filter &= ~JS_GPN_STRING_MASK;
    }

    if (key_filter & napi_key_enumerable) {
      get_filter |= JS_GPN_ENUM_ONLY;
    }

    if (!(key_filter & napi_key_skip_symbols)) {
      get_filter |= JS_GPN_SYMBOL_MASK;
    }
  }

  JSValue array = JS_NewArray(env->context);
  JSValue proto = JS_DupValue(env->context, jsValue);
  uint32_t array_index = 0;

  while (!JS_IsNull(proto)) {
    JSPropertyEnum* tab = NULL;
    uint32_t len = 0;

    if (JS_GetOwnPropertyNames(env->context, &tab, &len, proto, get_filter)) {
      JS_FreeValue(env->context, proto);
      JS_FreeValue(env->context, array);
      return napi_pending_exception;
    }

    for (uint32_t i = 0; i < len; i++) {
      JSValue name = JS_AtomToValue(env->context, tab[i].atom);
      if (JS_SetPropertyInt64(env->context, array, array_index++, name) < 0) {
        JS_FreePropertyEnum(env->context, tab, len);
        JS_FreeValue(env->context, proto);
        JS_FreeValue(env->context, array);
        return napi_pending_exception;
      }
    }

    JS_FreePropertyEnum(env->context, tab, len);

    JSValue current_proto = proto;
    if (key_mode == napi_key_include_prototypes) {
        proto = JS_GetPrototype(env->context, current_proto);
        if (JS_IsException(proto)) {
            JS_FreeValue(env->context, current_proto);
            JS_FreeValue(env->context, proto);
            JS_FreeValue(env->context, array);
            return napi_pending_exception;
        }
    } else {
        proto = JS_NULL;
    }

    JS_FreeValue(env->context, current_proto);
  }

  return CreateScopedResult(env, array, result);
}

napi_status napi_get_property_names(napi_env env, napi_value object,
                                    napi_value* result) {
  return napi_get_all_property_names(
      env, object, napi_key_include_prototypes,
      (napi_key_filter)(napi_key_enumerable | napi_key_skip_symbols),
      napi_key_numbers_to_strings, result);
}

napi_status napi_set_property(napi_env env, napi_value object, napi_value key,
                              napi_value value) {
  CHECK_ARG(env)
  CHECK_ARG(object)
  CHECK_ARG(key)
  CHECK_ARG(value)

  JSValue jsObject = *((JSValue*)object);
  JSValue jsKey = *((JSValue*)key);
  JSValue jsValue = *((JSValue*)value);

  if (!JS_IsObject(jsObject)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  JSAtom keyAtom = JS_ValueToAtom(env->context, jsKey);
  int result = JS_SetProperty(env->context, jsObject, keyAtom,
                              JS_DupValue(env->context, jsValue));
  JS_FreeAtom(env->context, keyAtom);

  if (!result) {
    return napi_set_last_error(env, napi_generic_failure, NULL, 0, NULL);
  }

  return napi_clear_last_error(env);
}

napi_status napi_get_property(napi_env env, napi_value object, napi_value key,
                              napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(object)
  CHECK_ARG(key)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)object);
  JSValue jsKey = *((JSValue*)key);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  JSAtom keyAtom = JS_ValueToAtom(env->context, jsKey);
  JSValue jsResult = JS_GetProperty(env->context, jsValue, keyAtom);
  JS_FreeAtom(env->context, keyAtom);

  if (JS_IsException(jsResult)) {
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }

  return CreateScopedResult(env, jsResult, result);
}

napi_status napi_has_property(napi_env env, napi_value object, napi_value key,
                              bool* result) {
  CHECK_ARG(env)
  CHECK_ARG(object)
  CHECK_ARG(key)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)object);
  JSValue jsKey = *((JSValue*)key);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  JSAtom keyAtom = JS_ValueToAtom(env->context, jsKey);
  int status = JS_HasProperty(env->context, jsValue, keyAtom);
  JS_FreeAtom(env->context, keyAtom);

  if (status == -1) {
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }

  *result = status;

  return napi_clear_last_error(env);
}

napi_status napi_delete_property(napi_env env, napi_value object,
                                 napi_value key, bool* result) {
  CHECK_ARG(env)
  CHECK_ARG(object)
  CHECK_ARG(key)

  JSValue jsValue = *((JSValue*)object);
  JSValue jsKey = *((JSValue*)key);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  JSAtom keyAtom = JS_ValueToAtom(env->context, jsKey);
  int status = JS_DeleteProperty(env->context, jsValue, keyAtom, JS_PROP_THROW);
  JS_FreeAtom(env->context, keyAtom);

  if (status == -1) {
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }

  if (result != NULL) {
    *result = status;
  }

  return napi_clear_last_error(env);
}

napi_status napi_has_own_named_property(napi_env env, napi_value object,
                                        const char* utf8name, bool* result) {
  CHECK_ARG(env)
  CHECK_ARG(object)
  CHECK_ARG(utf8name)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)object);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  JSValue jsKey = JS_NewString(env->context, utf8name);
  JSAtom keyAtom = JS_ValueToAtom(env->context, jsKey);
  int status = JS_GetOwnProperty(env->context, NULL, jsValue, keyAtom);
  JS_FreeAtom(env->context, keyAtom);

  if (status == -1) {
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }

  *result = status;

  return napi_clear_last_error(env);
}

napi_status napi_has_own_property(napi_env env, napi_value object,
                                  napi_value key, bool* result) {
  CHECK_ARG(env)
  CHECK_ARG(object)
  CHECK_ARG(key)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)object);
  JSValue jsKey = *((JSValue*)key);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  JSAtom keyAtom = JS_ValueToAtom(env->context, jsKey);
  int status = JS_GetOwnProperty(env->context, NULL, jsValue, keyAtom);
  JS_FreeAtom(env->context, keyAtom);

  if (status == -1) {
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }

  *result = status;

  return napi_clear_last_error(env);
}

napi_status napi_set_named_property(napi_env env, napi_value object,
                                    const char* utf8Name, napi_value value) {
  CHECK_ARG(env)
  CHECK_ARG(object)
  CHECK_ARG(utf8Name)
  CHECK_ARG(value)

  JSValue jsObject = *((JSValue*)object);
  JSValue jsValue = *((JSValue*)value);

  if (!JS_IsObject(jsObject)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  int status = JS_SetPropertyStr(env->context, jsObject, utf8Name,
                                 JS_DupValue(env->context, jsValue));

  if (status == -1) {
    return napi_set_last_error(env, napi_generic_failure, NULL, 0, NULL);
  }

  return napi_clear_last_error(env);
}

napi_status napi_get_named_property(napi_env env, napi_value object,
                                    const char* utf8Name, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(object)
  CHECK_ARG(utf8Name)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)object);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  JSValue jsResult = JS_GetPropertyStr(env->context, jsValue, utf8Name);

  if (JS_IsException(jsResult)) {
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }

  return CreateScopedResult(env, jsResult, result);
}

napi_status napi_has_named_property(napi_env env, napi_value object,
                                    const char* utf8Name, bool* result) {
  CHECK_ARG(env)
  CHECK_ARG(object)
  CHECK_ARG(utf8Name)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)object);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  JSAtom keyAtom = JS_NewAtom(env->context, utf8Name);
  int status = JS_HasProperty(env->context, jsValue, keyAtom);
  JS_FreeAtom(env->context, keyAtom);

  if (status == -1) {
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }

  *result = status;

  return napi_clear_last_error(env);
}

napi_status napi_set_element(napi_env env, napi_value object, uint32_t index,
                             napi_value value) {
  CHECK_ARG(env)
  CHECK_ARG(object)
  CHECK_ARG(value)

  JSValue jsObject = *((JSValue*)object);
  JSValue jsValue = *((JSValue*)value);

  if (!JS_IsObject(jsObject)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  int status = JS_SetPropertyUint32(env->context, jsObject, index,
                                    JS_DupValue(env->context, jsValue));

  if (!status) {
    return napi_set_last_error(env, napi_generic_failure, NULL, 0, NULL);
  }

  return napi_clear_last_error(env);
}

napi_status napi_get_element(napi_env env, napi_value object, uint32_t index,
                             napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(object)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)object);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  JSValue jsResult = JS_GetPropertyUint32(env->context, jsValue, index);

  if (JS_IsException(jsResult)) {
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }

  return CreateScopedResult(env, jsResult, result);
}

napi_status napi_has_element(napi_env env, napi_value object, uint32_t index,
                             bool* result) {
  CHECK_ARG(env)
  CHECK_ARG(object)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)object);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  JSAtom key = JS_NewAtomUInt32(env->context, index);
  int status = JS_HasProperty(env->context, jsValue, key);
  JS_FreeAtom(env->context, key);

  if (status == -1) {
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }

  *result = status;

  return napi_clear_last_error(env);
}

napi_status napi_delete_element(napi_env env, napi_value object, uint32_t index,
                                bool* result) {
  CHECK_ARG(env)
  CHECK_ARG(object)
  CHECK_ARG(result)

  JSValue jsValue = *((JSValue*)object);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  JSAtom key = JS_NewAtomUInt32(env->context, index);
  int status = JS_DeleteProperty(env->context, jsValue, key, JS_PROP_THROW);
  JS_FreeAtom(env->context, key);

  if (status == -1) {
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }

  *result = status;

  return napi_clear_last_error(env);
}

static inline napi_status napi_set_property_descriptor(
    napi_env env, napi_value object, napi_property_descriptor descriptor) {
  JSAtom key;

  if (descriptor.name) {
    JSValue symbol = *((JSValue*)descriptor.name);
    key = JS_ValueToAtom(env->context, symbol);
  } else {
    key = JS_NewAtom(env->context, descriptor.utf8name);
  }

  JSValue jsObject = *((JSValue*)object);

  int flags =
      JS_PROP_HAS_WRITABLE | JS_PROP_HAS_ENUMERABLE | JS_PROP_HAS_CONFIGURABLE;

  if ((descriptor.attributes & napi_writable) != 0 || descriptor.getter ||
      descriptor.setter) {
    flags |= JS_PROP_WRITABLE;
  }

  if ((descriptor.attributes & napi_enumerable) != 0) {
    flags |= JS_PROP_ENUMERABLE;
  }

  if ((descriptor.attributes & napi_configurable) != 0) {
    flags |= JS_PROP_CONFIGURABLE;
  }

  JSValue value = JS_UNDEFINED, getterValue = JS_UNDEFINED,
          setterValue = JS_UNDEFINED;

  if (descriptor.value) {
    flags |= JS_PROP_HAS_VALUE;
    value = *((JSValue*)descriptor.value);
  } else if (descriptor.method) {
    flags |= JS_PROP_HAS_VALUE;
    napi_value function = NULL;
    napi_status status =
        napi_create_function(env, descriptor.utf8name, NAPI_AUTO_LENGTH,
                             descriptor.method, descriptor.data, &function);
    if (status != napi_ok) {
      JS_FreeAtom(env->context, key);
      return napi_set_last_error(env, status, NULL, 0, NULL);
    }
    if (function) {
      value = *((JSValue*)function);
    }
  } else if (descriptor.getter || descriptor.setter) {
    if (descriptor.getter) {
      napi_value getter = NULL;
      flags |= JS_PROP_HAS_GET;
      napi_status status =
          napi_create_function(env, descriptor.utf8name, NAPI_AUTO_LENGTH,
                               descriptor.getter, descriptor.data, &getter);
      if (status != napi_ok) {
        JS_FreeAtom(env->context, key);
        return napi_set_last_error(env, status, NULL, 0, NULL);
      }
      if (getter) {
        getterValue = *((JSValue*)getter);
      }
    }

    if (descriptor.setter) {
      napi_value setter = NULL;
      flags |= JS_PROP_HAS_SET;
      napi_status status =
          napi_create_function(env, descriptor.utf8name, NAPI_AUTO_LENGTH,
                               descriptor.setter, descriptor.data, &setter);
      if (status != napi_ok) {
        JS_FreeAtom(env->context, key);
        return napi_set_last_error(env, status, NULL, 0, NULL);
      }
      if (setter) {
        setterValue = *((JSValue*)setter);
      }
    }
  }

  JS_DefineProperty(env->context, jsObject, key, value, getterValue,
                    setterValue, flags);
  JS_FreeAtom(env->context, key);

  return napi_clear_last_error(env);
}

napi_status napi_define_properties(napi_env env, napi_value object,
                                   size_t property_count,
                                   const napi_property_descriptor* properties) {
  CHECK_ARG(env)
  CHECK_ARG(object)
  CHECK_ARG(properties)

  JSValue jsValue = *((JSValue*)object);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  for (size_t i = 0; i < property_count; i++) {
    CHECK_NAPI(napi_set_property_descriptor(env, object, properties[i]));
  }

  return napi_clear_last_error(env);
}

napi_status napi_object_freeze(napi_env env, napi_value object) {
  CHECK_ARG(env)
  CHECK_ARG(object)

  JSValue jsValue = *((JSValue*)object);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  JS_FreezeObject(env->context, *(JSValue*)object);

  return napi_clear_last_error(env);
}

napi_status napi_object_seal(napi_env env, napi_value object) {
  CHECK_ARG(env)
  CHECK_ARG(object)

  JSValue jsValue = *((JSValue*)object);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  JS_SealObject(env->context, *(JSValue*)object);

  return napi_clear_last_error(env);
}

/**
 * --------------------------------------
 *              FUNCTIONS
 * --------------------------------------
 */

napi_status napi_call_function(napi_env env, napi_value thisValue,
                               napi_value func, size_t argc,
                               const napi_value* argv, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(func)

  JSValue jsThis = *((JSValue*)thisValue);
  JSValue jsFunction = *(JSValue*)func;

  bool useGlobal = false;

  if (JS_IsUndefined(jsThis)) {
    useGlobal = true;
    jsThis = JS_GetGlobalObject(env->context);
  }

  JSValue* args = NULL;
  JSValue returnValue;

  if (argc > 0) {
    CHECK_ARG(argv)
    JSValue stack_args[8];
    if (argc <= 8) {
      args = stack_args;
    } else {
      args = (JSValue*)mi_malloc(sizeof(JSValue) * argc);
    }

    for (size_t i = 0; i < argc; ++i) {
      args[i] = *((JSValue*)argv[i]);
    }

    returnValue = JS_Call(env->context, jsFunction, jsThis, (int)argc, args);
    if (argc > 8) mi_free(args);
  } else {
    returnValue = JS_Call(env->context, jsFunction, jsThis, 0, NULL);
  }

  if (useGlobal) JS_FreeValue(env->context, jsThis);

  if (JS_IsException(returnValue)) {
    if (result) *result = (napi_value)&JSUndefined;
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }

  if (result) {
    return CreateScopedResult(env, returnValue, result);
  }

  JS_FreeValue(env->context, returnValue);

  return napi_clear_last_error(env);
}

static JSValue CallCFunction(JSContext* context, JSValueConst thisVal, int argc,
                             JSValueConst* argv, int magic, JSValue* funcData) {
  napi_env env = (napi_env)JS_GetContextOpaque(context);

  bool useGlobalValue = false;
  if (JS_IsUndefined(thisVal)) {
    useGlobalValue = true;
    thisVal = JS_GetGlobalObject(context);
  }

  FunctionInfo* functionInfo =
      (FunctionInfo*)JS_GetOpaque(funcData[0], env->runtime->functionClassId);

  struct napi_callback_info__ callbackInfo = {JSUndefined, thisVal, argv,
                                              functionInfo->data, argc};

  napi_handle_scope__ handleScope;
  handleScope.type = HANDLE_STACK_ALLOCATED;
  handleScope.handleCount = 0;
  handleScope.escapeCalled = false;
  SLIST_INIT(&handleScope.handleList);
  LIST_INSERT_HEAD(&env->handleScopeList, &handleScope, node);

  napi_value result = functionInfo->callback(env, &callbackInfo);

  if (useGlobalValue) {
    JS_FreeValue(context, thisVal);
  }

  JSValue returnValue = JSUndefined;
  if (result) {
    returnValue = JS_DupValue(context, *((JSValue*)result));
  }

  assert(LIST_FIRST(&env->handleScopeList) == &handleScope &&
         "napi_close_handle_scope() or napi_close_escapable_handle_scope() "
         "should follow FILO rule.");

  Handle *handle, *tempHandle;
  SLIST_FOREACH_SAFE(handle, &handleScope.handleList, node, tempHandle) {
    JS_FreeValue(env->context, handle->value);
    handle->value = JSUndefined;
    SLIST_REMOVE(&handleScope.handleList, handle, Handle, node);
    if (handle->type == HANDLE_HEAP_ALLOCATED) {
      mi_free(handle);
    }
  }
  LIST_REMOVE(&handleScope, node);

  if (JS_HasException(context)) {
    JS_FreeValue(context, returnValue);
    return JS_Throw(context, JS_GetException(context));
  }

  return returnValue;
}

napi_status napi_create_function(napi_env env, const char* utf8name,
                                 size_t length, napi_callback cb, void* data,
                                 napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(cb)
  CHECK_ARG(result)

  FunctionInfo* functionInfo = (FunctionInfo*)mi_malloc(sizeof(FunctionInfo));
  RETURN_STATUS_IF_FALSE(functionInfo, napi_generic_failure)
  functionInfo->data = data;
  functionInfo->callback = cb;

  if (TRUTHY(!env->runtime->functionClassId)) {
    assert(false && FUNCTION_CLASS_ID_ZERO);
    mi_free(functionInfo);

    return napi_set_last_error(env, napi_generic_failure, NULL, 0, NULL);
  }

  JSValue dataValue =
      JS_NewObjectClass(env->context, (int)env->runtime->functionClassId);
  if (TRUTHY(JS_IsException(dataValue))) {
    mi_free(functionInfo);

    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }

  JS_SetOpaque(dataValue, functionInfo);

  JSValue functionValue =
      JS_NewCFunctionData(env->context, CallCFunction, 0, 0, 1, &dataValue);

  JS_FreeValue(env->context, dataValue);

  RETURN_STATUS_IF_FALSE(!JS_IsException(functionValue), napi_pending_exception)

  // Node-API functions can be called with `new`.
  JS_SetConstructorBit(env->context, functionValue, true);

  if (utf8name && strcmp(utf8name, "") != 0) {
    JS_DefinePropertyValue(env->context, functionValue, env->atoms.name,
                           JS_NewString(env->context, utf8name),
                           JS_PROP_CONFIGURABLE);
  }

  return CreateScopedResult(env, functionValue, result);
}

napi_status napi_get_cb_info(napi_env env, napi_callback_info callbackInfo,
                             size_t* argc, napi_value* argv,
                             napi_value* thisArg, void** data) {
  CHECK_ARG(env)
  CHECK_ARG(callbackInfo)

  if (argv && argc) {
    size_t i = 0;
    size_t min = callbackInfo->argc < 0 || *argc > (size_t)callbackInfo->argc
                     ? callbackInfo->argc
                     : *argc;

    for (; i < min; ++i) {
      argv[i] = (napi_value)&callbackInfo->argv[i];
      //            CreateScopedResult(env, JS_DupValue(env->context,
      //            callbackInfo->argv[i]), &argv[i]);
    }

    if (i < *argc) {
      for (; i < *argc; ++i) {
        argv[i] = (napi_value)&JSUndefined;
      }
    }
  }

  if (argc) {
    *argc = callbackInfo->argc;
  }

  if (thisArg) {
    *thisArg = (napi_value)&callbackInfo->thisArg;
    // CreateScopedResult(env, JS_DupValue(env->context, callbackInfo->thisArg),
    // thisArg);
  }

  if (data) {
    *data = callbackInfo->data;
  }

  return napi_clear_last_error(env);
}

napi_status napi_get_new_target(napi_env env, napi_callback_info callbackInfo,
                                napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(callbackInfo)
  CHECK_ARG(result)

  if (JS_IsUndefined(callbackInfo->newTarget)) {
    *result = NULL;
    return napi_clear_last_error(env);
  }

  return CreateScopedResult(
      env, JS_DupValue(env->context, callbackInfo->newTarget), result);
}

napi_status napi_new_instance(napi_env env, napi_value constructor, size_t argc,
                              const napi_value* argv, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(constructor)
  CHECK_ARG(result)

  JSValue* args = NULL;
  JSValue returnValue;

  if (argc > 0) {
    CHECK_ARG(argv)
    JSValue stack_args[8];
    if (argc <= 8) {
      args = stack_args;
    } else {
      args = (JSValue*)mi_malloc(sizeof(JSValue) * argc);
    }

    for (size_t i = 0; i < argc; ++i) {
      args[i] = *((JSValue*)argv[i]);
    }
    returnValue = JS_CallConstructor(env->context, *((JSValue*)constructor),
                                     (int)argc, args);

    if (argc > 8) mi_free(args);
  } else {
    returnValue = JS_CallConstructor(env->context, *((JSValue*)constructor),
                                     (int)argc, args);
  }

  if (JS_IsException(returnValue)) {
    // The constructor's real error is already pending; leave it intact rather
    // than re-throwing the JS_EXCEPTION sentinel (which frees the real error
    // and replaces it with a non-object sentinel).
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }

  return CreateScopedResult(env, returnValue, result);
}

/**
 * --------------------------------------
 *             OBJECT WRAP
 * --------------------------------------
 */

static JSValue CallConstructor(JSContext* context, JSValueConst newTarget,
                               int argc, JSValueConst* argv, int magic,
                               JSValue* data) {
  napi_env env = (napi_env)JS_GetContextOpaque(context);

  FunctionInfo* constructorInfo =
      (FunctionInfo*)JS_GetOpaque(*data, env->runtime->constructorClassId);

  // QuickJS passes `this` in place of newTarget when called without `new`.
  JSValue thisValue;
  if (JS_IsConstructor(context, newTarget)) {
    JSValue prototype = JS_GetPropertyStr(context, newTarget, "prototype");
    thisValue = JS_NewObjectProto(context, prototype);
    JS_FreeValue(context, prototype);
  } else {
    thisValue = JS_DupValue(context, newTarget);
    newTarget = JS_UNDEFINED;
  }

  struct napi_callback_info__ callbackInfo = {newTarget, thisValue, argv,
                                              constructorInfo->data, argc};

  napi_handle_scope__ handleScope;
  handleScope.type = HANDLE_STACK_ALLOCATED;
  handleScope.handleCount = 0;
  handleScope.escapeCalled = false;
  SLIST_INIT(&handleScope.handleList);
  LIST_INSERT_HEAD(&env->handleScopeList, &handleScope, node);

  napi_value result = constructorInfo->callback(env, &callbackInfo);

  JSValue returnValue = JS_UNDEFINED;

  if (result) {
    returnValue = JS_DupValue(env->context, *((JSValue*)result));
  }
  // Always release the trampoline-created `this`; a null result (callback
  // returned undefined or bailed) previously leaked it.
  JS_FreeValue(env->context, thisValue);

  assert(LIST_FIRST(&env->handleScopeList) == &handleScope &&
         "napi_close_handle_scope() or napi_close_escapable_handle_scope() "
         "should follow FILO rule.");
  Handle *handle, *tempHandle;
  SLIST_FOREACH_SAFE(handle, &handleScope.handleList, node, tempHandle) {
    JS_FreeValue(env->context, handle->value);
    handle->value = JSUndefined;
    SLIST_REMOVE(&handleScope.handleList, handle, Handle, node);
    if (handle->type == HANDLE_HEAP_ALLOCATED) {
      mi_free(handle);
    }
  }
  LIST_REMOVE(&handleScope, node);

  if (JS_HasException(context)) {
    JS_FreeValue(context, returnValue);

    return JS_Throw(context, JS_GetException(context));
  }

  return returnValue;
}

napi_status napi_define_class(napi_env env, const char* utf8name, size_t length,
                              napi_callback constructor, void* data,
                              size_t property_count,
                              const napi_property_descriptor* properties,
                              napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(constructor)
  CHECK_ARG(result)

  FunctionInfo* constructorInfo =
      (FunctionInfo*)mi_malloc(sizeof(FunctionInfo));

  constructorInfo->data = data;
  constructorInfo->callback = constructor;

  JSValue external =
      JS_NewObjectClass(env->context, (int)env->runtime->constructorClassId);
  JS_SetOpaque(external, constructorInfo);

  JSValue cls =
      JS_NewCFunctionData(env->context, CallConstructor, 0, 0, 1, &external);
  JS_SetConstructorBit(env->context, cls, true);

  if (utf8name && strcmp(utf8name, "") != 0) {
    JS_DefinePropertyValue(env->context, cls, env->atoms.name,
                           JS_NewString(env->context, utf8name),
                           JS_PROP_CONFIGURABLE);
  }

  JSValue prototype = JS_NewObject(env->context);

  JS_SetConstructor(env->context, cls, prototype);

  for (size_t i = 0; i < property_count; i++) {
    napi_status status;
    if (properties[i].attributes & napi_static) {
      status =
          napi_set_property_descriptor(env, (napi_value)&cls, properties[i]);
    } else {
      status = napi_set_property_descriptor(env, (napi_value)&prototype,
                                            properties[i]);
    }
    if (status != napi_ok) {
      JS_FreeValue(env->context, external);
      JS_FreeValue(env->context, prototype);
      JS_FreeValue(env->context, cls);
      return napi_set_last_error(env, status, NULL, 0, NULL);
    }
  }

  JS_FreeValue(env->context, external);
  JS_FreeValue(env->context, prototype);

  return CreateScopedResult(env, cls, result);
}

napi_status napi_wrap(napi_env env, napi_value jsObject, void* nativeObject,
                      napi_finalize finalize_cb, void* finalize_hint,
                      napi_ref* result) {
  CHECK_ARG(env)
  CHECK_ARG(jsObject)
  CHECK_ARG(nativeObject)

  JSValue jsValue = *((JSValue*)jsObject);

  RETURN_STATUS_IF_FALSE(JS_IsObject(jsValue), napi_object_expected)

  int isWrapped =
      JS_GetOwnProperty(env->context, NULL, jsValue, env->atoms.napi_external);

  RETURN_STATUS_IF_FALSE(isWrapped != -1, napi_pending_exception)

  RETURN_STATUS_IF_FALSE(isWrapped == 0, napi_invalid_arg)

  ExternalInfo* externalInfo = (ExternalInfo*)mi_malloc(sizeof(ExternalInfo));

  externalInfo->data = nativeObject;
  externalInfo->finalizeHint = finalize_hint;
  externalInfo->finalizeCallback = finalize_cb;

  JSValue external =
      JS_NewObjectClass(env->context, (int)env->runtime->externalClassId);

  if (JS_IsException(external)) {
    mi_free(externalInfo);
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }

  JS_SetOpaque(jsValue, externalInfo);
  JS_SetOpaque(external, externalInfo);

  JS_DefinePropertyValue(env->context, jsValue, env->atoms.napi_external,
                         external, JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);

  if (result) {
    napi_ref ref;
    CHECK_NAPI(napi_create_reference(env, jsObject, 0, &ref));
    *result = ref;
  }

  return napi_clear_last_error(env);
}

napi_status napi_unwrap(napi_env env, napi_value jsObject, void** result) {
  CHECK_ARG(env)
  CHECK_ARG(jsObject)
  CHECK_ARG(result)
  *result = NULL;

  JSValue jsValue = *((JSValue*)jsObject);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  // Every object carries an opaque slot, but only externals store ExternalInfo
  // there; a function's holds engine data.
  JSClassID classId;
  void* data = JS_GetAnyOpaque(jsValue, &classId);
  if (data != NULL && classId == env->runtime->externalClassId) {
    ExternalInfo* externalInfo = (ExternalInfo*)data;
    *result = externalInfo->data;
    return napi_ok;
  }

  JSPropertyDescriptor descriptor;

  int isWrapped = JS_GetOwnProperty(env->context, &descriptor, jsValue,
                                    env->atoms.napi_external);

  if (!isWrapped) {
    *result = NULL;
    return napi_set_last_error(env, napi_generic_failure, NULL, 0, NULL);
  }

  JSValue external = descriptor.value;

  ExternalInfo* externalInfo =
      (ExternalInfo*)JS_GetOpaque(external, env->runtime->externalClassId);
  if (externalInfo == NULL) {
    JS_FreeValue(env->context, descriptor.value);
    return napi_set_last_error(env, napi_generic_failure, NULL, 0, NULL);
  }
  *result = externalInfo->data;

  JS_FreeValue(env->context, descriptor.value);

  return napi_clear_last_error(env);
}

napi_status napi_remove_wrap(napi_env env, napi_value jsObject, void** result) {
  CHECK_ARG(env)
  CHECK_ARG(jsObject)
  if (result != NULL) {
    *result = NULL;
  }

  JSValue jsValue = *((JSValue*)jsObject);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  JSPropertyDescriptor descriptor;
  int isWrapped = JS_GetOwnProperty(env->context, &descriptor, jsValue,
                                    env->atoms.napi_external);

  if (isWrapped == -1) {
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }

  if (!isWrapped) {
    return napi_clear_last_error(env);
  }

  JSValue external = descriptor.value;

  if (JS_IsObject(external)) {
    ExternalInfo* externalInfo =
        (ExternalInfo*)JS_GetOpaque(external, env->runtime->externalClassId);
    if (externalInfo && result != NULL) {
      *result = externalInfo->data;
    }
    mi_free(externalInfo);
    JS_SetOpaque(external, NULL);
    JS_SetOpaque(jsValue, NULL);

    int status =
        JS_DeleteProperty(env->context, jsValue, env->atoms.napi_external, 0);
    if (status == -1) {
      JS_FreeValue(env->context, descriptor.value);
      return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
    }

    JS_FreeValue(env->context, descriptor.value);
  }

  return napi_clear_last_error(env);
}

napi_status napi_add_finalizer(napi_env env, napi_value jsObject,
                               void* nativeObject, napi_finalize finalize_cb,
                               void* finalize_hint, napi_ref* result) {
  CHECK_ARG(env)
  CHECK_ARG(jsObject)
  CHECK_ARG(nativeObject)

  JSValue jsValue = *((JSValue*)jsObject);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  JSValue heldValue =
      JS_NewObjectClass(env->context, env->runtime->externalClassId);
  if (JS_IsException(heldValue)) {
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }
  ExternalInfo* info = (ExternalInfo*)mi_malloc(sizeof(ExternalInfo));
  if (info == NULL) {
    JS_FreeValue(env->context, heldValue);
    return napi_set_last_error(env, napi_generic_failure, NULL, 0, NULL);
  }

  info->data = nativeObject;
  info->finalizeCallback = finalize_cb;
  info->finalizeHint = finalize_hint;
  JS_SetOpaque(heldValue, info);

  JSValue params[] = {jsValue, heldValue};

  JSValue res = JS_Invoke(env->context, env->finalizationRegistry,
                          env->atoms.registerFinalizer, 2, params);
  bool failed = JS_IsException(res);

  if (failed) {
    JS_SetOpaque(heldValue, NULL);
    mi_free(info);
    JS_FreeValue(env->context, heldValue);
    JS_FreeValue(env->context, res);
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }
  JS_FreeValue(env->context, res);
  JS_FreeValue(env->context, heldValue);

  if (result) {
    napi_ref ref;
    CHECK_NAPI(napi_create_reference(env, jsObject, 0, &ref));
    *result = ref;
  }

  return napi_clear_last_error(env);
}

/**
 * --------------------------------------
 *             ENV INSTANCE DATA
 *  --------------------------------------
 */

napi_status napi_set_instance_data(napi_env env, void* data,
                                   napi_finalize finalize_cb,
                                   void* finalize_hint) {
  CHECK_ARG(env)

  // Match the Node-API contract used by the V8 backend: replacing instance
  // data releases the old holder without invoking its finalizer.
  ExternalInfo* instanceData = (ExternalInfo*)mi_malloc(sizeof(ExternalInfo));
  if (instanceData == NULL) {
    return napi_set_last_error(env, napi_generic_failure, NULL, 0, NULL);
  }

  instanceData->data = data;
  instanceData->finalizeCallback = finalize_cb;
  instanceData->finalizeHint = finalize_hint;

  mi_free(env->instanceData);
  env->instanceData = instanceData;

  return napi_clear_last_error(env);
}

napi_status napi_get_instance_data(napi_env env, void** data) {
  CHECK_ARG(env)
  CHECK_ARG(data)

  if (env->instanceData) {
    *data = env->instanceData->data;
  } else {
    *data = NULL;
  }

  return napi_clear_last_error(env);
}

/**
 * --------------------------------------
 *            PROMISES
 * --------------------------------------
 */

void deferred_finalize(napi_env env, void* finalizeData, void* finalizeHint) {
  napi_deferred__* deferred = (napi_deferred__*)finalizeData;
  JS_FreeValue(env->context, *(JSValue*)deferred->resolve);
  JS_FreeValue(env->context, *(JSValue*)deferred->reject);
  mi_free(deferred->resolve);
  mi_free(deferred->reject);
};

napi_status napi_create_promise(napi_env env, napi_deferred* deferred,
                                napi_value* result) {
  CHECK_ARG(env);
  CHECK_ARG(deferred);
  CHECK_ARG(result);

  JSValue resolving_funcs[2];
  JSValue promise = JS_NewPromiseCapability(env->context, resolving_funcs);
  if (JS_IsException(promise)) {
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }

  *deferred = (napi_deferred__*)mi_malloc(sizeof(napi_deferred__));

  // resolving_funcs is a stack array: it is gone the moment this function
  // returns, so the deferred must own heap copies and hold a reference on each
  // (deferred_finalize drops them). Pointing straight at the locals leaves the
  // deferred dangling and unretained -- fetch() then resolves/rejects through a
  // garbage callable and the promise never reaches JS.
  JSValue* resolve = (JSValue*)mi_malloc(sizeof(JSValue));
  JSValue* reject = (JSValue*)mi_malloc(sizeof(JSValue));
  if (*deferred == NULL || resolve == NULL || reject == NULL) {
    mi_free(*deferred);
    mi_free(resolve);
    mi_free(reject);
    JS_FreeValue(env->context, resolving_funcs[0]);
    JS_FreeValue(env->context, resolving_funcs[1]);
    JS_FreeValue(env->context, promise);
    return napi_set_last_error(env, napi_generic_failure, NULL, 0, NULL);
  }

  *resolve = JS_DupValue(env->context, resolving_funcs[0]);
  *reject = JS_DupValue(env->context, resolving_funcs[1]);

  (*deferred)->resolve = (napi_value)resolve;
  (*deferred)->reject = (napi_value)reject;

  JSValue heldValue =
      JS_NewObjectClass(env->context, env->runtime->externalClassId);
  if (JS_IsException(heldValue)) {
    deferred_finalize(env, *deferred, NULL);
    *deferred = NULL;
    JS_FreeValue(env->context, resolving_funcs[0]);
    JS_FreeValue(env->context, resolving_funcs[1]);
    JS_FreeValue(env->context, promise);
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }
  ExternalInfo* info = (ExternalInfo*)mi_malloc(sizeof(ExternalInfo));
  if (info == NULL) {
    JS_FreeValue(env->context, heldValue);
    deferred_finalize(env, *deferred, NULL);
    *deferred = NULL;
    JS_FreeValue(env->context, resolving_funcs[0]);
    JS_FreeValue(env->context, resolving_funcs[1]);
    JS_FreeValue(env->context, promise);
    return napi_set_last_error(env, napi_generic_failure, NULL, 0, NULL);
  }
  info->data = *deferred;
  info->finalizeCallback = deferred_finalize;
  info->finalizeHint = NULL;
  JS_SetOpaque(heldValue, info);

  JSValue params[] = {promise, heldValue};

  JSValue res = JS_Invoke(env->context, env->finalizationRegistry,
                          env->atoms.registerFinalizer, 2, params);
  bool registrationFailed = JS_IsException(res);
  JS_FreeValue(env->context, resolving_funcs[0]);
  JS_FreeValue(env->context, resolving_funcs[1]);

  if (registrationFailed) {
    JS_SetOpaque(heldValue, NULL);
    mi_free(info);
    JS_FreeValue(env->context, heldValue);
    JS_FreeValue(env->context, res);
    deferred_finalize(env, *deferred, NULL);
    *deferred = NULL;
    JS_FreeValue(env->context, promise);
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }
  JS_FreeValue(env->context, heldValue);
  JS_FreeValue(env->context, res);

  return CreateScopedResult(env, promise, result);
}

napi_status napi_resolve_deferred(napi_env env, napi_deferred deferred,
                                  napi_value resolution) {
  CHECK_ARG(env);
  CHECK_ARG(deferred);

  JSValue value = JS_UNDEFINED;
  if (resolution != NULL) {
    value = *((JSValue*)resolution);
  }
  JSValue jsResult = JS_Call(env->context, *((JSValue*)deferred->resolve),
                             JS_UNDEFINED, 1, &value);
  JS_FreeValue(env->context, jsResult);

  return napi_clear_last_error(env);
}

napi_status napi_reject_deferred(napi_env env, napi_deferred deferred,
                                 napi_value rejection) {
  CHECK_ARG(env);
  CHECK_ARG(deferred);

  JSValue value = JS_UNDEFINED;
  if (rejection != NULL) {
    value = *((JSValue*)rejection);
  }
  JSValue jsResult = JS_Call(env->context, *((JSValue*)deferred->reject),
                             JS_UNDEFINED, 1, &value);
  JS_FreeValue(env->context, jsResult);

  return napi_clear_last_error(env);
}

napi_status napi_is_promise(napi_env env, napi_value value, bool* is_promise) {
  CHECK_ARG(env);
  CHECK_ARG(value);

  JSValue constructor =
      JS_GetProperty(env->context, *((JSValue*)value), env->atoms.constructor);
  JSValue name = JS_GetProperty(env->context, constructor, env->atoms.name);
  const char* cName = JS_ToCString(env->context, name);
  *is_promise = !strcmp("Promise", cName ? cName : "");
  JS_FreeCString(env->context, cName);
  JS_FreeValue(env->context, name);
  JS_FreeValue(env->context, constructor);

  return napi_clear_last_error(env);
}

NAPI_EXTERN napi_status NAPI_CDECL napi_adjust_external_memory(
    napi_env env, int64_t change_in_bytes, int64_t* adjusted_value) {
  size_t cur = JS_GetGCThreshold(env->runtime->runtime);
  if (cur != env->usedMemory && change_in_bytes < 0)
    return napi_ok;  // don't update, changed after GC
  int64_t new = cur - change_in_bytes;
  if (new < 0) new = 0;
  JS_SetGCThreshold(env->runtime->runtime, new);
  env->usedMemory = new;
  *adjusted_value = new;
  return napi_ok;
}

/**
 * --------------------------------------
 *             TYPE TAG
 * --------------------------------------
 */
napi_status napi_type_tag_object(napi_env env, napi_value object,
                                 const napi_type_tag* tag) {
  CHECK_ARG(env);
  CHECK_ARG(object);
  CHECK_ARG(tag);

  JSValue jsValue = *((JSValue*)object);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  int hasTag =
      JS_GetOwnProperty(env->context, NULL, jsValue, env->atoms.napi_typetag);
  if (hasTag < 0) {
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }
  RETURN_STATUS_IF_FALSE(!hasTag, napi_invalid_arg);

  const uint32_t size = 2;
  uint64_t words[2] = {tag->lower, tag->upper};
  JSValue value = JS_CreateBigIntWords(env->context, 0, size, words);
  if (JS_IsException(value)) {
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }
  int status = JS_DefinePropertyValue(
      env->context, jsValue, env->atoms.napi_typetag, value,
      JS_PROP_CONFIGURABLE | JS_PROP_HAS_CONFIGURABLE |
          JS_PROP_HAS_ENUMERABLE | JS_PROP_HAS_VALUE);
  if (status < 0) {
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }

  return napi_clear_last_error(env);
}

napi_status napi_check_object_type_tag(napi_env env, napi_value object,
                                       const napi_type_tag* tag, bool* result) {
  CHECK_ARG(env);
  CHECK_ARG(object);
  CHECK_ARG(tag);
  CHECK_ARG(result);

  JSValue jsValue = *((JSValue*)object);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  JSPropertyDescriptor descriptor;
  int hasTag = JS_GetOwnProperty(env->context, &descriptor, jsValue,
                                 env->atoms.napi_typetag);
  if (hasTag < 0) {
    return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
  }
  if (!hasTag) {
    *result = false;
    return napi_clear_last_error(env);
  }

  JSValue value = descriptor.value;
  int sign = 0;
  size_t wordCount = 2;
  uint64_t words[2] = {0};
  bool converted =
      JS_GetBigIntWords(env->context, value, &sign, &wordCount, words);
  JS_FreeValue(env->context, value);
  *result = converted && sign == 0 && wordCount == 2 &&
            words[0] == tag->lower && words[1] == tag->upper;

  return napi_clear_last_error(env);
}

napi_status napi_run_script(napi_env env, napi_value script,
                            napi_value* result) {
  return qjs_execute_script(env, script, NULL, result);
}

/* Module evaluation and source-URL-aware script execution. Ported from the
 * Apple backend, which was the only one that had them; the per-call
 * js_enter/js_exit pairs it used are gone because microtasks are drained by
 * NapiScope once the native stack unwinds (see MICROTASK HANDLING above). */
napi_status napi_run_script_source(napi_env env, napi_value script,
                                   const char* source_url, napi_value* result) {
  return qjs_execute_script(env, script, source_url, result);
}

napi_status napi_run_script_as_module(napi_env env, napi_value script,
                                      const char* source_url,
                                      napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(script)
  CHECK_ARG(source_url)
  CHECK_ARG(result)

  size_t script_len = 0;
  const char* cScript =
      JS_ToCStringLen(env->context, &script_len, *((JSValue*)script));
  RETURN_STATUS_IF_FALSE(cScript != NULL, napi_pending_exception)

  JSValue module = JS_Eval(env->context, cScript, script_len, source_url,
                           JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
  JS_FreeCString(env->context, cScript);

  if (JS_IsException(module)) {
    JSValue exception = JS_GetException(env->context);
    const char* exceptionMessage = JS_ToCString(env->context, exception);
    napi_set_last_error(env, napi_cannot_run_js, exceptionMessage, 0, NULL);
    JS_FreeCString(env->context, exceptionMessage);
    JS_Throw(env->context, exception);
    return napi_cannot_run_js;
  }

  JSModuleDef* moduleDef = (JSModuleDef*)JS_VALUE_GET_PTR(module);
  JSValue meta = JS_GetImportMeta(env->context, moduleDef);
  if (JS_IsException(meta)) {
    JS_FreeValue(env->context, module);
    JSValue exception = JS_GetException(env->context);
    const char* exceptionMessage = JS_ToCString(env->context, exception);
    napi_set_last_error(env, napi_cannot_run_js, exceptionMessage, 0, NULL);
    JS_FreeCString(env->context, exceptionMessage);
    JS_Throw(env->context, exception);
    return napi_cannot_run_js;
  }

  if (JS_DefinePropertyValueStr(env->context, meta, "url",
                                JS_NewString(env->context, source_url),
                                JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr(env->context, meta, "main", JS_TRUE,
                                JS_PROP_C_W_E) < 0) {
    JS_FreeValue(env->context, meta);
    JS_FreeValue(env->context, module);
    JSValue exception = JS_GetException(env->context);
    const char* exceptionMessage = JS_ToCString(env->context, exception);
    napi_set_last_error(env, napi_cannot_run_js, exceptionMessage, 0, NULL);
    JS_FreeCString(env->context, exceptionMessage);
    JS_Throw(env->context, exception);
    return napi_cannot_run_js;
  }
  JS_FreeValue(env->context, meta);

  JSValue eval_result =
      JS_EvalFunction(env->context, JS_DupValue(env->context, module));
  if (JS_IsException(eval_result)) {
    JS_FreeValue(env->context, module);
    JSValue exception = JS_GetException(env->context);
    const char* exceptionMessage = JS_ToCString(env->context, exception);
    napi_set_last_error(env, napi_cannot_run_js, exceptionMessage, 0, NULL);
    JS_FreeCString(env->context, exceptionMessage);
    JS_Throw(env->context, exception);
    return napi_cannot_run_js;
  }

  if (JS_IsPromise(eval_result)) {
    int attempts = 0;
    while (JS_PromiseState(env->context, eval_result) == JS_PROMISE_PENDING &&
           attempts < 100) {
      qjs_execute_pending_jobs(env);
      attempts++;
    }

    JSPromiseStateEnum state = JS_PromiseState(env->context, eval_result);
    if (state == JS_PROMISE_REJECTED) {
      JSValue rejection = JS_PromiseResult(env->context, eval_result);
      JS_FreeValue(env->context, eval_result);
      JS_FreeValue(env->context, module);
      JS_Throw(env->context, rejection);
      return napi_set_last_error(env, napi_cannot_run_js, NULL, 0, NULL);
    }

    if (state == JS_PROMISE_PENDING) {
      JS_FreeValue(env->context, eval_result);
      JS_FreeValue(env->context, module);
      napi_throw_error(env, NULL, "Module evaluation did not settle");
      return napi_cannot_run_js;
    }
  }
  JS_FreeValue(env->context, eval_result);

  JSValue namespace = JS_GetModuleNamespace(env->context, moduleDef);
  JS_FreeValue(env->context, module);
  if (JS_IsException(namespace)) {
    JSValue exception = JS_GetException(env->context);
    const char* exceptionMessage = JS_ToCString(env->context, exception);
    napi_set_last_error(env, napi_cannot_run_js, exceptionMessage, 0, NULL);
    JS_FreeCString(env->context, exceptionMessage);
    JS_Throw(env->context, exception);
    return napi_cannot_run_js;
  }

  return CreateScopedResult(env, namespace, result);
}

#ifdef USE_HOST_OBJECT

// Open/close a temporary handle scope around a host-object callback. Mirrors
// the function-callback trampoline (only heap-allocated handles are freed;
// stack handles live in the scope struct).
#define HO_SCOPE_OPEN                \
  napi_handle_scope__ _hs;           \
  _hs.type = HANDLE_STACK_ALLOCATED; \
  _hs.handleCount = 0;               \
  _hs.escapeCalled = false;          \
  SLIST_INIT(&_hs.handleList);       \
  LIST_INSERT_HEAD(&env->handleScopeList, &_hs, node);
#define HO_SCOPE_CLOSE                                    \
  do {                                                    \
    Handle *_h, *_th;                                     \
    SLIST_FOREACH_SAFE(_h, &_hs.handleList, node, _th) {  \
      JS_FreeValue(env->context, _h->value);              \
      _h->value = JSUndefined;                            \
      SLIST_REMOVE(&_hs.handleList, _h, Handle, node);    \
      if (_h->type == HANDLE_HEAP_ALLOCATED) mi_free(_h); \
    }                                                     \
    LIST_REMOVE(&_hs, node);                              \
  } while (0)

void host_object_finalizer(JSRuntime* rt, JSValue value) {
  napi_env env = (napi_env)JS_GetRuntimeOpaque(rt);
  NapiHostObjectInfo* info = (NapiHostObjectInfo*)JS_GetOpaque(
      value, env->runtime->napiHostObjectClassId);
  if (info == NULL) return;
  if (info->finalize_cb) {
    info->finalize_cb(env, info->data, NULL);
  }
  mi_free(info);
}

int host_object_set(JSContext* ctx, JSValue obj, JSAtom atom, JSValue value,
                    JSValue receiver, int flags) {
  napi_env env = (napi_env)JS_GetContextOpaque(ctx);
  NapiHostObjectInfo* info = (NapiHostObjectInfo*)JS_GetOpaque(
      obj, env->runtime->napiHostObjectClassId);
  if (info == NULL || info->methods.set == NULL) return true;

  HO_SCOPE_OPEN
  napi_value host, prop, val;
  CreateScopedResult(env, JS_DupValue(ctx, obj), &host);
  CreateScopedResult(env, JS_AtomToValue(ctx, atom), &prop);
  CreateScopedResult(env, JS_DupValue(ctx, value), &val);
  info->methods.set(env, host, prop, val, info->data);
  HO_SCOPE_CLOSE;

  if (JS_HasException(ctx)) return -1;
  return true;
}

JSValue host_object_get(JSContext* ctx, JSValue obj, JSAtom atom,
                        JSValue receiver) {
  napi_env env = (napi_env)JS_GetContextOpaque(ctx);
  NapiHostObjectInfo* info = (NapiHostObjectInfo*)JS_GetOpaque(
      obj, env->runtime->napiHostObjectClassId);
  if (info == NULL || info->methods.get == NULL) return JS_UNDEFINED;

  HO_SCOPE_OPEN
  napi_value host, prop;
  CreateScopedResult(env, JS_DupValue(ctx, obj), &host);
  CreateScopedResult(env, JS_AtomToValue(ctx, atom), &prop);
  napi_value result = info->methods.get(env, host, prop, info->data);
  JSValue ret = JS_UNDEFINED;
  if (result != NULL) {
    ret = JS_DupValue(ctx, *((JSValue*)result));
  }
  HO_SCOPE_CLOSE;

  if (JS_HasException(ctx)) {
    JS_FreeValue(ctx, ret);
    return JS_EXCEPTION;
  }
  return ret;
}

int host_object_has(JSContext* ctx, JSValue obj, JSAtom atom) {
  napi_env env = (napi_env)JS_GetContextOpaque(ctx);
  NapiHostObjectInfo* info = (NapiHostObjectInfo*)JS_GetOpaque(
      obj, env->runtime->napiHostObjectClassId);
  if (info == NULL || info->methods.has == NULL) return false;

  HO_SCOPE_OPEN
  napi_value host, prop;
  CreateScopedResult(env, JS_DupValue(ctx, obj), &host);
  CreateScopedResult(env, JS_AtomToValue(ctx, atom), &prop);
  bool present = info->methods.has(env, host, prop, info->data);
  HO_SCOPE_CLOSE;

  if (JS_HasException(ctx)) return -1;
  return present;
}

static int host_object_delete(JSContext* ctx, JSValue obj, JSAtom atom) {
  napi_env env = (napi_env)JS_GetContextOpaque(ctx);
  NapiHostObjectInfo* info = (NapiHostObjectInfo*)JS_GetOpaque(
      obj, env->runtime->napiHostObjectClassId);
  if (info == NULL || info->methods.delete_property == NULL) return true;

  HO_SCOPE_OPEN
  napi_value host, prop;
  CreateScopedResult(env, JS_DupValue(ctx, obj), &host);
  CreateScopedResult(env, JS_AtomToValue(ctx, atom), &prop);
  bool deleted = info->methods.delete_property(env, host, prop, info->data);
  HO_SCOPE_CLOSE;

  if (JS_HasException(ctx)) return -1;
  return deleted;
}

#undef HO_SCOPE_OPEN
#undef HO_SCOPE_CLOSE

JSClassExoticMethods NapiHostObjectExoticMethods = {
    .set_property = host_object_set,
    .get_property = host_object_get,
    .has_property = host_object_has,
    .delete_property = host_object_delete,
};

napi_status napi_create_host_object(napi_env env, napi_finalize finalize,
                                    void* data,
                                    const napi_host_object_methods* methods,
                                    napi_value* result) {
  CHECK_ARG(env);
  CHECK_ARG(methods);
  CHECK_ARG(result);
  RETURN_STATUS_IF_FALSE(methods->get != NULL && methods->set != NULL,
                         napi_invalid_arg);

  JSValue jsValue =
      JS_NewObjectClass(env->context, env->runtime->napiHostObjectClassId);

  NapiHostObjectInfo* info =
      (NapiHostObjectInfo*)mi_malloc(sizeof(NapiHostObjectInfo));
  info->data = data;
  info->finalize_cb = finalize;
  info->methods = *methods;

  JS_SetOpaque(jsValue, info);
  return CreateScopedResult(env, jsValue, result);
}

napi_status napi_get_host_object_data(napi_env env, napi_value object,
                                      void** data) {
  CHECK_ARG(env);
  CHECK_ARG(object);
  CHECK_ARG(data);

  JSValue jsValue = *((JSValue*)object);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  NapiHostObjectInfo* info = (NapiHostObjectInfo*)JS_GetOpaque(
      jsValue, env->runtime->napiHostObjectClassId);
  if (info) {
    *data = info->data;
  } else {
    *data = NULL;
  }

  return napi_clear_last_error(env);
}

napi_status napi_is_host_object(napi_env env, napi_value object, bool* result) {
  CHECK_ARG(env);
  CHECK_ARG(object);

  JSValue jsValue = *((JSValue*)object);

  if (!JS_IsObject(jsValue)) {
    return napi_set_last_error(env, napi_object_expected, NULL, 0, NULL);
  }

  void* data = JS_GetOpaque(jsValue, env->runtime->napiHostObjectClassId);
  *result = data != NULL;

  return napi_clear_last_error(env);
}

#endif  // USE_HOST_OBJECT

/**
 * --------------------------------
 *             JS RUNTIME
 * --------------------------------
 */

/* SharedArrayBuffer backing store, refcounted so a buffer can be handed to a
 * worker thread and outlive whichever side frees it first. quickjs calls
 * sab_dup/sab_free on transfer; the retain/release pair is exported so the
 * worker message layer can hold a reference while a message is in flight.
 * Ported from the Apple backend, which was the only one that had it. */
typedef struct QJSSABHeader {
  atomic_int ref_count;
  uint8_t buf[];
} QJSSABHeader;

static void* qjs_shared_array_buffer_alloc(void* opaque, size_t size) {
  QJSSABHeader* sab = mi_malloc(sizeof(QJSSABHeader) + (size == 0 ? 1 : size));
  if (sab == NULL) {
    return NULL;
  }

  atomic_init(&sab->ref_count, 1);
  return sab->buf;
}

static QJSSABHeader* qjs_shared_array_buffer_header(uint8_t* ptr) {
  return (QJSSABHeader*)(ptr - offsetof(QJSSABHeader, buf));
}

void qjs_shared_array_buffer_data_retain(uint8_t* ptr) {
  if (ptr == NULL) {
    return;
  }

  QJSSABHeader* sab = qjs_shared_array_buffer_header(ptr);
  atomic_fetch_add_explicit(&sab->ref_count, 1, memory_order_relaxed);
}

void qjs_shared_array_buffer_data_release(uint8_t* ptr) {
  if (ptr == NULL) {
    return;
  }

  QJSSABHeader* sab = qjs_shared_array_buffer_header(ptr);
  int previous =
      atomic_fetch_sub_explicit(&sab->ref_count, 1, memory_order_acq_rel);
  assert(previous > 0);
  if (previous == 1) {
    mi_free(sab);
  }
}

static void qjs_shared_array_buffer_free(void* opaque, void* ptr) {
  qjs_shared_array_buffer_data_release((uint8_t*)ptr);
}

static void qjs_shared_array_buffer_dup(void* opaque, void* ptr) {
  qjs_shared_array_buffer_data_retain((uint8_t*)ptr);
}

napi_status qjs_create_runtime(napi_runtime* runtime) {
  assert(runtime);

  *runtime = mi_malloc(sizeof(napi_runtime__));
  if (*runtime == NULL) {
    return napi_generic_failure;
  }

#ifdef USE_MIMALLOC
  (*runtime)->runtime = JS_NewRuntime2(&mi_mf, NULL);
#else
  (*runtime)->runtime = JS_NewRuntime();
#endif
  if ((*runtime)->runtime == NULL) {
    mi_free(*runtime);
    *runtime = NULL;
    return napi_generic_failure;
  }

  JSSharedArrayBufferFunctions sharedArrayBufferFunctions = {0};
  sharedArrayBufferFunctions.sab_alloc = qjs_shared_array_buffer_alloc;
  sharedArrayBufferFunctions.sab_free = qjs_shared_array_buffer_free;
  sharedArrayBufferFunctions.sab_dup = qjs_shared_array_buffer_dup;
  JS_SetSharedArrayBufferFunctions((*runtime)->runtime,
                                   &sharedArrayBufferFunctions);

#ifdef __QJS_NG__
#ifndef NDEBUG
  JS_SetDumpFlags((*runtime)->runtime, JS_DUMP_LEAKS);
#endif
#endif

  JS_SetMaxStackSize((*runtime)->runtime, 0);

  (*runtime)->constructorClassId = 0;
  (*runtime)->functionClassId = 0;
  (*runtime)->externalClassId = 0;
  (*runtime)->napiHostObjectClassId = 0;

  JSClassDef ExternalClassDef = {"ExternalInfo", external_finalizer, NULL, NULL,
                                 NULL};
  JSClassDef FunctionClassDef = {"FunctionInfo", function_finalizer, NULL, NULL,
                                 NULL};
  JSClassDef ConstructorClassDef = {"ConstructorInfo", function_finalizer, NULL,
                                    NULL, NULL};
#ifdef USE_HOST_OBJECT
  JSClassDef NapiHostObjectClassDef = {"NapiHostObject", host_object_finalizer,
                                       NULL, NULL,
                                       &NapiHostObjectExoticMethods};
#endif
#ifndef __QJS_NG__
  JS_NewClassID(&(*runtime)->napiHostObjectClassId);
  JS_NewClassID(&(*runtime)->constructorClassId);
  JS_NewClassID(&(*runtime)->functionClassId);
  JS_NewClassID(&(*runtime)->externalClassId);
#else
  JS_NewClassID((*runtime)->runtime, &(*runtime)->napiHostObjectClassId);
  JS_NewClassID((*runtime)->runtime, &(*runtime)->constructorClassId);
  JS_NewClassID((*runtime)->runtime, &(*runtime)->functionClassId);
  JS_NewClassID((*runtime)->runtime, &(*runtime)->externalClassId);
#endif

#ifdef USE_HOST_OBJECT
  JS_NewClass((*runtime)->runtime, (*runtime)->napiHostObjectClassId,
              &NapiHostObjectClassDef);
#endif
  JS_NewClass((*runtime)->runtime, (*runtime)->externalClassId,
              &ExternalClassDef);
  JS_NewClass((*runtime)->runtime, (*runtime)->functionClassId,
              &FunctionClassDef);
  JS_NewClass((*runtime)->runtime, (*runtime)->constructorClassId,
              &ConstructorClassDef);

  return napi_ok;
}

static JSValue JSRunGCCallback(JSContext* ctx, JSValue this_val, int argc,
                               JSValue* argv) {
  JSRuntime* rt = JS_GetRuntime(ctx);
  JS_ClearWeakRefKeepAlives(rt);
  JS_RunGC(rt);
#ifdef USE_MIMALLOC
  napi_env env = (napi_env)JS_GetContextOpaque(ctx);
  if (env != NULL && env->runtime != NULL && env->runtime->heap != NULL) {
    mi_heap_collect(env->runtime->heap, true);
  }
#endif
  return JS_TRUE;
}

static JSValue JSFinalizeValueCallback(JSContext* ctx, JSValueConst this_val,
                                       int argc, JSValueConst* argv) {
  napi_env env = (napi_env)JS_GetContextOpaque(ctx);

  JSValue heldValue = argv[0];
  if (!JS_IsUndefined(heldValue)) {
    ExternalInfo* info =
        (ExternalInfo*)JS_GetOpaque(heldValue, env->runtime->externalClassId);
    if (info != NULL) {
      JS_SetOpaque(heldValue, NULL);
      napi_finalize callback = info->finalizeCallback;
      void* data = info->data;
      void* hint = info->finalizeHint;
      mi_free(info);
      if (callback != NULL) {
        callback(env, data, hint);
      }
    }
  }
  return JS_UNDEFINED;
}

static JSValue JSEngineCallback(JSContext* ctx, JSValueConst this_val, int argc,
                                JSValueConst* argv) {
  return JS_UNDEFINED;
}

#ifndef __QJS_NG__
void JSR_PromiseRejectionTracker(JSContext* ctx, JSValueConst promise,
                                 JSValueConst reason, JS_BOOL is_handled,
                                 void* opaque)
#else
void JSR_PromiseRejectionTracker(JSContext* ctx, JSValue promise,
                                 JSValue reason, bool is_handled, void* opaque)
#endif
{
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue onUnhandledRejection =
      JS_GetPropertyStr(ctx, global, "onUnhandledPromiseRejectionTracker");
  if (JS_IsFunction(ctx, onUnhandledRejection)) {
    JSValue isHandled = JS_NewBool(ctx, is_handled);
    JSValue argv[3] = {promise, reason, isHandled};
    JS_Call(ctx, onUnhandledRejection, global, 3, argv);
    JS_FreeValue(ctx, isHandled);
  }
  JS_FreeValue(ctx, onUnhandledRejection);
  JS_FreeValue(ctx, global);
}

napi_status qjs_create_napi_env(napi_env* env, napi_runtime runtime) {
  assert(env && runtime);

  *env = (napi_env__*)mi_zalloc(sizeof(struct napi_env__));
  if (*env == NULL) {
    return napi_generic_failure;
  }

  (*env)->runtime = runtime;

  JSContext* context = JS_NewContext(runtime->runtime);
  if (context == NULL) {
    mi_free(*env);
    *env = NULL;
    return napi_generic_failure;
  }
  JS_SetContextOpaque(context, *env);

  (*env)->context = context;

  JS_SetRuntimeOpaque(runtime->runtime, *env);

  // Create runtime atoms
  JSValue externalSymbol = JS_NewSymbol(context, "napi_external", false);
  (*env)->atoms.napi_external = JS_ValueToAtom(context, externalSymbol);
  JS_FreeValue(context, externalSymbol);
  (*env)->atoms.registerFinalizer = JS_NewAtom(context, "register");
  (*env)->atoms.name = JS_NewAtom(context, "name");
  (*env)->atoms.constructor = JS_NewAtom(context, "constructor");
  (*env)->atoms.prototype = JS_NewAtom(context, "prototype");
  (*env)->atoms.buffer = JS_NewAtom(context, "buffer");
  (*env)->atoms.length = JS_NewAtom(context, "length");
  (*env)->atoms.object = JS_NewAtom(context, "Object");
  (*env)->atoms.Symbol = JS_NewAtom(context, "Symbol");
  (*env)->atoms.NAPISymbolFor = JS_NewAtom(context, "NAPISymbolFor");
  (*env)->atoms.freeze = JS_NewAtom(context, "freeze");
  (*env)->atoms.is = JS_NewAtom(context, "is");
  (*env)->atoms.byteLength = JS_NewAtom(context, "byteLength");
  (*env)->atoms.byteOffset = JS_NewAtom(context, "byteOffset");
  (*env)->atoms.seal = JS_NewAtom(context, "seal");
  (*env)->atoms.napi_buffer = JS_NewAtom(context, "napi_buffer");
  (*env)->atoms.napi_typetag = JS_NewAtom(context, "napi_typetag");
  (*env)->atoms.weakref = JS_NewAtom(context, "WeakRef");

  JS_SetClassProto(context, runtime->externalClassId, JS_NewObject(context));
  JS_SetClassProto(context, runtime->functionClassId, JS_NewObject(context));
  JS_SetClassProto(context, runtime->constructorClassId, JS_NewObject(context));
  JS_SetClassProto(context, runtime->napiHostObjectClassId,
                   JS_NewObject(context));
  JSValue globalValue = JS_GetGlobalObject(context);

  JSValue gc = JS_NewCFunction(context, JSRunGCCallback, "gc", 0);
  JS_SetPropertyStr(context, globalValue, "gc", gc);

  JSValue FinalizationRegistry =
      JS_GetPropertyStr(context, globalValue, "FinalizationRegistry");
  JSValue FinalizeCallback =
      JS_NewCFunction(context, JSFinalizeValueCallback, NULL, 0);
  (*env)->finalizationRegistry =
      JS_CallConstructor(context, FinalizationRegistry, 1, &FinalizeCallback);

  JSValue EngineCallback = JS_NewCFunction(context, JSEngineCallback, NULL, 0);
  JS_SetPropertyStr(context, globalValue, "directFunction", EngineCallback);

  JS_SetHostPromiseRejectionTracker(runtime->runtime,
                                    JSR_PromiseRejectionTracker, *env);

  // referenceSymbolValue is otherwise unassigned but is JS_FreeValue'd in
  // qjs_free_napi_env; without this it holds uninitialized mi_malloc garbage
  // and freeing it at env teardown dereferences a bogus refcount pointer
  // (SIGSEGV).
  (*env)->referenceSymbolValue = JS_UNDEFINED;
  (*env)->instanceData = NULL;
  (*env)->isThrowNull = false;
  (*env)->gcBefore = NULL;
  (*env)->gcAfter = NULL;

  LIST_INIT(&(*env)->handleScopeList);
  LIST_INIT(&(*env)->referencesList);

  static const char script[] =
      "globalThis.CreateBigIntWords = (sign, word) => { "
      " const max_v = BigInt(2 ** 64 - 1);"
      " var bg = 0n;"
      "  for (var i=0; i<word.length/2; i++) {"
      "      bg = bg + (BigInt(word[i*2]) * 2n**32n + BigInt(word[i*2 +1])) * "
      "(max_v ** BigInt(i));"
      "  }"
      "  if (sign  !=  0) {"
      "      bg = bg * (-1n);"
      "  }"
      "  return bg;"
      "};"
      "globalThis.GetBigIntWords = (big) => {"
      "const max_v = BigInt(2 ** 64 - 1);"
      "var rev = {};"
      "rev.sign = 0;"
      "rev.count = 0;"
      "rev.words = [];"
      "if (big < 0n) {"
      "    rev.sign = 1;"
      "    big = big * (-1n);"
      "}"
      "while (big >= max_v) {"
      "    rev.words[rev.count] = big % max_v;"
      "    big = big / max_v;"
      "    rev.count++;"
      "}"
      "rev.words[rev.count] = big % max_v;"
      "rev.count++;"
      "return rev;"
      "};"
      "globalThis.NAPISymbolFor = (description) => {return "
      "Symbol.for(description)};";

  JSValue result = JS_Eval((*env)->context, script, strlen(script),
                           "<napi_script>", JS_EVAL_TYPE_GLOBAL);

  JS_FreeValue((*env)->context, result);
  JS_FreeValue(context, FinalizationRegistry);
  JS_FreeValue(context, FinalizeCallback);
  JS_FreeValue(context, globalValue);

  return napi_clear_last_error((*env));
}

napi_status qjs_free_napi_env(napi_env env) {
  CHECK_ARG(env)

  // Instance data owns bridge state whose finalizer deletes N-API references.
  // Run it while the reference and handle lists are still intact.
  ExternalInfo* instanceData = env->instanceData;
  env->instanceData = NULL;
  if (instanceData != NULL) {
    if (instanceData->finalizeCallback != NULL) {
      instanceData->finalizeCallback(env, instanceData->data,
                                     instanceData->finalizeHint);
    }
    mi_free(instanceData);
  }

  napi_handle_scope handleScope, nextHandleScope;
  LIST_FOREACH_SAFE(handleScope, &env->handleScopeList, node,
                    nextHandleScope) {
    struct Handle *handle, *nextHandle;
    SLIST_FOREACH_SAFE(handle, &handleScope->handleList, node, nextHandle) {
      JS_FreeValue(env->context, handle->value);
      if (handle->type == HANDLE_HEAP_ALLOCATED) {
        mi_free(handle);
      }
    }
    LIST_REMOVE(handleScope, node);
    if (handleScope->type == HANDLE_HEAP_ALLOCATED) {
      mi_free(handleScope);
    }
  }

  napi_ref ref, nextRef;
  LIST_FOREACH_SAFE(ref, &env->referencesList, node, nextRef) {
    LIST_REMOVE(ref, node);
    JS_FreeValue(env->context, ref->value);
    mi_free(ref);
  }

  JS_FreeValue(env->context, env->referenceSymbolValue);
  JS_FreeValue(env->context, env->finalizationRegistry);

  if (env->gcAfter != NULL) {
    mi_free(env->gcAfter);
  }

  if (env->gcBefore != NULL) {
    mi_free(env->gcBefore);
  }

  // Free Atoms
  JS_FreeAtom(env->context, env->atoms.napi_external);
  JS_FreeAtom(env->context, env->atoms.registerFinalizer);
  JS_FreeAtom(env->context, env->atoms.buffer);
  JS_FreeAtom(env->context, env->atoms.napi_buffer);
  JS_FreeAtom(env->context, env->atoms.byteLength);
  JS_FreeAtom(env->context, env->atoms.byteOffset);
  JS_FreeAtom(env->context, env->atoms.constructor);
  JS_FreeAtom(env->context, env->atoms.prototype);
  JS_FreeAtom(env->context, env->atoms.name);
  JS_FreeAtom(env->context, env->atoms.length);
  JS_FreeAtom(env->context, env->atoms.is);
  JS_FreeAtom(env->context, env->atoms.freeze);
  JS_FreeAtom(env->context, env->atoms.seal);
  JS_FreeAtom(env->context, env->atoms.Symbol);
  JS_FreeAtom(env->context, env->atoms.NAPISymbolFor);
  JS_FreeAtom(env->context, env->atoms.object);
  JS_FreeAtom(env->context, env->atoms.napi_typetag);
  JS_FreeAtom(env->context, env->atoms.weakref);

  // Free Context
  JS_FreeContext(env->context);

  return napi_clear_last_error(env);
}

napi_status qjs_free_runtime(napi_runtime runtime) {
  assert(runtime);

  napi_env env = (napi_env)JS_GetRuntimeOpaque(runtime->runtime);

  JS_FreeRuntime(runtime->runtime);

  mi_free(env);
#ifdef USE_MIMALLOC
  mi_heap_destroy(runtime->heap);
#endif
  mi_free(runtime);

  return napi_ok;
}

napi_status qjs_execute_script(napi_env env, napi_value script,
                               const char* file, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(script)

  JSValue eval_result;
  // JS_ToCStringLen, not JS_ToCString + strlen: a module may legitimately
  // contain an embedded NUL, and strlen would silently truncate the source
  // there (see the "module with null char in it" spec).
  size_t script_len = 0;
  const char* cScript =
      JS_ToCStringLen(env->context, &script_len, *((JSValue*)script));
  RETURN_STATUS_IF_FALSE(cScript != NULL, napi_pending_exception)
  eval_result =
      JS_Eval(env->context, cScript, script_len, file, JS_EVAL_TYPE_GLOBAL);
  JS_FreeCString(env->context, cScript);
  if (JS_IsException(eval_result)) {
    // JS_Eval failed (e.g. a syntax error) and already left the real error
    // object as the context's pending exception. Leave it intact so the
    // caller can retrieve it via napi_get_and_clear_last_exception.
    //
    // Do NOT JS_Throw(eval_result) here: eval_result is only the JS_EXCEPTION
    // sentinel, and JS_Throw frees the real pending error and replaces it with
    // that sentinel. The caller would then receive a non-object sentinel
    // instead of the actual Error/SyntaxError (which fails napi_typeof and any
    // subsequent property set on it).
    napi_set_last_error(env, napi_cannot_run_js, NULL, 0, NULL);
    return napi_cannot_run_js;
  }

  if (result) {
    CHECK_NAPI(CreateScopedResult(env, eval_result, result));
  } else {
    JS_FreeValue(env->context, eval_result);
  }

  return napi_clear_last_error(env);
}

/* Deserialize and run pre-compiled bytecode (JS_WriteObject output). Mirrors
 * qjs_execute_script but reads bytecode instead of compiling source; the
 * completion value (the module wrapper function) is returned via *result. */
napi_status qjs_run_bytecode(napi_env env, const uint8_t* buf, size_t buf_len,
                             const char* file, napi_value* result) {
  CHECK_ARG(env)
  CHECK_ARG(buf)

  /* Errors here return napi_pending_exception (not napi_cannot_run_js): the
   * file IS bytecode, so the caller must surface the error, not fall back to
   * source. */
  JSValue fun_obj =
      JS_ReadObject(env->context, buf, buf_len, JS_READ_OBJ_BYTECODE);
  if (JS_IsException(fun_obj)) {
    // The real error is already the context's pending exception; leave it
    // intact. Re-throwing fun_obj (the JS_EXCEPTION sentinel) via JS_Throw
    // frees the real error and replaces it with the non-object sentinel.
    napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
    return napi_pending_exception;
  }

  /* JS_EvalFunction consumes fun_obj. */
  JSValue eval_result = JS_EvalFunction(env->context, fun_obj);
  if (JS_IsException(eval_result)) {
    // See above: leave the real pending exception in place instead of
    // clobbering it with the eval_result sentinel.
    napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
    return napi_pending_exception;
  }

  if (result) {
    CHECK_NAPI(CreateScopedResult(env, eval_result, result));
  } else {
    JS_FreeValue(env->context, eval_result);
  }

  return napi_clear_last_error(env);
}

napi_status qjs_runtime_before_gc_callback(napi_env env, napi_finalize cb,
                                           void* data) {
  CHECK_ARG(env)
  CHECK_ARG(cb)

  ExternalInfo* info = mi_malloc(sizeof(ExternalInfo));
  info->data = data;
  info->finalizeCallback = cb;
  info->finalizeHint = NULL;
  env->gcBefore = info;

  return napi_clear_last_error(env);
}

napi_status qjs_runtime_after_gc_callback(napi_env env, napi_finalize cb,
                                          void* data) {
  CHECK_ARG(env)
  CHECK_ARG(cb)

  ExternalInfo* info = mi_malloc(sizeof(ExternalInfo));
  info->data = data;
  info->finalizeCallback = cb;
  info->finalizeHint = NULL;

  env->gcAfter = info;

  return napi_clear_last_error(env);
}

napi_status qjs_execute_pending_jobs(napi_env env) {
  CHECK_ARG(env)
  int error;
  do {
    JSContext* context;
    error = JS_ExecutePendingJob(JS_GetRuntime(env->context), &context);
    if (error == -1) {
      return napi_set_last_error(env, napi_pending_exception, NULL, 0, NULL);
    }
  } while (error != 0);

  return napi_clear_last_error(env);
}

napi_status qjs_update_stack_top(napi_env env) {
  CHECK_ARG(env)
  JS_UpdateStackTop(env->runtime->runtime);
  return napi_clear_last_error(env);
}

/* Engine handles for embedders that need to reach past Node-API into quickjs
 * itself (the Apple node:vm module compiles modules and inspects JSValues
 * directly). Kept here rather than in the consumer so napi_env__ stays opaque.
 */
napi_status qjs_create_scoped_value(napi_env env, JSValue value,
                                    napi_value* result) {
  return CreateScopedResult(env, value, result);
}

JSContext* qjs_get_context(napi_env env) {
  return env != NULL ? env->context : NULL;
}

JSRuntime* qjs_get_runtime(napi_env env) {
  if (env == NULL || env->runtime == NULL) {
    return NULL;
  }
  return env->runtime->runtime;
}
