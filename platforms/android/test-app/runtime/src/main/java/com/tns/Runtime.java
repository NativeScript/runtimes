package com.tns;

import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.os.Message;
import android.os.Process;
import android.util.Log;

import com.tns.bindings.ProxyGenerator;
import com.tns.system.classes.caching.impl.ClassCacheImpl;
import com.tns.system.classes.loading.ClassStorageService;
import com.tns.system.classes.loading.impl.ClassStorageServiceImpl;
import com.tns.system.classloaders.impl.ClassLoadersCollectionImpl;

import java.io.File;
import java.io.IOException;
import java.lang.reflect.Array;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Comparator;
import java.util.Date;
import java.util.HashMap;
import java.util.Map;
import java.util.Collections;
import dalvik.annotation.optimization.CriticalNative;
import dalvik.annotation.optimization.FastNative;
import java.util.Queue;
import java.util.concurrent.Callable;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ConcurrentLinkedQueue;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.FutureTask;
import java.util.concurrent.RunnableFuture;
import java.util.concurrent.atomic.AtomicInteger;

public class Runtime {
    private native void initNativeScript(int runtimeId, String filesPath, String nativeLibDir, boolean verboseLoggingEnabled, boolean isDebuggable, String packageName,
                                         Object[] v8Options, String callingDir, int maxLogcatObjectSize, boolean forceLog);

    // The guest counterpart of initNativeScript, implemented by
    // @nativescript/react-native rather than by the standalone runtime: instead
    // of standing a VM up it binds to `hostRuntimePtr`, a jsi::Runtime the
    // embedder created and still owns. Unresolved (and never called) in a
    // standalone build, which binds natives lazily on first invocation.
    private native void attachNativeScript(int runtimeId, String metadataPath, long hostRuntimePtr,
                                           boolean verboseLoggingEnabled, int maxLogcatObjectSize, boolean forceLog,
                                           String bootstrapScript);

    // Implemented alongside attachNativeScript.
    private native void detachNativeScript(int runtimeId);

    private native void runModule(int runtimeId, String filePath) throws NativeScriptException;

    private native Object runScript(int runtimeId, String filePath) throws NativeScriptException;

    private native Object callJSMethodNative(int runtimeId, int javaObjectID, Class<?> claz, String methodName, int methodNameId, int retType, boolean isConstructor, int argCount, long[] argValues, Object[] argRefs) throws NativeScriptException;

    private native void createJSInstanceNative(int runtimeId, Object javaObject, int javaObjectID, String canonicalName);

    // Dynamic JNI lookup for @CriticalNative / @FastNative is unimplemented on
    // Android 8-10 and buggy on Android 11; it works reliably only on Android 12+
    // (API 31). For 8-11 the annotated methods are bound via RegisterNatives in
    // JNI_OnLoad; older devices fall back to the auto-bound *Legacy variants.
    private static final boolean SUPPORTS_OPTIMIZED_NATIVE = android.os.Build.VERSION.SDK_INT >= 26;

    @CriticalNative
    private static native int generateNewObjectIdCritical(int runtimeId);
    private static native int generateNewObjectIdLegacy(int runtimeId);

    private static int generateNewObjectId(int runtimeId) {
        return SUPPORTS_OPTIMIZED_NATIVE
                ? generateNewObjectIdCritical(runtimeId)
                : generateNewObjectIdLegacy(runtimeId);
    }

    @FastNative
    private native boolean notifyGcFast(int runtimeId, int[] javaObjectIds);
    private native boolean notifyGcLegacy(int runtimeId, int[] javaObjectIds);

    private boolean notifyGc(int runtimeId, int[] javaObjectIds) {
        return notifyGcLegacy(runtimeId, javaObjectIds);
    }

    private native void lock(int runtimeId);

    private native void unlock(int runtimeId);

    private native void passExceptionToJsNative(int runtimeId, Throwable ex, String message, String fullStackTrace, String jsStackTrace, boolean isDiscarded, boolean isPendingError);

    @CriticalNative
    private static native int getCurrentRuntimeIdCritical();
    private static native int getCurrentRuntimeIdLegacy();

    public static int getCurrentRuntimeId() {
        return SUPPORTS_OPTIMIZED_NATIVE ? getCurrentRuntimeIdCritical() : getCurrentRuntimeIdLegacy();
    }

    @CriticalNative
    private static native int getPointerSizeCritical();
    private static native int getPointerSizeLegacy();

    public static int getPointerSize() {
        return SUPPORTS_OPTIMIZED_NATIVE ? getPointerSizeCritical() : getPointerSizeLegacy();
    }

    @FastNative
    private static native void setManualInstrumentationModeFast(String mode);
    private static native void setManualInstrumentationModeLegacy(String mode);

    public static void SetManualInstrumentationMode(String mode) {
        if (SUPPORTS_OPTIMIZED_NATIVE) {
            setManualInstrumentationModeFast(mode);
        } else {
            setManualInstrumentationModeLegacy(mode);
        }
    }

    private static native void ResetDateTimeConfigurationCache(int runtimeId);

    void passUncaughtExceptionToJs(Throwable ex, String message, String fullStackTrace, String jsStackTrace) {
        passExceptionToJsNative(getRuntimeId(), ex, message, fullStackTrace, jsStackTrace, false, false);
    }

    void passExceptionToJS(Throwable ex, boolean isPendingError, boolean isDiscarded) {
        //String message = prefix + ex.getMessage();
        // we'd better not prefix the error with something like - Error on "main" thread for reportSupressedException
        // as it doesn't seem very useful for the users
        passExceptionToJsNative(getRuntimeId(), ex, ex.getMessage(), Runtime.getStackTraceErrorMessage(ex), Runtime.getJSStackTrace(ex), isDiscarded, isPendingError);
    }

    public static void passSuppressedExceptionToJs(Throwable ex, String methodName) {
        com.tns.Runtime runtime = com.tns.Runtime.getCurrentRuntime();
        if (runtime != null) {
            String errorMessage = "Error on \"" + Thread.currentThread().getName() + "\" thread for " + methodName + "\n";
            runtime.passExceptionToJS(ex, false , true);
        }
    }

    private boolean initialized;

    private final static String FAILED_CTOR_RESOLUTION_MSG = "Check the number and type of arguments.\n" +
            "Primitive types need to be manually wrapped in their respective Object wrappers.\n" +
            "If you are creating an instance of an inner class, make sure to always provide reference to the outer `this` as the first argument.";

    private final ObjectTable objectTable;

    private final ObjectTable.IdSource objectIds = new ObjectTable.IdSource() {
        @Override
        public int newId() {
            return generateNewObjectId(getRuntimeId());
        }
    };

    private Map<Class<?>, JavaScriptImplementation> loadedJavaScriptExtends = new HashMap<Class<?>, JavaScriptImplementation>();

