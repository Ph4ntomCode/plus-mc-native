package org.plusmc.bridge.paper;

import java.lang.management.ManagementFactory;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.atomic.AtomicReference;
import java.util.stream.Stream;

/**
 * Boots a real Paper 26.3 server inside the JVM that {@code JvmHost} owns.
 *
 * <p>This is the embedded Paper driver: it has no
 * {@code System.exit}, no ready-hold, and no probe. The native host calls
 * {@link #start} on the JVM worker thread, then {@link #stop} before it tears
 * the JVM down. Paper's classes load in a child-first loader, the two
 * {@link PaperClassPatch} rewrites must be first on that loader's path. The
 * caller supplies an explicit data directory; it becomes `user.dir` before
 * Paper starts, so Paper's `world/`, `plugins/`, `logs/` and
 * `server.properties` never land in the host process's working directory.
 *
 * <p>Status lines are machine-readable and returned to native code:
 *
 * <pre>
 *   paper:READY pid=… plugins=0 levels=3 listener=false classes=… elapsed_ms=…
 *   paper:STOPPED fully=true exit_ms=…
 *   paper:NOT_RUNNING
 * </pre>
 *
 * <p>Only one boot is allowed per JVM lifetime. The caller must keep the
 * original thread's context class loader while this class runs; it is restored
 * on every exit path.
 */
public final class EmbeddedPaper {
    private static URLClassLoader loader;
    private static Class<?> serverClass;
    private static Object server;
    private static Object bukkit;
    private static Thread bootThread;
    private static AtomicReference<Throwable> bootFailure;
    private static boolean started;
    // One boot per JVM lifetime, even after a failed attempt: Paper's pools
    // cannot be stopped reliably, so a retry would start a second server.
    private static boolean bootedOnce;
    private EmbeddedPaper() {}

