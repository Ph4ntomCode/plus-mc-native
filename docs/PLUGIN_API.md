# The native plugin API (Phase 6, slices 1-21)

`docs/PLAN.md` §9.2 puts the native C++ plugin API first in the plugin strategy:
a stable, versioned **C ABI** with a C++ header wrapper, so a plugin binary is
compiled once and keeps loading across engine builds that share the ABI. This is
the working surface so far: the ABI, the loader, an event bus, commands, a tick
scheduler, player join/leave events, read-only player/world accessors, an
authoritative block writer, an entity listing and a by-id lookup that carry
position, motion and facing, player-inventory accessors, entity writes
(despawn, damage and teleport), player lifecycle events, cancelable block and
item-use events, manifest dependency ordering, a private data directory and a
flat config file per plugin, an off-thread async worker, operator levels on
commands, runtime unload and hot reload, and a frozen, machine-checked ABI
baseline, one checked-in example plugin, and a wire test that drives all of it
over the real protocol.

What is here:

| Piece | File |
| --- | --- |
| The whole plugin-facing ABI | `src/pluginapi/plugin.h` |
| The frozen ABI 1 layout | `src/pluginapi/abi-v1.json` |
| The ABI gate and its negative tests | `tools/check_plugin_abi.py`, `tests/plugin_abi_test.py` |
| Discovery, loading, dispatch | `src/pluginapi/plugin_host.{h,cpp}` |
| The example plugin + manifest | `examples/greeter/` |
| The end-to-end pin | `tests/plugin_test.py` (ctest `plugin-load`) |
| The example module target | `CMakeLists.txt`'s `plusmc-plugin-greeter` |
| The pre-velocity ABI fixture (player and entity) | `tests/fixtures/old_player_plugin.cpp` |
| The original-host-table fixture | `tests/fixtures/old_host_plugin.cpp` |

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
plugins: loaded greeter 1.13.0 (25 commands, 9 listeners) from .../greeter.dylib
plugins: enabled greeter
plugins: [greeter] data dir: .../greeter/data
plugins: [greeter] config: greeting=(default) heartbeat_ticks=20 debug=0
plugins: 1 loaded, 0 failed from examples/greeter
```

## The manifest: `+mc-plugin.toml`

The host reads a deliberately tiny TOML subset — `key = value`, `#` comments,
`depends = ["a", "b"]` (the only array), unknown keys ignored — so the manifest
needs no parser dependency. Required: `name`, `version`, `library`. Optional:
`entry` (default `pmc_plugin_entry`), `api` (default 1), `author`,
`description`, `depends` (default no dependencies).

```toml
name = "greeter"
version = "1.13.0"
api = 1
library = "greeter"          # resolved in this directory, with .dylib/.so/.dll added
entry = "pmc_plugin_entry"
# depends = ["other-plugin"]
```

`library` is the file's base name; the host tries the name as given and then the
platform suffix (`.dylib` on macOS, `.so` on Linux, `.dll` on Windows). On
Windows it opens the module with `LoadLibraryExW` and the plugin's own directory
on the dependency search path, so a plugin that ships a sibling DLL resolves it
next to itself. `name` must equal the name
in the plugin's own descriptor, and `api` must equal the host's ABI version —
both are checked with a line that names the two values, so a mismatch is a log
line, not a mystery.

## Dependencies and the data directory

`depends` names other plugins, not versions: an entry must be another manifest
in the same `--plugins` tree, or one an earlier load call already brought in.
The host parses every manifest first and computes a topological order, so a
dependency's `on_load` and `on_enable` both run before its dependent's, and
shutdown disables the dependent first. A missing dependency, a dependency that
failed to load, or a dependency cycle refuses only the plugins that need it; it
is counted in the startup summary, logged with the name that could not be
satisfied, and the server still starts. A cycle is printed as the path that
closes it (`a -> b -> a`). There are no version constraints yet.

Each plugin also gets a private directory: `<plugin directory>/data`, made
absolute by the host and created before `on_load` runs. `data_dir(host)` returns
it; the string belongs to the host and is valid until the plugin is unloaded, so
a plugin that needs it later copies it. Keep settings and saved state there
rather than beside the module, so reinstalling the module does not overwrite
them. A plugin whose directory cannot be created is refused rather than handed
a path it cannot use.

## Plugin config (`config.toml`)

Before `on_load`, the host reads `<data_dir>/config.toml` when it exists. It is
the same deliberately small syntax as the manifest: one `key = value` per line,
`#` comments, quoted strings, integers and `true`/`false`. There are no
sections, arrays or nested keys. A missing file is an empty config; a malformed
line, an empty value or a duplicate key logs the file and line and refuses the
plugin (the server still starts, with that plugin counted as failed).

```toml
greeting = "Welcome to the server!"
heartbeat_ticks = 20
debug = true
```

`config_string(host, key)` answers a string value or NULL; `config_int(host,
key, fallback)` and `config_bool(host, key, fallback)` answer the typed value or
the fallback when the key is absent or has a different type. Keys are
case-sensitive. The appended `config_set_string` / `config_set_int` /
`config_set_bool` writers update the live value and rewrite the file atomically
(see "Config writes" below); without them the file is read at load and a change
made while the server runs is picked up on the next start.

## Async work

`schedule_async(host, fn, data)` queues a one-shot callback on the host's single
worker thread and returns an id. It is the path for blocking work — file,
database and network I/O — that must not run on a tick or a session thread. The
callback may call any host function, but it has no player reply handle and must
lock any plugin state that session handlers also touch. `cancel` drops a queued
task; a task already running cannot be interrupted. Unload drains the queue and
waits for the running callback before `on_disable`, then closes the module, so a
plugin is never unloaded underneath its own async code. There is one workerand the queue is FIFO; a long task delays the tasks behind it.

## Command permissions