    private final java.lang.Runtime dalvikRuntime = java.lang.Runtime.getRuntime();

    private int currentObjectId = -1;
    private Class<?> currentObjectClass;

    private ExtractPolicy extractPolicy;

    private ArrayList<Constructor<?>> ctorCache = new ArrayList<Constructor<?>>();

    private Logger logger;

    private boolean isLiveSyncStarted;

    public boolean getIsLiveSyncStarted() {
        return this.isLiveSyncStarted;
    }

    public void setIsLiveSyncStarted(boolean value) {
        this.isLiveSyncStarted = value;
    }

    public Logger getLogger() {
        return this.logger;
    }

    private ThreadScheduler threadScheduler;

    private DexFactory dexFactory;

    private final ClassResolver classResolver;

    private final GcListener gcListener;

    private final static Comparator<Method> methodComparator = new Comparator<Method>() {
        public int compare(Method lhs, Method rhs) {
            return lhs.getName().compareTo(rhs.getName());
        }
    };

    private final StaticConfiguration config;
    private static StaticConfiguration staticConfiguration;

    // Config flags hoisted out of the boxed AppConfig.values[] Object[] and cached
    // as primitive fields, so every JS->Java callback dispatch avoids two enum
    // ordinal lookups + Boolean unboxes. Set once in init(); config is immutable
    // after load.
    private boolean cachedDiscardUncaughtJsExceptions;
    private boolean cachedEnableMultithreadedJavascript;

    // Methods wrapped in __nonBlocking, by object id. Read from any thread
    // without the engine lock.
    private final ConcurrentHashMap<Integer, String[]> nonBlockingMethods = new ConcurrentHashMap<>();

    private final DynamicConfiguration dynamicConfig;

    private final int runtimeId;

    /*
        The worker's id (0 for the main thread's runtime)
     */
    private final int workerId;

    private static AtomicInteger nextRuntimeId = new AtomicInteger(0);
    private final static ThreadLocal<Runtime> currentRuntime = new ThreadLocal<Runtime>();
    private final static Map<Integer, Runtime> runtimeCache = new ConcurrentHashMap<>();
    private static volatile Runtime[] runtimesById = new Runtime[8];
    private static final int MAX_INDEXED_RUNTIME_ID = 1024;

    private static synchronized void indexRuntime(int runtimeId, Runtime runtime) {
        if (runtimeId < 0 || runtimeId >= MAX_INDEXED_RUNTIME_ID) {
            return;
        }
        Runtime[] index = runtimesById;
        index = Arrays.copyOf(index, Math.max(index.length, Integer.highestOneBit(runtimeId) * 2));
        index[runtimeId] = runtime;
        runtimesById = index;
    }

    private static Runtime runtimeForId(int runtimeId) {
        Runtime[] index = runtimesById;
        if (runtimeId >= 0 && runtimeId < index.length) {
            return index[runtimeId];
        }
        return runtimeCache.get(runtimeId);
    }
    public static boolean nativeLibraryLoaded;

    private static final ClassStorageService classStorageService = new ClassStorageServiceImpl(ClassCacheImpl.INSTANCE, ClassLoadersCollectionImpl.INSTANCE);

    private static final ConcurrentHashMap<Class<?>, Integer> classIndices = new ConcurrentHashMap<>();
    private static int nextClassIndex = 1;

    static int classIndexOf(Class<?> clazz) {
        Integer index = classIndices.get(clazz);
        return index != null ? index : registerClass(clazz);
    }

    private static int registerClass(Class<?> clazz) {
        synchronized (classIndices) {
            Integer index = classIndices.get(clazz);
            if (index == null) {
                classStorageService.storeClass(clazz.getName(), clazz);
                index = nextClassIndex++;
                classIndices.put(clazz, index);
            }
            return index;
        }
    }

    static long packIdAndClass(int objectId, Object obj) {
        return ((long) classIndexOf(obj.getClass()) << 32) | (objectId & 0xFFFFFFFFL);
    }

    public Runtime(ClassResolver classResolver, GcListener gcListener, StaticConfiguration config, DynamicConfiguration dynamicConfig, int runtimeId, int workerId, ObjectTable objectTable) {
        this.classResolver = classResolver;
        this.gcListener = gcListener;
        this.config = config;
        this.dynamicConfig = dynamicConfig;
        this.runtimeId = runtimeId;
        this.workerId = workerId;
        this.objectTable = objectTable;
    }

    public Runtime(StaticConfiguration config, DynamicConfiguration dynamicConfiguration) {
        this.objectTable = new ObjectTable(android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.N);
        synchronized (Runtime.currentRuntime) {
            ManualInstrumentation.Frame frame = ManualInstrumentation.start("new Runtime");
            try {
                Runtime existingRuntime = currentRuntime.get();
                if (existingRuntime != null) {
                    throw new NativeScriptException("There is an existing runtime on this thread with id=" + existingRuntime.getRuntimeId());
                }

                this.runtimeId = nextRuntimeId.getAndIncrement();

                Log.d("TNS.Runtime.ID", String.valueOf(this.runtimeId));

                this.config = config;
                this.dynamicConfig = dynamicConfiguration;
                this.threadScheduler = dynamicConfiguration.myThreadScheduler;
                this.workerId = dynamicConfiguration.workerId;

                // if multithreadedJS, make all instance maps concurrent or synchronized:
                if (config.appConfig.getEnableMultithreadedJavascript()) {
                    // loadedJavaScriptExtends can store null values (unsupported by ConcurrentHashMap),
                    // so use a synchronized map instead.
                    this.loadedJavaScriptExtends = Collections.synchronizedMap(new HashMap<>());
                }

                classResolver = new ClassResolver(classStorageService);

                runtimeCache.put(this.runtimeId, this);
                indexRuntime(this.runtimeId, this);

                gcListener = GcListener.getInstance(config.appConfig.getMemoryCheckInterval(), config.appConfig.getFreeMemoryRatio());
                currentRuntime.set(this);
            } finally {
                frame.close();
            }
        }
    }

    public int getRuntimeId() {
        return this.runtimeId;
    }

    public static Runtime getCurrentRuntime() {
        Runtime runtime = currentRuntime.get();

        if (runtime == null && nativeLibraryLoaded) {
            // Attempt to retrieve the runtime id from the currently
            // entered V8 isolate
            int runtimeId = getCurrentRuntimeId();
            runtime = runtimeForId(runtimeId);
        }

        return runtime;
    }

    public static boolean isDebuggable() {
        Runtime runtime = com.tns.Runtime.getCurrentRuntime();
        if (runtime != null) {
            return runtime.config.isDebuggable;
        } else {
            return false;
        }
    }

