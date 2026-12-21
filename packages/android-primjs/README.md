# @nativescript/android-primjs

NativeScript runtime package for Android, built with the PrimJS JavaScript engine.

## Build

From the repo root:

```sh
npm run build-android -- --engine=PRIMJS
```

The staged package lands in `dist/android_primjs_napi/` and the tarball in
`build/npm-tarballs/`. Add `--binding=jsi` for the jsi runtime tree
(`dist/android_primjs_jsi/`).

## Callbacks from other threads

By default, a JS method that Java calls from another thread runs on the runtime thread while the caller waits. With `android.enableMultithreadedJavascript` set in the app's `package.json`, it runs on the calling thread under the engine lock, and the runtime thread releases the engine while it runs Java code, so JS can wait for a thread whose callback needs JS.

To let the Java caller return without waiting, wrap a method that returns `void` in `__nonBlocking`. It is queued on the runtime thread:

```js
executor.execute(new java.lang.Runnable({ run: __nonBlocking(() => console.log("on the runtime thread")) }));
```