`command_level` registers a command with a minimum operator level (0..4), and
`player_op_level` answers a name's level from the same ops.json the engine uses.
The host checks the level on the session thread before the handler: an operator
below it gets a permission line and the command does not run. This refines the
engine's existing command gate rather than replacing it — when `ops.json` is
non-empty every command is still operator-only, and the plugin levels decide
which operators may run a given plugin command. A listed operator with no
`level` in the file uses `op-permission-level` from `server.properties`.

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
   loaded, in dependency order, so a plugin may rely on the plugins it names in
   `depends` already being enabled (never on the order of unrelated peers).
3. `PMC_EVENT_SERVER_START` is fired when the listener is up.
4. ... the server runs: events, commands and scheduled tasks ...
5. `PMC_EVENT_SERVER_STOP` on shutdown, before anything is disabled.
6. `on_disable(plugin_data)`, then `on_unload(plugin_data)`, in **reverse
   dependency order** (a dependent before the plugin it depends on), then the
   library is closed.

Plugins load before the listener opens, so no client can join a process whose
chat filter or command surface is not there yet. Unloading drops the plugin's
listeners, commands and scheduled tasks wholesale. A loaded plugin can also be
disabled and unloaded while the server runs, or replaced by a hot reload; both
follow the same steps (see "Runtime unload and hot reload" below).

## The host table (`pmc_host_api`)

Every function is safe to call from any handler. `struct_size` is the
forward-compatibility rule: a plugin sets `sizeof(pmc_host_api)` in its
descriptor and only reads fields it knows; a host with a larger table stays
compatible with it, and the host only reads the descriptor bytes an older plugin
actually has. `tests/fixtures/old_host_plugin.cpp` is the reverse pin: it
declares the original table (through `server_version`), checks the host's
advertised size before touching a field, and then logs, registers and answers a
command using that prefix alone.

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
- `data_dir(host)` — the absolute path of this plugin's private directory
  (`<plugin directory>/data`), created before `on_load`. The string is owned by
  the host and valid until unload; NULL outside a plugin callback.
- `config_string(host, key)`, `config_int(host, key, fallback)` and
  `config_bool(host, key, fallback)` — typed reads of `<data_dir>/config.toml`,
  loaded before `on_load`. The appended `config_set_string` / `config_set_int`
  / `config_set_bool` write one value and persist the whole file; see "Config
  writes" below.
- `schedule_async(host, fn, data)` — queue one callback on the host's worker
  thread; returns an id usable with `cancel`, or 0 while unloading. See "Async
  work" above.
- `command_level(host, name, usage, op_level, fn, data)` — register a command
  that needs operator level 0..4; `command` is the level-0 form. The host refuses
  a caller below the level before the handler runs. `player_op_level(host,
  name)` answers the caller's level, or -1 when unlisted. See "Command
  permissions" below.

### Read accessors (slice 2, appended to the table)

These are the first engine *queries*. Every answer is a **copy**, never a live
handle, so a plugin can hold it across a callback boundary without racing a
player leaving or a column unloading. All are safe from any handler thread.

- `player_get(host, name, pmc_player*)` — a snapshot of a player currently in
  play, by case-insensitive name: position, observed velocity, yaw/pitch,
  gamemode, health and entity id. Set `struct_size` before the call and check
  the return: `0` on success, `-1` when nobody of that name is connected or the
  declared struct is smaller than the original `pmc_player` (through
  `entity_id`, trailing padding included).
  `vx/vy/vz` are appended after those fields with the same meaning they have in
  `pmc_entity` (blocks per tick, 0 until the second position packet and after a
  teleport). A plugin built against the older header keeps its shorter struct
  and the host does not write past it; a larger caller gets every field this
  host knows. On return `struct_size` is the number of bytes the host filled,
  not the caller's declaration, so a newer caller sees an older host as a
  smaller value and leaves the bytes past it alone.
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
player), their position and observed velocity, the block at their feet and the
biome there. `tests/plugin_test.py` asserts the filled snapshot, the by-name
lookup agreeing with the sender, the unknown-player answer, the velocity
`player_get` returns after a tracked move agreeing with `entity_get`, a
diagonal move reaching all three components, and a plugin teleport reporting
zero. The test also loads a fixture module
(`tests/fixtures/old_player_plugin.cpp`) that declares the pre-velocity
`pmc_player` and `pmc_entity` and calls `player_get` and `entity_get` with
those shorter sizes: the host fills each prefix and leaves every byte where
`vx/vy/vz` now start untouched. Two more calls pass structs that stop before
the pre-velocity prefix; `player_get` returns `-1` and `entity_get`
`PMC_ENTITY_INVALID`, both without writing to the caller's struct. The reverse
case is pinned too: a caller built against a newer header declares a larger
snapshot, and the host fills its own size, reports that count in `struct_size`,
and leaves the extension bytes alone. The visitor path is pinned as well:
every host-owned `pmc_entity` handed to an `entities` callback reports the
host's `sizeof(pmc_entity)`.

### World writes (slice 3, appended to the table)

- `world_set_block(host, x, y, z, state)` — writes a block through **the
  engine's own block-change path**, the one `/setblock` uses in its default
  replace mode: the world state, every client holding the chunk, the neighbour
  fan-out (leaves and fluids), the redstone graph and a new fire's scheduled
  clock all see it. It is not a column handle a plugin can keep; the call is
  synchronous and the engine serialises the write. The command's `destroy` drop
  and `keep` gate are policy, not the write path: a plugin that wants either
  reads the old block with `world_block` first. `state` is a canonical name in the form
  `world_block` returns, with or without the `minecraft:` namespace, and
  omitted properties keep the block's default. A name or property the registry
  does not know is rejected (`PMC_BLOCK_UNKNOWN_STATE`), not silently ignored.
  Returns `PMC_BLOCK_OK` (0) or one of `PMC_BLOCK_NO_WORLD` (-1),
  `PMC_BLOCK_OUT_OF_RANGE` (-2), `PMC_BLOCK_UNKNOWN_STATE` (-3) and
  `PMC_BLOCK_WRITE_FAILED` (-4).