    private static Runtime getObjectRuntime(Object object) {
        Runtime runtime = null;

        for (Runtime r : runtimeCache.values()) {
            if (r.getJavaObjectID(object) != null) {
                runtime = r;
                break;
            }
        }

        return runtime;
    }

    /*
        Removes the error message lines to leave just the stack trace
     */
    private static String getStackTraceOnly(String content) {
        String[] lines = content.split("\n");
        while (lines.length > 0 && !lines[0].trim().startsWith("at")) {
            lines = Arrays.copyOfRange(lines, 1, lines.length);
        }
        String result = "";
        for (String line : lines) {
            result += line + "\n";
        }
        return result;
    }

    public static String getJSStackTrace(Throwable ex) {
        Throwable cause = ex;
        while (cause != null) {
            if (cause instanceof NativeScriptException) {
                return ((NativeScriptException) cause).getIncomingStackTrace();
            }
            cause = cause.getCause();
        }
        return null;
    }

    public static String getStackTraceErrorMessage(Throwable ex) {
        String content;
        java.io.PrintStream ps = null;

        try {
            java.io.ByteArrayOutputStream baos = new java.io.ByteArrayOutputStream();
            ps = new java.io.PrintStream(baos);
            ex.printStackTrace(ps);

            try {
                content = baos.toString("UTF-8");
                String jsStackTrace = Runtime.getJSStackTrace(ex);
                if (jsStackTrace != null) {
                    content = getStackTraceOnly(content);
                    content = jsStackTrace + content;
                }
            } catch (java.io.UnsupportedEncodingException e) {
                content = e.getMessage();
            }
        } finally {
            if (ps != null) {
                ps.close();
            }
        }

        return content;
    }

    public DynamicConfiguration getDynamicConfig() {
        return dynamicConfig;
    }

    @RuntimeCallable
    public static boolean getLineBreakpointsEnabled() {
        if (staticConfiguration != null && staticConfiguration.appConfig != null) {
            return staticConfiguration.appConfig.getLineBreakpointsEnabled();
        } else {
            return ((boolean) AppConfig.KnownKeys.EnableLineBreakpoins.getDefaultValue());
        }
    }

    @RuntimeCallable
    public int getMarkingModeOrdinal() {
        if (staticConfiguration != null && staticConfiguration.appConfig != null) {
            return staticConfiguration.appConfig.getMarkingMode().ordinal();
        } else {
            return ((MarkingMode) AppConfig.KnownKeys.MarkingMode.getDefaultValue()).ordinal();
        }
    }

    public static boolean isInitialized() {
        Runtime runtime = Runtime.getCurrentRuntime();
        return (runtime != null) ? runtime.isInitializedImpl() : false;
    }

    public int getWorkerId() {
        return workerId;
    }

    public Handler getHandler() {
        return this.threadScheduler.getHandler();
    }

    public void ResetDateTimeConfigurationCache() {
        Runtime runtime = getCurrentRuntime();
        if (runtime != null) {
            ResetDateTimeConfigurationCache(runtime.getRuntimeId());
        }
    }

    public void releaseNativeCounterpart(int nativeObjectId) {
        objectTable.remove(nativeObjectId);
        nonBlockingMethods.remove(nativeObjectId);
    }

    /*
        This method initializes the runtime and should always be called first and through the main thread
        in order to set static configuration that all following workers can use
     */
    public static Runtime initializeRuntimeWithConfiguration(StaticConfiguration config) {
        staticConfiguration = config;
        WorkThreadScheduler mainThreadScheduler = new WorkThreadScheduler(new Handler(Looper.myLooper()));
        DynamicConfiguration dynamicConfiguration = new DynamicConfiguration(0, mainThreadScheduler, null);
        Runtime runtime = initRuntime(dynamicConfiguration);
        return runtime;
    }

    /*
        Binds the runtime to a JavaScript runtime an embedder owns, for
        @nativescript/react-native. Must be called on the embedder's JS thread:
        the native side installs the metadata globals into that runtime straight
        away, and jsi may only be touched from the thread the host designates.

        The differences from initializeRuntimeWithConfiguration are all
        consequences of being a guest. There is no VM to create. There is no
        app/ directory to require from, so Module is not initialized and
        ts_helpers.js is not run -- the host's bundler owns module loading.
        `metadataPath` is the directory the .dat files were staged into, which
        is the only part of the standalone file layout a guest still needs.
     */
    public static Runtime attachToHostRuntime(Logger logger, String appName, String nativeLibDir,
                                              File filesDir, ClassLoader classLoader, File dexDir,
                                              String dexThumb, boolean isDebuggable,
                                              long hostRuntimePtr, String metadataPath,
                                              String bootstrapScript) {
        // Built here rather than by the caller so that AppConfig, which is
        // package-private and reads a package.json a guest does not have, stays
        // an implementation detail. Its defaults are what a guest wants anyway.
        StaticConfiguration config = new StaticConfiguration(logger, appName, nativeLibDir,
                filesDir, filesDir, classLoader, dexDir, dexThumb, new AppConfig(filesDir),
                isDebuggable);
        return attachToHostRuntime(config, hostRuntimePtr, metadataPath, bootstrapScript);
    }

    static Runtime attachToHostRuntime(StaticConfiguration config, long hostRuntimePtr, String metadataPath,
                                       String bootstrapScript) {
        staticConfiguration = config;
        WorkThreadScheduler scheduler = new WorkThreadScheduler(new Handler(Looper.myLooper()));
        DynamicConfiguration dynamicConfiguration = new DynamicConfiguration(0, scheduler, null);
        Runtime runtime = new Runtime(config, dynamicConfiguration);
        try {
            runtime.attach(hostRuntimePtr, metadataPath, bootstrapScript);
        } catch (Throwable t) {
            // Same rollback as initRuntime: the constructor already registered
            // the instance, so a failed bootstrap must not leave a stale one
            // reachable through the caches.
            runtimeCache.remove(runtime.getRuntimeId());
            indexRuntime(runtime.getRuntimeId(), null);
            currentRuntime.remove();
            GcListener.unsubscribe(runtime);
            throw t;
        }
        return runtime;
    }

    private void attach(long hostRuntimePtr, String metadataPath, String bootstrapScript) {
        if (initialized) {
            throw new RuntimeException("NativeScript is already attached to a runtime");
        }

        this.logger = config.logger;

        AppConfig appConfig = config.appConfig;
        if (appConfig != null) {
            this.cachedDiscardUncaughtJsExceptions = appConfig.getDiscardUncaughtJsExceptions();
            this.cachedEnableMultithreadedJavascript = appConfig.getEnableMultithreadedJavascript();
        }

        // Generated proxies still need somewhere to be defined and injected:
        // extending a Java class from JS works the same way under a host runtime.
        this.dexFactory = new DexFactory(logger, config.classLoader, config.dexDir, config.dexThumb, classStorageService, true);

        boolean forceConsoleLog = appConfig != null
                && (appConfig.getForceLog() || "timeline".equalsIgnoreCase(appConfig.getProfilingMode()));
        int maxLogcatObjectSize = appConfig != null ? appConfig.getMaxLogcatObjectSize() : 1024;

        attachNativeScript(getRuntimeId(), metadataPath, hostRuntimePtr, logger.isEnabled(), maxLogcatObjectSize, forceConsoleLog,
                bootstrapScript);

        GcListener.subscribe(this);

        initialized = true;
    }

