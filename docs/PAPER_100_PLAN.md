# Plan: unmodified Paper/Bukkit plugins at 100%, the converter that matches, and millisecond speed

This is a plan, not a status claim. It answers three questions the owner asked:

1. How do we make **unmodified** Paper/Bukkit `.jar` plugins run at 100%?
2. How do we make the **converter** (`plusmc-convert`) cover the same ground?
3. How do we make both **fast** — milliseconds, not seconds?

Numbers marked **[measured]** were measured on this tree on 11 December 2026.
Numbers marked **[research]** come from the sources listed in §12. Everything
else is an estimate and is labelled as one.

---

## 0. The answer in one page

A hand-written reimplementation of `org.bukkit.*` cannot reach 100%. Two facts
settle it:

- Real plugins do not stay inside the API. MiniMOTD, pinned in
  `docs/evidence/paper/`, names only seven Bukkit classes, and it still cannot
  run here. Cardboard, which implements a large Bukkit surface on Fabric, still
  breaks ProtocolLib on a missing `entity.CraftPlayer` class
  (**[research]**).
- Banner applied **93% of the CraftBukkit patches** and still rated its own
  1.21.1 plugin compatibility **"poor"** (**[research]**). Patch percentage is
  not behavioural compatibility.

The one architecture with evidence of running real plugins is the one
PatchBukkit moved to: **host the genuine Paper server classes** (Paper API,
CraftBukkit and NMS), headless, inside our JVM, and bridge the operations the
world needs (**[research]**). Its integration suite loads 17 real JARs —
EssentialsX, LuckPerms, WorldEdit, WorldGuard, VaultUnlocked, PlaceholderAPI,
ProtocolLib, PacketEvents, ViaVersion, GrimAC, Multiverse-Core, TAB, Chunky,
AuraSkills, GSit, VeinMiner — on one server. Its own blog still calls many
things broken. So "100%" is not a switch we flip; it is a **catalog that grows
until every plugin we claim is proven by a real run**.

The plan therefore has three parts:

| Part | What it is | Reaches 100% how |
|---|---|---|
| **A. Real runtime** | A headless Paper server inside our JVM, with our engine authoritative for the world, entities and network | Compatibility is inherited from Paper itself, not reimplemented |
| **B. Bridge** | ByteBuddy instrumentation and a narrow native contract that keep the two worlds equal | Every engine operation gets a sync path and a test |
| **C. Catalog** | Pinned JARs, hashes, real client runs, and a public score | "100%" means 100% of the catalog, with a named unsupported list |

This plan adopts the PatchBukkit architecture (GPL-3.0, same as this repo) and
reimplements it. It does **not** copy its code.

**Execution status on 12 December 2026.** This is a live plan, not a promise.
What landed so far:

**Commit scope.** The commit that adds this file carries only the production
status-path change, the Paper host prerequisite it needs, and the
`paper-motd-live` proof. The other Paper slice gates, drivers, and fixtures
named below come from the same work but are not part of that commit.

