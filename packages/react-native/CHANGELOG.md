# Changelog

## Unreleased

- Free JavaScript callbacks passed as C function pointers to functions known to stop using them, such as `dispatch_async_f`, `dispatch_sync_f`, `qsort` and `CFArrayApplyFunction`. They used to stay in memory for the life of the runtime.
- Native objects no longer cross runtimes: using one from another runtime throws and points at `interop.handleof` / `interop.object`, and `NativeScript.runOnUI` hands `NSObject` results back as objects of the caller's runtime.
- Blocks and method implementations called after their JS runtime was destroyed (e.g. across a reload) log and return zero instead of crashing.
- Rewrite the README.