The example uses it in `/pillar [height]`: it reads the sender's snapshot and
writes `height` stone blocks upward from their feet, then answers with the
position. `tests/plugin_test.py` asserts the reply, both `block_update` packets
and a following `/whereami` that reads the new state back through
`world_block`.

### Entity listing (slice 4, appended to the table)

- `entities(host, fn, data)` — visits every entity currently in the world, once
each: players, mobs, dropped items, experience orbs, primed TNT, arrows and
thrown items, thrown potions and the area-effect clouds they leave. Each visit
carries a `pmc_entity` **snapshot** (id, type id, registry type name, display
name, position, health, age, delta movement and look angles); the pointer is
valid only during the callback, so a plugin copies what it needs. The host
holds no lock while the visitor runs, so the callback may call any host
function, including a write. Returns the number of entities visited, or `-1`
when the server has no world.

The listing is assembled one registry at a time (each lock taken and released
before the next), so it is coherent per registry rather than across all of them:
a mob and an item can be read a moment apart, the same way two `player_get`
calls can see two positions. Entries already flagged for removal are skipped. A
visitor checks `struct_size` before reading fields appended after the ones its
host's header knows. Velocity is in blocks per tick and facing in degrees. What
a kind tracks is what it reports: a player's velocity, in both the listing and
`player_get`, is the stance delta between its last two position packets divided
by the ticks between them (0 until the second packet and after a teleport),
because the server observes the client's movement rather than simulating it; a mob has yaw but no pitch; a drop,
orb, primed TNT or cloud has no rotation; an arrow or thrown potion reports the
rotation its velocity implies, the same one its spawn packet carries.

`/entities` in the example counts the visit by type and names the first few
players. `tests/plugin_test.py` asserts the sender is a `minecraft:player` and
that a summoned zombie joins the same snapshot.

### Player inventory (slice 4, appended to the table)

Slots are the **player inventory's own** numbering, not the menu numbering the
wire uses (`inventory.h` documents both): `0..8` hotbar, `9..35` main, `36..39`
armour in feet/legs/chest/head order, `40` offhand.

- `inventory_get(host, player, slot, pmc_item*)` — a copy of one slot. Set
`struct_size` first; the call fills every field, and an empty slot answers
`PMC_INVENTORY_OK` with `item`/`count` zero rather than an error. `name` is the
canonical item name, `damage` the durability used and `max_stack_size` the
item's cap. A `pmc_item` whose `struct_size` is below `sizeof(pmc_item)` answers
`PMC_INVENTORY_OUT_OF_RANGE` without writing, the exact-size counterpart of the
snapshots' append-only floor. The answer is the snapshot the player's session
published on its last processed packet — the same freshness `player_get`'s
position has, because the live inventory belongs to that session's thread.
- `inventory_set(host, player, slot, item, count)` — queues a write, by item
name (`minecraft:` optional). `count` 0 clears the slot; otherwise `count` is
`1..max_stack_size`. The target player's **own session** applies it on its next
tick through the same path a menu mutation takes: the stack moves, the menu
revision advances, and the client is sent the slot under whichever menu it has
open. When the open menu does not show the slot (armour or the offhand under a
crafting table), the open menu is resynced and the equipment relay carries an
armour or hand change to the other players. A plugin therefore gets
`PMC_INVENTORY_OK` for an *accepted* write, not a completed one; the next
`inventory_get` reflects it. Refusals are
`PMC_INVENTORY_NO_PLAYER` (-1), `PMC_INVENTORY_OUT_OF_RANGE` (-2, a slot outside
`0..40`, a count outside `0..max_stack_size`, or a `pmc_item` whose `struct_size`
is too small), `PMC_INVENTORY_UNKNOWN_ITEM` (-3) and
`PMC_INVENTORY_WRITE_FAILED` (-4).

The example's `/invset <slot> <item> [count] [player]` queues a stack (and
reports that it did), and `/invget <slot> [player]` reads one back.
`tests/plugin_test.py` asserts the reply, the `container_set_slot` that reaches
the client with an advanced revision, the read-back, the clear (`count` 0), the
unknown-item and unknown-player refusals, a write to *another* player that
that player's own session applies, and a fixture call whose `pmc_item` stops
before `name`, proving that size is refused before anything is written.

### Entity writes (slice 5, appended to the table)

These address an entity by its `pmc_entity.entity_id` from the listing. Every
write answers an `enum pmc_entity_result`: `PMC_ENTITY_OK` (0),
`PMC_ENTITY_NOT_FOUND` (-1), `PMC_ENTITY_UNSUPPORTED` (-2), `PMC_ENTITY_INVALID`
(-3) and `PMC_ENTITY_REFUSED` (-4).

- `entity_despawn(host, id)` — discard one entity, the way `Entity.discard`
does: the registry entry leaves immediately, every client tracking it is sent
Remove Entities in the same call, and the tracking relationship is dropped.
There is **no death event, no loot and no experience** — a plugin that wants a
kill uses `entity_damage`. Every non-player kind the listing reports can be
discarded (mob, drop, orb, TNT, projectile, potion, cloud); a player answers
`PMC_ENTITY_UNSUPPORTED`.
- `entity_damage(host, id, amount)` — hurt one *living* entity through the
engine's own hurt path. A mob's hit lands synchronously under the registry lock
and its viewers are sent the damage event (`minecraft:generic`), the hurt
animation and its new health word. A lethal hit leaves the death to the world
tick, exactly as a sword hit does, so the death event, the drops and the
experience still come from the tick that runs the kill. A player's health
belongs to that player's own session thread, so the hit is **queued** through
the same action `/damage <player> <amount>` uses; `PMC_ENTITY_OK` means accepted,
not completed. `amount` must be positive and finite; an entity with no health
pool answers `PMC_ENTITY_UNSUPPORTED`, and a hit inside the invulnerability
window answers `PMC_ENTITY_REFUSED`.
- `entity_teleport(host, id, x, y, z)` — move one entity to a position and zero
its velocity. The registry write and the authoritative `entity_position_sync`
are synchronous for a mob, drop, orb, TNT, projectile, potion, or cloud; the
next tick's tracking sweep pairs or drops viewers the move crossed. A player is
moved by their own session on its next tick (the queued `/tp` action), so
`PMC_ENTITY_OK` means accepted; its own client receives `player_position` and
the other viewers `entity_position_sync`. Coordinates must be finite.

