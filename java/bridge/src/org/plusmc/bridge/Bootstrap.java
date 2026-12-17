package org.plusmc.bridge;

import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;

/** JNI entry points for the single, dedicated native JVM host thread. */
public final class Bootstrap {
    private static Thread owner;
    private static boolean startedOnce;
    private static ClassLoader previousContextLoader;
    private static URLClassLoader bridgeLoader;
    private static Method runtimePing;
    private static Method runtimePlanPlugins;
    private static Method runtimeShutdown;
    private static Method runtimeBootPaper;
    private static Method runtimeStopPaper;
    private static Method runtimePingPaper;

    private Bootstrap() {}

    /** Load the bridge runtime independently of the system class loader. */
    public static synchronized void start() throws Exception {
        checkOwner();
        if (startedOnce) {
            throw new IllegalStateException("The bridge runtime cannot be restarted");
        }

        var source = Bootstrap.class.getProtectionDomain().getCodeSource();
        if (source == null) {
            throw new IllegalStateException("Cannot locate the bridge runtime JAR");
        }
        URL location = source.getLocation();
        // The Paper boot classes are a separate, JDK-25 artifact. They are
        // added to the bridge loader only when the native host asks for them;
        // the Paper server JAR never joins this class path.
        String paperBoot = System.getProperty("plusmc.bridge.paper-boot", "");
        List<URL> urls = new ArrayList<>();
        urls.add(location);
        if (!paperBoot.isBlank()) {
            urls.add(Path.of(paperBoot).toUri().toURL());
        }
        ClassLoader previous = Thread.currentThread().getContextClassLoader();
        var candidate = new URLClassLoader(
                "plusmc-paper-bridge", urls.toArray(URL[]::new),
                ClassLoader.getPlatformClassLoader());
        try {
            Thread.currentThread().setContextClassLoader(candidate);
            Class<?> runtime = Class.forName("org.plusmc.bridge.BridgeRuntime", true, candidate);
            if (runtime.getClassLoader() != candidate) {
                throw new IllegalStateException("Bridge runtime escaped its dedicated class loader");
            }
            Method start = runtime.getMethod("start");
            Method ping = runtime.getMethod("ping", String.class);
            Method planPlugins = runtime.getMethod("planPlugins", String[].class,
                    String[].class, String[].class, String[].class, boolean[].class);
            Method shutdown = runtime.getMethod("shutdown");
            Method bootPaper = null;
            Method stopPaper = null;
            if (!paperBoot.isBlank()) {
                Class<?> embedded = Class.forName(
                        "org.plusmc.bridge.paper.EmbeddedPaper", true, candidate);
                bootPaper = embedded.getMethod("start", String.class, String.class,
                        String.class, String.class, String.class);
                stopPaper = embedded.getMethod("stop");
                runtimePingPaper = embedded.getMethod("ping", String.class, int.class,
                        int.class, int.class, String.class);
            }
            invoke(start);

            owner = Thread.currentThread();
            startedOnce = true;
            previousContextLoader = previous;
            bridgeLoader = candidate;
            runtimePing = ping;
            runtimePlanPlugins = planPlugins;
            runtimeShutdown = shutdown;
            runtimeBootPaper = bootPaper;
            runtimeStopPaper = stopPaper;
        } catch (Throwable failure) {
            try {
                Thread.currentThread().setContextClassLoader(previous);
            } catch (Throwable restoreFailure) {
                failure.addSuppressed(restoreFailure);
            }
            try {
                candidate.close();
            } catch (Throwable closeFailure) {
                failure.addSuppressed(closeFailure);
            }
            rethrow(failure);
        }
    }

    /** Execute inside the isolated runtime, on the same thread as start(). */
    public static synchronized String ping(String value) throws Exception {
        checkOwner();
        if (bridgeLoader == null) {
            throw new IllegalStateException("Bridge runtime is not running");
        }
        return (String) invoke(runtimePing, value);
    }

    /**
     * Hand the native dependency planner's enable order to Java. Result rows
     * are flattened triples: plugin name, state, reason. The planner only
     * records the order; it does not load plugin classes.
     */
    public static synchronized String[] planPlugins(String[] names, String[] versions,
            String[] mainClasses, String[] jarPaths, boolean[] paperPlugins) throws Exception {
        checkOwner();
        if (bridgeLoader == null) {
            throw new IllegalStateException("Bridge runtime is not running");
        }
        return (String[]) invoke(runtimePlanPlugins, names, versions, mainClasses,
                jarPaths, paperPlugins);
    }

