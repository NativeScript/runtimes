# Changelog

## Unreleased

- A subclass declared with `class` syntax on the engine bridges registers its own Objective-C class instead of silently behaving as its parent.
- Native objects no longer cross runtimes: using one from another runtime throws and points at `interop.handleof` / `interop.object`, and `NativeScript.runOnUI` hands `NSObject` results back as objects of the caller's runtime.
- Blocks and method implementations called after their JS runtime was destroyed (e.g. across a reload) log and return zero instead of crashing.
- Rewrite the README.