The example's `/entdmg <id> <amount>`, `/enttp <id> <x> <y> <z>` and
`/entdespawn <id>` exercise all three. `tests/plugin_test.py` asserts a mob's
damage event, hurt animation and health word; the position sync carrying the
new coordinates and a zero velocity; Remove Entities followed by the entity
leaving `/entities` and never moving again; the unknown-id and
already-discarded refusals; the player half, where the queued move and hit land
in the target's own session and a player despawn is refused; and a lethal
plugin hit on a cow, where the world tick sends the death event and Remove
Entities and spawns the guaranteed beef and 1..3 experience as real entities.

### Entity lookup (slice 6, appended to the table)

- `entity_get(host, id, pmc_entity*)` — the single-entity counterpart of
  `entities`: one snapshot (id, type id, registry type name, display name,
  position, health, age, velocity and facing), copied under the owning
  registry's lock. Set `struct_size` before the call; on success the host fills
  at most the caller's declared size and at most its own sizeof(pmc_entity),
  then sets `struct_size` to the number filled, so a larger caller sees an
  older host as a smaller value. The floor is the original fields through
  `age`, so a plugin built against an older header still gets that prefix,
  while a current header also receives velocity and facing. Unlike the
  listing, the call reads only the registry that owns the id, so a known id can
  be probed without assembling every entity in the world. Returns
  `PMC_ENTITY_OK`, `PMC_ENTITY_NOT_FOUND` when no live entity has that id (it
  died, was discarded, or never existed), `PMC_ENTITY_INVALID` for a
  non-positive id or a `pmc_entity` that does not even hold the original
  fields, and `PMC_ENTITY_UNSUPPORTED` when the host has no engine behind it.

The example's `/entget <id>` prints that snapshot, and its write commands now
resolve their target with `entity_get` instead of visiting the whole listing.
`tests/plugin_test.py` asserts a summoned zombie's type, display name, health
and downward velocity, a player's yaw/pitch and one-block x delta read back from
two of its own position packets, the unknown-id and discarded-id refusals, and
the non-positive-id usage line.

### Block events (slice 8, appended)

`PMC_EVENT_BLOCK_PLACE` and `PMC_EVENT_BLOCK_BREAK` are the first events with a
block payload. Both fire on the session thread that owns the player, before the
world is written, and both are cancelable.

- `block_x`, `block_y`, `block_z` — the cell the action targets (the placement
  cell, not the clicked block; for a break, the broken cell).
- `block` — the canonical state name, properties included, of the state being
  placed or broken.
- `previous` — the state the cell held before the action. For a place that is
  the replaced state (water, grass, air); for a break it is `block`.
- `block_id` — the engine's network state id for `block`, or -1 when the name
  has no id.
- `player` is the placer or breaker, and `reply` answers them.

Cancelling a placement leaves the cell and the item stack untouched: the
session broadcasts the cell's current state, resends the predicted slot and
acknowledges the sequence. Cancelling a break restores the state the client
predicted away and skips the block's drops, statistics, container spill, tool
wear and exhaustion. The dig is still acknowledged, so a cancelled action does
not stall the client's predictor.

The example logs both events and `/blockguard <place|break> <allow|deny>` sets
the policy. `tests/plugin_test.py` builds its platform with real `use_item_on`
packets, places and breaks stone, then denies each kind in turn: the block
stays or returns, the stack count is unchanged, the player receives the event's
reply, and the log line carries `[denied]`.

Not every world change is a block event: a bucket, flint and steel, TNT priming
or a fire placement is an item use, and explosions, pistons and other engine
removals are not player digs. The block event cannot substitute a different
block; veto it and write through `world_set_block` if a plugin wants to decide
the outcome itself.

### Item use on block (slice 9, appended)

`PMC_EVENT_ITEM_USE_ON` fires when a player right-clicks a block with an item
that acts on it instead of placing a block. This slice covers the two such
items the engine models: a bucket (empty, water or lava) and flint and steel,
including flint and steel on a TNT block. It fires on the session thread after
the reach and cursor checks, before the item's effect is attempted — including
when the click would do nothing.

- `item` — the canonical name of the held item, e.g. `minecraft:bucket`.
- `block_x`, `block_y`, `block_z` — the clicked cell, not the cell past the face.
- `block` — the clicked block's canonical state; `block_id` its engine state id,
  or -1 when the name has none.
- `face` — the clicked face: 0 down, 1 up, 2 north, 3 south, 4 west, 5 east.
- `player` is the user, `reply` answers them, and `previous` is null.

Cancelling skips the whole effect: no fluid is picked up or placed, no TNT is
primed, no fire is lit, and the item takes no wear or stat. Because the client
may have predicted the block change (TNT priming is the one it predicts away),
the session broadcasts the clicked and target cells' current states, resends the
used slot and acknowledges the sequence. The handler may answer the player
through `reply`.

The example logs every event and `/itemguard <allow|deny>` sets the policy.
`tests/plugin_test.py` drives a real bucket pickup, a denied and allowed
pickup, a denied and allowed filled-bucket placement, and a denied and allowed
TNT priming over the wire; the allowed priming is checked for a real
`minecraft:tnt` entity in the listing, and the flint's durability is read back.

