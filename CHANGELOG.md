# Changelog

## Unreleased

### Android

- Node-API on JSC: native constructors are ordinary functions that see `new.target`, as on other engines.
- Assigning to a Kotlin or bean property calls the setter again, on QuickJS with Node-API and on QuickJS, Hermes and JSC with JSI.
- Node-API: a value that cannot convert to a number throws the conversion error on QuickJS, and a BigInt is rejected on JSC, instead of passing `NaN` or a converted value to Java.
- Node-API on QuickJS and JSC: methods can be called with `new`, as on V8.
- Node-API on QuickJS and JSC: a typed array or `DataView` with a byte offset passes its own bytes to native code, not the start of the buffer.
- Node-API on QuickJS: unsigned 32-bit values above 2147483647 no longer arrive as negative numbers.
- Fix data races on per-runtime statics (array constructors, the JSON stringify helper and the app root path) when workers start or stop.
- JSI: fix a data race on the console timer map when workers start or stop.
- Node-API: fix `console.time` and `console.timeEnd` reading a timer map entry that was never created.
- Pass strings across the JNI bridge as UTF-16, cache the thread's JNIEnv, resolve primitive and String call sites without the overload matcher, resolve return classes once per call site, create wrappers on the class prototype, read numeric array arguments in bulk, create `ArrayBuffer.from` without `ByteBuffer.isDirect`, and speed up object lifecycle and call paths.
- Release Java-returned wrappers when JavaScript drops them, and release JS errors handed to Java instead of leaking a handle per throw.
- Keep native tombstones and record runtime crash breadcrumbs.
- Guard MetadataNode's process-wide node caches.
- Load prebuilt classes for constructor-less and dollar-named extends, including SWC-compiled `return` super calls.
- Convert typed arrays passed to Java calls, and surface throwing getters during bulk number reads on every engine.
- Convert values assigned to primitive array elements like the V8 runtime, and throw to JS when that conversion throws.
- Skip the V8 ES module cleanup the Android build does not link.
- With `enableMultithreadedJavascript`, the runtime thread releases the engine while it runs Java code, so a callback from another thread no longer deadlocks when JS is waiting for that thread. Every engine, Node-API and JSI.
- Add `__nonBlocking(fn)`: when Java calls the wrapped `void` method from another thread, it is queued on the runtime thread and the caller returns without waiting.

### Apple

