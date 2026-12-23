#ifndef NATIVESCRIPT_FFI_OBJC_SHARED_FUNCTION_POINTER_USE_H
#define NATIVESCRIPT_FFI_OBJC_SHARED_FUNCTION_POINTER_USE_H

#include <cstdint>
#include <cstring>

namespace nativescript {

// How long a C function uses a function pointer it is given. C has no way to
// report this, so a callback passed to an unlisted function is never freed.
enum class FunctionPointerUse : uint8_t {
  Unknown,
  DuringCall,  // not used after the function returns
  Once,        // called exactly once, possibly after the function returns
};

inline FunctionPointerUse functionPointerUse(const char* functionName) {
  static constexpr const char* kDuringCall[] = {
      "dispatch_sync_f",
      "dispatch_barrier_sync_f",
      "dispatch_async_and_wait_f",
      "dispatch_barrier_async_and_wait_f",
      "dispatch_apply_f",
      "dispatch_once_f",
      "qsort",
      "bsearch",
      "heapsort",
      "mergesort",
      "CFArrayApplyFunction",
      "CFArrayBSearchValues",
      "CFArraySortValues",
      "CFBagApplyFunction",
      "CFDictionaryApplyFunction",
      "CFSetApplyFunction",
      "CGPathApply",
  };
  static constexpr const char* kOnce[] = {
      "dispatch_async_f",
      "dispatch_barrier_async_f",
      "dispatch_after_f",
      "dispatch_group_async_f",
      "dispatch_group_notify_f",
  };
  for (const char* name : kDuringCall) {
    if (std::strcmp(functionName, name) == 0) {
      return FunctionPointerUse::DuringCall;
    }
  }
  for (const char* name : kOnce) {
    if (std::strcmp(functionName, name) == 0) {
      return FunctionPointerUse::Once;
    }
  }
  return FunctionPointerUse::Unknown;
}

}  // namespace nativescript

#endif  // NATIVESCRIPT_FFI_OBJC_SHARED_FUNCTION_POINTER_USE_H
