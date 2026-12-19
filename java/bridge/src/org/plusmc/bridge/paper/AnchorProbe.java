package org.plusmc.bridge.paper;

import com.destroystokyo.paper.event.server.PaperServerListPingEvent;
import com.destroystokyo.paper.network.StatusClient;
import net.kyori.adventure.text.Component;
import net.kyori.adventure.text.serializer.plain.PlainTextComponentSerializer;
import org.bukkit.Bukkit;
import org.bukkit.Server;
import org.bukkit.command.CommandSender;
import org.bukkit.event.HandlerList;
import org.bukkit.plugin.Plugin;
import org.bukkit.plugin.PluginManager;
import org.bukkit.plugin.RegisteredListener;
import org.bukkit.scheduler.BukkitScheduler;

import java.io.PrintStream;
import java.lang.reflect.Proxy;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.URLEncoder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.TimeUnit;

/**
 * The M1 anchor probe: asks the real Paper API what happened to a real plugin.
 *
 * <p>docs/PAPER_100_PLAN.md §4 says an anchor passes only when the unmodified
 * JAR enables, registers its listener, answers its own command and receives the
 * event the engine fires. This class runs after Paper is ready, on the server
 * thread through {@link BukkitScheduler#callSyncMethod}, and prints one
 * machine-readable {@code ANCHOR-*} line per claim. It never infers a pass from
 * a log line: every field comes from the Bukkit API.
 *
 * <p>The class is loaded by the Paper runtime loader, not the host loader, so
 * its Bukkit/Paper references resolve against the genuine server classes.
 *
 * <p>Fields are {@code key=value} with values URL-encoded ({@code +} for a
 * space, {@code %XX} for the rest), so a command message can never break the
 * line protocol.
 */
public final class AnchorProbe {
    private static final String SENTINEL = "SENTINEL-MOTD-plusmc";
    private static final long CALL_TIMEOUT_SECONDS = 90;

    private AnchorProbe() {}

    public static void run(PrintStream out, String pluginName) {
        Server server = Bukkit.getServer();
        PluginManager manager = server.getPluginManager();
        Plugin plugin = manager.getPlugin(pluginName);
        boolean present = plugin != null;
        boolean enabled = present && plugin.isEnabled();
        out.println("ANCHOR-PLUGIN present=" + present + " enabled=" + enabled
                + " name=" + encode(present ? plugin.getName() : "-")
                + " version=" + encode(present
                        ? plugin.getDescription().getVersion() : "-"));
        if (!enabled) {
            out.println("ANCHOR-DONE result=failed reason="
                    + encode(present ? "plugin is not enabled" : "plugin is not loaded"));
            out.flush();
            return;
        }

        int totalListeners = HandlerList.getRegisteredListeners(plugin).size();
        int pingListeners = 0;
        for (RegisteredListener listener
                : PaperServerListPingEvent.getHandlerList().getRegisteredListeners()) {
            if (listener.getPlugin() == plugin) ++pingListeners;
        }
        out.println("ANCHOR-LISTENERS total=" + totalListeners + " ping=" + pingListeners);

        BukkitScheduler scheduler = server.getScheduler();
        String commandOk = "false";
        String commandSender = "-";
        String commandOutput = "";
        try {
            String[] result = (String[]) scheduler.callSyncMethod(plugin, () -> {
                List<Component> messages = new ArrayList<>();
                CommandSender sender = server.createCommandSender(messages::add);
                boolean ok;
                String used = "custom";
                try {
                    ok = server.dispatchCommand(sender, "minimotd");
                } catch (RuntimeException failure) {
                    ok = false;
                }
                if (!ok) {
                    used = "console";
                    ok = server.dispatchCommand(server.getConsoleSender(), "minimotd");
                }
                StringBuilder text = new StringBuilder();
                for (Component message : messages) {
                    if (text.length() > 0) text.append('|');
                    text.append(PlainTextComponentSerializer.plainText().serialize(message));
                }
                return new String[] {String.valueOf(ok), used, text.toString()};
            }).get(CALL_TIMEOUT_SECONDS, TimeUnit.SECONDS);
            commandOk = result[0];
            commandSender = result[1];
            commandOutput = result[2];
        } catch (Exception failure) {
            commandOutput = "probe failed: " + failure;
        }
        out.println("ANCHOR-COMMAND ok=" + commandOk + " sender=" + commandSender
                + " output=" + encode(commandOutput));

        String eventName = "-";
        String before = "";
        String after = "";
        boolean fired = false;
        try {
            eventName = PaperServerListPingEvent.class.getName();
            StatusClient client = (StatusClient) Proxy.newProxyInstance(
                    AnchorProbe.class.getClassLoader(),
                    new Class<?>[] {StatusClient.class},
                    (proxy, method, args) -> {
                        switch (method.getName()) {
                            case "getSocketAddress":
                                return new InetSocketAddress(
                                        InetAddress.getLoopbackAddress(), 12345);
                            case "getClientAddress":
                                return InetAddress.getLoopbackAddress();
                            case "getProtocolVersion":
                                return 770;
                            case "isLegacy":
                                return false;
                            case "toString":
                                return "plusmc-anchor-probe";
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
            Component initial = Component.text(SENTINEL);
            PaperServerListPingEvent event = new PaperServerListPingEvent(
                    client, initial, 0, 20, "26.3", 770, null);
            event.setMotd(SENTINEL);
            before = event.getMotd();
            // Paper rejects a synchronous call of this event: its own ping path
            // fires it from the Netty thread. The probe is not the server
            // thread, so this is the same asynchronous context Paper requires.
            manager.callEvent(event);
            after = event.getMotd();
            fired = true;
        } catch (Exception failure) {
            after = "probe failed: " + failure;
        }
        boolean changed = fired && after != null && !after.equals(SENTINEL)
                && !after.equals(before);
        out.println("ANCHOR-PING event=" + encode(eventName) + " fired=" + fired
                + " changed=" + changed + " before=" + encode(before)
                + " after=" + encode(after));
        out.println("ANCHOR-DONE result=" + (changed ? "ok" : "failed"));
        out.flush();
    }

    private static String encode(String value) {
        if (value == null) return "-";
        return URLEncoder.encode(value, StandardCharsets.UTF_8);
    }
}
