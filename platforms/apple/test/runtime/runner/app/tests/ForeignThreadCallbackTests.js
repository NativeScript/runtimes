describe("Callbacks invoked from another thread", function () {
    var appConfig = require("../package.json");
    var multithreaded = !!(appConfig.ios && appConfig.ios.enableMultithreadedJavascript);

    function backgroundQueue() {
        return dispatch_get_global_queue(0, 0);
    }

    function waitFor(results, count, expectMainThread, done) {
        var deadline = Date.now() + 5000;
        (function poll() {
            if (results.length >= count) {
                results.forEach(function (result) {
                    expect(result.value).toBe(result.expected);
                    expect(result.isMainThread).toBe(expectMainThread);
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
        waitFor(results, 5, !multithreaded, done);
    });

    it("runs a JS block", function (done) {
        var results = [];
        dispatch_async(backgroundQueue(), function () {
            results.push({ value: "block", expected: "block", isMainThread: NSThread.isMainThread });
        });
        waitFor(results, 1, !multithreaded, done);
    });

    it("runs a JS C function pointer", function (done) {
        var results = [];
        dispatch_async_f(backgroundQueue(), null, function () {
            results.push({ value: "function", expected: "function", isMainThread: NSThread.isMainThread });
        });
        waitFor(results, 1, !multithreaded, done);
    });

    it("runs a callback while JS waits in a native call for it", function () {
        if (!multithreaded) {
            pending("Needs ios.enableMultithreadedJavascript.");
        }
        var received = [];
        var finished = TNSTestNativeCallbacks.callOnBackgroundThreadTimeout(function (value, number) {
            received.push(value, number, NSThread.isMainThread);
        }, 2);

        expect(finished).toBe(true);
        expect(received).toEqual(["value-42", 42, false]);
    });

    describe("interop.nonBlocking", function () {
        it("lets the native caller return before the JS block runs", function (done) {
            var received = [];
            var finished = TNSTestNativeCallbacks.callOnBackgroundThreadTimeout(interop.nonBlocking(function (value, number) {
                received.push({ value: String(value) + ":" + number, expected: "value-42:42", isMainThread: NSThread.isMainThread });
            }), 2);

            expect(finished).toBe(true);
            expect(received.length).toBe(0);
            waitFor(received, 1, true, done);
        });

        it("queues a JS method", function (done) {
            var results = [];
            var Receiver = NSObject.extend({
                receive: interop.nonBlocking(function (value) {
                    results.push({ value: String(value), expected: "method", isMainThread: NSThread.isMainThread });
                })
            }, {
                exposedMethods: {
                    "receive:": { returns: interop.types.void, params: [NSString] }
                }
            });
            Receiver.new().performSelectorInBackgroundWithObject("receive:", "method");
            waitFor(results, 1, true, done);
        });

        it("queues a JS C function pointer", function (done) {
            var results = [];
            dispatch_async_f(backgroundQueue(), null, interop.nonBlocking(function () {
                results.push({ value: "function", expected: "function", isMainThread: NSThread.isMainThread });
            }));
            waitFor(results, 1, true, done);
        });

        it("rejects callbacks that return a value", function () {
            expect(function () {
                TNSTestNativeCallbacks.callOnThread(interop.nonBlocking(function () {
                    return "value";
                }));
            }).toThrow();
        });

        it("rejects values that aren't functions", function () {
            expect(function () { interop.nonBlocking({}); }).toThrowError(TypeError);
        });
    });
});