    /*
        Unbinds from the embedder's runtime and frees what NativeScript holds in
        it. Must run while that runtime is still alive and not running JS.
     */
    public void detach() {
        detachRuntime(runtimeId);
        detachNativeScript(runtimeId);
    }

    /*
        Called via JNI from a native-spawned worker thread (WorkerWrapper), after
        the thread has attached to the JVM and before the worker script runs.
        Prepares the thread's Java Looper - this must happen before initRuntime so
        that the native runtime (timers, worker inbox, message loop) binds its fds
        to the looper that runWorkerLoop later pumps - and creates the worker's
        Runtime with a Looper-backed scheduler so cross-thread Java->JS calls
        (dispatchCallJSMethodNative, runScript) keep working.
        Should only be called after the static configuration has been initialized.
        Returns the created runtime's id.
     */
    @RuntimeCallable
    public static int initWorkerRuntime(int workerId, String callingJsDir) {
        Looper.prepare();

        WorkThreadScheduler workThreadScheduler = new WorkThreadScheduler(new Handler(Looper.myLooper()));
        DynamicConfiguration dynamicConfiguration = new DynamicConfiguration(workerId, workThreadScheduler, null, callingJsDir);

        if (staticConfiguration.logger.isEnabled()) {
            staticConfiguration.logger.write("Worker (id=" + workerId + ")'s Runtime is initializing!");
        }

        Runtime runtime = initRuntime(dynamicConfiguration);

        if (staticConfiguration.logger.isEnabled()) {
            staticConfiguration.logger.write("Worker (id=" + workerId + ")'s Runtime initialized!");
        }

        return runtime.getRuntimeId();
    }

    /*
        Called via JNI from the native worker thread. Blocks pumping the worker's
        looper (Java Handler messages and the native fds registered on it) until
        the looper is quit by WorkerWrapper on terminate()/close().
     */
    @RuntimeCallable
    public static void runWorkerLoop() {
        Looper.loop();
    }

    /*
        Called before a runtime is disposed: via JNI from the native worker
        thread during shutdown, and by detach().
     */
    @RuntimeCallable
    public static void detachRuntime(int runtimeId) {
        Runtime runtime = runtimeCache.remove(runtimeId);
        indexRuntime(runtimeId, null);
        if (runtime != null) {
            GcListener.unsubscribe(runtime);

            if (runtime.logger != null && runtime.logger.isEnabled()) {
                runtime.logger.write("Worker(id=" + runtime.workerId + ", name=\"" + Thread.currentThread().getName() + "\") has terminated execution. Don't make further function calls to it.");
            }
        }
        currentRuntime.remove();
    }

    /*
        This method deals with initializing the runtime with given configuration
        Does it for both workers and for the main thread
     */
    private static Runtime initRuntime(DynamicConfiguration dynamicConfiguration) {
        Runtime runtime = new Runtime(staticConfiguration, dynamicConfiguration);
        try {
            runtime.init();
            runtime.runScript(new File(staticConfiguration.appDir, "internal/ts_helpers.js"));
        } catch (Throwable t) {
            // the constructor already registered the instance - roll back so a
            // failed bootstrap doesn't leave a stale, half-initialized runtime
            // reachable through the caches
            runtimeCache.remove(runtime.getRuntimeId());
            indexRuntime(runtime.getRuntimeId(), null);
            currentRuntime.remove();
            GcListener.unsubscribe(runtime);
            throw t;
        }

        return runtime;
    }

    private boolean isInitializedImpl() {
        return initialized;
    }

    public void init() {
        init(config.logger, config.appName, config.nativeLibDir, config.rootDir, config.appDir, config.classLoader, config.dexDir, config.dexThumb, config.appConfig, dynamicConfig.callingJsDir, config.isDebuggable);
    }

    private void init(Logger logger, String appName, String nativeLibDir, File rootDir, File appDir, ClassLoader classLoader, File dexDir, String dexThumb, AppConfig appConfig, String callingJsDir, boolean isDebuggable) throws RuntimeException {
        if (initialized) {
            throw new RuntimeException("NativeScriptApplication already initialized");
        }

        ManualInstrumentation.Frame frame = ManualInstrumentation.start("Runtime.init");
        try {
            this.logger = logger;

            // Cache the hot per-call config flags as primitives (see field decls).
            if (appConfig != null) {
                this.cachedDiscardUncaughtJsExceptions = appConfig.getDiscardUncaughtJsExceptions();
                this.cachedEnableMultithreadedJavascript = appConfig.getEnableMultithreadedJavascript();
            }

            // Only inject generated proxies into the app's PathClassLoader on the main
            // thread, so Class.forName() (used by framework components like FragmentFactory)
            // can find them.
            boolean isMainThread = this.workerId == 0;
            this.dexFactory = new DexFactory(logger, classLoader, dexDir, dexThumb, classStorageService, isMainThread);

            if (logger.isEnabled()) {
                logger.write("Initializing NativeScript JAVA");
            }

            try {
                Module.init(logger, rootDir, appDir);
            } catch (IOException ex) {
                throw new RuntimeException("Fail to initialize Require class", ex);
            }

            boolean forceConsoleLog = appConfig.getForceLog() || "timeline".equalsIgnoreCase(appConfig.getProfilingMode());

            initNativeScript(getRuntimeId(), Module.getApplicationFilesPath(), nativeLibDir, logger.isEnabled(), isDebuggable, appName, appConfig.getAsArray(),
                    callingJsDir, appConfig.getMaxLogcatObjectSize(), forceConsoleLog);

            if (logger.isEnabled()) {
                Date d = new Date();
                int pid = android.os.Process.myPid();
                File f = new File("/proc/" + pid);
                Date lastModDate = new Date(f.lastModified());
                logger.write("init time=" + (d.getTime() - lastModDate.getTime()));
            }

            GcListener.subscribe(this);

            initialized = true;
        } finally {
            frame.close();
        }
    }

    @RuntimeCallable
    public void enableVerboseLogging() {
        logger.setEnabled(true);
        ProxyGenerator.IsLogEnabled = true;
    }


    @RuntimeCallable
    public void disableVerboseLogging() {
        logger.setEnabled(false);
        ProxyGenerator.IsLogEnabled = false;
    }