    public static synchronized String start(String serverJarText, String librariesText,
            String patchText, String pluginsText, String dataText) throws Exception {
        if (started || bootedOnce) {
            throw new IllegalStateException("Paper was already booted in this JVM");
        }
        bootedOnce = true;
        if (dataText == null || dataText.isBlank()) {
            throw new IllegalStateException("Paper data directory is required");
        }
        Path serverJar = Path.of(serverJarText);
        Path libraries = Path.of(librariesText);
        Path patch = Path.of(patchText);
        Path data = Path.of(dataText).toAbsolutePath();
        Path pluginSource = pluginsText == null || pluginsText.isBlank()
                ? null : Path.of(pluginsText);
        for (Path required : List.of(serverJar, patch)) {
            if (!Files.exists(required)) {
                throw new IllegalStateException("missing " + required);
            }
        }
        if (!Files.isDirectory(libraries)) {
            throw new IllegalStateException("libraries directory is missing: " + libraries);
        }
        if (pluginSource != null && !Files.isDirectory(pluginSource)) {
            throw new IllegalStateException("plugin source directory is missing: " + pluginSource);
        }
        Files.createDirectories(data);
        // Paper resolves its relative paths (server.properties, world, logs)
        // through the default filesystem, which uses this property. The host's
        // own working directory is never Paper's data directory.
        System.setProperty("user.dir", data.toString());

        List<URL> classPath = new ArrayList<>();
        classPath.add(patch.toUri().toURL());
        classPath.add(serverJar.toUri().toURL());
        try (Stream<Path> stream = Files.walk(libraries)) {
            for (Path jar : stream.filter(p -> p.toString().endsWith(".jar")).sorted().toList()) {
                classPath.add(jar.toUri().toURL());
            }
        }
        System.setProperty("joml.nounsafe", "true");
        System.setProperty("jdk.nio.maxCachedBufferSize", "262144");
        System.setProperty("library.jansi.version", "Paper");
        URLClassLoader candidate = new URLClassLoader("plusmc-paper-runtime",
                classPath.toArray(URL[]::new), ClassLoader.getPlatformClassLoader());
        ClassLoader previous = Thread.currentThread().getContextClassLoader();
        Thread.currentThread().setContextClassLoader(candidate);
        try {
            // Fail closed if a rewritten class comes from the Paper JAR: the
            // boot would then let Paper open its listener or end the host.
            Path expected = patch.toRealPath();
            List<String> requiredPatches = List.of(
                    "net.minecraft.server.network.ServerConnectionListener",
                    "net.minecraft.server.dedicated.DedicatedServer");
            for (String name : requiredPatches) {
                Class<?> patched = Class.forName(name, false, candidate);
                var source = patched.getProtectionDomain().getCodeSource();
                if (source == null || source.getLocation() == null
                        || !Path.of(source.getLocation().toURI()).toRealPath().equals(expected)) {
                    throw new IllegalStateException(name
                            + " was not loaded from the patch directory " + expected);
                }
            }

            // Paper's `plugins` option defaults to a path relative to the
            // process working directory, not to `user.dir`. The host working
            // directory must stay untouched, so the data directory's plugins
            // folder is passed explicitly below.
            Path pluginDir = data.resolve("plugins");
            Files.createDirectories(pluginDir);
            if (pluginSource != null) {
                try (Stream<Path> stream = Files.list(pluginSource)) {
                    for (Path jar : stream.filter(p -> p.toString().endsWith(".jar"))
                            .sorted().toList()) {
                        Files.copy(jar, pluginDir.resolve(jar.getFileName()),
                                StandardCopyOption.REPLACE_EXISTING);
                    }
                }
            }

            Class<?> mainClass = Class.forName("org.bukkit.craftbukkit.Main", true, candidate);
            Method main = mainClass.getMethod("main", String[].class);
            AtomicReference<Throwable> failure = new AtomicReference<>();
            long start = System.nanoTime();
            Thread boot = new Thread(() -> {
                try {
                    // --nogui keeps the console path out of the boot; the
                    // explicit plugins path keeps discovery inside the data
                    // directory even when the host cwd is elsewhere.
                    main.invoke(null, (Object) new String[] {"--nogui", "--plugins",
                            pluginDir.toString()});
                } catch (Throwable throwable) {
                    failure.set(throwable);
                }
            }, "plusmc-paper-boot");
            boot.setDaemon(true);
            boot.start();

            Class<?> serverType = Class.forName("net.minecraft.server.MinecraftServer", false,
                    candidate);
            Method getServer = serverType.getMethod("getServer");
            Method isReady = serverType.getMethod("isReady");
            Object instance = awaitReady(serverType, getServer, isReady, boot, failure);
            Object bukkitInstance = Class.forName("org.bukkit.Bukkit", true, candidate)
                    .getMethod("getServer").invoke(null);
            Object pluginManager = bukkitInstance.getClass().getMethod("getPluginManager")
                    .invoke(bukkitInstance);
            int plugins = ((Object[]) pluginManager.getClass().getMethod("getPlugins")
                    .invoke(pluginManager)).length;
            int levels = ((List<?>) bukkitInstance.getClass().getMethod("getWorlds")
                    .invoke(bukkitInstance)).size();
            long elapsed = (System.nanoTime() - start) / 1_000_000L;
            int classes = ManagementFactory.getClassLoadingMXBean().getLoadedClassCount();

            loader = candidate;
            serverClass = serverType;
            server = instance;
            bukkit = bukkitInstance;
            bootThread = boot;
            bootFailure = failure;
            started = true;
            return "paper:READY pid=" + ProcessHandle.current().pid()
                    + " plugins=" + plugins + " levels=" + levels
                    + " listener=false classes=" + classes
                    + " elapsed_ms=" + elapsed;
        } catch (Exception failure) {
            // A failed boot may still have started Paper's pools. Ask Bukkit to
            // stop before the exception reaches the host; bootedOnce keeps a
            // retry from starting a second server.
            try {
                Object current = Class.forName("org.bukkit.Bukkit", true, candidate)
                        .getMethod("getServer").invoke(null);
                if (current != null) {
                    current.getClass().getMethod("shutdown").invoke(current);
                }
            } catch (Throwable ignored) {
                // Best effort: the original failure is the useful one.
            }
            throw failure;
        } finally {
            Thread.currentThread().setContextClassLoader(previous);
        }
    }

