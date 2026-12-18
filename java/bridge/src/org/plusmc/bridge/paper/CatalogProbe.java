package org.plusmc.bridge.paper;

import net.kyori.adventure.text.Component;
import net.kyori.adventure.text.serializer.plain.PlainTextComponentSerializer;
import org.bukkit.Bukkit;
import org.bukkit.Server;
import org.bukkit.command.CommandSender;
import org.bukkit.command.PluginCommand;
import org.bukkit.event.HandlerList;
import org.bukkit.plugin.Plugin;
import org.bukkit.plugin.PluginDescriptionFile;
import org.bukkit.plugin.PluginManager;
import org.bukkit.scheduler.BukkitScheduler;

import java.io.PrintStream;
import java.net.URLEncoder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.StringJoiner;
import java.util.concurrent.TimeUnit;

/**
 * The catalog probe: what the real Bukkit API says about one unmodified plugin
 * after Paper has loaded it. This is the milestone-anchor evidence for M2 and
 * later; it never reads Paper's log to decide a result.
 *
 * <p>docs/PAPER_100_PLAN.md §4: an anchor needs a real JAR, a real load, its
 * commands and its listeners. This probe reports those facts as
 * {@code CATALOG-*} lines with URL-encoded values, plus one harmless console
 * command dispatch. Gameplay actions and a client connection are separate
 * steps; this class does not pretend to cover them.
 *
 * <p>Run it through {@code HeadlessBoot ... <probe-class> <plugin-name>}; it is
 * defined by the Paper runtime loader, so its Bukkit references resolve against
 * the genuine server classes.
 */
public final class CatalogProbe {
    private static final long CALL_TIMEOUT_SECONDS = 120;

    private CatalogProbe() {}

    public static void run(PrintStream out, String pluginName) {
        Server server = Bukkit.getServer();
        PluginManager manager = server.getPluginManager();
        Plugin plugin = manager.getPlugin(pluginName);
        boolean present = plugin != null;
        boolean enabled = present && plugin.isEnabled();
        PluginDescriptionFile description = present ? plugin.getDescription() : null;
        out.println("CATALOG-PLUGIN present=" + present + " enabled=" + enabled
                + " name=" + encode(present ? plugin.getName() : "-")
                + " version=" + encode(description != null ? description.getVersion() : "-"));
        if (!enabled) {
            String reason = present
                    ? "plugin is present but not enabled"
                    : "plugin is not loaded";
            out.println("CATALOG-DONE result=failed reason=" + encode(reason));
            out.flush();
            return;
        }

        int listeners = HandlerList.getRegisteredListeners(plugin).size();
        out.println("CATALOG-LISTENERS total=" + listeners);

        Map<String, Map<String, Object>> declared = description.getCommands();
        List<String> names = new ArrayList<>(declared.keySet());
        Collections.sort(names);
        StringJoiner listed = new StringJoiner(",");
        int limit = Math.min(names.size(), 40);
        for (int index = 0; index < limit; index++) listed.add(names.get(index));
        int registered = 0;
        for (String name : names) {
            if (server.getCommandMap().getCommand(name) != null) ++registered;
        }
        out.println("CATALOG-COMMANDS declared=" + names.size() + " registered=" + registered
                + " names=" + encode(listed.toString()));

        StringJoiner probes = new StringJoiner(",");
        for (String name : List.of("essentials", "balance", "pay")) {
            PluginCommand command = server.getPluginCommand(name);
            probes.add(name + ":" + (command != null ? "yes" : "no"));
        }
        PluginCommand essentials = server.getPluginCommand("essentials");
        String aliases = essentials == null ? "-" : String.join(",", essentials.getAliases());
        out.println("CATALOG-COMMAND-MAP probes=" + encode(probes.toString())
                + " aliases=" + encode(aliases));

        String commandOk = "false";
        String commandSender = "-";
        String commandOutput = "";
        try {
            BukkitScheduler scheduler = server.getScheduler();
            String[] result = (String[]) scheduler.callSyncMethod(plugin, () -> {
                List<Component> messages = new ArrayList<>();
                CommandSender sender = server.createCommandSender(messages::add);
                boolean ok;
                String used = "custom";
                try {
                    ok = server.dispatchCommand(sender, "essentials");
                } catch (RuntimeException failure) {
                    ok = false;
                }
                if (!ok) {
                    used = "console";
                    ok = server.dispatchCommand(server.getConsoleSender(), "essentials");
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
        out.println("CATALOG-COMMAND ok=" + commandOk + " sender=" + commandSender
                + " output=" + encode(commandOutput));
        out.println("CATALOG-DONE result=" + ("true".equals(commandOk) ? "ok" : "failed")
                + " reason=" + encode("true".equals(commandOk) ? "" : commandOutput));
        out.flush();
    }

    private static String encode(String value) {
        if (value == null) return "-";
        return URLEncoder.encode(value, StandardCharsets.UTF_8);
    }
}
