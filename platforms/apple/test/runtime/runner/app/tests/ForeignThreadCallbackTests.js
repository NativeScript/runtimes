describe("Callbacks invoked from another thread", function () {
    // Hermes runs these on the caller's thread by design, and the Node-API
    // bridge in engine builds only forwards blocks.
    var runsOnCallerThread = !global.__nativeScriptNativeApi ||
        (global.process && global.process.versions &&
            global.process.versions.engine === "hermes");

    function backgroundQueue() {
        return dispatch_get_global_queue(0, 0);
    }

    function waitFor(results, count, done) {
        var deadline = Date.now() + 5000;
        (function poll() {
            if (results.length >= count) {
                results.forEach(function (result) {
                    expect(result.value).toBe(result.expected);
                    if (!runsOnCallerThread) {
                        expect(result.isMainThread).toBe(true);
                    }
                });
                done();
            } else if (Date.now() > deadline) {
                fail("Expected " + count + " callbacks, got " + results.length + ".");
                done();
            } else {
                setTimeout(poll, 10);
            }
        })();
    }

    it("runs a JS method", function (done) {
        var results = [];
        var Receiver = NSObject.extend({
            receive: function (value) {
                results.push({ value: String(value), expected: "method", isMainThread: NSThread.isMainThread });
            }
        }, {
            exposedMethods: {
                "receive:": { returns: interop.types.void, params: [NSString] }
            }
        });
        var receiver = Receiver.new();
        for (var i = 0; i < 5; i++) {
            receiver.performSelectorInBackgroundWithObject("receive:", "method");
        }
        waitFor(results, 5, done);
    });

    it("runs a JS block", function (done) {
        var results = [];
        dispatch_async(backgroundQueue(), function () {
            results.push({ value: "block", expected: "block", isMainThread: NSThread.isMainThread });
        });
        waitFor(results, 1, done);
    });

    it("runs a JS C function pointer", function (done) {
        var results = [];
        dispatch_async_f(backgroundQueue(), null, function () {
            results.push({ value: "function", expected: "function", isMainThread: NSThread.isMainThread });
        });
        waitFor(results, 1, done);
    });
});