    public void run() {
        ManualInstrumentation.Frame frame = ManualInstrumentation.start("Runtime.run");
        try {
            String mainModule = Module.bootstrapApp();
            runModule(new File(mainModule));
        } catch (NativeScriptException e){
            passExceptionToJS(e, false, false);
        } finally {
            frame.close();
        }
    }

    public void runModule(File jsFile) {
        try {
            String filePath = jsFile.getPath();
            runModule(getRuntimeId(), filePath);
        } catch (NativeScriptException ex) {
            passExceptionToJS(ex, false, false);
        }
    }

    public Object runScript(File jsFile) {
        try {
            return this.runScript(jsFile, true);
        } catch (NativeScriptException ex) {
            passExceptionToJS(ex, false, false);
            return null;
        }
    }

    public Object runScript(File jsFile, final boolean waitForResultOnMainThread) {
        Object result = null;
        try {
            if (jsFile.exists() && jsFile.isFile()) {
                final String filePath = jsFile.getAbsolutePath();

                boolean isWorkThread = threadScheduler.getThread().equals(Thread.currentThread());

                if (isWorkThread) {
                    result = runScript(getRuntimeId(), filePath);
                } else {
                    final Object[] arr = new Object[2];

                    Runnable r = new Runnable() {
                        @Override
                        public void run() {
                            synchronized (this) {
                                try {
                                    arr[0] = runScript(getRuntimeId(), filePath);
                                } finally {
                                    this.notify();
                                    arr[1] = Boolean.TRUE;
                                }
                            }
                        }
                    };

                    boolean success = threadScheduler.post(r);

                    if (success) {
                        synchronized (r) {
                            try {
                                if (arr[1] == null && waitForResultOnMainThread) {
                                    r.wait();
                                }
                            } catch (InterruptedException e) {
                                result = e;
                            }
                        }
                    }
                }
            }
        } catch (NativeScriptException ex) {
            passExceptionToJS(ex, false, false);
        }

        return result;
    }

    @RuntimeCallable
    private Class<?> resolveClass(String baseClassName, String fullClassName, String[] methodOverrides, String[] implementedInterfaces, boolean isInterface) throws ClassNotFoundException, IOException {
        Class<?> javaClass = classResolver.resolveClass(baseClassName, fullClassName, dexFactory, methodOverrides, implementedInterfaces, isInterface);

        return javaClass;
    }

    @RuntimeCallable
    private long getUsedMemory() {
        long usedMemory = dalvikRuntime.totalMemory() - dalvikRuntime.freeMemory();
        return usedMemory;
    }

    public void notifyGc() {
        int[] objectIds = new int[0];
        notifyGc(runtimeId, objectIds);
    }

    public void notifyGc(int[] objectIds) {
        for (int id: objectIds) {
                objectTable.remove(id);
                nonBlockingMethods.remove(id);
        }
        notifyGc(runtimeId, objectIds);
    }

    public void lock() {
        lock(runtimeId);
    }

    public void unlock() {
        unlock(runtimeId);
    }

    public static void initInstanceFromPossibleNonMainThread(final Object instance) {
        if (isNotOnMainThread()) {
            Runnable runnable = new Runnable() {
                @Override
                public void run() {
                    initInstance(instance);
                }
            };

            RunnableFuture<Void> task = new FutureTask<>(runnable, null);
            getMainThreadHandler().post(task);

            try {
                task.get(); // this will block until Runnable completes
            } catch (InterruptedException | ExecutionException e) {
                throw new RuntimeException(e);
            }

        } else {
            initInstance(instance);
        }
    }

    private static Handler getMainThreadHandler() {
        return new Handler(Looper.getMainLooper());
    }

    private static boolean isNotOnMainThread() {
        return Looper.myLooper() != Looper.getMainLooper();
    }

    public static void initInstance(Object instance) {
        ManualInstrumentation.Frame frame = ManualInstrumentation.start("Runtime.initInstance");
        try {
            Runtime runtime = Runtime.getCurrentRuntime();

            int objectId = runtime.currentObjectId;

            if (objectId != -1 && instance.getClass() == runtime.currentObjectClass) {
                runtime.currentObjectId = -1;
                runtime.makeInstanceStrong(instance, objectId);
            } else {
                objectId = runtime.createJSInstance(instance);
            }

            recordOwningRuntime(instance, runtime.getRuntimeId(), objectId);
        } finally {
            frame.close();
        }
    }

    private static void recordOwningRuntime(Object instance, int runtimeId, int objectId) {
        if (instance instanceof NativeScriptRuntimeBound) {
            NativeScriptRuntimeBound bound = (NativeScriptRuntimeBound) instance;
            if (bound.getRuntimeTag__ns() == 0) {
                bound.setObjectId__ns(objectId);
                bound.setRuntimeTag__ns(runtimeId + 1);
            }
        }
    }

    private int createJSInstance(Object instance) {
        int javaObjectID = generateNewObjectId(getRuntimeId());

        makeInstanceStrong(instance, javaObjectID);

        Class<?> clazz = instance.getClass();

        if (!loadedJavaScriptExtends.containsKey(clazz)) {
            JavaScriptImplementation jsImpl = clazz.getAnnotation(JavaScriptImplementation.class);
            if (jsImpl != null) {
                File jsFile = new File(jsImpl.javaScriptFile());
                runModule(jsFile);
            } else {
                logger.write("Couldn't find JavaScriptImplementation annotation for class " + clazz.toString());
            }
            loadedJavaScriptExtends.put(clazz, jsImpl);
        }

        String className = clazz.getName();

        createJSInstanceNative(getRuntimeId(), instance, javaObjectID, className);

        if (logger.isEnabled()) {
            logger.write("JSInstance for " + instance.getClass().toString() + " created with overrides");
        }

        return javaObjectID;
    }

    @RuntimeCallable
    private static String[] getTypeMetadata(String className, int index) throws ClassNotFoundException {
        Class<?> clazz = classStorageService.retrieveClass(className);

        String[] result = getTypeMetadata(clazz, index);

        return result;
    }