Not covered: a block placement is `PMC_EVENT_BLOCK_PLACE`; item use in air, a
fire charge, bone meal, hoes and the other use-on items the engine does not
model yet. A container interaction opens the menu before any item use, so a
bucket clicked on a chest does not reach this event.

### Entity death (slice 15, appended)

`PMC_EVENT_ENTITY_DEATH` is the first non-cancelable entity notification. It
fires once per mob death, after the kill credit, loot and experience orbs are
resolved, so a handler observes the same outcome the death message announced.
It runs on whichever thread resolved the death: the world tick for a mob that
fell, burned or was killed by another mob, and the killer's session thread for
a player kill.

- `entity_id` — the dead mob's entity id (never reused).
- `entity_type` — its registry name, e.g. `minecraft:cow`.
- `entity_x`, `entity_y`, `entity_z` — the position the loot was dropped at.
- `killer_entity_id` / `killer_name` — the credited killer, or -1 and null when
  nothing was credited. `killer_name` is a host-owned string valid only during
  the handler.

The event is a notification: the death already happened, so `cancel` is not
honoured. A player death is not this event; the session's own death message
path owns it. The example records every death and `/deaths` prints the most
recent one, which `tests/plugin_test.py` reads after the lethal-hit arm.

Events today (the set is additive; a plugin must ignore types it does not know):

| Event | Cancelable | Player/message | Fired |
| --- | --- | --- | --- |
| `PMC_EVENT_SERVER_START` / `PMC_EVENT_SERVER_STOP` | no | — | once, around the listener's life |
| `PMC_EVENT_TICK` | no | `tick` | once per tick-loop pass |
| `PMC_EVENT_PLAYER_CHAT` | **yes** | sender + raw text | after the slash-command path, before the broadcast |
| `PMC_EVENT_PLAYER_JOIN` | no | name + reply handle | after the join burst, before the first input packet |
| `PMC_EVENT_PLAYER_LEAVE` | no | last known name | after the registry entry and leave burst are gone |
| `PMC_EVENT_BLOCK_PLACE` | **yes** | placer + reply; cell/block/previous | before the world write |
| `PMC_EVENT_BLOCK_BREAK` | **yes** | breaker + reply; cell/block/previous | before drops, stats and the write |
| `PMC_EVENT_ITEM_USE_ON` | **yes** | user + reply; item/clicked cell/face | before a bucket or flint-and-steel effect |
| `PMC_EVENT_ENTITY_DEATH` | no | —; dead id/type/position and killer | after a mob's credit, loot and orbs |

Cancelling `PMC_EVENT_PLAYER_CHAT` drops the broadcast (and the relay log line)
for everyone; the plugin can still answer the sender through the reply handle.
Every registered listener still runs when another one cancels — one chat filter
cannot starve another plugin's observer — and the host honours a cancel from
any of them.
A slash command never reaches the chat event — it is a command. The lifecycle
events are notifications: join carries a reply handle for the joining player,
leave has none, and neither can be cancelled because the player is already in
or out of the world. A join that fails before the host announces it produces no
leave. The block events are vetoes rather than notifications: a cancelled
placement or break leaves the world as it was, restores the client's predicted
state and slot, and answers the player through the reply handle. The item-use
event is the same kind of veto for buckets and flint and steel, including TNT
priming: a cancel restores the predicted cells and the used slot and answers
the player. The example welcomes joins (its `player_get` also confirms the
entry is live), logs leaves, and logs or denies block and item-use actions; the
wire test asserts all of those ends.

### World clock and weather (slice 16, appended)

Four entries extend the table with the level's clock and weather, the pair a
status or event plugin needs:

- `world_time` — the overworld's game time in ticks (0 is dawn on day 0, 24000
  ticks a day), the same atomic clock `advance_world_time` moves. `-1` when the
  host has no clock behind it.
- `world_set_time(ticks)` — sets the clock and sends every player the `SetTime`
  update in the same call, exactly as `/time set` does. Negative ticks are
  refused with `PMC_WORLD_INVALID`.
- `world_weather` — `PMC_WEATHER_CLEAR`, `PMC_WEATHER_RAIN` or
  `PMC_WEATHER_THUNDER`: the mode that was set, not the ramped rain level a
  client is drawing. `PMC_WORLD_NO_WORLD` when the host has no level.
- `world_set_weather(weather, duration_ticks)` — `/weather <mode> [duration]`'s
  own path, including the mode's default duration when `duration_ticks <= 0`.
  The level ramps its rain/thunder levels over the following ticks and every
  player receives the same game events the command broadcasts.

All four may be called from any handler thread; the clock is atomic and the
weather has its own lock. The example's `/worldclock` prints both, and
`/setworldtime`/`/setweather` drive the writes; `tests/plugin_test.py` asserts
the `SetTime` packet and the read-back mode. The mode, its two countdowns and
the ramped levels are written to `level.dat` on the autosave tick and at
shutdown (`rainTime` / `thunderTime` / `raining` / `thundering`, plus +MC's own
`rainLevel` / `thunderLevel` float tags that vanilla ignores) and resumed on the
next start. A fade therefore resumes mid-ramp; a file written before the two
level tags existed falls back to full strength for a storm.

### Player messaging (slice 17, appended)

Three entries let a plugin talk to players other than the one whose command or
event it is handling:

- `player_message(name, text)` — one `system_chat` (0x79) line to the player
  with that name (case-insensitive), the same packet the server's own chat,
  death messages and command feedback use. The whole line is rendered as one
  plain text component: no translation key, hover or click event, and no
  `<name>` chat decoration unless the text carries it. Because the component
  writer escapes it, a message containing `<` or JSON punctuation is literal
  text, not markup.
- `broadcast(text)` — the same line to every player in play. The answer is the
  number of players reached, so 0 means nobody was connected.
