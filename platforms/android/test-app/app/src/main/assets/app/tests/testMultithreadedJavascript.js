describe("Test multithreaded javascript ", () => {
    it("Should execute callbacks on specified native thread", done => {

        const currentThreadId = java.lang.Thread.currentThread().getId();
        new java.lang.Thread(new java.lang.Runnable({
            run() {
                const threadId = java.lang.Thread.currentThread().getId();
                expect(threadId).not.toEqual(currentThreadId);

                const mainHandler = new android.os.Handler(android.os.Looper.getMainLooper());
//                // done() must called on the main thread to ensure that jasmine tests
//                // continue executing there
                mainHandler.post(new java.lang.Runnable({
                    run: done
                }));
            }
        })).start();
    });

    it("runs a callback while JS waits in a Java call for it", () => {
        const mainThreadId = java.lang.Thread.currentThread().getId();
        const latch = new java.util.concurrent.CountDownLatch(1);
        let callbackThreadId = -1;
        new java.lang.Thread(new java.lang.Runnable({
            run() {
                callbackThreadId = java.lang.Thread.currentThread().getId();
                latch.countDown();
            }
        })).start();

        expect(latch.await(2, java.util.concurrent.TimeUnit.SECONDS)).toBe(true);
        expect(callbackThreadId).not.toEqual(mainThreadId);
    });

    describe("__nonBlocking", () => {
        function waitFor(calls, done, check) {
            const deadline = Date.now() + 5000;
            (function poll() {
                if (calls.length > 0) {
                    check();
                    done();
                } else if (Date.now() > deadline) {
                    fail("The non-blocking method never ran.");
                    done();
                } else {
                    setTimeout(poll, 10);
                }
            })();
        }

        it("lets the Java caller return before the JS method runs", done => {
            const mainThreadId = java.lang.Thread.currentThread().getId();
            const calls = [];
            const runnable = new java.lang.Runnable({
                run: __nonBlocking(() => calls.push(java.lang.Thread.currentThread().getId()))
            });
            const executor = java.util.concurrent.Executors.newSingleThreadExecutor();
            executor.submit(runnable).get(2, java.util.concurrent.TimeUnit.SECONDS);
            executor.shutdown();

            expect(calls.length).toBe(0);
            waitFor(calls, done, () => expect(calls).toEqual([mainThreadId]));
        });

        it("applies to instances Java creates", done => {
            const calls = [];
            const Task = java.lang.Object.extend({
                interfaces: [java.lang.Runnable],
                run: __nonBlocking(() => calls.push(true))
            });
            const executor = java.util.concurrent.Executors.newSingleThreadExecutor();
            executor.submit(Task.class.newInstance()).get(2, java.util.concurrent.TimeUnit.SECONDS);
            executor.shutdown();

            expect(calls.length).toBe(0);
            waitFor(calls, done, () => expect(calls.length).toBe(1));
        });

        it("rejects methods that return a value", () => {
            const callable = new java.util.concurrent.Callable({
                call: __nonBlocking(() => "value")
            });
            const executor = java.util.concurrent.Executors.newSingleThreadExecutor();
            try {
                expect(() => executor.submit(callable).get(2, java.util.concurrent.TimeUnit.SECONDS)).toThrow();
            } finally {
                executor.shutdown();
            }
        });

        it("rejects values that aren't functions", () => {
            expect(() => __nonBlocking({})).toThrowError(/__nonBlocking expects a function/);
        });
    });
});