- The one-day spike passed. Real Paper 26.3 build 273 boots headless with
  JDK 25 in **15.3 s warm** (13.7 s by Paper's own timer), loads **29,765
  classes**, prepares and saves all three levels, with zero plugins. The
  no-listener boot is now proven by slice 2.
  Evidence: `docs/evidence/paper/paper-26.3-headless-spike.json`.
- `paper-artifact` exists: Fill v3 resolve, SHA-256 pin, cache, EULA refusal
  and offline refusal, with a local-server gate (`paper-artifact`); its driver is not part of this commit.
- The converter front door is fixed: the unmodified pinned MiniMOTD JAR now
  analyzes (452 classes) where it used to refuse line 7 `- jmp`.
- **Slice 2 passed.** The genuine Paper classes boot *in process* with no TCP
  listener (`bridge-headless-boot`, `lsof`-checked), 0 plugins, three prepared
  levels, and a clean Paper shutdown. Two version-specific rewrites
  (`ServerConnectionListener` bind, `DedicatedServer` `System.exit`) use the
  JDK 25 class-file API and fail closed when Paper moves either method. Boot
  cost on this shared host: 16.8–45.7 s. Evidence:
  `docs/evidence/paper/paper-26.3-inprocess-boot.json`. Slice 2b also passed:
  `JvmHost` boots the same Paper classes in its own JVM (`bridge-jvm-paper`),
  stops Paper first, and keeps one JVM lifetime; `plusmc-paper-host` is the
  driver. Paper's idle pools keep the JVM from a full `DestroyJavaVM`, so the
  host process exits rather than destroying it.
- **M0 passed; M1's ping path passed.** The unmodified MiniMOTD 2.2.5 JAR
  (pinned SHA-256) enables, registers 2 listeners, answers `/minimotd`, and
  changes the MOTD when Paper's ping event reaches it. Evidence:
  `docs/evidence/paper/minimotd-2.2.5-inprocess.json`.
- **M1's network half passed.** +MC owns the status port; a real TCP client
  sends the vanilla handshake and status request, and Paper's
  `PaperServerListPingEvent` runs before the JSON response. The same unchanged
  MiniMOTD JAR changes `description.text`, so a normal client now sees the
  plugin's MOTD. Paper itself still opens no listener: `lsof` shows only +MC's
  status port. `EmbeddedPaper` passes `--plugins <data>/plugins` explicitly
  because Paper's `plugins` option is relative to the process working
  directory, not `user.dir`; without it no plugin loaded when the host cwd was
  elsewhere. The MOTD hook is a `run_status_session` parameter, not part of
  `StatusInfo`, so the codec value type stays plain data; `paper_ping` waits at
  most 2 s and a timeout keeps +MC's base MOTD, so a stalled Paper cannot hold
  a status reply. A timed-out call stays on the single JVM worker, so the host
  also caps pings that are running or queued (`kMaxOutstandingPaperPings`, 8 by
  default; `--ping-queue-cap 1..64`): past the cap, a ping sends nothing to the
  worker and the reply keeps the base MOTD at once, so repeated timeouts cannot
  pile events on Paper. The gate forces that path on a second boot: one 2000 ms
  ping event against a 250 ms bound kept the base MOTD (255 ms); the request
  sent while that event still ran was refused at once with a full-queue error
  and kept the base MOTD; and the request after the event finished returned the
  plugin MOTD, so the single slot was freed. Evidence:
  `docs/evidence/paper/minimotd-2.2.5-live-ping.json`; gate `paper-motd-live`.
- **Production status path passed (16 Dec 2026).** The real `plusmc` server
  now routes its own status replies through Paper's ping event. When
  `--bridge-paper` boots Paper, `main.cpp` installs a
  `SessionSettings::status_motd_provider` that calls `paper_ping` with the
  negotiated version, protocol, online and max players under the same 2 s
  timeout and 8-ping queue cap; on timeout or a full queue it keeps the base
  MOTD. `serve_connection` passes that provider to `run_status_exchange`, so
  the hook stays out of `StatusInfo` and the codec value type stays plain data.
  `paper-motd-live` now also boots the production `plusmc` server with the
  unchanged MiniMOTD JAR and proves a real status client receives MiniMOTD's
  MOTD from the production port while Paper owns no listener. A second
  production boot forces its first ping slow with the same test hook (3000 ms
  against the 2 s bound): the reply kept the base MOTD in 2.002 s, a later
  request returned MiniMOTD's MOTD, and `lsof` showed only +MC's listener.
- **M1's listener join half passed in the host tool.** `paper-listener-join`
  proves Paper's own join path: it boots Paper with the unchanged MiniMOTD JAR
  and a repository fixture plugin, keeps Paper's own loopback listener through
  a test-only `PaperClassPatch --keep-listener` mode, and sends a real TCP
  client through login, configuration and Join Game. The fixture's
  `PlayerJoinEvent` handler wrote `JoinBot <uuid> world online=1` to its data
  folder, and MiniMOTD stayed loaded and still answered the status ping after
  the join. The production host still patches the listener away, so
  `paper-motd-live` and `bridge-jvm-paper` keep their no-listener proof.
  MiniMOTD has no join listener, so the observer is a fixture, not the anchor
  plugin. Evidence:
  `docs/evidence/paper/minimotd-2.2.5-listener-join.json`; gate
  `paper-listener-join`. This gate does **not** prove the +MC bridge join:
  the client talks to Paper's own listener, not +MC's session path.
  `paper-bridge-join` is the separate gate for a real +MC client whose login
  fires Paper's `PlayerJoinEvent` through the bridge.
- **M1's bridge join half passed (13 Dec 2026).** `paper-bridge-join` starts
  the production `plusmc` server, which boots Paper headless with both
  production class patches (no listener), copies the unchanged MiniMOTD JAR
  and the JoinObserver fixture into Paper's data directory, and accepts a real
  +MC protocol client through login, configuration and Join Game. The
  session's native join event calls the bridge observer; the bridge places the
  session in Paper as a real `ServerPlayer`/`CraftPlayer` through
  `PlayerList.placeNewPlayer`, which fires Paper's own `PlayerJoinEvent` on its
  server thread. JoinObserver records
  `BridgeBot <offline uuid> world online=1 class=org.bukkit.craftbukkit.entity.CraftPlayer`.
  **Quit half (17 Dec 2026):** when the +MC client closes its socket, the
  session's native leave calls the bridge observer, which removes the real
  Paper player through `PlayerList.remove`; Paper fires its own
  `PlayerQuitEvent`, JoinObserver writes `quits.txt` and a next-tick
  `quits-after.txt` with `online=0 player=false`, and the bridge logs
  `paper:LEAVE removed=true`. Evidence:
  `docs/evidence/paper/minimotd-2.2.5-bridge-join.json`; gate
  `paper-bridge-join`. The player's connection is an embedded loopback channel,
  not a TCP socket; the native player/entity bridge remains open.
- **M2's bridge command half passed as the real player (14 Dec 2026).**
  `paper-bridge-command` starts the production `plusmc` server, boots Paper
  headless with the unchanged MiniMOTD 2.2.5 and EssentialsX 2.22.0 JARs plus
  a repository PlayerCommands fixture, and accepts a real +MC client through
  Join Game. `/time query daytime` answers from +MC's native command map;
  `/minimotd` and `/essentials` run through the bridge and their chat replies
  return to the client; `/not-a-command` still returns +MC's `Unknown command`.
  The command sender is the same real `CraftPlayer`/`ServerPlayer` the join
  placed in Paper's player list, so the unchanged EssentialsX `/sethome`
  answered "Home set to current location.", a fixture move changed the Paper
  player's position, and `/home` returned it to the saved home. The fixture
  recorded `sender=org.bukkit.craftbukkit.entity.CraftPlayer`; a reply sent
  from its next tick reached the client through a 500 ms post-command window;
  a throwing command was reported with its cause and contained while Paper
  stayed up. The player's connection is an embedded loopback channel, not a
  TCP socket, and the player is op because +MC has already accepted the
  command; the op is persisted in Paper's ops.json, and per-session op levels
  are not projected. **Command tree and suggestions (17 Dec 2026):** the
  client's Commands packet advertises Paper plugin roots `minimotd`,
  `plusmc-async-tab`, `plusmc-slow-tab` and `essentials` with one greedy
  `args` argument that
  asks the server for suggestions; the gate parses the Commands nodes
  structurally (literal root, argument parser id 5, greedy kind 2,
  `minecraft:ask_server`) instead of substring checks, and `/help` lists those
  roots. The bridge caches Paper plugin roots in native memory for 5 s (a
  failed refresh keeps the last list and waits for the next TTL), so `/help`
  and tab keystrokes do not cross JNI each time; the gate checks that repeated
  `/help` and root completion calls inside the TTL cause one refresh, that a
  fixture-armed refresh failure logs the stale fallback and serves the cached
  roots without retrying per query, and that the next successful refresh
  recovers. Suggestions come from Paper's server Brigadier dispatcher
  (`MinecraftServer.getCommands().getDispatcher()`) and await the suggestion
  future off Paper's server thread with a 1.5 s bound inside the native 2 s
  suggestion budget: `minimotd ` returns `about`, `help`, `reload`;
  `/minimotd re` returns `reload`; `plusmc-async-tab ` returns the
  AsyncCommands fixture's `async-alpha`, `async-beta` after its 150 ms
  background future; `essentials ` returns EssentialsX subcommands through the
  same dispatcher as the real CraftPlayer. The fixture's `plusmc-slow-tab`
  suggester completes after 8 s: the request returns empty at the 1.5 s bound,
  the fixture's per-tick heartbeat shows Paper kept ticking during the wait,
  and `/minimotd` answers before the slow future finishes. Evidence:
  `docs/evidence/paper/minimotd-2.2.5-bridge-command.json`; gate
  `paper-bridge-command`. The gate skips the EssentialsX half when the pinned
  JAR is absent; the evidence run had both.
- **Slice 3 native half passed.** `bridge-handle-table` (generation-checked
  `uint64` handles, 13 ms per 1M resolves) and `bridge-world-sync` (queued
  block writes, time/weather, 1,000 writes with zero drift) are green.
- **Slice 6 Bukkit half passed.** `bridge-scheduler` runs delayed, repeating,
  async and cancelled tasks on Paper's real tick.
- **Slice 10 groundwork passed.** `paper-event-matrix` generates 464 events
  (318 cancellable) from the pinned `paper-api` JAR with a visible rule table.
- **Slice 11 works for `paper-plugin.yml`.** M1's load uses Paper's real plugin
  loader; the converter now prefers `paper-plugin.yml` too (MiniMOTD reports
  `MiniMOTDPaper`, not the stub).
- **M2 started.** The unmodified EssentialsX 2.22.0 JAR (SHA-256 pinned)
  enables: 54 listeners, 153/153 commands, `/essentials` answers. It logs
  "unsupported server version" at enable; economy, teleport, permissions,
  chat and Vault/LuckPerms are untested. Evidence:
  `docs/evidence/paper/essentialsx-inprocess.json`.
- **Slice 7 commands passed on the Bukkit/Brigadier side.** A fixture plugin's
  modern, legacy and Brigadier commands execute through Paper's real command
  map (`bridge-commands`); legacy tab completion is end-to-end, modern
  suggestions come from the command's callback. Paper throws on YAML command
  declarations for `paper-plugin.yml` ("Paper plugins do not support YAML-based
  command declarations"), so the converter must not treat them as valid.
  Paper plugin roots are advertised in the client command tree with a greedy
  `args` argument and server-requested suggestions (`paper-bridge-command`);
  full plugin subcommand grammar is not projected into the client tree.
- **Still untouched:** slices 4–5 (players, entities), 8–9 (libraries,
  packets), 12–14 (drift, persistence, catalog). The estimate in §7 stands.

**Decision that must be made first:** do we download and run the Paper server
JAR at first start, with the owner's consent and a pinned SHA-256? There is no
100% route without the real classes. We do not bundle it, and the reason is
**distribution policy, not GPL-3.0**: the GPL allows redistribution when the
source is offered, but Paper is distributed through PaperMC's own channels and
the Minecraft classes inside it are under Mojang's EULA. We fetch from PaperMC
Fill, verify the hash, and cache it, exactly as the launcher already does for
`.pmcmod`.

---

## 1. What exists today (do not rebuild it)

| Piece | File | Use in this plan |
|---|---|---|
| Jar discovery, `plugin.yml`/`paper-plugin.yml` parsing, dependency plan | `src/bridge/plugin_loader.*` | Keep. It becomes the pre-JVM plan the real Paper loader is checked against |
| One JVM on one worker, JNI handshake, teardown rules | `src/bridge/jvm_host.*` | Keep. It becomes the host for the real Paper classes |
| Bridge bootstrap JAR, isolated class loaders | `java/bridge/src/org/plusmc/bridge/` | Keep the loader hygiene; the `PluginEntrypoint` prototype is retired once Paper's loader runs |
| Converter analyzer, mapper, porter, catalog, signed site | `src/converter/`, `docs/PHASE7.md` | Keep; §8–§10 extend it |
| ABI 1 host table (40 calls, 10 events at HEAD) | `src/pluginapi/plugin.h` | Keep for native plugins. The bridge adds a *second*, wider path |

Gates that already exist and must stay green: `bridge-loader`,
`bridge-startup`, `bridge-java`, `bridge-jvm`, `bridge-jvm-startup`,
`bridge-plugin-lifecycle`, `bridge-jvm-stub`, `converter-*`, `plugin-*`,
`mod-*`.

---

## 2. Architecture A — the real runtime

### 2.1 Process model: one process, one JVM, one authority

In-process is required, not preferred. A separate process makes every
`World#getBlock` an IPC round trip: a shared-memory ring measures
**270–1,980 ns** per round trip and a Unix socket **4.6–5.9 µs**
(**[research]**). WorldEdit touches millions of blocks; 5 µs each is 5 s per
million.

```
┌──────────────────────── +MC process ────────────────────────┐
│  native engine (authority: world, entities, network, tick)  │
│      ▲  ▲                       │                            │
│      │  │  FFM upcalls + JNI    │  handle-addressed ops      │
│      │  └───────────────┐       ▼                            │
│  bridge worker thread   │   handle table (world/entity/     │
│  (JNIEnv TLS, one lock) │   player/inventory/block-state)   │
│      ▲                  │       │                            │
│  JVM: headless Paper classes + Bukkit/Paper API + plugins    │
└─────────────────────────────────────────────────────────────┘
```

- **One JVM lifetime per process.** `jvm_host` already enforces it; keep it.
- **The native engine is the single source of truth** for blocks, entities,
  time, weather, inventories and the wire. Paper's `ServerLevel` is a
  *projection*: it exists because plugins hold `World`/`Block`/`Entity`
  objects, not because it simulates.
- **One tick loop today: Paper's.** The boot starts Paper's real server thread
  and tick loop; the scheduler and command gates depend on it. The target is
  still the PatchBukkit model — never start Paper's tick loop and drive
  `SchedulerBridge`'s heartbeat from the native tick at 20 Hz — but that is
  future work (slice 6b), not a current claim.

### 2.2 Boot sequence (target ≤ 2.5 s to `listening on`, warm cache)

1. Parse `--bridge-plugins` and build the plan (already implemented, ~ms).
2. Start the JVM (`--enable-native-access=ALL-UNNAMED`, `-Xrs`, `--add-opens`
   for the NMS packages instruments touch; JDK 25 for Paper 26.x).
3. Load the Paper bootstrap classes from the verified jar and boot
   `DedicatedServer`/`CraftServer` headless: registries, `ServerLevel`,
   `PaperPluginManagerImpl`, `CraftScheduler`, command map, permission
   provider. Do **not** open a socket. The current boot does start Paper's
   tick loop (see §2.1); the native-tick takeover is slice 6b.
4. Install ByteBuddy bridges (§3).
5. Hand the load plan to Paper's real `loadPlugins()`/`enablePlugins()`.
6. Publish the plugin list to the native side; native listener opens after
   `bridge: JVM ready`.

Startup cost is real: loading ~21,000 classes takes 4.49 s cold and 2.60 s with
an AOT cache (**[research]**, JEP 483). Use AppCDS/AOT for the bridge JAR and
the Paper classes; the paper cache is content-addressed, so the archive can be
rebuilt on hash change.

### 2.3 Authority matrix (the part that decides whether this works)

Every operation is either native-owned, Java-owned, or mirrored. Ambiguity here
is what produces "loads but behaves wrong".

| Subsystem | Owner | Java sees | Writes travel |
|---|---|---|---|
| Blocks (`getBlock`, `setType`, `setBlockData`) | native | projection, chunk-granular | sync write-back, then event |
| Chunk load/generate, biomes | native | view handles | read-only projection |
| Time, weather, gamerules | native | values | write-back |
| Players: connection, movement, chat | native | `Player` handle | join/quit/move/chat events |
| Player inventory, held item | native | `Inventory`/`ItemStack` views | write-back + resync packet |
| Mobs: AI, pathfinding, damage | native | `Entity` handle | spawn/despawn/teleport/velocity/health mirrored |
| Block & item events | native fires | Bukkit event | cancel/result returns |
| **Save: world, player data, `level.dat`** | **native** | `World#save()` is a no-op that logs the refusal, or is mapped onto our writer | Paper autosave and its region writer are **disabled**; Paper's cache and `level.dat` live in the bridge cache dir, never beside our world |
| Scheduler | Paper's `CraftScheduler` | real | tasks run on the bridge worker or the tick thread |
| Commands, permissions, config, data folder | Paper | real | effects go through the bridge |

Known drift risks, to test explicitly: mob AI (two brains), block-entity
inventories, chunk unload while Java holds a handle, and teleports that move a
player between worlds.

**Persistence is decided before any bridge code.** A plugin that calls
`World#save()` must not write Paper's own region files next to ours. Paper's
autosave is disabled at boot, the world and player save methods are refused
with a logged reason, and the gate `bridge-persistence` asserts that our region
files are byte-identical after a plugin saves. Paper's own data directory is
explicit (`PaperBootOptions.data_dir`, passed as `user.dir` before boot), never
the host process's working directory; `bridge-jvm-paper` asserts that no
`world/`, `plugins/`, `logs/` or `server.properties` appears beside the host.

**Projection reads are the hot loop.** A plugin asks for one block at a time,
so the projection needs a chunk cache, not a per-call native read: a cache of
`view_distance + 2` square chunks per world, an L1 of 64 block states, and a
read budget. Target: 99% cache hit on a 10,000-block scan, and 65,536 reads in
≤ 50 ms. Gate: `bridge-world-read`. This is what makes WorldEdit possible at
M4, and it is cheaper to design now than to discover at M4.

**[measured 12 Dec 2026]** The first cache build
hits **99.36%** on a 10,000-block scan
(64 provider loads) and does 65,536 reads in **2.67 ms**; the gate passes.

### 2.4 Memory and handles

Never pass `World`/`Entity`/`ItemStack` objects across the FFI. Use a handle
table: a `uint64` id, resolved on the Java side in one hash lookup, with a
generation counter so a stale handle fails closed instead of aliasing a new
entity. Cache `jmethodID`/`jfieldID` at init: uncached lookup made a 10M-call
loop 24× slower (86,217 ms vs 3,572 ms — **[research]**).

---

## 3. Architecture B — the bridge

### 3.1 Instrumentation list (ByteBuddy, one class per concern)

| Bridge | Hooks | Native work |
|---|---|---|
| `WorldBridge` | `CraftWorld`/`ServerLevel` block get/set, `LevelChunk` section access, `ServerLevel#setDayTime`, weather setters | block read/write by state id; chunk presence check |
| `EntityBridge` | `CraftEntity` spawn/remove, `ServerEntity` teleport/velocity, `LivingEntity` health/damage | entity create/destroy, transform, health, damage with source |
| `PlayerBridge` | `CraftPlayer` join/quit, `ServerPlayer#doTick` position, chat/death/respawn | player lookup, message, kick, gamemode, position |
| `InventoryBridge` | `CraftInventory`, `CraftItemStack` construction and writes | inventory get/set by slot, item stack codec |
| `EventBridge` | `PaperEventManager#callEvent`, `PaperPluginManagerImpl` registration | *no work*: Java dispatch stays in Java |
| `CommandBridge` | `CraftServer#getCommandMap`, Brigadier `Commands` send | suggestions + execution round trip |
| `SchedulerBridge` | `CraftScheduler#mainThreadHeartbeat` | native tick calls it 20×/s |
| `PacketBridge` | Netty `Channel` creation | virtual channel, so ProtocolLib/PacketEvents/ ViaVersion see a pipeline |
| `PluginBridge` | `JavaPluginLoader`/`PaperPluginManagerImpl` | notify native of enable/disable and listener counts |

PatchBukkit runs the real event bus in Java and only needs a native event for
the ones the engine fires. That halves the work: **events are a Java problem,
world state is a native problem.**

### 3.2 Event coverage (the long tail)

The Paper API declares far more events than the ABI's 12. Generate the list
from the pinned `paper-api` JAR (one scanner pass, §10), then classify each:

- **Fired by the engine** (player, block, entity, inventory, world, server,
  weather): the bridge fires it from the native action, synchronously, with a
  `FireEventResponse { cancelled, data }` round trip (**[research]**, PatchBukkit
  schema).
- **Fired by Paper code we run** (command, plugin, lifecycle): Paper fires it;
  nothing to do.
- **Not applicable** (e.g. `ServerListPingEvent` before our ping path is
  bridged): listed as unsupported with a reason.

The gate is a generated test per event family: a fixture plugin registers a
listener, the client performs the action, the test asserts the payload and the
cancel result. Track coverage as a number in `bench/`. The target is a number,
not a mood: **every `Event` in the pinned `paper-api` jar that has an
`isCancelled()`**, plus every event any catalog plugin registers. The generator
emits the list and its count; the count only goes up on purpose.

### 3.3 Threads

- **Current boot:** Paper's own server thread runs the tick loop and the
  scheduler; the native tick takeover is slice 6b.
- Target: the native tick thread takes `PRIMARY_LOCK`, then fires synchronous
  Java events in place (zero channel hop).
- Async events (`AsyncChatEvent`, pre-login) run on a Java pool without the
  lock.
- `CraftScheduler.mainThreadHeartbeat()` is called from the native tick; a task
  that blocks the heartbeat is reported as a health signal, not hidden.
- A reentrancy check: a plugin thread that calls a world write gets a clear
  exception instead of a race.

### 3.4 Commands, permissions, libraries

- `plugin.yml` commands go to Paper's command map; Brigadier nodes built by
  plugins go to the dispatcher and the client's command tree.
- Permissions: real `PermissionManager`, so LuckPerms and Vault see normal
  Bukkit permissions.
- Libraries: Paper's `LibraryLoader` with `MavenLibraryResolver`
  (**[research]**), a per-server cache, `CHECKSUM_POLICY_FAIL`, and an
  `--bridge-offline` mode that refuses rather than silently skipping a plugin.
- ProtocolLib/PacketEvents need a real Netty `Channel` per player
  (`VirtualChannelManager` in PatchBukkit). Without it those plugins load but
  do nothing, which is worse than a refusal.

### 3.5 Where a plugin can still fail, and the policy

1. **NMS/reflection into CraftBukkit internals.** Real classes exist, so
   reflection mostly works; a version mismatch fails loudly.
2. **Native libraries inside a plugin (JNI).** Allowed; run unsandboxed.
3. **`Unsafe`, `sun.misc`, agents.** Allowed; the JVM flags expose them.
4. **Two sims disagreeing.** Mitigated by the authority matrix and by the
   drift tests: a mob fight near a chunk border, a teleport across worlds, a
   hopper next to a plugin-written block.
5. **A plugin that inspects `Bukkit.getVersion()`.** Return the Paper profile
   string, since that is the API it is compiled against.

**No plugin-specific hacks in the product.** Special cases live in `tests/`.

---

## 4. Reaching "100%" — the catalog ladder

"100%" is defined as: **every JAR in the catalog passes its acceptance run on
the current commit, and every JAR we refuse is listed with a reason.** The
catalog starts with the anchors and grows by pull request.

| Milestone | Anchors | What it proves | Gate |
|---|---|---|---|
| **M0** | none | headless Paper boots inside +MC, 0 plugins, `/plugins` empty, clean shutdown | `bridge-headless-boot` |
| **M1** | MiniMOTD 2.2.5 (hash pinned today) | ping path, manifest, commands, config, event — **12 Dec 2026**: enabled, 2 listeners, `/minimotd`, fired ping changes MOTD; **network half**: a real status client receives the plugin's MOTD over +MC's port, Paper owns none, and a forced slow ping falls back to the base MOTD inside the bound; **production status path (16 Dec 2026)**: the real `plusmc` binary's status listener routes through Paper's ping event and returns MiniMOTD's MOTD; **listener join half (13 Dec 2026)**: a real login/configuration/play client joined Paper on its test-only loopback listener with MiniMOTD loaded, and a fixture plugin recorded `PlayerJoinEvent`; the production host still owns the port. This is Paper's join path, not the bridge join. **bridge join half (13 Dec 2026)**: the production server booted Paper headless with no listener and a real +MC client's login fired Paper's `PlayerJoinEvent` through the bridge; the fixture recorded the joining player. | `paper-anchor-minimotd`, `paper-motd-live`, `paper-listener-join`, `paper-bridge-join` |
| **M2** | EssentialsX | commands, config, permissions, scheduler, economy hooks, teleport, chat — **probe 12 Dec 2026**: 2.22.0 enables, 54 listeners, 153 commands, `/essentials` answers; **bridge command half (13 Dec 2026)**: a real +MC client ran `/essentials` through Paper's command map and received EssentialsX's help, with MiniMOTD `/minimotd` and +MC `/time query daytime` in the same run; gameplay, permissions and economy untested | `paper-anchor-essentials`, `paper-bridge-command` |
| **M3** | LuckPerms, VaultUnlocked, PlaceholderAPI | permission provider, service registry, PlaceholderAPI expansion registration | `paper-anchor-perms` |
| **M4** | WorldEdit, WorldGuard | block volume read/write at speed, region events, brush tools | `paper-anchor-worldedit` |
| **M5** | CoreProtect, Multiverse-Core | block log through events, world create/load | `paper-anchor-worlds` |
| **M6** | ProtocolLib, PacketEvents, ViaVersion, GrimAC | real pipeline, packet interception, async combat checks | `paper-anchor-packets` |
| **M7** | TAB, Chunky, GSit, AuraSkills, VeinMiner | scoreboard, chunk gen, poses, skills, tool events | `paper-anchor-misc` |
| **M8** | 50-plugin catalog + 24 h soak with 20 bots | no leak, no deadlock, tick time stable | `paper-catalog`, `bench` |

Each anchor test does the same five things:

1. Stage the exact JAR, verify SHA-256 against the profile.
2. Boot the real server binary with the bridge.
3. Join a real client bot; run the plugin's own commands.
4. Assert gameplay and packets, not log lines.
5. Record an evidence JSON: hashes, versions, results, timings.

**Completion rule** (already written in `docs/PLUGIN_ACCEPTANCE.md`): a row is
complete only with an unmodified upstream artifact, an executable run, a
failure report tied to the hash, and an independent rerun. Keep that rule; it
is the difference between a catalog and a poster.

**What "100%" will not mean:** every JAR on the internet. It will mean every
JAR in the catalog, with a published unsupported list (NMS-only plugins with
private protocols, plugins with hardcoded server-brand checks, plugins that
require a Paper-specific patch we do not carry).

---

## 5. Effort and order (native side)

| # | Slice | Size | Depends on |
|---|---|---|---|
| 0 | ~~One-day spike~~ **done 12 Dec 2026**: Paper 26.3 boots headless in 15.3 s warm, 29,765 classes, `ServerLevel` constructs. The no-listener boot is proven by slice 2 | XS | — |
| 1 | Paper artifact fetch, hash pin, cache, `--accept-eula`, refuse-without | S | 0 |
| 2 | Headless Paper boot **done 12 Dec 2026**, both standalone (`bridge-headless-boot`) and through `JvmHost` (`bridge-jvm-paper`) | M | 1 |
| 3 | Handle table and world sync **native half done 12 Dec 2026** (`bridge-handle-table`, `bridge-world-sync`); Java-facing block get/set open | M | 2 |
| 4 | Player join/quit/move/chat, inventory view/write, item codec | L | 3 |
| 5 | Entity spawn/despawn/teleport/velocity/health/damage | L | 3 |
| 6 | `SchedulerBridge` heartbeat and thread contract — **Bukkit half done 12 Dec 2026** (`bridge-scheduler`); native-tick heartbeat open | S | 2 |
| 7 | Command map + Brigadier suggestions — **Bukkit/Brigadier half done 12 Dec 2026** (`bridge-commands`); **Paper plugin roots + cached root list + awaited Brigadier suggestions in the client tree done 17 Dec 2026** (`paper-bridge-command`); full plugin grammar not projected | M | 4 |
| 8 | Maven libraries through Paper's loader | S | 2 |
| 9 | Real Netty virtual channel (ProtocolLib class of plugin) | L | 4 |
| 10 | Event firing for the remaining families | L | 3–5 |
| 11 | Paper plugin loader (`paper-plugin.yml`, bootstrap) — **`paper-plugin.yml` proven by M1**; Paper refuses YAML commands in it; bootstrapper-only plugins open | M | 2 |
| 12 | Drift test suite (AI, hoppers, teleport, chunk unload) | M | 4–5 |
| 13 | Persistence policy: disable Paper autosave, refuse/map `World#save()`, `bridge-persistence` | S | 2 |
| 14 | M1 → M8 catalog — **M1 ping path (headless + real status client), M2 probe and bridge command half done**; M5–M8 open | L | all |

Slice **0** is the real decision point, and it is one day, not one week: if
headless Paper cannot construct a level without a network listener, the plan
changes before any bridge code exists. Slice 2 then repeats the same boot
inside our process, with our classpath, and has one week of budget.

---

## 6. Converter — what "100%" means there

The converter's 100% is not "ports everything". It is:

1. **Reads every JAR** in the catalog, including the full YAML a real
   `plugin.yml` uses.
2. **Predicts** what will happen on the bridge, and that prediction is checked
   against the real run.
3. **Emits a scaffold that compiles** for every Green plugin, and a precise
   why-not for every Red one.
4. **Keeps a port current** as the jar changes.

### 6.1 The front door (fixed 12 December 2026)

**[measured 11 Dec 2026]** `plusmc-convert analyze` on the pinned MiniMOTD JAR
exited with `plugin.yml: line 7: expected 'key: value'`. Line 7 is `- jmp`, a
block-list item under `authors:`.

**[measured 12 Dec 2026]** The same unmodified JAR now analyzes: exit 0, 452
classes, authors `jmp`, score red with 42 reflection members. The reader now
accepts block lists, nested `commands:`/`permissions:` maps and `|`/`>`
scalars, and refuses anchors, tab indents, flow mappings and a second document
with a line number. Two classification bugs went with it: Brigadier is Paper API, not NMS,
and lambda/string-concat `invokedynamic` plumbing is not reflection.
**Still open:** full unification with the bridge reader. That file is in flight
in another change, so the converter keeps its own reader for now; the fix above
is a superset of the shape that failed, not a third parser design. Also open:
`porter.cpp` still treats an empty `main` as "no main class", so a
bootstrapper-only Paper plugin would be flagged; the reader now records
`bootstrapper`/`loader`, the porter does not read them yet.

The first fix is **not** a third parser. `src/bridge/plugin_loader.cpp` already
reads block lists, nested frames, `dependencies.server` objects, tabs and
comments — the converter's `src/converter/jar_scan.cpp` is the poorer copy.
Unify on the bridge parser, extend it with `commands:`/`permissions:`
extraction for the IR, and delete the other reader. A real YAML subset then
lives in one place, with one test set.

| YAML shape | Today | Needed |
|---|---|---|
| Scalars, comments | yes | yes |
| Inline lists | yes | yes |
| **Block lists** (`- item`) | **no** | yes |
| **Nested mappings** (`commands:`, `permissions:` with sub-keys) | **no** | yes |
| Multi-line strings (`|`, `>`) | no | yes |
| Anchors/aliases, tags, multi-doc | no | refuse with a line number |

`commands:` and `permissions:` are the important ones: they are nested maps in
almost every real plugin.

### 6.2 Mapping table, generated not typed

**[measured]** MiniMOTD's report is dominated by
`member is not in the mapping table; its owner has a native path`. The table
was written by hand; it covers a slice of the API.

Generate it:

1. Emit the native side from `src/pluginapi/plugin.h` (40 host calls and 10
   events at HEAD; the ABI checker already parses this header, so the table
   follows the header instead of being typed twice).
2. Scan the pinned `paper-api` JAR for every class and method.
3. Join them with a **mapping spec**: status (`mapped`, `partial`, `gap`) plus
   a note for each member.
4. Gate it: a mapping checker refuses a member that the bridge
   implements but the table calls a gap (and the reverse), the same shape as
   `tools/check_plugin_abi.py`.

This turns "coverage" from an opinion into a generated number, and it is the
same table the bridge's event matrix can use.

### 6.3 A real IR, not a log

The analyzer should produce one typed intermediate representation:

- classes: name, super, interfaces, class-file version, annotations;
- methods: descriptor, instructions of interest, `invokedynamic` targets,
  string constants, field accesses;
- call edges, so a call into a bundled library can be followed one level;
- resources: config files, messages, schematics, models;
- manifest: commands, permissions, libraries, dependencies.

Everything else (score, map, port, catalog) reads the IR. One parse, many
products — this is also how the converter gets fast (§10).

### 6.4 Score that matches reality

Replace Green/Yellow/Red as the headline with a **capability vector**:

```
events: 18/18   commands: 4/4   world: 2/9   inventory: 3/3
scheduler: yes  config: yes     nms: 0 refs  reflection: 3 dynamic
```

Each cell has a bridge test behind it. A plugin's predicted score is then
"these capabilities, these gaps", and the catalog records the **real** result
next to it. Prediction accuracy is the converter's headline metric: on the
catalog, predicted-vs-actual must agree for ≥ 98% of capabilities, and every
mismatch is a bug in the table or the bridge.

### 6.5 Porter

Keep the current `port`/`--from-port` behaviour: native project, per-handler
files, work diff. Add:

- a **compile gate**: generated projects build in CI (already possible with the
  example plugin's CMake shape);
- a **behaviour gate**: for Green plugins, the scaffold's empty handlers are
  filled by a template per command/event, and a bot test checks the plugin
  enables and answers `/plugin`;
- **honest TODOs**: reflection computed at runtime, NMS version-specific code,
  and event-order assumptions are emitted as a report, never guessed.

What automation cannot do, with evidence: the best Java decompiler produced
syntactically correct output for 85.7% of classes and semantically equivalent
output for 78% (**[research]**). A port tool that claims more than "scaffold +
precise gaps" is lying.

### 6.6 Catalog

- Hosted index, signed, with history (the local `catalog --publish` already
  signs a static site).
- Every entry: JAR hash, Paper profile, capability vector, real run evidence,
  known issues, port status.
- Revocation: a hash pulled from the index is marked bad everywhere.
- Submission process with an independent rerun.

---

## 7. What "100%" costs

The slice table in §5 is the only estimate; these totals follow from it, so
there is one table to keep current, not two.

| Work | Calendar, one engineer |
|---|---|
| Native bridge to M1 (MiniMOTD green) | 3–5 weeks |
| M2–M3 (EssentialsX, perms stack) | 6–10 weeks |
| M4–M5 (WorldEdit, worlds) | 6–10 weeks |
| M6 (packets) | 6–8 weeks, highest risk |
| M7–M8 (catalog + soak) | 8–12 weeks, partly other people's plugins |
| Converter to the same bar | 8–12 weeks, overlapping |
| **Total to M8** | **about 9–12 months of one full-time engineer**, or 4–6 months with two |

The dominant risk is not code volume; it is the long tail of "loads but behaves
wrong": entity AI, inventory edge cases, event ordering.

---

## 8. Speed — measured today and targets

### 8.1 Measured baseline

**[measured]** On this tree, with the MiniMOTD 2.2.5 JAR (750 KB, 452 classes)
and a corrected `plugin.yml`. These are wall times from 11 December; the
`converter-speed` gate now asserts CPU time on a generated 500-class JAR
(median 14.1 ms analyze, 14.3 ms map, 15.5 ms port, 14.5 ms catalog on
12 December):

| Command | Wall time | Output |
|---|---|---|
| `plusmc-convert analyze` | **0.03 s** (3 runs: 0.03 / 0.03 / 0.03) | 452 classes scanned (455 entries, 3 skipped), score red, gaps |
| `plusmc-convert map` | **0.03 s** | member table, 4,530 non-API refs ignored |
| `plusmc-convert port` | **0.03 s** | 5 files, 48 KB |

So the scan is already millisecond-scale. The plan's speed work is about the
parts that are not built yet (decompile-free IR is fine; the bridge's runtime
path is not) and about keeping this number as the pipeline grows.

Reference points from research: a 1,234-class/8 MB corpus parses in 17.3 ms in
Rust (71k classes/s, 470 MB/s); ASM reads 36k–72k classes/s; ClassGraph does
51k classes/s cold. A 300-class plugin is **4–15 ms** of bytecode work. The
bottlenecks are ZIP inflation (libdeflate 413–921 MB/s vs zlib 236–473 MB/s),
process startup, and everything after the scan.

### 8.2 Converter targets

| Operation | Target | Why this number |
|---|---|---|
| `analyze` 500-class jar, warm | ≤ 15 ms | scan-only, single pass |
| `analyze`, cold process | ≤ 60 ms | process start dominates |
| `map` | ≤ 20 ms | same IR, table lookup |
| `port` | ≤ 50 ms | emit ~10 files |
| `catalog` 500 jars, 1 process, 8 threads | ≤ 3 s | ~6 ms/jar amortised |
| `--from-port` incremental | ≤ 15 ms | hash-compare, one parse |

**Measurement protocol:** the gate runs on a quiet machine and records both
wall clock and CPU (`user + sys`). Under load, wall clock is not evidence — one
run of the same 30 ms command took 13.95 s wall with 0.03 s CPU. The assertion
is on CPU time, with wall clock reported for information.

Rules that get there:

1. **One parse.** Build the IR once; `analyze`, `map`, `port` and `catalog` all
   read it. No second pass over the JAR.
2. **No allocation per class.** Arena-allocate the IR; classes are a flat
   array, not a tree of objects.
3. **Parallel by class.** A worker pool over the central directory; results
   merged in file order for deterministic output.
4. **Flat lookup tables.** The mapping table compiles to a sorted array of
   interned names; one binary search, no hash map churn.
5. **Read the ZIP once.** Memory-map the file, read the central directory, and
   inflate only the class entries in one pass.
6. **Cache by SHA-256.** A repeated `catalog` run over unchanged jars does not
   inflate them again; the cache lives beside the catalog.
7. **No JSON in the hot loop.** Serialise once, at the end.
8. **Benchmark gate.** `bench/converter` asserts the table above on the
   MiniMOTD JAR and a 500-jar synthetic corpus; a regression fails CI.

### 8.3 Bridge runtime targets

| Path | Research number | Target in +MC |
|---|---|---|
| JNI downcall | 6.7 ns warm (**[research]**) | not the budget |
| FFM downcall | 6.7–8.5 ns warm | use for hot primitives |
| FFM upcall | ~50–150 ns (planning number) | batch per event |
| Protobuf small message | 0.6–2 µs | **not** on the per-block path |
| String across the boundary | JNI 86–190 ns vs FFM 21–53 ns | UTF-8 + length, never `jstring` |
| Per-event round trip (fire + cancel + data) | — | **≤ 5 µs** |
| Tick overhead with 10 listeners on 5 events | — | **≤ 0.2 ms** |
| `WorldEdit` block write, 1M blocks | — | ≤ 1.5 s through a batched handle path |

Rules: batch, do not call per element (10M `GetLongArrayElements` per element
cost 12 s vs 1.4 s with region copies — **[research]**); cache handles; keep
`JNIEnv` in TLS (attach/detach is 50–100 µs — **[research]**); avoid critical
arrays for long work.

### 8.4 Startup

- JVM start: ~100–200 ms.
- Paper class load: seconds. JEP 483's AOT cache took 21k classes from 4.49 s to
  2.60 s (**[research]**); plugin classes use their own class loaders and are
  **not** cached by it, so each plugin pays its own parse.
- Target: `bridge: JVM ready` ≤ 1.5 s warm, ≤ 3 s cold.
- **[measured 12 Dec 2026]** A real headless Paper 26.3 boot is **15.3 s**
  wall warm (13.7 s by Paper's own timer) on this host. The first draft's
  "`listening on` ≤ 2.5 s" was not backed by a measurement and is withdrawn.
- **[measured 12 Dec 2026]** The same boot *in process* measures **16.8–45.7 s**
  (`bridge-headless-boot`, fresh server dir each run, shared host). The gate
  ceiling is 90 s. The spread is host load plus world creation, not a bridge
  cost; a quiet-machine number and a reused data dir are still open.
- **[measured 12 Dec 2026]** Through `JvmHost` the boot measured **22.6–53.2 s**
  (`bridge-jvm-paper`), including JNI start and Paper's save on stop. A plugin
  (EssentialsX) added about 15 s on the same shared host.
- Measure with `-Xlog:class+load,startuptime` in CI and keep the number in
  `bench/`.

---

## 9. Benchmarks and gates to add

| Gate | What it asserts |
|---|---|
| `paper-artifact` | fetch, hash pin, cache, offline refusal (**present**) |
| `bridge-headless-boot` | headless Paper boots, no TCP listener, clean shutdown, ≤ 90 s on this host (**present**) |
| `bridge-world-sync` | block/time/weather round trips, drift after 1,000 random writes (**present**, native half) |
| `bridge-handle-table` | generation-checked handles fail closed on stale/wrong-kind; 1M resolves ≤ 200 ms (**present**) |
| `bridge-world-read` | 99% projection-cache hit on a 10,000-block scan; 65,536 reads ≤ 50 ms (**present**) |
| `bridge-persistence` | Paper autosave off; a plugin `World#save()` leaves our region files byte-identical |
| `bridge-entity-sync` | spawn/despawn/teleport/velocity/health, 100 entities |
| `bridge-events` | generated per-family listener tests, payload + cancel |
| `bridge-scheduler` | 20 Hz heartbeat, delayed/repeating/async tasks, cancel (**present**, Bukkit side) |
| `bridge-jvm-paper` | the same boot through `JvmHost`, Paper stopped first, no listener (**present**) |
| `bridge-commands` | modern, legacy and Brigadier commands, suggestions (**present**, Bukkit side) |
| `bridge-commands` | plugin.yml and Brigadier commands, suggestions |
| `bridge-libraries` | Maven resolution, cache hit, checksum failure, offline |
| `bridge-packets` | ProtocolLib registers, sees a real packet, cancels one |
| `paper-event-matrix` | 464 events generated from the pinned `paper-api` JAR; rule table auditable (**present**) |
| `paper-listener-join` | a real login/configuration/play client joins Paper on loopback; a loaded plugin records `PlayerJoinEvent`; MiniMOTD still answers status afterward (**present**, Paper's own join path, not the bridge; test-only listener) |
| `paper-bridge-join` | the production `plusmc` server boots Paper with no listener; a real +MC client joins as a real Paper `ServerPlayer`/`CraftPlayer`, Paper's `PlayerJoinEvent` reaches a loaded plugin, and the client's disconnect fires Paper's `PlayerQuitEvent` and removes the player (**present**, Paper's online count is 1 during join; quit event carries the real player) |
| `paper-bridge-command` | the production `plusmc` server boots Paper with no listener; a real +MC client's Commands packet is parsed structurally for Paper plugin roots and MiniMOTD's greedy `args`/`ask_server` node, `/help` lists the roots, the native root cache is checked for hits inside its TTL, a stale fallback after a fixture-armed refresh failure, and recovery; Paper-backed tab suggestions (including an async Brigadier fixture and an 8 s slow fixture that times out empty at the 1.5 s bound while Paper keeps ticking and still runs `/minimotd` before the slow future ends) answer, and built-in, `/minimotd`, `/essentials`, player-only `/sethome`/`/home`, next-tick, throwing and unknown commands run as the real Paper player (**present**, real `CraftPlayer`/`ServerPlayer`; embedded loopback connection) |
| `paper-anchor-*` | one per catalog entry, real JAR, real client (**M1 present with real status and join clients, the join observer is a fixture; M2 probe present**) |
| `paper-drift` | AI/hopper/teleport/chunk-unload scenarios over 1,000 ticks |
| `converter-speed` | §8.2 table (**present**) |
| — | *Duplication debt:* six Paper gates repeat compile/patch/lsof, and `HeadlessBoot`/`EmbeddedPaper` both own a boot sequence; extract one shared driver and one `PaperRuntime` before adding more gates |
| `converter-predict` | predicted vs actual capability vector ≥ 98% |
| `bridge-speed` | ≤ 5 µs per event, ≤ 0.2 ms tick overhead, 1M block writes |

---

## 10. Risks and open decisions

| Risk | Impact | Mitigation |
|---|---|---|
| Headless Paper will not boot against a projected world | Blocks everything | Slice 0 proves it in one day; slice 2 repeats it in-process |
| Two world states drift | Silent data loss | Authority matrix + drift suite; one owner per subsystem |
| Paper distribution policy and the Mojang EULA | Legal | Fetch, never bundle; owner accepts the EULA; cache and pin the hash |
| Paper API profile changes each release | Constant work | Pin one profile; bump deliberately; catalog re-runs |
| JDK 25 requirement | Deployment | Bundle nothing; require a JDK, as Paper does |
| Entity AI duplicated | Combat bugs | Native owns AI; Java sees results. Battle-tested by grim/ViaVersion anchors |
| Protocol plugins need a real pipeline | M6 risk | Virtual channel slice early; it is the gate for 4 popular plugins |
| Speed work gold-plating | Time | Targets above are gates, not goals; stop when green |

**Decisions to make before slice 1:**

1. Paper jar: fetch or refuse? (Recommend: fetch, pinned, consented.)
2. World authority: native (recommended) or Paper?
3. One Paper profile per Minecraft version, or one moving profile?
4. Do we ever accept a plugin-specific shim in the product? (Recommend: no.)
5. Is the catalog public and signed from day one? (Recommend: yes; the signed
   site already exists.)

---

## 11. First two weeks, concretely

0. Run the one-day spike first: boot headless Paper standalone, print class
   count and boot time, prove a level constructs without a network listener.
   If it fails, stop here and rewrite §2.
1. Add `paper-artifact`: fetch the pinned Paper 26.3 jar from Fill, verify
   SHA-256, cache it under the config dir, refuse offline runs cleanly. Test:
   `paper-artifact`.
2. Add the headless boot to `java/bridge`: `DedicatedServer` with no network,
   no tick, log the server banner, shut down cleanly. Test:
   `bridge-headless-boot`, with a time budget.
3. Add the first bridge: block get/set and time/weather, with a handle table.
   Test: `bridge-world-sync`.
4. Unify the converter on the bridge's manifest parser (block lists, nested
   maps, `commands:`/`permissions:`), re-run MiniMOTD, and record the first
   real capability vector.
5. Add `bench/converter` with the table above on the MiniMOTD JAR, so the
   30 ms number cannot regress while the IR grows.

**Status 12 Dec 2026:** step 0 done (spike passed, 15.3 s warm); step 1 done
(gate `paper-artifact`, whose driver is not part of this commit); step 2 done both in a
standalone driver and through `JvmHost` (`bridge-headless-boot`,
`bridge-jvm-paper`); step 3 done on the native side (handle table, world
sync); step 4 done for the reader (unmodified MiniMOTD analyzes; shared-reader
unification still open) and extended to prefer `paper-plugin.yml`; step 5 done
(`converter-speed`). Beyond the two weeks: the Bukkit scheduler and command
contracts, M1's listener and bridge join halves, and the M2 EssentialsX probe
and bridge command half on the boot.

That produces the first honest data point: either headless Paper works here, or
the plan changes early and cheaply. It works: the risk now moves from "will
Paper boot" to "what does an in-process boot cost" (slice 2).

---

## 12. Sources

Measured in this tree: `plusmc-convert analyze|map|port` timings and the
MiniMOTD manifest failure (11 Dec 2026); the ABI counts from
`src/pluginapi/plugin.h`; the test results in `docs/PLUGIN_ACCEPTANCE.md`.

Research (all fetched December 2026):

- PatchBukkit: architecture, headless Paper, ByteBuddy bridges, FFM+protobuf,
  the 17-plugin integration list, GPL-3.0, no published benchmark —
  `github.com/Pumpkin-MC/PatchBukkit`, `blog.pumpkinmc.org/2026-10-23-patchbukkit-nms-and-headless-paper`.
- Cardboard: real `paper-api` artifact, PaperPluginLoader switch, missing
  plugin bootstrap, ProtocolLib `CraftPlayer` failure, no compatibility
  list — `github.com/CardboardPowered/cardboard`, issues #189, #483, #498,
  `github.com/dmulloy2/ProtocolLib/issues/1146`.
- Banner: 93% CraftBukkit patches applied, plugin compatibility "poor" —
  `github.com/TaiyitistMC/Banner`.
- Patch vs behaviour: CraftFabric's minimal working set —
  `github.com/tr7zw/CraftFabric`.
- JNI vs FFM: 6.7–8.5 ns no-op downcalls — `github.com/apangin/nalim`,
  `github.com/canetizen/jni-ffm-benchmark`; string cost —
  `minborgsjavapot.blogspot.com/2023/08/java-22-panama-ffm-provides-massive.html`;
  attach cost — `ptupitsyn.github.io/Ignite-JNI-Thread-Detach`; JNI best
  practices (cached ids, array regions) — `developer.ibm.com/articles/j-jni`;
  JEP 454 (`openjdk.org/jeps/454`), JEP 472, JEP 423.
- Protobuf and IPC: ~0.9 µs/764 B — `github.com/GSSwain/benchmark-serialization-deserialization`;
  ring vs socket — `victoranderssen.com/blog/linux-ipc-benchmark`.
- Class loading and AOT: JEP 483 (`openjdk.org/jeps/483`); warmup —
  `usenix.org/system/files/conference/osdi16/osdi16-lion.pdf`.
- Scanner speed: ASM (`asm.ow2.io/performance.html`), ClassGraph 6.0.2 release
  notes, Rust class parse benchmark
  (`github.com/JavaPerformance/jvmti/blob/main/docs/BENCHMARKS.md`).
- Decompiler accuracy: `arxiv.org/pdf/2005.11315`.
- Paper libraries: `docs.papermc.io/paper/dev/plugin-yml`,
  `LibraryLoader.java`, `MavenLibraryResolver.java`,
  `maven.apache.org/resolver/about-checksums.html`.
- Mappings and licence: `minecraft.wiki/w/Obfuscation_map`,
  `minecraft.net` 2025 unobfuscation announcement,
  `github.com/FabricMC/mapping-io`, `github.com/FabricMC/tiny-remapper`.
- MiniMOTD profile and hash: `docs/evidence/paper/minimotd-2.2.5-plusmc-26.3.json`.