- **Breaking:** methods whose names only start like `alloc`, `init`, `copy` or `new` (such as `initialValue` or `copyrightHolder`), or that return something other than an object, are converted by their declared type instead of crashing or releasing their object. Regenerate metadata to pick this up.
- JSC + Node-API: `new X()` on a JavaScript class that extends a native class creates an instance of X instead of its parent, and native constructors are ordinary functions, as on other engines.
- arm64: an Objective-C exception raised by a call or callback that goes through libffi, such as an out-of-range `substringWithRange`, throws a JavaScript error instead of aborting the process.
- Free JavaScript callbacks passed as C function pointers to functions known to stop using them, such as `dispatch_async_f`, `dispatch_sync_f`, `qsort` and `CFArrayApplyFunction`. They used to stay in memory for the life of the runtime.
- Node-API: calling a C function pointer to a JavaScript function after its environment is gone (for example a terminated Node worker) returns zero instead of crashing.
- Fixed `interop.Reference` arguments failing with "Invalid Reference", and a crash when several threads call JavaScript methods, on Hermes with the Node-API bridge.
- Spread, `Object.assign` and `Object.keys` now copy a struct's fields on the engine bridges.
- A method named after an Objective-C property overrides its getter on the engine bridges, as it does on Node-API.
- A subclass declared with `class` syntax on the engine bridges registers its own Objective-C class instead of silently behaving as its parent.
- Node-API: class-cluster return values such as `NSURLSessionWebSocketTask` keep the declared class's members.
- Node-API: spread, `Object.assign` and `Object.keys` now copy a struct's fields.
- Node-API: collecting a pointer during another pointer operation no longer corrupts the pointer cache (JSC and Hermes).
- Node-API: calling a method the receiver does not implement throws a JavaScript error instead of aborting the process.
- Blocks that native code passes to JavaScript, such as completion and decision handlers, are now copied, so they can be called after the method returns.
- Node-API: a `NativeClass` that native code allocates before JavaScript touches it (collection view cells, `objectClass`) now has its JS methods.
- Metadata: a class no longer gets property accessors borrowed from a subclass's property of the same name (for example `NSView.autoscroll`).
- **Breaking:** block parameters typed with CoreFoundation typedefs (`CMSampleBufferRef`, `CGImageRef`, `CFErrorRef`, …) arrive as bridged objects instead of pointers once metadata is regenerated. Pass them straight to native APIs, and remove pointer handling and manual `CFRetain`/`CFRelease`. Generic collection blocks are now typed with the class's type parameter.
- **Breaking:** the minimum iOS version is now 15.0 (was 13.0).
- QuickJS + Node-API: errors thrown as `TypeError`, `RangeError` or `SyntaxError` are now instances of those types instead of plain errors.
- Fixed native calls such as `NSMutableArray.alloc()` occasionally returning `undefined`, calling a native class constructor without `new` (as TypeScript's ES5 classes do), and an internal `napi_external` key showing up on wrapped objects, on QuickJS with the Node-API bridge.
- Node-API: a failed number conversion now throws on QuickJS, and a BigInt is rejected on JSC.
- Node-API on QuickJS and JSC: native functions can be called with `new`, as on V8.
- Node-API on QuickJS and JSC: native code receives the bytes of a typed array or `DataView` view, not the start of its buffer.
- Node-API on QuickJS: unsigned 32-bit values above 2147483647 no longer arrive as negative numbers.
- Node-API on QuickJS: using an object after `__releaseNativeCounterpart` throws instead of crashing.
- QuickJS + Node-API: fixed two startup crashes (creating a symbol without a description, and `napi_unwrap` returning engine data for objects that were never wrapped).
- Node-API: fix the JSC build on Apple failing to link (`napi_get_instance_data` undefined).
- JSC: `napi_add_finalizer` on a wrapped object, and wrapping again after `napi_remove_wrap`, no longer fail.
- JSC: `napi_unwrap` on a value that isn't an object returns an error instead of crashing.
- JSC + Node-API: JS subclasses of native classes keep their own native class without clearing their parent's, native constructors have `apply` and `call`, and internal keys no longer appear in `Object.getOwnPropertyNames`.
- Generate macOS metadata against the SDK version instead of macOS 11, so APIs added since then (ScreenCaptureKit capture classes, `NSGlassEffectView`, …) are available. Classes missing on the running OS resolve to `undefined`.
- Node-API: enter a Node callback scope for Objective-C callbacks that arrive with no JS on the stack, so hosts that own the run loop (Electron's main process) no longer abort on the first callback.
- Node-API: classes from frameworks loaded after startup (e.g. ScreenCaptureKit's `SCWindow`) wrap as their real class, including `Class` values returned from native code.
- Node-API: members of protocols a class adopts only at runtime (in a class extension, a category, or on a private class) are available on its instances, as on the V8 bridge.
- Node-API: reading a struct field that holds a null pointer returns `null` instead of throwing.
- Node-API: JS methods and C function pointers that native code calls from another thread run on the JS thread, like blocks, instead of aborting the host, and callbacks still queued when a worker terminates no longer abort the process.
- Add `__releaseNativeCounterpart(obj)`, as on Android: it releases the native object behind a wrapper now instead of when the wrapper is collected. Later use of the wrapper throws, and releasing it again does nothing.
- Hermes: bridge objects stay in the runtime that created them and the bridge survives that runtime's teardown.
- Add `ios.enableMultithreadedJavascript` (package.json, default off), as on Android: callbacks from other threads run on the calling thread under the engine lock, and the runtime thread releases the engine while it runs native code, so a callback no longer deadlocks when JS is waiting for its thread. Every engine. Hermes used to do this unconditionally and now follows the setting; with it off, callbacks run on the JS thread and the caller waits.
- Add `interop.nonBlocking(fn)`: when native code calls the wrapped `void` callback from another thread, it is queued on the JS thread and the caller returns without waiting. Arguments are copied or retained. Also in Node, Bun and Deno.
- Zero-argument `void` blocks called from another thread wait for JS again instead of being queued; use `interop.nonBlocking` to queue them.
