package plusmc.fixtures.asynccommands;

import com.mojang.brigadier.arguments.StringArgumentType;
import com.mojang.brigadier.suggestion.SuggestionsBuilder;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.util.Locale;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.atomic.AtomicBoolean;
import io.papermc.paper.command.brigadier.Commands;
import io.papermc.paper.plugin.lifecycle.event.types.LifecycleEvents;
import org.bukkit.Bukkit;
import org.bukkit.plugin.java.JavaPlugin;

/**
 * The `paper-bridge-command` suggestion fixture.
 *
 * <p>Registers a Paper Brigadier root whose argument suggester completes on
 * another thread after 150 ms, plus a slow root whose future completes after
 * 8 s (longer than the bridge's 1.5 s await bound). The old
 * CommandMap.tabComplete bridge returned synchronously and dropped the async
 * list; the dispatcher path must await the suggestion future and return both
 * values. The slow root must time out to empty suggestions without stopping
 * Paper's server thread. A per-tick heartbeat file records timestamps only
 * while the slow suggester is being observed, so the gate can see Paper kept
 * ticking during that wait without disk writes for the whole run.
 */
public final class AsyncCommands extends JavaPlugin {
    public static final long SUGGESTION_DELAY_MS = 150L;
    public static final long SLOW_SUGGESTION_DELAY_MS = 8000L;
    private final AtomicBoolean slowObserving = new AtomicBoolean();

    @Override
    public void onEnable() {
        Path heartbeat = getDataFolder().toPath().resolve("heartbeat.txt");
        try {
            Files.createDirectories(heartbeat.getParent());
        } catch (IOException failure) {
            throw new IllegalStateException(
                    "cannot create the AsyncCommands heartbeat directory", failure);
        }
        Bukkit.getScheduler().runTaskTimer(this, () -> {
            if (!slowObserving.get()) return;
            try {
                Files.writeString(heartbeat, System.currentTimeMillis() + "\n",
                        StandardCharsets.UTF_8, StandardOpenOption.CREATE,
                        StandardOpenOption.APPEND);
            } catch (IOException ignored) {
                // The gate reads this file; a missing tick fails the gate.
            }
        }, 1L, 1L);
        getLifecycleManager().registerEventHandler(LifecycleEvents.COMMANDS, event -> {
            event.registrar().register(Commands.literal("plusmc-async-tab")
                    .then(Commands.argument("value", StringArgumentType.word())
                            .suggests((context, builder) -> CompletableFuture.supplyAsync(() -> {
                                try {
                                    Thread.sleep(SUGGESTION_DELAY_MS);
                                } catch (InterruptedException interrupted) {
                                    Thread.currentThread().interrupt();
                                }
                                String input = builder.getInput();
                                int space = input.indexOf(' ');
                                int argumentStart = space < 0 ? 0 : space + 1;
                                String remaining = input.substring(argumentStart)
                                        .toLowerCase(Locale.ROOT);
                                SuggestionsBuilder fixed = builder.createOffset(argumentStart);
                                if ("async-alpha".startsWith(remaining)) {
                                    fixed.suggest("async-alpha");
                                }
                                if ("async-beta".startsWith(remaining)) {
                                    fixed.suggest("async-beta");
                                }
                                return fixed.build();
                            }))
                            .executes(context -> 1))
                    .build());
            event.registrar().register(Commands.literal("plusmc-slow-tab")
                    .then(Commands.argument("value", StringArgumentType.word())
                            .suggests((context, builder) -> {
                                slowObserving.set(true);
                                return CompletableFuture.supplyAsync(() -> {
                                    try {
                                        Thread.sleep(SLOW_SUGGESTION_DELAY_MS);
                                    } catch (InterruptedException interrupted) {
                                        Thread.currentThread().interrupt();
                                    }
                                    slowObserving.set(false);
                                    String input = builder.getInput();
                                    int space = input.indexOf(' ');
                                    int argumentStart = space < 0 ? 0 : space + 1;
                                    SuggestionsBuilder fixed = builder.createOffset(argumentStart);
                                    fixed.suggest("slow-alpha");
                                    return fixed.build();
                                }, task -> {
                                    Thread thread = new Thread(task, "plusmc-slow-suggester");
                                    thread.setDaemon(true);
                                    thread.start();
                                });
                            })
                            .executes(context -> 1))
                    .build());
        });
    }
}
