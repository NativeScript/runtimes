const assert = require("assert");
const fs = require("fs");
const path = require("path");

const repoRoot = path.resolve(__dirname, "../../..");
const callbackSourcePaths = [
  "NativeScript/ffi/objc/shared/bridge/Callbacks.mm",
];

for (const relativePath of callbackSourcePaths) {
  const callbacksSource = fs.readFileSync(
    path.join(repoRoot, relativePath),
    "utf8",
  );

  assert(
    /if \(bridge_->invokeCallbacksOnNativeCallerThread\(\)\) \{\s*callOnNativeCallerThread\(\);\s*\} else if \(currentThreadIsJs/.test(
      callbacksSource,
    ),
    `${relativePath} should have an explicit native-caller path ahead of the JS thread hop`,
  );

  assert(
    !callbacksSource.includes("dispatchZeroArgVoidBlockAsync"),
    `${relativePath} must only queue callbacks wrapped in interop.nonBlocking`,
  );

  const legacyVoidBlockFallback = callbacksSource.indexOf(
    "!currentThreadIsJs && returnsVoid && block_ &&\n               jsThreadCallbackInvoker",
  );
  assert.strictEqual(
    legacyVoidBlockFallback,
    -1,
    `${relativePath} must not force void native blocks from a caller-thread runtime onto JS`,
  );
}

console.log("callback thread policy tests passed");
