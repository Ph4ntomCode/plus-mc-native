package org.plusmc.bridge.paper;

import java.io.PrintStream;
import java.lang.reflect.Method;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.atomic.AtomicReference;
import java.util.stream.Stream;

/**
 * Boots a real Paper 26.3 server inside the current JVM, without a network
 * listener and without letting Paper end the process.
 *
 * <p>This is the slice-2 proof for docs/PAPER_100_PLAN.md: the genuine
 * Paper/CraftBukkit/NMS classes, loaded in a dedicated child-first class loader,
 * with zero plugins, three prepared levels, and a shutdown the host controls.
 * The {@link PaperClassPatch} output must be the first class-path entry: it
 * makes the listener bind a no-op and removes Paper's {@code System.exit} from
 * the shutdown path. Nothing else about Paper is changed.
 *
 * <p>Line protocol, one line each on the original stdout (Paper later replaces
 * {@code System.out} with its logger):
 *
 * <pre>
 *   HEADLESS-READY pid=… plugins=0 levels=3 listener=false elapsed_ms=…
 *   HEADLESS-STOPPED fully=true exit_ms=…
 *   HEADLESS-FAILED reason=…
 * </pre>
 *
 * <p>Arguments: {@code <paper-server.jar> <libraries-dir> <patch-dir>
 * [plugin-source-dir [probe-class [probe-argument]]]}. The process working
 * directory is the server data directory. When a plugin source directory is
 * given, its JARs are copied into {@code plugins/} before Paper initialises.
 * A probe class is loaded through the Paper runtime loader after the server is
 * ready and its static {@code run(PrintStream, String)} is invoked with the
 * optional probe argument; the boot itself knows nothing about any plugin.
 * The ready-hold duration is read from {@code PLUSMC_HEADLESS_HOLD_MS} (or
 * {@code -Dplusmc.headless.hold.ms}), default 5000 ms and capped at 60 s; it
 * gives an external check time to inspect the process's sockets and is a
 * tested contract, not a hint.
 */
public final class HeadlessBoot {
    private static final String READY_PREFIX = "HEADLESS-READY";
    private static final String STOPPED_PREFIX = "HEADLESS-STOPPED";
    private static final String FAILED_PREFIX = "HEADLESS-FAILED";

    private HeadlessBoot() {}