- `player_count()` — how many players are in play right now, or -1 when the
  host has no engine behind it.

A line of 1..4096 UTF-8 bytes is accepted; an empty, null or longer line is
refused with `PMC_MESSAGE_INVALID` rather than truncated, so a plugin can tell
its caller the send did not happen. A name that is not in play answers
`PMC_MESSAGE_NO_PLAYER` (a player whose session is still joining is not in the
registry yet). All three run synchronously on the caller's thread and hold the
player registry's lock for the lookup and the write, the same order every
engine sender uses, so a found player cannot disconnect between the two and
the line is ordered with the engine's own messages on that connection.

The example's `/dm <player> <message>`, `/broadcast <message>` and `/online`
drive the three; `tests/plugin_test.py` decodes the real `system_chat` packets
and checks that `/online`'s count and the broadcast's reached-count agree.

### Player state writes (slice 18, appended)

Three entries change the state the engine owns for a player — the heal, feed and
game-mode trio a minigame, economy or hub plugin needs:

- `player_set_gamemode(name, gamemode)` — 0 survival, 1 creative, 2 adventure,
  3 spectator, through the same change path `/gamemode <mode> <player>` runs:
  the registry entry, the target's `GameEvent` (3), the abilities packet and the
  `PlayerInfoUpdate` gamemode action, and the tab-list broadcast all move
  together.
- `player_set_health(name, health)` — `0 < health <= 20` half-hearts, written to
  the survival state the engine's own damage and healing move. The target's
  `set_health` carries the new bar, and the health word every other client holds
  follows from the same call. A dead player is not revived: the queued write is
  consumed without effect, and the respawn resets the state anyway.
- `player_set_food(name, food, saturation)` — food 0..20 and a non-negative
  saturation, clamped to the food level with vanilla's `FoodData.setSaturation`
  rule. The same `set_health` carries both numbers.

All three are **queued**, like `inventory_set`: the call answers
`PMC_PLAYER_OK` when the write was accepted for the target's own session, which
applies it on its next tick through the engine's own functions. `PMC_PLAYER_NO_PLAYER`
means nobody of that name is in play (a player still joining is not in the
registry yet) and `PMC_PLAYER_INVALID` a refused argument — a mode outside 0..3,
health outside `(0, 20]`, food outside 0..20, or a non-finite saturation. A
player who disconnects between the queue and the tick never applies the write.
A game-mode change reaches the client in the applying tick (its packets are
sent by the change itself); health and food go out through the survival tick's
`set_health` guard when a carried number differs from the last packet.

The example's `/setgm <player> <mode>`, `/heal <player> [health]` and
`/feed <player> [food] [saturation]` drive all three; `tests/plugin_test.py`
decodes the real `GameEvent` 3, the abilities packet and the `set_health`
carrying health and food.

### Entity lookup by name (slice 19, appended)

`entity_find(name, pmc_entity*)` is the by-name counterpart of `entity_get`: it
copies the first live entity whose name matches, case-insensitively, using the
same snapshot fields and the same `struct_size` rule. The order is fixed and
documented in the header:

1. players, by account name (unique, so this is the unambiguous case);
2. mobs, by their type's display name (`Zombie`) or registry name
   (`minecraft:zombie`);
3. dropped items, by item name (`minecraft:stone`);
4. experience orbs, primed TNT, projectiles, thrown potions and area-effect
   clouds, by their display or type name (`Experience Orb`, `minecraft:tnt`,
   `Splash Potion`, `minecraft:area_effect_cloud`, …).

The first match wins. A name shared by several mobs or items is therefore
ambiguous and resolves to the first in registry order; `entities` remains the
way to walk every one of them. A player name always wins over a mob or item of
the same spelling. The lookup takes one registry lock at a time, like the
listing and `entity_get`, so it never nests two of them and can be called from
any handler thread. `PMC_ENTITY_NOT_FOUND` means nothing live carries the name;
`PMC_ENTITY_INVALID` a null or empty name (or a struct too small for the
original fields); `PMC_ENTITY_UNSUPPORTED` a host with no engine behind it.

The example's `/find <name>` prints the id, type and position that came back;
`tests/plugin_test.py` resolves the player case-insensitively, a summoned cow by
both display and registry name, and refuses a name nobody has.

### Config writes (slice 20, appended)

Three entries make the flat config writable at runtime:

- `config_set_string(host, key, value)`, `config_set_int(host, key, value)` and
  `config_set_bool(host, key, value)` update one live value and rewrite
  `<data_dir>/config.toml` as a whole. The write is serialized per plugin and
  the file is replaced atomically (temporary + rename), so two handler threads
  cannot interleave a read-modify-write and a failed write leaves both memory
  and disk unchanged.
- A key is 1..64 bytes of `[A-Za-z0-9_.-]`. Writing a key that already exists
  replaces its value and may change its type, so `heartbeat_ticks = 7` can
  become a string. The getters see the new value immediately; the host does not
  re-read the file until the next start.
- The whole file is rewritten sorted by key. Comments and the operator's
  ordering are not preserved; the values are. A `config_string` pointer received
  before a write stays valid until unload, because replaced strings are kept
  until then.

Returns `PMC_CONFIG_OK` (0), `PMC_CONFIG_INVALID` (-1) for a bad key, a string
with a quote or newline, or a boolean outside 0/1, and `PMC_CONFIG_IO` (-2) when
the file cannot be written. Only a plugin's own callback may write, exactly
like the getters: the owner is the running plugin, so the directory and the
live map are unambiguous.

The example's `/config <key> [value]` prints a typed value with one argument and
writes it with two (`true`/`false` → boolean, a full integer → integer,
anything else → string). `tests/plugin_test.py` writes all three types, changes
a key's type, round-trips the getters, refuses an invalid key, checks the
rewritten file, and restarts the server to prove the values were re-read.