    private static String[] getTypeMetadata(Class<?> clazz, int index) {
        Class<?> mostOuterClass = clazz.getEnclosingClass();
        ArrayList<Class<?>> outerClasses = new ArrayList<Class<?>>();
        while (mostOuterClass != null) {
            outerClasses.add(0, mostOuterClass);
            Class<?> nextOuterClass = mostOuterClass.getEnclosingClass();
            if (nextOuterClass == null) {
                break;
            }
            mostOuterClass = nextOuterClass;
        }

        Package p = (mostOuterClass != null)
                ? mostOuterClass.getPackage()
                : clazz.getPackage();
        int packageCount = p != null ? 1 : 0;

        String pname = p != null ? p.getName() : "";

        for (int i = 0; i < pname.length(); i++) {
            if (pname.charAt(i) == '.') {
                ++packageCount;
            }
        }

        String name = clazz.getName();
        String[] parts = name.split("[\\.\\$]");

        int endIdx = parts.length;
        int len = endIdx - index;
        String[] result = new String[len];

        int endOuterTypeIdx = packageCount + outerClasses.size();

        for (int i = index; i < endIdx; i++) {
            if (i < packageCount) {
                result[i - index] = "P";
            } else {
                if (i < endOuterTypeIdx) {
                    result[i - index] = getTypeMetadata(outerClasses.get(i - packageCount));
                } else {
                    result[i - index] = getTypeMetadata(clazz);
                }
            }
        }

        return result;
    }

    private static String getTypeMetadata(Class<?> clazz) {
        StringBuilder sb = new StringBuilder();

        if (clazz.isInterface()) {
            sb.append("I ");
        } else {
            sb.append("C ");
        }

        if (Modifier.isStatic(clazz.getModifiers())) {
            sb.append("S\n");
        } else {
            sb.append("I\n");
        }

        Class<?> baseClass = clazz.getSuperclass();
        sb.append("B " + ((baseClass != null) ? baseClass.getName() : "").replace('.', '/') + "\n");

        Method[] methods = clazz.getDeclaredMethods();
        Arrays.sort(methods, methodComparator);

        for (Method m : methods) {
            int modifiers = m.getModifiers();
            if (!Modifier.isStatic(modifiers) && (Modifier.isPublic(modifiers) || Modifier.isProtected(modifiers))) {
                sb.append("M ");
                sb.append(m.getName());
                Class<?>[] params = m.getParameterTypes();
                String sig = MethodResolver.getMethodSignature(m.getReturnType(), params);
                sb.append(" ");
                sb.append(sig);
                int paramCount = params.length;
                sb.append(" ");
                sb.append(paramCount);
                sb.append("\n");
            }
        }

        Field[] fields = clazz.getDeclaredFields();
        for (Field f : fields) {
            int modifiers = f.getModifiers();
            if (!Modifier.isStatic(modifiers) && (Modifier.isPublic(modifiers) || Modifier.isProtected(modifiers))) {
                sb.append("F ");
                sb.append(f.getName());
                sb.append(" ");
                String sig = MethodResolver.getTypeSignature(f.getType());
                sb.append(sig);
                sb.append(" 0\n");
            }
        }

        String ret = sb.toString();

        return ret;
    }

    @RuntimeCallable
    private long registerConstructedInstance(Object instance, int objectId) {
        makeInstanceStrong(instance, objectId);
        return getUsedMemory();
    }

    @RuntimeCallable
    private void makeInstanceStrong(Object instance, int objectId) {
        if (instance == null) {
            throw new IllegalArgumentException("instance cannot be null");
        }

        objectTable.putStrong(objectId, instance);

        classIndexOf(instance.getClass());

        if (logger != null && logger.isEnabled()) {
            logger.write("MakeInstanceStrong (" + objectId + ", " + instance.getClass().toString() + ")");
        }
        // TODO: This can be done async
        this.gcListener.createPhantomReference(this, instance, objectId);
    }

    @RuntimeCallable
    private void makeInstanceStrong(int objectId) {
        try {
            Object instance = getJavaObjectByID(objectId);
            if (instance == null) return;
            makeInstanceStrong(instance, objectId);
        } catch (Exception e) {

        }
    }

    @RuntimeCallable
    private void makeInstancesWeak(int[] objectIds, int count) {
        if (logger.isEnabled()) {
            logger.write("makeInstancesWeak count=" + count);
        }
        objectTable.weakenAndCheckAlive(objectIds, count);
    }

    @RuntimeCallable
    private Object getJavaObjectByID(int javaObjectID) throws Exception {
        if (logger.isEnabled()) {
            logger.write("Platform.getJavaObjectByID:" + javaObjectID);
        }

        Object instance = objectTable.get(javaObjectID);
        if (instance == null) {
            throw new NativeScriptException(objectTable.contains(javaObjectID)
                    ? "Attempt to use cleared object reference id=" + javaObjectID
                    : "No weak reference found. Attempt to use cleared object reference id=" + javaObjectID);
        }

        return instance;
    }

    @RuntimeCallable
    private boolean releaseIfCollected(int javaObjectID) {
        if (objectTable.get(javaObjectID) != null) {
            return false;
        }
        objectTable.remove(javaObjectID);
        nonBlockingMethods.remove(javaObjectID);
        return true;
    }

    private Integer getJavaObjectID(Object obj) {
        int id = objectTable.findId(obj);
        return id == ObjectTable.NO_ID ? null : id;
    }

    @RuntimeCallable
    private long getOrCreateJavaObjectIDAndClass(Object obj) {
        return packIdAndClass(getOrCreateJavaObjectID(obj), obj);
    }

    @RuntimeCallable
    private int getOrCreateJavaObjectID(Object obj) {
        Integer result = getJavaObjectID(obj);

        if (result == null) {
            int objectId = generateNewObjectId(getRuntimeId());
            makeInstanceStrong(obj, objectId);
            result = objectId;
        }

        return result;
    }

    public static Object callJSMethodFromPossibleNonMainThread(int runtimeId, Object javaObject, String methodName, Class<?> retType, Object... args) throws NativeScriptException {
        return callJSMethodFromPossibleNonMainThread(runtimeId, javaObject, methodName, retType, false /* isConstructor */, args);
    }

    public static Object callJSMethodFromPossibleNonMainThread(int runtimeId, Object javaObject, String methodName, Class<?> retType, boolean isConstructor, Object... args) throws NativeScriptException {
        return callJSMethodFromPossibleNonMainThread(runtimeId, javaObject, methodName, retType, isConstructor, 0, args);
    }

    public static Object callJSMethodFromPossibleNonMainThread(int runtimeId, Object javaObject, String methodName, boolean isConstructor, Object... args) throws NativeScriptException {
        return callJSMethodFromPossibleNonMainThread(runtimeId, javaObject, methodName, void.class, isConstructor, 0, args);
    }

    public static Object callJSMethodFromPossibleNonMainThread(int runtimeId, final Object javaObject, final String methodName, final Class<?> retType, final boolean isConstructor, final long delay, final Object... args) throws NativeScriptException {
        if (isNotOnMainThread()) {
            Callable<Object> callable = new Callable<Object>() {
                @Override
                public Object call() {
                    return callJSMethod(runtimeId, javaObject, methodName, retType, isConstructor, delay, args);
                }
            };

            RunnableFuture<Object> task = new FutureTask<>(callable);
            getMainThreadHandler().post(task);

            try {
                return task.get(); // this will block until Runnable completes
            } catch (InterruptedException | ExecutionException e) {
                throw new RuntimeException(e);
            }

        } else {
            return callJSMethod(runtimeId, javaObject, methodName, retType, isConstructor, delay, args);
        }
    }


