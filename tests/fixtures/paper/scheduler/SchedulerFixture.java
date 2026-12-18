package plusmc.fixture;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import org.bukkit.Bukkit;
import org.bukkit.plugin.java.JavaPlugin;
import org.bukkit.scheduler.BukkitTask;

/**
 * The `bridge-scheduler` fixture (docs/PAPER_100_PLAN.md §3.3, slice 6).
 *
 * <p>It runs on the genuine Paper server inside the in-process headless boot
 * and exercises the real {@code CraftScheduler}: an immediate sync task, a
 * delayed task, a repeating task that cancels itself, an async task, and a task
 * cancelled before its delay expires. Every callback appends one line to the
 * file named by {@code plusmc.test.marker}, so the gate reads task evidence
 * from the callbacks themselves, not from a log pattern.
 *
 * <p>The plugin does nothing else: no commands, no listeners, no config, no
 * network. It is a scheduler probe, not a compatibility claim.
 */
public final class SchedulerFixture extends JavaPlugin {
    private final long enableNanos = System.nanoTime();
    private int repeatingRuns;
    private BukkitTask repeating;

    @Override
    public void onEnable() {
        record("enable:" + Thread.currentThread().getName());

        Bukkit.getScheduler().runTask(this, () -> {
            record("sync:" + Thread.currentThread().getName());
            record("tick-visible:" + Bukkit.getCurrentTick());
        });

        Bukkit.getScheduler().runTaskLater(this, () -> {
            long elapsedMs = (System.nanoTime() - enableNanos) / 1_000_000L;
            record("delayed@" + elapsedMs);
            record("tick-visible:" + Bukkit.getCurrentTick());
        }, 20L);

        repeating = Bukkit.getScheduler().runTaskTimer(this, () -> {
            repeatingRuns++;
            record("repeating:" + repeatingRuns + "@" + Thread.currentThread().getName());
            if (repeatingRuns >= 5) {
                repeating.cancel();
            }
        }, 1L, 5L);

        Bukkit.getScheduler().runTaskAsynchronously(this,
                () -> record("async:" + Thread.currentThread().getName()));

        BukkitTask cancelled = Bukkit.getScheduler().runTaskLater(this,
                () -> record("cancelled-ran"), 20L);
        cancelled.cancel();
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
}