    public static synchronized String stop() throws Exception {
        if (!started) return "paper:NOT_RUNNING";
        ClassLoader previous = Thread.currentThread().getContextClassLoader();
        Thread.currentThread().setContextClassLoader(loader);
        try {
            long start = System.nanoTime();
            bukkit.getClass().getMethod("shutdown").invoke(bukkit);
            boolean fully = awaitFullyShutdown();
            long elapsed = (System.nanoTime() - start) / 1_000_000L;
            if (!fully) {
                throw new IllegalStateException(
                        "Paper did not reach hasFullyShutdown within 120 s");
            }
            if (bootThread != null) bootThread.join(30_000);
            if (bootThread != null && bootThread.isAlive()) {
                throw new IllegalStateException("Paper boot thread did not return after shutdown");
            }
            if (bootFailure != null && bootFailure.get() != null) {
                throw new IllegalStateException("Paper boot failed: " + bootFailure.get());
            }
            // Paper normally ends the process from onServerExit, so its idle
            // non-daemon pools (dimension I/O, async scheduler, scheduled
            // executor) are still parked. An embedded host must not let them
            // block DestroyJavaVM: after hasFullyShutdown the saves are done,
            // so interrupt and join them.
            int lingering = interruptLingeringThreads();
            started = false;
            return "paper:STOPPED fully=true exit_ms=" + elapsed + " threads=" + lingering;
        } finally {
            Thread.currentThread().setContextClassLoader(previous);
        }
    }

    /**
     * Test hook, off in normal operation: when the JVM has
     * {@code plusmc.bridge.test-ping-delay-motd} set to the incoming MOTD, the
     * first such ping sleeps for {@code plusmc.bridge.test-ping-delay-ms}. The
     * live gate uses it to make one ping outlast the host's bound and prove the
     * base-MOTD fallback. With the properties unset this is one property read.
     */
    private static final java.util.concurrent.atomic.AtomicBoolean testPingDelayUsed =
            new java.util.concurrent.atomic.AtomicBoolean();

    private static void fireTestPingDelay(String motd) {
        String watched = System.getProperty("plusmc.bridge.test-ping-delay-motd");
        if (watched == null || !watched.equals(motd)
                || !testPingDelayUsed.compareAndSet(false, true)) {
            return;
        }
        long delay;
        try {
            delay = Long.parseLong(
                    System.getProperty("plusmc.bridge.test-ping-delay-ms", "0"));
        } catch (NumberFormatException ignored) {
            return;
        }
        if (delay <= 0 || delay > 60_000) {
            return;
        }
        try {
            Thread.sleep(delay);
        } catch (InterruptedException interrupted) {
            Thread.currentThread().interrupt();
        }
    }

