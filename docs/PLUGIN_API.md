# The native plugin API (Phase 6, slice 1)

`docs/PLAN.md` §9.2 puts the native C++ plugin API first in the plugin strategy:
a stable, versioned **C ABI** with a C++ header wrapper, so a plugin binary is
compiled once and keeps loading across engine builds that share the ABI. This is
the first working slice of it: the ABI, the loader, an event bus, commands, a
tick scheduler and read-only player/world accessors, one checked-in example
plugin, and a wire test that drives all of it over the real protocol.

What is here:

| Piece | File |
| --- | --- |
| The whole plugin-facing ABI | `src/pluginapi/plugin.h` |
| Discovery, loading, dispatch | `src/pluginapi/plugin_host.{h,cpp}` |
| The example plugin + manifest | `examples/greeter/` |
| The end-to-end pin | `tests/plugin_test.py` (ctest `plugin-load`) |
| The example module target | `CMakeLists.txt`'s `plusmc-plugin-greeter` |

## Running a server with plugins

```sh
cmake --build build -j                       # builds plusmc and the example module
build/src/plusmc --offline-mode --data data/vanilla --plugins examples/greeter
```

`--plugins <dir>` loads **every immediate subdirectory of `<dir>` that holds a
`+mc-plugin.toml`** (or `<dir>` itself when it is one plugin, which is what the
command above points at). A path that is not a directory is an error: the server
logs it and exits 1, and `--validate-config` reports it as `config: error` —
running with none of the plugins an operator expects is worse than not starting.
A single plugin that fails to load is different: it is logged, counted in the
startup summary, and skipped, because one broken plugin must not take a server
down.

The startup log names the trade:

```
plugins: loaded greeter 1.0.0 (2 commands, 2 listeners) from .../greeter.dylib
plugins: enabled greeter
plugins: 1 loaded, 0 failed from examples/greeter
```

## The manifest: `+mc-plugin.toml`

The host reads a deliberately tiny TOML subset — `key = value`, `#` comments,
unknown keys ignored — so the manifest needs no parser dependency. Required:
`name`, `version`, `library`. Optional: `entry` (default `pmc_plugin_entry`),
`api` (default 1), `author`, `description`.

```toml
name = "greeter"
version = "1.0.0"
api = 1
library = "greeter"          # resolved in this directory, with .dylib/.so added
entry = "pmc_plugin_entry"
```

`library` is the file's base name; the host tries the name as given and then the
platform suffix (`.dylib` on macOS, `.so` on Linux). `name` must equal the name
in the plugin's own descriptor, and `api` must equal the host's ABI version —
both are checked with a line that names the two values, so a mismatch is a log
line, not a mystery.

## The lifecycle

A plugin exports one symbol:

```cpp
extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void);
```

The descriptor carries the name/version/author/description and four optional
callbacks, called in this order:

1. `on_load(api, &plugin_data)` — the only place registrations are accepted
   (listeners, commands, tasks). A non-zero return refuses the plugin; the host
   logs it and unloads the library.
2. `on_enable(plugin_data)` — after **every** plugin in the directory has
   loaded, so a plugin may rely on its peers existing (never on their order).
3. `PMC_EVENT_SERVER_START` is fired when the listener is up.
4. ... the server runs: events, commands and scheduled tasks ...
5. `PMC_EVENT_SERVER_STOP` on shutdown, before anything is disabled.
6. `on_disable(plugin_data)`, then `on_unload(plugin_data)`, in **reverse load
   order**, then the library is closed.

Plugins load before the listener opens, so no client can join a process whose
chat filter or command surface is not there yet. Unloading drops the plugin's
listeners, commands and scheduled tasks wholesale.

## The host table (`pmc_host_api`)

Every function is safe to call from any handler. `struct_size` is the
forward-compatibility rule: a plugin sets `sizeof(pmc_host_api)` in its
descriptor and only reads fields it knows; a host with a larger table stays
compatible with it, and the host only reads the descriptor bytes an older plugin
actually has.

- `log(host, level, message)` — one line to the server log, prefixed with the
  plugin's name.
- `on(host, event_type, fn, data)` — subscribe; registration is accepted only
  inside a lifecycle callback, `0` on success, `-1` otherwise.
- `command(host, name, usage, fn, data)` — register by bare name. **Built-in
  commands keep precedence**: the session path only offers plugins the lines no
  built-in accepted, so a plugin cannot shadow `/tp` or `/time`.
- `reply(host, reply, message)` — answer whoever an event or command came from;
  `reply` may be null (tick/scheduler context) and the message is copied.
- `schedule(host, delay_ticks, repeat_ticks, fn, data)` /
  `cancel(host, task_id)` — the tick scheduler. A delay of 0 runs on the next
  pump; `repeat_ticks > 0` reschedules after each run. A task that falls behind
  runs once and reschedules from that moment rather than storming.
- `tick_count(host)`, `server_version(host)` — the engine's tick counter and
  version string.

### Read-only accessors (slice 2, appended to the table)