    public static void main(String[] args) throws Exception {
        if (args.length < 3 || args.length > 6) {
            System.err.println("usage: HeadlessBoot <paper-server.jar> <libraries-dir> <patch-dir> "
                    + "[plugin-source-dir [probe-class [probe-argument]]]");
            System.exit(2);
        }
        // Paper replaces System.out inside initServer(); keep the real stream.
        PrintStream console = System.out;
        Path serverJar = Path.of(args[0]);
        Path libraries = Path.of(args[1]);
        Path patch = Path.of(args[2]);
        Path pluginSource = args.length >= 4 ? Path.of(args[3]) : null;
        String probeClass = args.length >= 5 ? args[4] : null;
        String probeArgument = args.length >= 6 ? args[5] : "";
        for (Path required : List.of(serverJar, patch)) {
            if (!Files.exists(required)) {
                failed(console, "missing " + required);
                return;
            }
        }
        if (!Files.isDirectory(libraries)) {
            failed(console, "libraries directory is missing: " + libraries);
            return;
        }
        if (pluginSource != null && !Files.isDirectory(pluginSource)) {
            failed(console, "plugin source directory is missing: " + pluginSource);
            return;
        }

        List<URL> classPath = new ArrayList<>();
        classPath.add(patch.toUri().toURL());
        classPath.add(serverJar.toUri().toURL());
        try (Stream<Path> stream = Files.walk(libraries)) {
            for (Path jar : stream.filter(p -> p.toString().endsWith(".jar")).sorted().toList()) {
                classPath.add(jar.toUri().toURL());
            }
        }
        // The probe is compiled beside this class; the Paper runtime loader
        // must see that directory so it, not the host loader, defines the
        // probe and resolves its Bukkit references against Paper.
        var codeSource = HeadlessBoot.class.getProtectionDomain().getCodeSource();
        if (codeSource != null && codeSource.getLocation() != null) {
            classPath.add(codeSource.getLocation());
        }
        System.setProperty("joml.nounsafe", "true");
        System.setProperty("jdk.nio.maxCachedBufferSize", "262144");
        System.setProperty("library.jansi.version", "Paper");

        var loader = new URLClassLoader("plusmc-paper-runtime",
                classPath.toArray(URL[]::new), ClassLoader.getPlatformClassLoader());
        Thread.currentThread().setContextClassLoader(loader);
        // Fail closed if the loader resolves either class from the Paper jar
        // instead of the patch: the boot would then open a port or let Paper
        // exit the host, and the READY line must not claim otherwise.
        Path expected = patch.toRealPath();
        for (String name : List.of("net.minecraft.server.network.ServerConnectionListener",
                "net.minecraft.server.dedicated.DedicatedServer")) {
            Class<?> patched = Class.forName(name, false, loader);
            var source = patched.getProtectionDomain().getCodeSource();
            if (source == null || source.getLocation() == null
                    || !Path.of(source.getLocation().toURI()).toRealPath().equals(expected)) {
                failed(console, name + " was not loaded from the patch directory " + expected);
                return;
            }
        }

        if (pluginSource != null) {
            Path plugins = Path.of("plugins");
            Files.createDirectories(plugins);
            try (Stream<Path> stream = Files.list(pluginSource)) {
                for (Path jar : stream.filter(p -> p.toString().endsWith(".jar"))
                        .sorted().toList()) {
                    Files.copy(jar, plugins.resolve(jar.getFileName()),
                            java.nio.file.StandardCopyOption.REPLACE_EXISTING);
                }
            }
        }

        AtomicReference<Throwable> bootFailure = new AtomicReference<>();
        Class<?> mainClass = Class.forName("org.bukkit.craftbukkit.Main", true, loader);
        Method main = mainClass.getMethod("main", String[].class);
        long start = System.nanoTime();
        Thread boot = new Thread(() -> {
            try {
                // --nogui keeps the console path out of the boot.
                main.invoke(null, (Object) new String[] {"--nogui"});
            } catch (Throwable failure) {
                bootFailure.set(failure);
            }
        }, "plusmc-paper-boot");
        boot.setDaemon(true);
        boot.start();

        Class<?> serverClass = Class.forName("net.minecraft.server.MinecraftServer", false, loader);
        Method getServer = serverClass.getMethod("getServer");
        Method isReady = serverClass.getMethod("isReady");
        Object server = awaitReady(console, boot, bootFailure, getServer, isReady, serverClass);
        if (server == null) return;

        Object bukkit = Class.forName("org.bukkit.Bukkit", true, loader)
                .getMethod("getServer").invoke(null);
        Object pluginManager = bukkit.getClass().getMethod("getPluginManager").invoke(bukkit);
        int plugins = ((Object[]) pluginManager.getClass().getMethod("getPlugins")
                .invoke(pluginManager)).length;
        int levels = ((List<?>) bukkit.getClass().getMethod("getWorlds").invoke(bukkit)).size();
        long elapsed = (System.nanoTime() - start) / 1_000_000L;
        int classes = java.lang.management.ManagementFactory.getClassLoadingMXBean()
                .getLoadedClassCount();
        console.println(READY_PREFIX + " pid=" + ProcessHandle.current().pid()
                + " plugins=" + plugins + " levels=" + levels
                + " listener=false classes=" + classes + " elapsed_ms=" + elapsed);
        console.flush();

        if (probeClass != null) {
            try {
                Class<?> probe = Class.forName(probeClass, true, loader);
                probe.getMethod("run", PrintStream.class, String.class)
                        .invoke(null, console, probeArgument);
            } catch (Throwable failure) {
                console.println("PROBE-FAILED reason=" + failure);
                console.flush();
            }
        }

        long holdMs = Long.getLong("plusmc.headless.hold.ms", -1L);
        if (holdMs < 0) {
            String configured = System.getenv("PLUSMC_HEADLESS_HOLD_MS");
            holdMs = 5000L;
            if (configured != null && !configured.isBlank()) {
                try {
                    holdMs = Long.parseLong(configured.trim());
                } catch (NumberFormatException ignored) {
                    holdMs = 5000L;
                }
            }
        }
        holdMs = Math.max(0L, Math.min(holdMs, 60_000L));
        Thread.sleep(holdMs);
        long stop = System.nanoTime();
        bukkit.getClass().getMethod("shutdown").invoke(bukkit);
        boolean fully = awaitShutdown(serverClass, server);
        long stopMs = (System.nanoTime() - stop) / 1_000_000L;
        console.println(STOPPED_PREFIX + " fully=" + fully + " exit_ms=" + stopMs
                + " boot_failure=" + bootFailure.get());
        console.flush();
        // Paper is fully stopped and has saved. A gate driver is a disposable
        // process; an embedded +MC host would keep running here instead. Exit
        // explicitly so a lingering non-daemon pool cannot hang the gate.
        System.exit(fully && bootFailure.get() == null ? 0 : 1);
    }

    private static Object awaitReady(PrintStream console, Thread boot,
            AtomicReference<Throwable> bootFailure, Method getServer, Method isReady,
            Class<?> serverClass) throws Exception {
        long deadline = System.nanoTime() + 120_000_000_000L;
        while (System.nanoTime() < deadline) {
            Object server = getServer.invoke(null);
            if (server != null) {
                if ((Boolean) isReady.invoke(server)) return server;
                if ((Boolean) serverClass.getField("hasFullyShutdown").getBoolean(server)) {
                    failed(console, "server stopped before it was ready; boot_failure="
                            + bootFailure.get());
                    return null;
                }
            }
            if (!boot.isAlive() && bootFailure.get() != null) {
                failed(console, "boot thread failed: " + bootFailure.get());
                return null;
            }
            Thread.sleep(50);
        }
        failed(console, "server did not report ready within 120 s; boot_failure="
                + bootFailure.get());
        return null;
    }

    private static boolean awaitShutdown(Class<?> serverClass, Object server) throws Exception {
        long deadline = System.nanoTime() + 120_000_000_000L;
        while (System.nanoTime() < deadline) {
            if ((Boolean) serverClass.getField("hasFullyShutdown").getBoolean(server)) return true;
            Thread.sleep(50);
        }
        return false;
    }

    private static void failed(PrintStream console, String reason) {
        console.println(FAILED_PREFIX + " reason=" + reason);
        console.flush();
        System.exit(1);
    }
}