    /**
     * Boot the genuine Paper classes inside this JVM. The classes are compiled
     * for JDK 25 and must have been supplied as `plusmc.bridge.paper-boot`.
     */
    public static synchronized String bootPaper(String serverJar, String libraries,
            String patchDir, String pluginsDir, String dataDir) throws Exception {
        checkOwner();
        if (bridgeLoader == null) {
            throw new IllegalStateException("Bridge runtime is not running");
        }
        if (runtimeBootPaper == null) {
            throw new IllegalStateException(
                    "Paper boot classes are not configured; set plusmc.bridge.paper-boot");
        }
        return (String) invoke(runtimeBootPaper, serverJar, libraries, patchDir, pluginsDir,
                dataDir);
    }

    /**
     * Fire Paper's server-list ping event and return the plugin-modified MOTD.
     * The caller owns the network port; Paper has no listener.
     */
    public static synchronized String pingPaper(String motd, int online, int max,
            int protocol, String version) throws Exception {
        checkOwner();
        if (bridgeLoader == null) {
            throw new IllegalStateException("Bridge runtime is not running");
        }
        if (runtimePingPaper == null) {
            throw new IllegalStateException(
                    "Paper ping classes are not configured; set plusmc.bridge.paper-boot");
        }
        return (String) invoke(runtimePingPaper, motd, online, max, protocol, version);
    }

    /** Stop Paper without destroying the JVM; a no-op when it never booted. */
    public static synchronized String stopPaper() throws Exception {
        checkOwner();
        if (bridgeLoader == null || runtimeStopPaper == null) {
            return "paper:NOT_RUNNING";
        }
        return (String) invoke(runtimeStopPaper);
    }

    /** Release the runtime and restore the host thread's original context loader. */
    public static synchronized void shutdown() throws Exception {
        checkOwner();
        if (bridgeLoader == null) {
            return;
        }

        URLClassLoader closingLoader = bridgeLoader;
        Method closingRuntime = runtimeShutdown;
        Method closingStopPaper = runtimeStopPaper;
        ClassLoader restoringLoader = previousContextLoader;
        bridgeLoader = null;
        runtimePing = null;
        runtimePlanPlugins = null;
        runtimeShutdown = null;
        runtimeBootPaper = null;
        runtimeStopPaper = null;
        runtimePingPaper = null;
        previousContextLoader = null;

        Throwable failure = null;
        // Paper must save and stop before the bridge runtime and its loader go.
        try {
            if (closingStopPaper != null) invoke(closingStopPaper);
        } catch (Throwable paperFailure) {
            failure = paperFailure;
        }
        try {
            invoke(closingRuntime);
        } catch (Throwable runtimeFailure) {
            failure = combine(failure, runtimeFailure);
        }
        try {
            Thread.currentThread().setContextClassLoader(restoringLoader);
        } catch (Throwable restoreFailure) {
            failure = combine(failure, restoreFailure);
        }
        try {
            closingLoader.close();
        } catch (Throwable closeFailure) {
            failure = combine(failure, closeFailure);
        }
        if (failure != null) {
            rethrow(failure);
        }
    }

    private static void checkOwner() {
        if (owner != null && owner != Thread.currentThread()) {
            throw new IllegalStateException("Bridge calls must run on the JVM host thread");
        }
    }

    private static Object invoke(Method method, Object... args) throws Exception {
        try {
            return method.invoke(null, args);
        } catch (InvocationTargetException failure) {
            rethrow(failure.getCause());
            throw new AssertionError("Unreachable");
        }
    }

    private static Throwable combine(Throwable original, Throwable additional) {
        if (original == null) {
            return additional;
        }
        original.addSuppressed(additional);
        return original;
    }

    private static void rethrow(Throwable failure) throws Exception {
        if (failure instanceof Exception exception) {
            throw exception;
        }
        if (failure instanceof Error error) {
            throw error;
        }
        throw new IllegalStateException("Bridge runtime failed", failure);
    }
}