These are the first engine *queries*. Every answer is a **copy**, never a live
handle, so a plugin can hold it across a callback boundary without racing a
player leaving or a column unloading. All are safe from any handler thread.

- `player_get(host, name, pmc_player*)` — a snapshot of a player currently in
  play, by case-insensitive name: position, yaw/pitch, gamemode, health and
  entity id. Set `struct_size` before the call and check the return: `0` on
  success, `-1` when nobody of that name is connected. The fields live in
  `pmc_player`, so a plugin written against an older ABI that lacks the function
  pointer can test for null.
- `world_block(host, x, y, z, out, capacity)` — the canonical state name at a
  world position, properties included in the disk's sorted form
  (`minecraft:oak_stairs[facing=east,half=bottom]`). `0` on success, `-1` when
  the server has no world, `-2` when the buffer cannot hold the whole name.
  The read goes through the world's own load path, like vanilla's
  `Level.getBlockState`: a column that is not resident may be read from disk
  or generated. That is what makes a read of the spawn answer grass instead of
  the air an unmaterialised generated column would; it also means a position
  read belongs in a command or an event, not in a per-tick loop.
- `world_biome(host, x, y, z, out, capacity)` — the biome's registry name at a
  position, with the same return values.

The example uses all three in `/whereami`: it reports the sender (or a named
player), the block at their feet and the biome there. `tests/plugin_test.py`
asserts the filled snapshot, the by-name lookup agreeing with the sender, and
the unknown-player answer.

Events today (the set is additive; a plugin must ignore types it does not know):

| Event | Cancelable | Player/message | Fired |
| --- | --- | --- | --- |
| `PMC_EVENT_SERVER_START` / `PMC_EVENT_SERVER_STOP` | no | — | once, around the listener's life |
| `PMC_EVENT_TICK` | no | `tick` | once per tick-loop pass |
| `PMC_EVENT_PLAYER_CHAT` | **yes** | sender + raw text | after the slash-command path, before the broadcast |

Cancelling `PMC_EVENT_PLAYER_CHAT` drops the broadcast (and the relay log line)
for everyone; the plugin can still answer the sender through the reply handle.
A slash command never reaches the chat event — it is a command.

## Threading and safety

This is the part a plugin cannot discover by itself, so it is stated in the
header too:

- `on_load`/`on_enable` run once, on the thread that started the server, before
  the first event.
- `PMC_EVENT_TICK` and scheduler callbacks run on the tick loop thread.
- `PMC_EVENT_PLAYER_CHAT` and command callbacks run on the **session thread**
  that owns the player's connection. Two players mean two threads: handlers for
  different players may run concurrently, and a handler must be quick (that
  thread is also the connection's reader).
- `on_disable`/`on_unload` run on the main thread after the tick loop stops.
- The host serialises its registries, so the host API may be called from any of
  those threads; a plugin's own state needs its own locking where two session
  threads can reach it.
- An exception escaping a callback is caught, logged with the plugin's name, and
  contained — a bug, not a crash.

Native plugins are trusted code, the server owner's choice — exactly like every
native game extension. The untrusted path in the roadmap is the WASM host
(`docs/PLAN.md` §9.5), not this one.

## Building a plugin

A plugin is a shared module that links nothing from the engine. The example's
whole build surface is:

```cmake
add_library(my-plugin MODULE my_plugin.cpp)
set_target_properties(my-plugin PROPERTIES PREFIX "" OUTPUT_NAME "my-plugin")
target_include_directories(my-plugin PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
```

The example (`examples/greeter/greeter.cpp`, ~220 lines) shows the whole shape:
it registers a chat listener that replies and cancels, `/greet` and `/whereami`
commands (the second exercising the accessors), a server-start logger, and a
20-tick repeating heartbeat. `tests/plugin_test.py` drives it over the wire and
asserts each of those, plus the ABI-mismatch arm and the bad-`--plugins`-path
arm.

## What this slice does not have (the honest list)

- **No writes and no entity/inventory accessors yet.** A plugin can read a
  player's snapshot and a position's block and biome; it cannot place a block,
  touch an inventory, or list the entities in the world. Writes need the
  engine's own update path (broadcast, physics, light) to stay authoritative,
  which is the next slice rather than a callback that pokes a column.
- **No permissions and no config.** The `permission` field is reserved; a plugin
  registers a command and gets every line that reaches it. Config files
  (`+mc-plugin.toml` is the host's, not the plugin's) are the plugin's own
  business for now.
- **No unload-at-runtime and no hot reload.** A plugin is loaded at boot and
  unloaded at shutdown. `dlclose` after a live session is deliberately out of
  scope until the accessors exist to make it safe.
- **The plugin data directory and manifest dependencies** (load ordering between
  plugins) are planned, not built: `on_enable` exists so the directory can later
  become a topological order without plugins having to change.
- **No version-independent ABI promise yet.** ABI 1 is the shape; the stability
  policy (`docs/PLAN.md` §9.2) becomes a promise when a second engine version
  can actually load a first-version plugin.
