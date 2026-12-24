# Changelog

## Unreleased

- **Breaking:** methods whose names only start like `alloc`, `init`, `copy` or `new` (such as `initialValue` or `copyrightHolder`), or that return something other than an object, are converted by their declared type instead of crashing or releasing their object. Regenerate metadata to pick this up.
- arm64: an Objective-C exception raised by a call or callback that goes through libffi, such as an out-of-range `substringWithRange`, throws a JavaScript error instead of aborting the process.
- Free JavaScript callbacks passed as C function pointers to functions known to stop using them, such as `dispatch_async_f`, `dispatch_sync_f`, `qsort` and `CFArrayApplyFunction`. They used to stay in memory for the life of the runtime.
- Spread, `Object.assign` and `Object.keys` now copy a struct's fields on the engine bridges.
- A method named after an Objective-C property overrides its getter on the engine bridges, as it does on Node-API.
- A subclass declared with `class` syntax on the engine bridges registers its own Objective-C class instead of silently behaving as its parent.
- Blocks that native code passes to JavaScript, such as completion and decision handlers, are now copied, so they can be called after the method returns.
- **Breaking:** block parameters typed with CoreFoundation typedefs (`CMSampleBufferRef`, `CGImageRef`, `CFErrorRef`, …) arrive as bridged objects instead of pointers once metadata is regenerated. Pass them straight to native APIs, and remove pointer handling and manual `CFRetain`/`CFRelease`. Generic collection blocks are now typed with the class's type parameter.
- Native objects no longer cross runtimes: using one from another runtime throws and points at `interop.handleof` / `interop.object`, and `NativeScript.runOnUI` hands `NSObject` results back as objects of the caller's runtime.
- Blocks and method implementations called after their JS runtime was destroyed (e.g. across a reload) log and return zero instead of crashing.
- Rewrite the README.
- Add `interop.nonBlocking(fn)`: a `void` callback called from another thread is queued on its JS thread and the native caller returns without waiting.
- Zero-argument `void` blocks called from another thread wait for JS again instead of being queued; use `interop.nonBlocking` to queue them.
