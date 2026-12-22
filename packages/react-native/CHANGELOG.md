# Changelog

## Unreleased

- Blocks that native code passes to JavaScript, such as completion and decision handlers, are now copied, so they can be called after the method returns.
- Native objects no longer cross runtimes: using one from another runtime throws and points at `interop.handleof` / `interop.object`, and `NativeScript.runOnUI` hands `NSObject` results back as objects of the caller's runtime.
- Blocks and method implementations called after their JS runtime was destroyed (e.g. across a reload) log and return zero instead of crashing.
- Rewrite the README.
