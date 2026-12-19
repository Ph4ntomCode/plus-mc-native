package org.plusmc.bridge.paper;

import java.lang.management.ManagementFactory;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Queue;
import java.util.Set;
import java.util.TreeSet;
import java.util.UUID;
import java.util.concurrent.Callable;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeoutException;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;
import java.util.stream.Stream;

/**
 * Boots a real Paper 26.3 server inside the JVM that {@code JvmHost} owns.
 *
 * <p>This is the embedded counterpart of {@link HeadlessBoot}: it has no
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
    // Test-only switch for the M1 login/join gate. When set, the test built
    // the patch with `--keep-listener`, so Paper keeps its own TCP listener
    // and a real client can log in on loopback. The production host never sets
    // this property; it keeps the patched, listener-free boot.
    private static final String KEEP_LISTENER_PROPERTY =
            "plusmc.bridge.test-paper-listener";

    // One real Paper player per +MC identity. The first join places it in
    // Paper's player list; commands, suggestions and the quit path reuse the
    // same object, so a plugin sees the joining player as the command sender.
    // Only the synchronized join/command/suggest/leave/stop methods touch this
    // map; the server-thread task runs while the caller waits on its latch, so
    // the map is not shared live.
    private static final Map<String, PlayerHandle> commandPlayers = new HashMap<>();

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
        // The property alone is not enough: the patch itself must record that
        // it left Paper's listener in place. Without the marker a normal patch
        // would silently bind nothing while READY claimed listener=true.
        final boolean keepListener = Boolean.getBoolean(KEEP_LISTENER_PROPERTY);
        if (keepListener) {
            if (!Files.isRegularFile(patch.resolve("plusmc-listener-kept"))) {
                throw new IllegalStateException(KEEP_LISTENER_PROPERTY
                        + " is set, but the patch directory has no plusmc-listener-kept "
                        + "marker; build it with PaperClassPatch --keep-listener");
            }
            if (Files.exists(patch.resolve("net/minecraft/server/network/"
                    + "ServerConnectionListener.class"))) {
                throw new IllegalStateException("the patch directory keeps a patched "
                        + "ServerConnectionListener beside the keep-listener marker; "
                        + "the listener mode is ambiguous");
            }
        }

        URLClassLoader candidate = new URLClassLoader("plusmc-paper-runtime",
                classPath.toArray(URL[]::new), ClassLoader.getPlatformClassLoader());
        ClassLoader previous = Thread.currentThread().getContextClassLoader();
        Thread.currentThread().setContextClassLoader(candidate);
        try {
            // Fail closed if a rewritten class comes from the Paper JAR: the
            // boot would then let Paper end the host. The listener class is
            // allowed from the Paper JAR only in the explicit test mode, where
            // the patch skipped it and a real client may log in on loopback.
            Path expected = patch.toRealPath();
            List<String> requiredPatches = keepListener
                    ? List.of("net.minecraft.server.dedicated.DedicatedServer")
                    : List.of("net.minecraft.server.network.ServerConnectionListener",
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
                    + " listener=" + keepListener + " classes=" + classes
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
            commandPlayers.clear();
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

    /**
     * Place the +MC session in Paper as a real {@code ServerPlayer} and let
     * Paper fire its own {@code PlayerJoinEvent}.
     *
     * <p>This is not a synthetic event over a bridge Player view. The player
     * has the session's name and UUID, a real {@code CraftPlayer}, an entry in
     * Paper's player list and an embedded, loopback-only connection. Paper's
     * {@code PlayerList.placeNewPlayer} fires the event, so a plugin sees the
     * same player object that a later command uses. The embedded connection
     * never binds a socket. The player has op reach: +MC has already accepted
     * the session's commands, and the console sender this path replaces had op
     * reach too.
     *
     * <p>The call runs on the JVM host worker and waits for the server thread
     * to place the player, so a stuck Paper cannot hold the joining session
     * forever. A rejoin removes the old player first, which fires Paper's own
     * {@code PlayerQuitEvent}. Returns a {@code paper:JOIN} status line.
     */
    public static synchronized String join(String name, String uuidText) throws Exception {
        if (!started) {
            throw new IllegalStateException("Paper is not running");
        }
        ClassLoader previous = Thread.currentThread().getContextClassLoader();
        Thread.currentThread().setContextClassLoader(loader);
        try {
            final UUID playerId = playerUuid(name, uuidText);
            AtomicReference<Throwable> failure = new AtomicReference<>();
            CountDownLatch finished = new CountDownLatch(1);
            Runnable task = () -> {
                try {
                    removePlayerIfPresent(playerId);
                    createPlayer(name, playerId);
                } catch (Throwable throwable) {
                    failure.set(unwrap(throwable));
                } finally {
                    finished.countDown();
                }
            };
            // PlayerJoinEvent is synchronous: run it on Paper's server thread,
            // not the JVM worker that called in.
            serverClass.getMethod("execute", Runnable.class).invoke(server, task);
            if (!finished.await(10, TimeUnit.SECONDS)) {
                throw new IllegalStateException("Paper did not join the player within 10 s");
            }
            if (failure.get() != null) {
                throw new IllegalStateException("Paper join failed", failure.get());
            }
            return "paper:JOIN player=" + name + " uuid=" + playerId;
        } finally {
            Thread.currentThread().setContextClassLoader(previous);
        }
    }

    /**
     * Run an unmodified Paper/Bukkit plugin command as the joining +MC player,
     * and return the plugin's chat replies.
     *
     * <p>The sender is a real {@code CraftPlayer} backed by a Paper
     * {@code ServerPlayer} with the session's name and UUID. Player-only
     * commands (for example EssentialsX {@code /home}) therefore take their
     * player path instead of a console path. The player's messages are written
     * to the embedded connection; the bridge reads the resulting system-chat
     * packets, so a plugin's String and Component replies both return.
     *
     * <p>The command runs on Paper's server thread through the real command
     * map. This call waits at most 10 s for the command, then keeps the
     * player's connection live for a 500 ms window so a reply a plugin sends
     * from its own next tick is still collected. A reply later than that
     * window is dropped, and a reply after the native 5 s budget is reported
     * as a timeout. Element 0 of the result is
     * {@code paper:COMMAND handled=true} or {@code ...=false}; the remaining
     * elements are the messages the command sent, in order, capped at 128
     * lines.
     */
    public static synchronized String[] command(String name, String uuidText, String line)
            throws Exception {
        if (!started) {
            throw new IllegalStateException("Paper is not running");
        }
        ClassLoader previous = Thread.currentThread().getContextClassLoader();
        Thread.currentThread().setContextClassLoader(loader);
        try {
            final UUID playerId = playerUuid(name, uuidText);
            String commandLine = line == null ? "" : line;
            if (commandLine.startsWith("/")) commandLine = commandLine.substring(1);
            final String dispatched = commandLine;
            final List<String> messages = new ArrayList<>();

            Class<?> chatPacketType = Class.forName(
                    "net.minecraft.network.protocol.game.ClientboundSystemChatPacket", true,
                    loader);
            Method contentMethod = chatPacketType.getMethod("content");
            Class<?> nmsComponentType = Class.forName(
                    "net.minecraft.network.chat.Component", true, loader);
            Class<?> adventureType = Class.forName(
                    "io.papermc.paper.adventure.PaperAdventure", true, loader);
            Method asAdventure = adventureType.getMethod("asAdventure", nmsComponentType);
            Class<?> serializerType = Class.forName(
                    "net.kyori.adventure.text.serializer.plain.PlainTextComponentSerializer",
                    true, loader);
            Object serializer = serializerType.getMethod("plainText").invoke(null);
            Method serialize = serializerType.getMethod("serialize",
                    Class.forName("net.kyori.adventure.text.Component", true, loader));

            AtomicReference<Boolean> handled = new AtomicReference<>(false);
            AtomicReference<Throwable> failure = new AtomicReference<>();
            CountDownLatch finished = new CountDownLatch(1);
            Runnable task = () -> {
                try {
                    PlayerHandle handle = commandPlayers.get(playerId.toString());
                    if (handle == null) handle = createPlayer(name, playerId);
                    // Drop anything the join or an earlier command left on the
                    // connection before this command's own replies.
                    drainChat(handle.channel, chatPacketType, contentMethod, asAdventure,
                            serializer, serialize, null);
                    Class<?> commandSenderType = Class.forName(
                            "org.bukkit.command.CommandSender", true, loader);
                    Method dispatch = Class.forName("org.bukkit.Server", true, loader)
                            .getMethod("dispatchCommand", commandSenderType, String.class);
                    handled.set((Boolean) dispatch.invoke(bukkit, handle.bukkitPlayer,
                            dispatched));
                } catch (Throwable throwable) {
                    failure.set(unwrap(throwable));
                } finally {
                    finished.countDown();
                }
            };
            // Commands run on Paper's primary thread, like the join event.
            serverClass.getMethod("execute", Runnable.class).invoke(server, task);
            if (!finished.await(10, TimeUnit.SECONDS)) {
                throw new IllegalStateException(
                        "Paper did not run the command within 10 s");
            }
            if (failure.get() != null) {
                throw commandFailure(failure.get());
            }
            // Keep the player's connection live while Paper ticks: a plugin may
            // answer from its own next-tick task, after dispatch returns.
            Thread.sleep(POST_COMMAND_CAPTURE_MS);
            PlayerHandle handle = commandPlayers.get(playerId.toString());
            if (handle == null) {
                throw new IllegalStateException("Paper lost the command player");
            }
            drainChat(handle.channel, chatPacketType, contentMethod, asAdventure,
                    serializer, serialize, messages);
            String[] result = new String[messages.size() + 1];
            result[0] = "paper:COMMAND handled=" + handled.get();
            for (int index = 0; index < messages.size(); index++) {
                result[index + 1] = messages.get(index);
            }
            return result;
        } finally {
            Thread.currentThread().setContextClassLoader(previous);
        }
    }

    private static final int MAX_COMMAND_LINES = 128;
    private static final int MAX_COMMAND_LINE_CHARS = 8192;
    // A plugin that replies from its own next-tick task writes after dispatch
    // returns. This bounded window keeps the sender's connection live long
    // enough for that reply without holding the native command far past its
    // own budget.
    private static final long POST_COMMAND_CAPTURE_MS = 500;
    private static final long SUGGESTION_AWAIT_MILLIS = 1500;
    private static final int MAX_PAPER_COMMANDS = 1024;
    private static final int MAX_SUGGESTIONS = 128;
    private static final int MAX_SUGGESTION_CHARS = 256;

    /**
     * Remove a +MC session's real Paper player when the session leaves, so
     * Paper fires its own {@code PlayerQuitEvent} and stops counting a ghost
     * player. Returns the machine-readable status line.
     */
    public static synchronized String leave(String name, String uuidText) throws Exception {
        if (!started) {
            throw new IllegalStateException("Paper is not running");
        }
        ClassLoader previous = Thread.currentThread().getContextClassLoader();
        Thread.currentThread().setContextClassLoader(loader);
        try {
            final UUID playerId = playerUuid(name, uuidText);
            final boolean removed = onServerThread(() -> {
                final boolean present = removePlayerIfPresent(playerId);
                commandPlayers.remove(playerId.toString());
                return present;
            });
            return "paper:LEAVE removed=" + removed;
        } finally {
            Thread.currentThread().setContextClassLoader(previous);
        }
    }

    /**
     * Return the root names of plugin commands registered in Paper's command
     * map. Vanilla wrappers are skipped, so the result only contains commands
     * owned by a plugin (Bukkit or Paper Brigadier). The names are lower-case,
     * sorted and free of namespace aliases; the caller still de-duplicates
     * against +MC's own roots.
     *
     * <p>Test hook, off in normal operation: when the JVM system property
     * {@code plusmc.bridge.test-fail-paper-commands} is true, this throws so
     * the gate can prove the native cache keeps its last roots after a failed
     * refresh.
     */
    public static synchronized String[] commands() throws Exception {
        if (!started) {
            throw new IllegalStateException("Paper is not running");
        }
        if (Boolean.getBoolean("plusmc.bridge.test-fail-paper-commands")) {
            throw new IllegalStateException(
                    "test hook: Paper command-list refresh failure requested");
        }
        ClassLoader previous = Thread.currentThread().getContextClassLoader();
        Thread.currentThread().setContextClassLoader(loader);
        try {
            return onServerThread(() -> {
                Class<?> identifiable = Class.forName(
                        "org.bukkit.command.PluginIdentifiableCommand", true, loader);
                Object commandMap = bukkit.getClass().getMethod("getCommandMap")
                        .invoke(bukkit);
                Map<?, ?> known = (Map<?, ?>) commandMap.getClass()
                        .getMethod("getKnownCommands").invoke(commandMap);
                Set<String> unique = new TreeSet<>(String.CASE_INSENSITIVE_ORDER);
                for (Map.Entry<?, ?> entry : known.entrySet()) {
                    if (!(entry.getKey() instanceof String raw)
                            || !identifiable.isInstance(entry.getValue())) {
                        continue;
                    }
                    String name = raw.toLowerCase(Locale.ROOT);
                    if (!validCommandRoot(name)) continue;
                    unique.add(name);
                    if (unique.size() >= MAX_PAPER_COMMANDS) break;
                }
                return unique.toArray(new String[0]);
            });
        } finally {
            Thread.currentThread().setContextClassLoader(previous);
        }
    }

    /**
     * Ask Paper's real command map for tab completions for the session's
     * player. The command text is passed without a leading slash. Completion
     * runs through Paper's server Brigadier dispatcher
     * ({@code MinecraftServer.getCommands().getDispatcher()}) as that real
     * CraftPlayer, using the source stack from the player's ServerPlayer. That
     * vanilla dispatcher also holds the mirrored Paper Brigadier and legacy
     * Bukkit command nodes, so all three kinds use one parser.
     * The completion request starts on Paper's server thread; the suggestion
     * future is awaited on this caller thread with a 1.5 s bound (inside the
     * native 2 s suggestion budget). An async suggester therefore returns its
     * values without blocking Paper's server thread, and a future that needs
     * Paper's server thread can still complete while the wait runs. A future
     * still pending at the bound fails this call; the client then gets no
     * suggestions. Returns the suggestion texts in Paper's order, bounded in
     * count and size.
     */
    public static synchronized String[] suggest(String name, String uuidText, String line)
            throws Exception {
        if (!started) {
            throw new IllegalStateException("Paper is not running");
        }
        ClassLoader previous = Thread.currentThread().getContextClassLoader();
        Thread.currentThread().setContextClassLoader(loader);
        try {
            final UUID playerId = playerUuid(name, uuidText);
            String commandLine = line == null ? "" : line;
            if (commandLine.startsWith("/")) commandLine = commandLine.substring(1);
            final String asked = commandLine;
            Object future = onServerThread(() -> {
                PlayerHandle handle = commandPlayers.get(playerId.toString());
                if (handle == null) handle = createPlayer(name, playerId);
                Object commands = serverClass.getMethod("getCommands").invoke(server);
                Object dispatcher = commands.getClass().getMethod("getDispatcher")
                        .invoke(commands);
                Object nmsPlayer = handle.bukkitPlayer.getClass()
                        .getMethod("getHandle").invoke(handle.bukkitPlayer);
                Object source = nmsPlayer.getClass()
                        .getMethod("createCommandSourceStack").invoke(nmsPlayer);
                Class<?> dispatcherType = Class.forName(
                        "com.mojang.brigadier.CommandDispatcher", true, loader);
                Class<?> parseResultsType = Class.forName(
                        "com.mojang.brigadier.ParseResults", true, loader);
                Object parse = dispatcherType
                        .getMethod("parse", String.class, Object.class)
                        .invoke(dispatcher, asked, source);
                return dispatcherType
                        .getMethod("getCompletionSuggestions", parseResultsType)
                        .invoke(dispatcher, parse);
            });
            Object suggestions;
            try {
                suggestions = future.getClass()
                        .getMethod("get", long.class, TimeUnit.class)
                        .invoke(future, SUGGESTION_AWAIT_MILLIS, TimeUnit.MILLISECONDS);
            } catch (InvocationTargetException failure) {
                Throwable cause = unwrap(failure);
                if (cause instanceof TimeoutException) {
                    throw new IllegalStateException(
                            "Paper suggestion future did not complete within "
                                    + SUGGESTION_AWAIT_MILLIS + " ms");
                }
                if (cause instanceof Exception exception) throw exception;
                if (cause instanceof Error error) throw error;
                throw new IllegalStateException(cause);
            }
            List<?> list = (List<?>) suggestions.getClass()
                    .getMethod("getList").invoke(suggestions);
            List<String> values = new ArrayList<>();
            for (Object item : list) {
                Object text = item.getClass().getMethod("getText").invoke(item);
                if (!(text instanceof String value)) continue;
                if (value.isEmpty() || value.length() > MAX_SUGGESTION_CHARS) continue;
                if (values.contains(value)) continue;
                values.add(value);
                if (values.size() >= MAX_SUGGESTIONS) break;
            }
            return values.toArray(new String[0]);
        } finally {
            Thread.currentThread().setContextClassLoader(previous);
        }
    }

    private static boolean validCommandRoot(String name) {
        if (name.isEmpty() || name.length() > 64) return false;
        for (int index = 0; index < name.length(); index++) {
            char c = name.charAt(index);
            boolean ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')
                    || c == '_' || c == '-' || c == '.';
            if (!ok) return false;
        }
        return true;
    }

    /**
     * Run a task on Paper's primary thread and wait for it, as the join and
     * command paths do. The server-thread task is the only code that touches
     * Paper's command map or player list for this call.
     */
    private static <T> T onServerThread(Callable<T> body) throws Exception {
        AtomicReference<T> value = new AtomicReference<>();
        AtomicReference<Throwable> failure = new AtomicReference<>();
        CountDownLatch finished = new CountDownLatch(1);
        Runnable task = () -> {
            try {
                value.set(body.call());
            } catch (Throwable throwable) {
                failure.set(unwrap(throwable));
            } finally {
                finished.countDown();
            }
        };
        serverClass.getMethod("execute", Runnable.class).invoke(server, task);
        if (!finished.await(10, TimeUnit.SECONDS)) {
            throw new IllegalStateException("Paper did not run the task within 10 s");
        }
        Throwable thrown = failure.get();
        if (thrown != null) {
            if (thrown instanceof Exception exception) throw exception;
            if (thrown instanceof Error error) throw error;
            throw new IllegalStateException(thrown);
        }
        return value.get();
    }

    /** The bridge player UUID: the session UUID when valid, else the offline one. */
    private static UUID playerUuid(String name, String uuidText) {
        try {
            String digits = uuidText == null ? "" : uuidText.replace("-", "");
            return digits.length() == 32
                    ? new UUID(Long.parseUnsignedLong(digits.substring(0, 16), 16),
                            Long.parseUnsignedLong(digits.substring(16), 16))
                    : UUID.nameUUIDFromBytes(("OfflinePlayer:" + name)
                            .getBytes(StandardCharsets.UTF_8));
        } catch (RuntimeException invalid) {
            return UUID.nameUUIDFromBytes(("OfflinePlayer:" + name)
                    .getBytes(StandardCharsets.UTF_8));
        }
    }

    /** One real Paper player and the embedded connection that receives its chat. */
    private static final class PlayerHandle {
        final Object bukkitPlayer;
        final Object channel;

        PlayerHandle(Object bukkitPlayer, Object channel) {
            this.bukkitPlayer = bukkitPlayer;
            this.channel = channel;
        }
    }

    /**
     * Remove the player a previous +MC session left behind, if Paper still has
     * it. Paper's own remove path fires {@code PlayerQuitEvent}; the following
     * place fires a fresh {@code PlayerJoinEvent}.
     */
    private static boolean removePlayerIfPresent(UUID playerId) throws Exception {
        Object playerList = serverClass.getMethod("getPlayerList").invoke(server);
        Class<?> playerListType = Class.forName("net.minecraft.server.players.PlayerList",
                true, loader);
        Object old = playerListType.getMethod("getPlayer", UUID.class)
                .invoke(playerList, playerId);
        if (old == null) return false;
        Class<?> serverPlayerType = Class.forName("net.minecraft.server.level.ServerPlayer",
                true, loader);
        playerListType.getMethod("remove", serverPlayerType).invoke(playerList, old);
        // Drop the old handle too, so a failed rejoin cannot leave a command
        // pointed at a player Paper has already removed.
        commandPlayers.remove(playerId.toString());
        return true;
    }

    /**
     * Build and place the real {@code ServerPlayer} for one +MC identity. Must
     * run on Paper's server thread: {@code placeNewPlayer} fires
     * {@code PlayerJoinEvent} there.
     */
    private static PlayerHandle createPlayer(String name, UUID playerId) throws Exception {
        Class<?> profileType = Class.forName("com.mojang.authlib.GameProfile", true, loader);
        Object profile = profileType.getConstructor(UUID.class, String.class)
                .newInstance(playerId, name);
        Class<?> clientInfoType = Class.forName("net.minecraft.server.level.ClientInformation",
                true, loader);
        Object clientInfo = clientInfoType.getMethod("createDefault").invoke(null);
        Class<?> levelType = Class.forName("net.minecraft.server.level.ServerLevel", true,
                loader);
        Class<?> serverPlayerType = Class.forName("net.minecraft.server.level.ServerPlayer",
                true, loader);
        Object level = serverClass.getMethod("overworld").invoke(server);
        Object serverPlayer = serverPlayerType
                .getConstructor(serverClass, levelType, profileType, clientInfoType)
                .newInstance(server, level, profile, clientInfo);

        // Spawn at the first Bukkit world's spawn, the same place a real login
        // starts, so commands that read the player's location see a sane spot.
        Object bukkitWorld = ((List<?>) bukkit.getClass().getMethod("getWorlds")
                .invoke(bukkit)).get(0);
        Class<?> worldType = Class.forName("org.bukkit.World", true, loader);
        Class<?> locationType = Class.forName("org.bukkit.Location", true, loader);
        Object spawn = worldType.getMethod("getSpawnLocation").invoke(bukkitWorld);
        double x = (Double) locationType.getMethod("getX").invoke(spawn);
        double y = (Double) locationType.getMethod("getY").invoke(spawn);
        double z = (Double) locationType.getMethod("getZ").invoke(spawn);
        serverPlayerType.getMethod("setPos", double.class, double.class, double.class)
                .invoke(serverPlayer, x, y, z);

        Object bukkitPlayer = serverPlayerType.getMethod("getBukkitEntity")
                .invoke(serverPlayer);
        // +MC has already accepted the session's commands. Keep the op reach
        // the console sender had, so an unchanged plugin does not deny an
        // already-authorized command. Per-session op levels are not projected
        // yet; that is recorded as a known limit.
        bukkitPlayer.getClass().getMethod("setOp", boolean.class)
                .invoke(bukkitPlayer, true);

        // Paper's player send path requires a live ServerGamePacketListenerImpl,
        // which placeNewPlayer creates and binds to this connection itself. An
        // EmbeddedChannel is open but never bound to a socket, so every chat
        // packet the player receives lands in its outbound queue instead of on
        // a network.
        Class<?> flowType = Class.forName("net.minecraft.network.protocol.PacketFlow", true,
                loader);
        @SuppressWarnings({"unchecked", "rawtypes"})
        Object serverbound = Enum.valueOf(
                (Class<? extends Enum>) flowType.asSubclass(Enum.class), "SERVERBOUND");
        Class<?> connectionType = Class.forName("net.minecraft.network.Connection", true,
                loader);
        Object connection = connectionType.getConstructor(flowType).newInstance(serverbound);
        Class<?> channelType = Class.forName("io.netty.channel.embedded.EmbeddedChannel",
                true, loader);
        Object channel = channelType.getConstructor().newInstance();
        connectionType.getField("channel").set(connection, channel);
        connectionType.getField("address").set(connection,
                new InetSocketAddress(InetAddress.getLoopbackAddress(), 0));

        Class<?> cookieType = Class.forName(
                "net.minecraft.server.network.CommonListenerCookie", true, loader);
        Object cookie = cookieType.getMethod("createInitial", profileType, boolean.class)
                .invoke(null, profile, false);

        Object playerList = serverClass.getMethod("getPlayerList").invoke(server);
        Class<?> playerListType = Class.forName("net.minecraft.server.players.PlayerList",
                true, loader);
        playerListType.getMethod("placeNewPlayer", connectionType, serverPlayerType,
                cookieType).invoke(playerList, connection, serverPlayer, cookie);

        PlayerHandle handle = new PlayerHandle(bukkitPlayer, channel);
        commandPlayers.put(playerId.toString(), handle);
        return handle;
    }

    /**
     * Poll the embedded connection's outbound queue and turn every system-chat
     * packet into a plain-text line. Non-chat packets are discarded; the
     * channel queue is concurrent because Paper may write while this drains.
     */
    private static void drainChat(Object channel, Class<?> chatPacketType, Method content,
            Method asAdventure, Object serializer, Method serialize, List<String> messages)
            throws Exception {
        Queue<?> outbound = (Queue<?>) channel.getClass()
                .getMethod("outboundMessages").invoke(channel);
        Object packet;
        while ((packet = outbound.poll()) != null) {
            if (!chatPacketType.isInstance(packet)) continue;
            Object nmsComponent = content.invoke(packet);
            Object adventure = asAdventure.invoke(null, nmsComponent);
            Object text = serialize.invoke(serializer, adventure);
            if (messages != null && text instanceof String value) {
                addMessage(messages, value);
            }
        }
    }

    /** Unwrap reflection's InvocationTargetException to the command's cause. */
    private static Throwable unwrap(Throwable throwable) {
        Throwable cause = throwable;
        while (cause instanceof InvocationTargetException invocation
                && invocation.getCause() != null) {
            cause = invocation.getCause();
        }
        return cause;
    }

    /**
     * The native error names the exception the command executor threw. Paper
     * wraps a plugin failure in a CommandException whose own message does not
     * repeat the plugin's message, so walk the cause chain too.
     */
    private static IllegalStateException commandFailure(Throwable cause) {
        StringBuilder detail = new StringBuilder();
        Throwable current = cause;
        for (int depth = 0; current != null && depth < 6; depth++) {
            if (depth > 0) detail.append(" <- ");
            detail.append(current.getClass().getName());
            if (current.getMessage() != null) {
                detail.append(": ").append(current.getMessage());
            }
            current = current.getCause();
        }
        StackTraceElement[] trace = cause.getStackTrace();
        for (int index = 0; index < Math.min(4, trace.length); index++) {
            detail.append(" | ").append(trace[index]);
        }
        return new IllegalStateException("Paper command failed: " + detail, cause);
    }

    private static void addMessage(List<String> messages, String text) {
        if (messages == null || text == null || messages.size() >= MAX_COMMAND_LINES) return;
        String line = text.replace("\r", "");
        if (line.length() > MAX_COMMAND_LINE_CHARS) {
            line = line.substring(0, MAX_COMMAND_LINE_CHARS);
        }
        messages.add(line);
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
