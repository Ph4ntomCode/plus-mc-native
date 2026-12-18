package plusmc.fixtures.joinobserver;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.util.UUID;
import org.bukkit.event.EventHandler;
import org.bukkit.event.EventPriority;
import org.bukkit.event.Listener;
import org.bukkit.event.player.PlayerJoinEvent;
import org.bukkit.event.player.PlayerQuitEvent;
import org.bukkit.plugin.java.JavaPlugin;

/**
 * A tiny Bukkit plugin that writes one line per real join to
 * {@code <data folder>/joins.txt} and one line per real quit to
 * {@code <data folder>/quits.txt}: name, UUID, world, the online count the
 * server reports from inside the event and the player's runtime class. One
 * tick after a quit it writes {@code quits-after.txt} with the online count and
 * player lookup after Paper finishes removing the player, so the bridge join
 * gate can prove there is no ghost player. The {@code paper-listener-join} and
 * {@code paper-bridge-join} gates read those files; they are the plugin's own
 * observation, not a server log line.
 *
 * <p>It exists because MiniMOTD has no join or quit listener. The gates load
 * MiniMOTD unchanged as the anchor and this fixture beside it to prove that
 * Paper's join and quit events reach a plugin, both through Paper's own
 * listener and through the +MC bridge.
 */
public final class JoinObserver extends JavaPlugin implements Listener {
    @Override
    public void onEnable() {
        getServer().getPluginManager().registerEvents(this, this);
        getLogger().info("JoinObserver is watching for PlayerJoinEvent and PlayerQuitEvent");
    }

    @EventHandler(priority = EventPriority.MONITOR)
    public void onJoin(PlayerJoinEvent event) {
        record("joins.txt", event.getPlayer(), "join");
    }

    @EventHandler(priority = EventPriority.MONITOR)
    public void onQuit(PlayerQuitEvent event) {
        record("quits.txt", event.getPlayer(), "quit");
        final String name = event.getPlayer().getName();
        final UUID playerId = event.getPlayer().getUniqueId();
        final String runtime = event.getPlayer().getClass().getName();
        try {
            getServer().getScheduler().runTaskLater(this,
                    () -> recordOnlineAfterQuit(name, playerId, runtime), 1L);
        } catch (RuntimeException ignored) {
            // Shutdown can fire quit events after the scheduler stops.
        }
    }

    private void recordOnlineAfterQuit(String name, UUID playerId, String runtime) {
        Path file = getDataFolder().toPath().resolve("quits-after.txt");
        String line = name + " " + playerId
                + " online=" + getServer().getOnlinePlayers().size()
                + " player=" + (getServer().getPlayer(playerId) != null)
                + " class=" + runtime
                + "\n";
        write(file, line, "quit-after");
    }

    private void record(String fileName, org.bukkit.entity.Player player, String event) {
        Path file = getDataFolder().toPath().resolve(fileName);
        String line = player.getName()
                + " " + player.getUniqueId()
                + " " + player.getWorld().getName()
                + " online=" + getServer().getOnlinePlayers().size()
                + " class=" + player.getClass().getName()
                + "\n";
        write(file, line, event);
    }

    private void write(Path file, String line, String event) {
        try {
            Files.createDirectories(file.getParent());
            Files.writeString(file, line, StandardCharsets.UTF_8,
                    StandardOpenOption.CREATE, StandardOpenOption.APPEND);
        } catch (IOException exception) {
            getLogger().warning("cannot record " + event + ": " + exception);
        }
    }
}
