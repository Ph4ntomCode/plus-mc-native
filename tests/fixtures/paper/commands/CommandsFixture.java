package plusmc.fixture;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.util.Collection;
import java.util.List;
import org.bukkit.Bukkit;
import org.bukkit.command.Command;
import org.bukkit.command.CommandSender;
import org.bukkit.plugin.java.JavaPlugin;
import io.papermc.paper.command.brigadier.BasicCommand;
import io.papermc.paper.command.brigadier.CommandSourceStack;
import io.papermc.paper.command.brigadier.Commands;
import io.papermc.paper.plugin.lifecycle.event.types.LifecycleEvents;

/**
 * The `bridge-commands` fixture (docs/PAPER_100_PLAN.md §3.4, slice 7).
 *
 * <p>It runs on the genuine Paper server inside the in-process headless boot
 * and exercises three real command paths:
 *
 * <ul>
 *   <li>Paper's modern {@code JavaPlugin#registerCommand} with an alias,
 *       permission and suggestions;</li>
 *   <li>the legacy Bukkit command map, with a {@link Command} subclass and a
 *       tab completer;</li>
 *   <li>a Brigadier command registered through
 *       {@code LifecycleEvents.COMMANDS}.</li>
 * </ul>
 *
 * <p>Paper plugins cannot declare commands in {@code paper-plugin.yml}:
 * {@code JavaPlugin#getCommand} throws {@link UnsupportedOperationException}
 * with "Paper plugins do not support YAML-based command declarations". The
 * fixture therefore registers commands in Java, which is the documented path,
 * and the gate records that refusal in the evidence.
 *
 * <p>Every interesting event appends one line to the file named by
 * {@code plusmc.test.marker}. The gate reads those lines, so a passing run is
 * evidence that the callbacks actually ran, not that a log pattern appeared.
 */
public final class CommandsFixture extends JavaPlugin {
    private GreetBasic greet;

    @Override
    public void onEnable() {
        record("enable:" + Thread.currentThread().getName());

        greet = new GreetBasic();
        registerCommand("greet", List.of("hello"), greet);
        record("command:registerCommand");
        record("command-name:greet:aliases=hello:permission=fixture.greet"
                + ":usage=/greet <name>");

        // The legacy Bukkit command map is still the path many plugins use.
        // A second name avoids colliding with the Paper command above.
        Bukkit.getCommandMap().register("commandsfixture", new LegacyGreetCommand());
        record("legacy-registered:legacygreet");

        getLifecycleManager().registerEventHandler(LifecycleEvents.COMMANDS, event -> {
            event.registrar().register(Commands.literal("fixture")
                    .then(Commands.literal("brigadier")
                            .executes(context -> {
                                record("brigadier-exec:"
                                        + context.getSource().getSender().getName());
                                return 1;
                            }))
                    .build());
            record("brigadier-registered:" + Thread.currentThread().getName());
        });

        // After onEnable, the command map and the Brigadier registrar have
        // both been populated. Twenty ticks leaves room for Paper's slow
        // startup tick, which the scheduler probe measured at 5-9 s.
        Bukkit.getScheduler().runTaskLater(this, this::runProbes, 20L);
    }

    private void runProbes() {
        record("probe:" + Thread.currentThread().getName());

        Command fromMap = Bukkit.getCommandMap().getCommand("greet");
        record("lookup:" + (fromMap == null ? "missing" : fromMap.getName()));

        boolean executed = Bukkit.dispatchCommand(Bukkit.getConsoleSender(), "greet Alice");
        record("dispatch:greet:" + executed);
        boolean aliased = Bukkit.dispatchCommand(Bukkit.getConsoleSender(), "hello Bob");
        record("dispatch:alias:" + aliased);
        boolean usage = Bukkit.dispatchCommand(Bukkit.getConsoleSender(), "greet");
        record("dispatch:usage:" + usage);

        // The suggestion callback is called directly here; the legacy command
        // below proves the command map invokes a completer end to end.
        Collection<String> suggested = greet.suggest(null, new String[] {""});
        record("suggest-call:" + String.join(",", suggested));

        Command legacy = Bukkit.getCommandMap().getCommand("legacygreet");
        record("legacy-lookup:" + (legacy == null ? "missing" : legacy.getName()));
        boolean legacyExecuted = Bukkit.dispatchCommand(Bukkit.getConsoleSender(),
                "legacygreet Carol");
        record("dispatch:legacy:" + legacyExecuted);
        if (legacy != null) {
            List<String> legacySuggestions = legacy.tabComplete(
                    Bukkit.getConsoleSender(), "legacygreet", new String[] {""});
            record("legacy-suggestions:" + String.join(",", legacySuggestions));
        }

        boolean brigadier = Bukkit.dispatchCommand(Bukkit.getConsoleSender(),
                "fixture brigadier");
        record("dispatch:brigadier:" + brigadier);
        record("brigadier-in-map:"
                + (Bukkit.getCommandMap().getCommand("fixture") != null));
        record("probe-done");
    }

    @Override
    public void onDisable() {
        record("disable:" + Thread.currentThread().getName());
    }

    private static void record(String line) {
        String marker = System.getProperty("plusmc.test.marker");
        if (marker == null || marker.isBlank()) {
            throw new IllegalStateException("plusmc.test.marker is not set");
        }
        try {
            Files.writeString(Path.of(marker), line + "\n", StandardCharsets.UTF_8,
                    StandardOpenOption.CREATE, StandardOpenOption.APPEND);
        } catch (IOException failure) {
            throw new IllegalStateException("cannot append to " + marker, failure);
        }
    }

    /** Paper's modern command API: alias, permission and suggestions. */
    private static final class GreetBasic implements BasicCommand {
        @Override
        public void execute(CommandSourceStack source, String[] args) {
            CommandSender sender = source.getSender();
            record("exec:" + String.join(",", args) + ":" + sender.getName()
                    + ":greet");
            if (args.length == 0) {
                sender.sendMessage("usage: /greet <name>");
                return;
            }
            sender.sendMessage("Hello, " + args[0]);
        }

        @Override
        public Collection<String> suggest(CommandSourceStack source, String[] args) {
            record("tab:greet:" + String.join(",", args));
            if (args.length <= 1) return List.of("Alice", "Bob");
            return List.of();
        }

        @Override
        public String permission() {
            return "fixture.greet";
        }
    }

    /** The legacy Bukkit command map path, with a real tab completer. */
    private static final class LegacyGreetCommand extends Command {
        LegacyGreetCommand() {
            super("legacygreet", "Slice-7 legacy command probe", "/legacygreet <name>",
                    List.of("lhello"));
            setPermission("fixture.legacy");
        }

        @Override
        public boolean execute(CommandSender sender, String label, String[] args) {
            record("legacy-exec:" + String.join(",", args) + ":" + sender.getName()
                    + ":" + label);
            if (args.length == 0) {
                sender.sendMessage("usage: /legacygreet <name>");
                return false;
            }
            sender.sendMessage("Hello from the legacy map, " + args[0]);
            return true;
        }

        @Override
        public List<String> tabComplete(CommandSender sender, String alias, String[] args) {
            record("legacy-tab:" + alias + ":" + String.join(",", args));
            if (args.length <= 1) return List.of("Carol", "Dave");
            return List.of();
        }
    }
}
