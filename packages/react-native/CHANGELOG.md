# Changelog

## Unreleased

- Node-API on QuickJS and JSC: native code receives the bytes of a typed array or `DataView` view, not the start of its buffer.
- Native objects no longer cross runtimes: using one from another runtime throws and points at `interop.handleof` / `interop.object`, and `NativeScript.runOnUI` hands `NSObject` results back as objects of the caller's runtime.
- Blocks and method implementations called after their JS runtime was destroyed (e.g. across a reload) log and return zero instead of crashing.
- Rewrite the README.
