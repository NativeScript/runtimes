# @nativescript/macos

NativeScript runtime package for macOS.

## Build

From the repo root:

```sh
npm run build-macos
```

This stages the package in `packages/macos/dist/package` and produces the npm artifact in `packages/macos/dist/`.

## Callbacks from other threads

By default, a JS callback that native code calls from another thread runs on the JS thread while the caller waits. To run it on the calling thread instead, set `enableMultithreadedJavascript` in the app's `package.json`:

```json
{
  "ios": { "enableMultithreadedJavascript": true }
}
```

The engine is then locked around each callback, and the JS thread releases it while it waits in native code, so JS can wait for a thread whose callback needs JS.

To let the caller return without waiting, wrap a callback that returns `void` in `interop.nonBlocking`. It is queued on the JS thread, with its arguments copied or retained:

```js
dispatch_async(queue, interop.nonBlocking(() => console.log("on the JS thread")));
```
