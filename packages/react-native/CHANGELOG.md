# Changelog

## Unreleased

- Native objects no longer cross runtimes: using one from another runtime throws and points at `interop.handleof` / `interop.object`, and `NativeScript.runOnUI` hands `NSObject` results back as objects of the caller's runtime.
- Blocks and method implementations called after their JS runtime was destroyed (e.g. across a reload) log and return zero instead of crashing.
- Rewrite the README.
- Add `interop.nonBlocking(fn)`: a `void` callback called from another thread is queued on its JS thread and the native caller returns without waiting.
- Zero-argument `void` blocks called from another thread wait for JS again instead of being queued; use `interop.nonBlocking` to queue them.