    /**
     * Fire Paper's real {@code PaperServerListPingEvent} for one status response
     * and return the MOTD the loaded plugins left behind.
     *
     * <p>This runs on the JVM host worker thread, which is the asynchronous
     * context Paper requires for this event (its own ping path fires it off the
     * server thread). A synthetic {@code StatusClient} satisfies the event
     * constructor; the values passed here are the +MC status values, not a
     * client's. No Paper listener exists, so the caller owns the port.
     */
    public static synchronized String ping(String motd, int online, int max, int protocol,
            String version) throws Exception {
        if (!started) {
            throw new IllegalStateException("Paper is not running");
        }
        fireTestPingDelay(motd);
        ClassLoader previous = Thread.currentThread().getContextClassLoader();
        Thread.currentThread().setContextClassLoader(loader);
        try {
            Class<?> statusClient = Class.forName(
                    "com.destroystokyo.paper.network.StatusClient", true, loader);
            Object client = Proxy.newProxyInstance(loader, new Class<?>[] {statusClient},
                    (proxy, method, args) -> {
                        switch (method.getName()) {
                            case "getSocketAddress":
                                return new InetSocketAddress(
                                        InetAddress.getLoopbackAddress(), 12345);
                            case "getClientAddress":
                                return InetAddress.getLoopbackAddress();
                            case "getProtocolVersion":
                                return protocol;
                            case "isLegacy":
                                return false;
                            case "toString":
                                return "plusmc-paper-ping";
                            case "hashCode":
                                return 1;
                            case "equals":
                                return proxy == args[0];
                            default:
                                Class<?> type = method.getReturnType();
                                if (type == boolean.class) return false;
                                if (type == int.class || type == long.class
                                        || type == short.class || type == byte.class) return 0;
                                return null;
                        }
                    });
            Class<?> component = Class.forName("net.kyori.adventure.text.Component", true,
                    loader);
            Object initial = component.getMethod("text", String.class).invoke(null, motd);
            Class<?> eventType = Class.forName(
                    "com.destroystokyo.paper.event.server.PaperServerListPingEvent", true,
                    loader);
            Class<?> iconType = Class.forName("org.bukkit.util.CachedServerIcon", true,
                    loader);
            Object event = eventType.getConstructor(statusClient, component, int.class,
                    int.class, String.class, int.class, iconType)
                    .newInstance(client, initial, online, max, version, protocol, null);
            eventType.getMethod("setMotd", String.class).invoke(event, motd);
            Class<?> bukkitEvent = Class.forName("org.bukkit.event.Event", true, loader);
            Object manager = bukkit.getClass().getMethod("getPluginManager").invoke(bukkit);
            manager.getClass().getMethod("callEvent", bukkitEvent).invoke(manager, event);
            Object after = eventType.getMethod("getMotd").invoke(event);
            return after instanceof String text ? text : motd;
        } finally {
            Thread.currentThread().setContextClassLoader(previous);
        }
    }

    private static Object awaitReady(Class<?> serverType, Method getServer, Method isReady,
            Thread boot, AtomicReference<Throwable> failure) throws Exception {
        long deadline = System.nanoTime() + 120_000_000_000L;
        while (System.nanoTime() < deadline) {
            Object instance = getServer.invoke(null);
            if (instance != null) {
                if ((Boolean) isReady.invoke(instance)) return instance;
                if ((Boolean) serverType.getField("hasFullyShutdown").getBoolean(instance)) {
                    throw new IllegalStateException("Paper stopped before it was ready; boot_failure="
                            + failure.get());
                }
            }
            if (!boot.isAlive() && failure.get() != null) {
                throw new IllegalStateException("Paper boot thread failed: " + failure.get());
            }
            Thread.sleep(50);
        }
        throw new IllegalStateException("Paper did not report ready within 120 s; boot_failure="
                + failure.get());
    }

    private static int interruptLingeringThreads() {
        int count = 0;
        for (Thread thread : Thread.getAllStackTraces().keySet()) {
            if (thread == Thread.currentThread() || thread.isDaemon() || !thread.isAlive()) {
                continue;
            }
            thread.interrupt();
            ++count;
        }
        long deadline = System.nanoTime() + 10_000_000_000L;
        for (Thread thread : Thread.getAllStackTraces().keySet()) {
            if (thread == Thread.currentThread() || thread.isDaemon()) continue;
            long remaining = (deadline - System.nanoTime()) / 1_000_000L;
            if (remaining <= 0) break;
            try {
                thread.join(Math.min(remaining, 1000));
            } catch (InterruptedException interrupted) {
                Thread.currentThread().interrupt();
                break;
            }
        }
        return count;
    }

    private static boolean awaitFullyShutdown() throws Exception {
        long deadline = System.nanoTime() + 120_000_000_000L;
        while (System.nanoTime() < deadline) {
            if ((Boolean) serverClass.getField("hasFullyShutdown").getBoolean(server)) return true;
            Thread.sleep(50);
        }
        return false;
    }
}
