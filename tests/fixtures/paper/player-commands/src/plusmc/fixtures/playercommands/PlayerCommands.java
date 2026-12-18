package plusmc.fixtures.playercommands;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.util.Locale;
import org.bukkit.Bukkit;
import org.bukkit.Location;
import org.bukkit.command.Command;
import org.bukkit.command.CommandExecutor;
import org.bukkit.command.CommandSender;
import org.bukkit.command.PluginCommand;
import org.bukkit.entity.Player;
import org.bukkit.plugin.java.JavaPlugin;

/**
 * The `paper-bridge-command` fixture: proves the command sender is the joining
 * +MC player, sends one reply after the command returns, and throws on demand.
 *
 * <p>Every command appends the sender's real runtime class, name, UUID and
 * world to {@code <data folder>/commands.txt}. The gate reads that file, so the
 * evidence is the plugin's own observation, not a server log line.
 */
public final class PlayerCommands extends JavaPlugin implements CommandExecutor {
    /** System property EmbeddedPaper.commands reads for the cache failure gate. */
    private static final String COMMAND_LIST_FAIL_PROPERTY =
            "plusmc.bridge.test-fail-paper-commands";

    @Override
    public void onEnable() {
        for (String name : new String[] {"plusmc-player", "plusmc-move",
                "plusmc-async", "plusmc-throw", "plusmc-command-list-test"}) {
            PluginCommand command = getCommand(name);
            if (command == null) {
                throw new IllegalStateException(name + " is missing from plugin.yml");
            }
            command.setExecutor(this);
        }
    }

    @Override
    public boolean onCommand(CommandSender sender, Command command, String label,
            String[] args) {
        switch (command.getName()) {
            case "plusmc-player":
                return reportPlayer(sender);
            case "plusmc-move":
                return movePlayer(sender, args);
            case "plusmc-async":
                return scheduleReply(sender);
            case "plusmc-throw":
                throw new IllegalStateException("plusmc fixture boom");
            case "plusmc-command-list-test":
                return toggleCommandListFailure(sender, args);
            default:
                return false;
        }
    }

    /** A command only a Player sender can reach in the +MC gate. */
    private boolean reportPlayer(CommandSender sender) {
        boolean player = sender instanceof Player;
        String uuid = player ? ((Player) sender).getUniqueId().toString() : "-";
        String world = player ? ((Player) sender).getWorld().getName() : "-";
        Location location = player ? ((Player) sender).getLocation() : null;
        String position = location == null ? "x=- y=- z=-" : String.format(Locale.ROOT,
                "x=%.2f y=%.2f z=%.2f", location.getX(), location.getY(),
                location.getZ());
        record("player sender=" + sender.getClass().getName()
                + " isPlayer=" + player + " op=" + sender.isOp()
                + " name=" + sender.getName()
                + " uuid=" + uuid + " world=" + world + " " + position);
        sender.sendMessage("plusmc fixture sees "
                + (player ? "player " : "console ") + sender.getName());
        return true;
    }

    /** Move the real Paper player so a later /home can be observed. */
    private boolean movePlayer(CommandSender sender, String[] args) {
        if (!(sender instanceof Player player) || args.length != 3) {
            sender.sendMessage("plusmc fixture move needs a player and x y z");
            return true;
        }
        double x;
        double y;
        double z;
        try {
            x = Double.parseDouble(args[0]);
            y = Double.parseDouble(args[1]);
            z = Double.parseDouble(args[2]);
        } catch (NumberFormatException invalid) {
            sender.sendMessage("plusmc fixture move needs numeric x y z");
            return true;
        }
        player.teleport(new Location(player.getWorld(), x, y, z));
        sender.sendMessage(String.format(Locale.ROOT, "moved to %.2f, %.2f, %.2f",
                x, y, z));
        return true;
    }

    /** One reply now and one from the next tick, after dispatch has returned. */
    private boolean scheduleReply(CommandSender sender) {
        sender.sendMessage("async reply scheduled");
        Bukkit.getScheduler().runTaskLater(this,
                () -> sender.sendMessage("async reply from plusmc fixture"), 2L);
        return true;
    }

    /** Arm or clear the Paper command-list refresh failure used by the cache gate. */
    private boolean toggleCommandListFailure(CommandSender sender, String[] args) {
        if (args.length != 1 || !(args[0].equals("fail") || args[0].equals("ok"))) {
            sender.sendMessage("plusmc fixture command-list test needs fail or ok");
            return true;
        }
        boolean fail = args[0].equals("fail");
        System.setProperty(COMMAND_LIST_FAIL_PROPERTY, Boolean.toString(fail));
        sender.sendMessage("plusmc fixture command-list refresh failure "
                + (fail ? "armed" : "cleared"));
        return true;
    }

    private void record(String line) {
        try {
            Path file = getDataFolder().toPath().resolve("commands.txt");
            Files.createDirectories(file.getParent());
            Files.writeString(file, line + "\n", StandardCharsets.UTF_8,
                    StandardOpenOption.CREATE, StandardOpenOption.APPEND);
        } catch (IOException failure) {
            getLogger().warning("cannot record command: " + failure);
        }
    }
}