### Runtime unload and hot reload (slice 21)

An operator can take one plugin out of a running server, or replace its module,
without restarting. Both are built-in commands, so the engine's operator gate
covers them on a server with an `ops.json`:

- `/plugins` or `/plugins list` — every loaded plugin, its version, whether it
  is enabled, and the dependencies it names.
- `/plugins reload <name>` — disable, unload, re-read `+mc-plugin.toml` and
  `config.toml`, open the module again and enable it. The reloaded plugin is a
  **new** instance: its in-memory state is whatever it saved in its data
  directory, and `on_load`/`on_enable` run again. `PMC_EVENT_SERVER_START` and
  `PMC_EVENT_SERVER_STOP` are host lifetime events and do not fire again.
- `/plugins unload <name>` — disable and close one plugin, leaving the server
  and its players untouched.

The command answers when the request is **accepted**; the work runs at the end
of that tick, on the tick loop. That is the one thread guaranteed not to be
inside a plugin callback at that point, so a reload can wait for handlers on
session and worker threads to return without closing a module underneath them.
A handler that never returns therefore blocks its own plugin's reload; native
code cannot be interrupted safely, and the log reports the reload only once it
completes.

While a plugin is retiring, new dispatches to it are skipped (a listener list
copied a moment earlier is not a reason to call into a closed module), and the
unload waits for the callbacks that already started. Its registrations are
dropped wholesale and the library is closed. The host keeps the plugin's small
bookkeeping object alive until shutdown so a dispatch that copied a listener
still reads live memory; the module itself is gone.

A plugin another loaded plugin `depends` on cannot be unloaded or reloaded:
the command answers `Cannot reload plugin 'x': y depends on it` and nothing is
queued. Unload the dependent first, then reload or unload the dependency.
Reloading a dependent on its own is fine. The manifest is re-read, so a rebuild
that changed the version is reported on the fresh `plugins: loaded` line; a
manifest that now names another plugin or another ABI refuses the reload, and
the plugin stays unloaded rather than half-loaded.

## Threading and safety

This is the part a plugin cannot discover by itself, so it is stated in the
header too:

- `on_load`/`on_enable` run once, on the thread that started the server, before
  the first event.
