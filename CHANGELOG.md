# Changelog

## Unreleased

### Android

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