    // sends args in pairs (typeID, value, null) except for objects where its
    // (typeid, javaObjectID, javaJNIClassPath)
    public static Object callJSMethod(int runtimeId, Object javaObject, String methodName, Class<?> retType, Object... args) throws NativeScriptException {

        return callJSMethod(runtimeId, javaObject, methodName, retType, false /* isConstructor */, args);
    }

    public static Object callJSMethod(int runtimeId, Object javaObject, String methodName, Class<?> retType, boolean isConstructor, Object... args) throws NativeScriptException {

        return callJSMethod(runtimeId, javaObject, methodName, retType, isConstructor, 0, args);
    }

    public static Object callJSMethod(int runtimeId, Object javaObject, String methodName, boolean isConstructor, Object... args) throws NativeScriptException {
        return callJSMethod(runtimeId, javaObject, methodName, void.class, isConstructor, 0, args);
    }

    public static Object callJSMethodWithDelay(int runtimeId, Object javaObject, String methodName, Class<?> retType, long delay, Object... args) throws NativeScriptException {
        return callJSMethod(runtimeId, javaObject, methodName, retType, false /* isConstructor */, delay, args);
    }

    public static Object callJSMethod(int runtimeId, Object javaObject, String methodName, Class<?> retType, boolean isConstructor, long delay, Object... args) throws NativeScriptException {
        Runtime runtime = null;
        Integer javaObjectID = null;

        if (javaObject instanceof NativeScriptRuntimeBound) {
            NativeScriptRuntimeBound bound = (NativeScriptRuntimeBound) javaObject;
            int tag = bound.getRuntimeTag__ns();
            if (tag != 0) {
                runtime = runtimeForId(tag - 1);
                int hint = bound.getObjectId__ns();
                if (runtime != null && hint != ObjectTable.NO_ID && runtime.objectTable.get(hint) == javaObject) {
                    javaObjectID = hint;
                }
            }
        }

        if (runtime == null) {
            runtime = runtimeForId(runtimeId);
        }

        // Resolve the object's id on the found runtime once and reuse it (the common
        // path previously looked it up here for the ownership check AND again in
        // callJSMethodImpl). Re-resolve only when we switch to a different runtime.
        if (javaObjectID == null && runtime != null) {
            javaObjectID = runtime.getJavaObjectID(javaObject);
        }

        // If we didn't find a runtime by id, or the one we found doesn't own this
        // object, locate the runtime that actually created it. This happens when a
        // worker fires a JS method on an object created in the main thread or another worker.
        if (runtime == null || javaObjectID == null) {
            runtime = getObjectRuntime(javaObject);
            javaObjectID = (runtime != null) ? runtime.getJavaObjectID(javaObject) : null;
        }

        if (runtime == null) {
            runtime = Runtime.getCurrentRuntime();
            javaObjectID = (runtime != null) ? runtime.getJavaObjectID(javaObject) : null;
        }

        if (runtime == null) {
            throw new NativeScriptException("Cannot find runtime for instance=" + ((javaObject == null) ? "null" : javaObject));
        }

        return runtime.callJSMethodImpl(javaObjectID, javaObject, methodName, retType, isConstructor, delay, args);
    }

    private Object callJSMethodImpl(Integer javaObjectID, Object javaObject, String methodName, Class<?> retType, boolean isConstructor, long delay, Object... args) throws NativeScriptException {
        if (javaObjectID == null) {
            throw new NativeScriptException("Cannot find object id for instance=" + ((javaObject == null) ? "null" : javaObject));
        }

        if (logger.isEnabled()) {
            logger.write("Platform.CallJSMethod: calling js method " + methodName + " with javaObjectID " + javaObjectID + " type=" + ((javaObject != null) ? javaObject.getClass().getName() : "null"));
        }

        Object result = dispatchCallJSMethodNative(javaObjectID, javaObject.getClass(), methodName, isConstructor, delay, retType, args);

        return result;
    }

    private static final class PackagedArgs {
        int count;
        long[] values;
        Object[] refs;
    }

    // Packages args as one long[]: count raw values (the bits of a primitive, an object's id
    // and class index), then one type id per byte, eight to a slot. A reference is kept only
    // for strings and objects. A javaObject with no javaObjectID, meaning javascript has no
    // object for it yet, is assigned one.
    private PackagedArgs packageArgs(Object... args) {
        PackagedArgs packaged = new PackagedArgs();
        if (args == null || args.length == 0) {
            return packaged;
        }

        int len = args.length;
        packaged.count = len;
        long[] values = new long[len + (len + 7) / 8];
        packaged.values = values;

        for (int i = 0; i < len; i++) {
            Object value = args[i];
            int typeId = TypeIDs.GetObjectTypeId(value);
            values[len + i / 8] |= ((long) typeId & 0xff) << ((i % 8) * 8);

            if (typeId == TypeIDs.Boolean) {
                values[i] = ((Boolean) value) ? 1L : 0L;
            } else if (typeId == TypeIDs.Char) {
                values[i] = (Character) value;
            } else if (typeId == TypeIDs.Byte || typeId == TypeIDs.Short || typeId == TypeIDs.Int || typeId == TypeIDs.Long) {
                values[i] = ((Number) value).longValue();
            } else if (typeId == TypeIDs.Float) {
                values[i] = Float.floatToRawIntBits((Float) value);
            } else if (typeId == TypeIDs.Double) {
                values[i] = Double.doubleToRawLongBits((Double) value);
            } else if (typeId == TypeIDs.string) {
                if (packaged.refs == null) {
                    packaged.refs = new Object[len];
                }
                packaged.refs[i] = value;
            } else if (typeId == TypeIDs.JsObject) {
                if (packaged.refs == null) {
                    packaged.refs = new Object[len];
                }
                packaged.refs[i] = value;
                values[i] = packIdAndClass(getOrCreateJavaObjectID(value), value);
            }
        }

        return packaged;
    }

    static Class<?> getClassForName(String className) {
        return classStorageService.retrieveClass(className);
    }

    @RuntimeCallable
    private String resolveConstructorSignature(Class<?> clazz, Object[] args) throws Exception {
        // Pete: cache stuff here, or in the cpp part

        if (logger.isEnabled()) {
            logger.write("resolveConstructorSignature: Resolving constructor for class " + clazz.getName());
        }

        String res = MethodResolver.resolveConstructorSignature(clazz, args);

        if (res == null) {
            throw new Exception("Failed resolving constructor for class \'" + clazz.getName() + "\' with " + (args != null ? args.length : 0) + " parameters. " + FAILED_CTOR_RESOLUTION_MSG);
        }

        return res;
    }