- `PMC_EVENT_TICK` and scheduler callbacks run on the tick loop thread.
- `PMC_EVENT_PLAYER_CHAT`, `PMC_EVENT_PLAYER_JOIN`,
  `PMC_EVENT_PLAYER_LEAVE`, `PMC_EVENT_BLOCK_PLACE`,
  `PMC_EVENT_BLOCK_BREAK`, `PMC_EVENT_ITEM_USE_ON` and command callbacks run on
  the **session thread** that owns the player's connection; an
  `PMC_EVENT_ENTITY_DEATH` runs on the thread that resolved the death (the world
  tick, or a killer's session). Two players mean two threads: handlers for
  different players may run concurrently, and a handler must be quick (that
  thread is also the connection's reader).
- `schedule_async` callbacks run on the host's single **worker thread**, never
  on the tick or session thread. Unload waits for them before `on_disable`.
- `on_disable`/`on_unload` run on the tick thread at shutdown, or at the end
  of a tick for `/plugins reload` and `/plugins unload`, after async work is
  drained and after the callbacks already on other threads have returned.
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

`PMC_PLUGIN_EXPORT` on the entry function is `__declspec(dllexport)` on Windows
and a default-visibility attribute on GCC/clang, so the platform loader finds
`pmc_plugin_entry` without a `.def` file.

The example (`examples/greeter/greeter.cpp`) shows the whole shape:
it registers a chat listener that replies and cancels, `/greet`, `/whereami`
(the read accessors), `/pillar` (the writer), `/entities` (the listing),
`/entget` (the by-id lookup), `/find` (the by-name lookup),
`/invget`+`/invset` (the inventory),
`/entdmg`+`/enttp`+`/entdespawn` (the entity writes), `/blockguard` (the block
policy), `/itemguard` (the item-use policy), `/dm`+`/broadcast`+`/online` (the
messaging), `/config` (the config reads and writes), `/opcmd` (a level-3 command),
a server-start logger, a repeating heartbeat whose interval comes from
`heartbeat_ticks`, a join greeting from `greeting`, and one async task that
sleeps to prove it runs off the tick thread; `debug` is logged on enable
alongside the other two config values.
`tests/plugin_test.py` drives it over the wire and asserts each of those, plus
the ABI-mismatch arm, the bad-`--plugins`-path arm, and the level-2/level-4
operator split on `/opcmd`.
`tests/plugin_loader_test.py` is the no-client half: it starts a server,
loads and enables the modules (the example and the original-host-table fixture),
stops it, and asserts both unloads — so the platform loader and the host-table
prefix rule are exercised on a runner with no vanilla data too. It also pins
the plugin's data directory, dependency-first enable and reverse disable, the
missing-dependency and cycle refusals (the server still starts for each), the
three typed config reads, a malformed config's refusal, and the async task
finishing before the module is unloaded.

## ABI stability

ABI 1 is frozen in `src/pluginapi/abi-v1.json`. `tools/check_plugin_abi.py`
parses `plugin.h` and refuses an inserted, removed, reordered, retyped or
renamed struct field, a host-table entry that is not appended, a changed enum
value, or a changed ABI/manifest version; adding fields and host entries at the
end is accepted. The checker's own test mutates a temporary header to prove both
sides. `plugin-loader` and `plugin-load` remain the runtime half: they load
modules built against the original host table and the pre-velocity snapshots.
The full policy, including what is *not* frozen and the baseline-update
procedure, is in `docs/PLUGIN_ABI_POLICY.md`.

## What this slice does not have (the honest list)

- **Inventory writes are queued, and components are not exposed.** An
  `inventory_set` is applied by the target's own session on its next tick, so
  the call reports that the write was *accepted*, not that it happened; a player
  who disconnects in between never applies it. A stack reads as its base item,
  count, damage and max stack size — enchantments, potion contents and trims
  stay engine-side, and a write installs a plain stack.
- **Entity lookup is one name, one match.** `entity_find` resolves the first
  live entity in a fixed order (player account name, mob display or registry
  name, item name, then the remaining kinds); a name carried by several mobs or
  items is ambiguous, and `entities` remains the way to walk them all.
  `entity_get` reads one id back. Despawn is a discard, not a kill; a player
  cannot be despawned, and damage only lands on a mob or a player (not an item,
  orb, projectile, TNT or cloud). A player's damage and teleport are queued for their
  own session, so the call reports *accepted*, not completed, and a player who
  disconnects in between never applies it. A mob's lethal damage is resolved by
  the world tick, one tick after the call. Teleport zeroes velocity and leaves
  tracking re-pairing to the next sweep; it does not carry rotation. A player's
  velocity is observed from position packets, not simulated: it is 0 until the
  second packet and after a teleport, and a player who stops sending position
  packets keeps the last observed delta. A mob has yaw but no pitch, and
  health/components beyond the snapshot fields are not exposed.
- **Entity positions are snapshots.** The listing copies a position under each
  registry's lock; a write takes effect immediately but a listing started before
  it may still report the old position, exactly as two `player_get` calls can
  see two stances.
- **Block events are player block actions, not a world hook.** A `BlockItem`
  placement and a completed player dig are covered; explosions, pistons and
  engine-driven removals are not. The event can veto the action but cannot
  change which block is placed, and a handler that writes the same cell through
  `world_set_block` races the action it is handling. The reply reaches the
  acting player only.
- **Item use is the modeled items only.** `PMC_EVENT_ITEM_USE_ON` covers
  buckets and flint and steel, including TNT priming; item use in air, a fire
  charge, bone meal and the other use-on items are not modelled, so they do not
  reach it. It cannot substitute the item or the resulting state either — veto
  it and write through `world_set_block` if a plugin wants to decide itself.
- **Messaging is one plain chat line.** `player_message` and `broadcast` send
  a chat component, not actionbar text, a title, a subtitle, a boss bar or a
  sound, and they cannot set a per-recipient sender or chat type. The text is
  escaped, so it cannot carry a translation key, hover/click event or other
  component structure; a plugin that wants `<name> text` writes it itself.
  There is no console recipient, no queued/delayed delivery and no retry: a
  line is either written to the connection in the call or refused.
- **Player state writes are queued and cover three fields.** Gamemode, health
  and food move; experience, effects, attributes, absorption and the rest of
  the player are separate surfaces. A write is accepted for the target's
  session, not completed, so a player who leaves before their next tick never
  applies it, and a dead player is not revived by a health write. Health is
  capped at the base 20 even where attribute modifiers give a larger bar.
- **No custom content.** ABI 1 can change the world a client already knows; it
  cannot describe a new block, item, mob, sound or dimension to the client.
  Adding those without a per-pack client mod is the server-driven content layer
  in `docs/PLAN.md` §9.6 — a later phase, with its own asset-verification and
  sandboxing work — not something a native plugin can bolt on here.
- **Packages are a separate gate.** The loader itself still reads unpacked
  directories. `--mods` verifies signed `.pmcmod` archives (host target, hashes,
  ABI/engine, binary header), extracts each into a content-addressed cache and
  then calls this same loader, so a package can only run if it passed that gate.
  The package format, packer and server cache are documented in
  `docs/MOD_DISTRIBUTION.md` (§9.7) and its §0.
- **Permissions are operator levels only.** A command can require level 0..4
  from `ops.json`; there are no permission nodes, groups or per-player grants.
  The engine's existing all-commands gate still makes every command
  operator-only when `ops.json` is non-empty. A listed operator with no `level`
  in the file uses `server.properties`' `op-permission-level`.
- **Config is flat, and writes rewrite it.** `config.toml` is one level of
  quoted strings, integers and booleans: no tables, arrays, nested keys or
  defaults file. The writers rewrite the whole file sorted by key, so comments
  and the operator's formatting are lost; keys are 1..64 bytes of
  `[A-Za-z0-9_.-]`. A changed setting is visible to the getters immediately,
  but no code re-reads the file until the next start, so a plugin that wants
  live settings must use the getters rather than cache them.
- **Async work is one worker and a FIFO queue.** There is no pool, priority,
  delay or repeat; use the tick scheduler for timed work and this only for
  blocking work. Shutdown waits for a running callback with no timeout, so a
  callback that never returns holds the process open, and a running callback
  cannot be cancelled.
- **Reload is command-driven and per plugin.** There is no file watcher and no
  automatic reload after a rebuild, and no single "reload everything" gesture:
  `/plugins reload <name>` names one plugin, and one that other plugins depend
  on needs its dependents unloaded first. State is not carried across a reload,
  only what the plugin saved itself, and `PMC_EVENT_SERVER_START`/`STOP` do not
  fire again. A module that fails to load on reload stays unloaded (the server
  keeps running), and a callback that never returns blocks that plugin's
  reload for as long as it runs. A plugin a session handler is still inside is
  closed only after that handler returns, which is why the work runs on the
  tick thread.
- **Dependencies are names, not version ranges.** `depends` cannot require a
  minimum version or an ABI range, and a dependency must be in the same
  `--plugins` tree or already loaded. A missing dependency, a refusal or a cycle
  refuses the plugins that need it rather than the process; the cycle is printed
  as the path that closes it.
- **ABI 1 is frozen, but there is no second engine binary in CI.** The layout
  and host table are machine-checked and the old-layout fixtures load real
  modules; cross-release loading is still proved by construction rather than by
  two engine versions side by side. Event behavior and accessor semantics are
  explicitly outside the policy.