    @RuntimeCallable
    private String resolveMethodOverload(String className, String methodName, Object[] args) throws Exception {
        if (logger.isEnabled()) {
            logger.write("resolveMethodOverload: Resolving method " + methodName + " on class " + className);
        }

        Class<?> clazz = classStorageService.retrieveClass(className);


        String res = MethodResolver.resolveMethodOverload(clazz, methodName, args);
        if (logger.isEnabled()) {
            logger.write("resolveMethodOverload: method found :" + res);
        }
        if (res == null) {
            throw new Exception("Failed resolving method " + methodName + " on class " + className);
        }

        return res;
    }

    private Object[] extendConstructorArgs(String methodName, boolean isConstructor, Object[] args) {
        Object[] arr = null;

        if (methodName.equals("init")) {
            if (args == null) {
                arr = new Object[]
                        {isConstructor};
            } else {
                arr = new Object[args.length + 1];
                System.arraycopy(args, 0, arr, 0, args.length);
                arr[arr.length - 1] = isConstructor;
            }
        } else {
            arr = args;
        }

        return arr;
    }

    @RuntimeCallable
    private void registerNonBlockingMethods(int javaObjectID, String[] methodNames) {
        nonBlockingMethods.put(javaObjectID, methodNames);
    }

    private boolean isNonBlockingMethod(int javaObjectID, String methodName) {
        if (nonBlockingMethods.isEmpty()) {
            return false;
        }
        String[] names = nonBlockingMethods.get(javaObjectID);
        if (names == null) {
            return false;
        }
        for (String name : names) {
            if (name.equals(methodName)) {
                return true;
            }
        }
        return false;
    }

    private Object dispatchCallJSMethodNative(final int javaObjectID, Class<?> claz, final String methodName, boolean isConstructor, Class<?> retType, final Object[] args) throws NativeScriptException {
        return dispatchCallJSMethodNative(javaObjectID, claz, methodName, isConstructor, 0, retType, args);
    }

    private Object dispatchCallJSMethodNative(final int javaObjectID, Class<?> claz, final String methodName, final boolean isConstructor, long delay, Class<?> retType, final Object[] args) throws NativeScriptException {
        final int returnType = TypeIDs.GetObjectTypeId(retType);
        Object ret = null;

        boolean isWorkThread = threadScheduler.getThread().equals(Thread.currentThread());

        final Object[] tmpArgs = extendConstructorArgs(methodName, isConstructor, args);
        final boolean discardUncaughtJsExceptions = this.cachedDiscardUncaughtJsExceptions;
        boolean enableMultithreadedJavascript = this.cachedEnableMultithreadedJavascript;

        if (!isWorkThread && !isConstructor && isNonBlockingMethod(javaObjectID, methodName)) {
            if (retType != void.class && retType != Void.class) {
                throw new NativeScriptException("__nonBlocking can only wrap methods that return void, but " + methodName + " returns " + retType.getName() + ".");
            }
            threadScheduler.post(new Runnable() {
                @Override
                public void run() {
                    PackagedArgs packagedArgs = packageArgs(tmpArgs);
                    try {
                        callJSMethodNative(getRuntimeId(), javaObjectID, claz, methodName, MethodNameIds.idOf(methodName), returnType, false, packagedArgs.count, packagedArgs.values, packagedArgs.refs);
                    } catch (NativeScriptException e) {
                        if (!discardUncaughtJsExceptions) {
                            throw e;
                        }
                        passExceptionToJS(e, false, true);
                    }
                }
            });
            return null;
        }

        if (enableMultithreadedJavascript || isWorkThread) {
            PackagedArgs packagedArgs = packageArgs(tmpArgs);
            try {
                ret = callJSMethodNative(getRuntimeId(), javaObjectID, claz, methodName, MethodNameIds.idOf(methodName), returnType, isConstructor, packagedArgs.count, packagedArgs.values, packagedArgs.refs);
            } catch (NativeScriptException e) {
                if (discardUncaughtJsExceptions) {
                    String errorMessage = "Error on \"" + Thread.currentThread().getName() + "\" thread for callJSMethodNative\n";
                    android.util.Log.w("Warning", "NativeScript discarding uncaught JS exception!");
                    passExceptionToJS(e, false, true);
                } else {
                    throw e;
                }
            }
        } else {
            final Object[] arr = new Object[2];

            final boolean isCtor = isConstructor;

            Runnable r = new Runnable() {
                @Override
                public void run() {
                    synchronized (this) {
                        try {
                            final PackagedArgs packagedArgs = packageArgs(tmpArgs);
                            arr[0] = callJSMethodNative(getRuntimeId(), javaObjectID, claz, methodName, MethodNameIds.idOf(methodName), returnType, isCtor, packagedArgs.count, packagedArgs.values, packagedArgs.refs);
                        } catch (NativeScriptException e) {
                            if (discardUncaughtJsExceptions) {
                                String errorMessage = "Error on \"" + Thread.currentThread().getName() + "\" thread for callJSMethodNative\n";
                                passExceptionToJS(e, false, true);
                                android.util.Log.w("Warning", "NativeScript discarding uncaught JS exception!");
                            } else {
                                throw e;
                            }
                        } finally {
                            this.notify();
                            arr[1] = Boolean.TRUE;
                        }
                    }
                }
            };

            if (delay > 0) {
                try {
                    Thread.sleep(delay);
                } catch (InterruptedException e) {
                }
            }

            boolean success = threadScheduler.post(r);

            if (success) {
                synchronized (r) {
                    try {
                        if (arr[1] == null) {
                            r.wait();
                        }
                    } catch (InterruptedException e) {
                        ret = e;
                    }
                }
            }

            ret = arr[0];
        }

        return ret;
    }

    @RuntimeCallable
    private static Class<?> getCachedClass(String className) {
        Class<?> clazz;

        try {
            clazz = classStorageService.retrieveClass(className);
            return clazz;
        } catch (RuntimeException e) {
            return null;
        }
    }

    @RuntimeCallable
    private Class<?> findClass(String className) throws ClassNotFoundException {
        Class<?> clazz = dexFactory.findClass(className);
        return clazz;
    }

    private void purgeAllProxies() {
        if (dexFactory == null) {
            return;
        }

        dexFactory.purgeAllProxies();
    }

    @RuntimeCallable
    private static Object createArrayHelper(String arrayClassName, int size) throws ClassNotFoundException {
        Class<?> clazz = getClassForName(arrayClassName);

        Object arr = Array.newInstance(clazz, size);

        return arr;
    }

    @RuntimeCallable
    private static boolean useGlobalRefs() {
        return true;
    }


    @Override
    protected void finalize() throws Throwable {
        GcListener.unsubscribe(this);
        super.finalize();
    }
}
