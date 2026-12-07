# Native C++ client (no JVM at runtime)

**Status: planned, not implemented.** This is a separate product from the +MC server
and from the stock Minecraft Java client. The server continues to speak the Java
Edition protocol; this client implements that protocol natively in C++.

The reference point is Horizon: a scratch-built client that does not run a JVM during
gameplay. This plan takes the same product direction, but the implementation is C++20,
uses the existing +MC protocol/data conventions, and is built and tested in this
repository. It is not a wrapper around a Java client and it is not a Bedrock client.

## 1. Goals

- A native executable that starts without a JVM, Java libraries, or a Java launcher.
- One-time preparation may use Java to run vanilla's data generator and to read the
  player's own client jar; after that, gameplay has no Java dependency.
- Connect to +MC canonical 777 first, then the T1 1.21.11 protocol 774.
- Reuse the server's generated protocol tables, packet-name vocabulary, data loaders and
  world/chunk code where the client and server share a concern.
- Reach a playable first-person client: terrain, movement, inventory, block interaction,
  chat, entities and a usable HUD.
- Support local native C++ mods under a frozen ABI. Server-delivered content remains
  WASM/data only, following [`MOD_DISTRIBUTION.md`](MOD_DISTRIBUTION.md).
- Keep the launcher and client startup native. No Java is installed or spawned by the
  launcher.

## 2. Non-goals

- Running Fabric, Forge, NeoForge, Paper plugins or any other Java mod in the client.
- Shipping Mojang textures, sounds, models, language files or other game assets in this
  repository. Preparation reads the user's legal copy; the cache is generated locally.
- Reimplementing Bedrock or its protocol.
- Full vanilla parity in the first milestone. The client grows through vertical slices,
  like the server did.
- Promising millisecond startup for the whole game. The native executable removes the
  JVM and the Java launcher; loading the world and connecting to a server still take
  measurable time. The targets are in §8.

## 3. What "native" means here

There are three different artifacts people call "the client":

| Artifact | Runtime | Status |
|---|---|---|
| Stock Minecraft Java client | JVM + `client-*.jar` | Works with +MC today; used by the real-client tests |
| Native +MC client | C++ executable, no JVM | Planned in this document |
| Bedrock client | Native, different protocol and assets | Out of scope |

The native client may read a vanilla client jar **once** during preparation because that
is where the user's textures, models, sounds and language files live. The preparation
tool converts them into a versioned asset cache. The game executable reads only that
cache; it does not load Java classes, start a JVM, or require a Java installation.

The client implements the Java Edition network protocol directly. A Java server does not
know or care whether the peer is a Java client or this native client; it sees the same
packets. Conversely, Java mods cannot be loaded because there is no JVM, which is the same
trade Horizon makes.

## 4. Target architecture

The eventual layout is deliberately separate from the server so the client can be built
and shipped independently:

```
client/
├─ app/                 native entry point, command line, crash handling
├─ platform/            window, input, gamepad, clipboard, audio device
├─ render/              renderer abstraction, texture atlas, chunk/entity passes
├─ assets/              prepared-cache reader, resource handles, hot reload in dev
├─ net/                 status/login/configuration/play state machine
├─ world/               chunk decode, palette, light, collision, block entities
├─ game/                player state, prediction, inventory, interaction, chat
├─ ui/                  HUD, screens, chat, inventory and menus
├─ audio/               sound events and streaming
└─ mods/                local native C++ ABI; no server-supplied native code
```

Candidate stack, pinned by the 14A decision gate:

- **Language/build:** C++20 and CMake, matching the server.
- **Platform:** SDL3 for window, input, gamepad, clipboard and audio device. It is a
  C library with no JVM or Rust runtime.
- **Rendering:** start with an OpenGL 4.1 baseline (the macOS ceiling) behind a thin
  renderer interface; evaluate bgfx on macOS/Linux/Windows before committing to a
  cross-platform backend. No Rust renderer dependency is required.
- **Assets:** a prepared, memory-mappable cache. The game does not parse the vanilla jar
  at startup.
- **Threading:** one render thread and a bounded worker pool for meshing, asset decode
  and chunk preparation. Network reads stay off the render thread.

The first renderer milestone only has to draw a stable world. The renderer interface is
kept small enough to swap OpenGL for another backend without touching game logic.

## 5. Protocol and server compatibility

The client uses the same generated packet-name tables as the server. It does not copy a
second set of hand-written packet ids.

- **Canonical first:** connect to a +MC 26.3 / 777 server. This is the same protocol the
  server already tests with real vanilla clients, so a native client has a known peer.
- **Offline first:** complete status, login, configuration and play in offline mode.
  Online-mode authentication comes after the protocol path is stable.
- **Then T1:** add 1.21.11 / 774 after the canonical path. T1 is a server translation
  target, not a second native protocol architecture; the client can simply speak 774
  when connecting to a server that advertises it.
- **Shared data:** reuse the server's registry, block-state, item, chunk and NBT readers
  where they are client-safe. Do not fork packet code that can be generated.
- **Fail closed:** unknown packet ids, malformed lengths, out-of-range palette ids and
  bad registry indices disconnect with a readable reason. The client is a network
  parser and gets the same fuzz/ownership discipline as the server.

## 6. One-time preparation and assets

The existing `tools/vanilla_assets.py` and `tools/vanilla-data` are the starting point.
They already document the Horizon-style prepare step: use Java once to run vanilla's
data generator, then convert the user's client jar into assets the native client can
read.

Preparation output is versioned and hash-addressed:

- texture atlas source images and animation strips;
- block/item models, blockstate variants and item display transforms;
- fonts and language strings needed by the client UI;
- sound definitions and audio files;
- registry and protocol metadata generated for the same release.

The cache is not committed. A cache built for one release is not silently used for
another; the client records the source jar hash, release id and asset schema version.
Missing or bad entries fall back to explicit placeholder resources and a logged reason,
never to an unverified file.

## 7. Milestones

Phase 14 is post-1.0 and should not delay the server's 1.0 gates. It can start as a
parallel spike once the server protocol and T1 paths are stable.

### 14A — Headless native protocol client

**Goal:** prove that a native process can join a +MC 777 server with no Java runtime.

- CMake target `plusmc-client` (headless mode), no window required.
- Generated clientbound/serverbound tables; login, configuration and play (a
  status probe can follow).
- Read the server's registries, tags, Join Game, chunk batch, keep-alive and chat.
- Read the chunk batch and print world/entity/inventory summaries; section decoding
  arrives with the renderer in 14B.
- Test with the existing socket test server and a no-Java process check.

**Gate:** join, receive terrain, send movement and chat, disconnect cleanly; no `java`
process is started by the client.

**Status:** `plusmc-client` implements this slice for canonical 777. It reuses the
engine's framing and generated packet tables, reports the registry/tag payload, the
view-distance chunk batch and entity/inventory packet counts, sends movement and chat,
and requires the server's chat echo before exiting. `ctest -R native-client` starts the
real server and puts a fake `java` executable on `PATH`; the marker stays absent. The
client has no window, asset cache or JVM.

### 14B — Native window and terrain

**Goal:** the first visible native client.

- SDL3 window, input, resize and frame loop.

  **Status (14B-1):** the window and frame loop are in. SDL 3.4.20 is vendored in
  `third_party/SDL3` (zlib, unpatched, tests/examples/docs/IDE projects removed) and
  linked static-only behind `-DPLUSMC_CLIENT_WINDOW=OFF`; `plusmc-client --window`
  opens a window and presents frames, `--render-smoke frame.ppm` renders one frame
  offscreen. Rendering goes through a software surface, so the same pixels come out
  with or without a display and `ctest -R client-window` checks the frame headless.
  The scene is a placeholder (sky gradient, sun, a ground of the game's own block
  textures from the prepared cache, HUD bar) until chunk meshing below lands.
  `--window` opens on the title screen
  instead — wordmark, `in cpp` subtitle, tilted splash, and the game's button
  column (`Singleplayer`, `Play Multiplayer`, `Options...`, `Quit Game`) with the
  multiplayer screen behind it — and `--scene` draws the placeholder world.
  `docs/PHASE14.md` §2/§2b track the details.
- Prepared asset cache and texture atlas.

  **Status (14B-3):** the cache is in. `plusmc-client --prepare-assets` reads the
  player's client jar and asset store once and writes `<root>/<version>/assets/**`
  with a `cache.json` naming every file's size and SHA-1, under the user's own
  data directory (`$PLUSMC_ASSET_CACHE`, `~/Library/Application Support/plusMC`,
  `%APPDATA%/plusMC` or `$XDG_DATA_HOME/plusmc`); the build is written to
  `<version>.new` and renamed into place, so an interrupted preparation cannot
  look complete. The frame loop reads only that cache and never parses the jar:
  a missing cache is prepared from the install on first use, an edited entry is
  detected by its digest and rebuilt (or, with no install left, the menu run
  fails and names it), and a warm title-screen frame is 0.49 s against 4.7 s for
  a run that prepares first. `ctest -R asset-cache` proves the layout, the
  digests, the traversal-skips and the no-assets refusal with a synthetic jar.
  Details and the measured numbers: `docs/PHASE14.md` §2c.

  **Status (14B-4):** the texture atlas is in. `client/atlas.cpp` packs the
  cache's `textures/block/*.png` into a 256×256 RGBA atlas, a 16×16 grid of 16×16
  tiles in sorted path order, with a four-level mip chain built per tile so no
  filter crosses a tile boundary; every file is hash-checked against the cache
  manifest before it is decoded, the jar is never opened, animated strips
  contribute their first frame and non-16×16 images are skipped. The scene's
  ground is drawn from it (`--render-smoke`, `--scene`), sampling level 0–2 by row
  height, and `--atlas-smoke [--atlas-mip N]` renders the atlas itself one texel
  per pixel. The atlas is built only for runs that draw blocks: that guard saves
  ~0.15 s of startup the title screen cannot use. `ctest -R asset-atlas` checks
  the atlas texel for texel against the cache's PNGs, mip 1 against an
  independently computed average, and the scene with the jar and store deleted.
  Details and numbers: `docs/PHASE14.md` §2d.

  **Status (14B-5):** chunk meshing is in, on the real window path. `--world`
  joins a server, keeps the spawn chunk batch, decodes each section's paletted
  containers off the wire (`client/chunk_data.cpp`), resolves the registry ids
  through the shared block-state table, and turns sections into per-face quads
  with the cache atlas' texture for that face and light from the cell the face
  looks into (`client/chunk_mesh.cpp`). The camera is the synchronise-position
  packet's (eye height 1.62, its yaw and pitch), and `client/raster.cpp` draws the
  frame with a perspective-correct, z-buffered CPU rasteriser — sky gradient, mip
  choice by texels per pixel, fog into the horizon colour. The light is the
  packet's own: `max(sky, block)` through vanilla's lightmap ramp
  (`0.15 + 0.85 * light / 15`) times the face brightness, so a side under an
  overhang is dimmer than open ground. Chunks are meshed in column order, so a
  batch is one quad list and one frame every run (`frame_stable` says so).
  `--world-smoke <ppm>` renders one such frame offscreen for the tests. The atlas grid grows with the
  cache (a real 26.3 cache is 1251 block textures, so 512×656 rather than the
  256×256 a 16×16 grid could hold), which 14B-4's fixed grid had silently made
  most of the world untextured. `ctest -R world-mesh` checks the batch decode, the
  quads, the camera, the textures and shades in the frame, determinism (two frames
  of a batch byte-identical; two sessions agree on the batch), and a run with the
  install directory gone. Details, bugs and numbers: `docs/PHASE14.md`
  §2e.

  **Status (14B-6):** input is in. `--world` captures the mouse on click
  (Escape releases), mouse motion turns the camera (0.15°/pixel, pitch clamped
  to ±90), and WASD/arrows, Shift and Space move and jump the player; the eye is
  `feet + 1.62`. `client/player.cpp` is a pure 0.6×1.8×0.6 AABB with
  axis-separated, bisected contacts over the decoded spawn batch, using the
  shared registry's `blocksMotion()` predicate; walk 4.317 m/s, sprint 5.612,
  jump 8.4 m/s under 32 m/s² gravity. The moves are local (the session is still
  the snapshot), and full-vanilla player physics/reconciliation stays in 14C.
  `ctest -R client-player` pins the signs, speeds, wall contact and jump;
  `--world --window --frames 2` against a live server is the path smoke.
  Details: `docs/PHASE14.md` §2f.

  **Status (14B-5b, step 5):** the world streams. The session stays open; the
  client sends its position at 20 Hz, the server moves its chunk centre and
  streams a batch per crossing, and `client/chunk_store.cpp` holds exactly the
  announced square — the server sends no forget packet, so the client prunes on
  Set Chunk Cache Center itself, and drops a chunk data packet that arrives
  outside the centre + radius it announced. `client/chunk_mesh.cpp` keeps one
  quad list per column and rebuilds only the columns an arrival or an unload
  can have changed (neighbours included, invalidated internally so a caller
  cannot forget), and `client/raster.cpp` walks those lists in place, so a
  streaming frame copies no quads. Measured against a real 26.3 server at view
  distance 3: a 48-block walk crosses three boundaries, 15 columns arrive and
  15 are pruned, 49 are held at every point, the incremental mesh equals a
  from-scratch rebuild, and meshing costs 3.0–3.5 ms per column (79 columns for
  the whole walk); a frame that streams nothing does no mesh work. `ctest -R
  world-stream` walks, settles on the full square, and checks the frame is
  textured; `ctest -R client-stream` pins the store, the seams and the budget
  without a server. Details, bugs and numbers: `docs/PHASE14.md` §2g.
- Chunk section meshing, block textures, fog, sky and a first-person camera —
  meshing, textures, fog, sky, the camera's position/look (14B-5), input that
  moves it (14B-6) and the streaming world that arrives while it moves (14B-5b)
  are in.
- Render a server-generated world; screenshot comparison against a known view —
  a real generated world is rendered from the server's spawn batch; the
  screenshot comparison is still open.
- Startup targets measured on the development machine.

**Gate:** stable 60 fps target at the configured view distance, no JVM, and a screenshot
that matches the expected terrain layout.

### 14C — Interaction, entities and inventory

**Goal:** a playable survival/creative loop.

- Player physics and server-authoritative reconciliation.
- Block placement/breaking, hotbar, inventory and container screens.
- Chat, commands and the first HUD.
- Entity spawn/remove, item entities, player skins and basic mob rendering.
- Connect to T1 774 as the second protocol target.

**Status (14C-1):** blocks break and place. `client/picking.cpp` casts the
crosshair's ray with the shared `mc::world::clip_solids` walk against the
client's own store, so the client and the server agree on the block and on the
face ordinal the wire carries; the window sends `player_action` on left click
(creative: one START, the server breaks instantly; survival: START on press and
STOP on release, since mining time is not modelled yet) and `use_item_on` on
right click, and applies the server's `block_update` back into the store through
a palette write that appends states and ignores columns it no longer holds.
Keys 1–4 pick a hotbar slot, and the crosshair is drawn while a window is open.
A creative session seeds four slots with the same `set_creative_mode_slot` write
the inventory screen will send — an empty hand cannot place, and that screen is
still 14C's inventory work. Picking costs 0.51 µs, a break's round trip 2 ms and
a placement's 0 ms against a local server, both acked; `ctest -R client-picking`
and `ctest -R world-interact` are the unit and end-to-end tests. Details,
numbers: `docs/PHASE14.md` §2h.

**Status (14C-2):** other entities arrive and are drawn. `client/entity_store.h`
decodes the canonical 777 Add Entity, Entity Position Sync and Remove Entities
packets (the layouts `src/server/entity_packets.h` writes, with the LpVec3
velocity and 26.3's `PositionPath` type), keeps them in an id-ordered map — a
re-pair is not a second spawn, and a sync carries no type so the spawn's stands —
and `LiveSession` counts spawns, removals and syncs, ignores Set Entity Data's
body, and never predicts motion. The frame draws a camera-facing quad per entity
into the terrain's depth buffer, so a mob behind a hill is hidden, with one flat
colour per type as a model placeholder. 0.016 µs per applied sync;
`ctest -R client-entities` (wire layouts, store, truncation, cost) and
`ctest -R entity-stream` are the tests. The end-to-end run follows a summoned pig
from its Add Entity (6.47 blocks, 20 syncs, 1,818 billboard pixels over 91,130
terrain pixels) through `/mobs kill` to the Remove Entities that empties the store
and a second frame with no billboard in it, then pairs a real second client's
player (type 159, 12.11 blocks, 760 pixels) through the same store. Details:
`docs/PHASE14.md` §2i.

**Status (14C-3):** the hotbar is the server's player menu. `client/inventory.h`
keeps the 46 menu slots the server describes with `container_set_content` and
`container_set_slot`, through a clientbound ItemStack reader that walks every
component codec the 26.3 registry can write (a clientbound patch value has no
length prefix, so an unknown codec is refused rather than guessed at);
`client/hotbar.h` draws the nine slots from that store — the selected slot's
outline, each stack's block texture from the same prepared-cache atlas the
terrain uses, and the stack's count — and keys 1..9 select a slot. A content
packet for another window (a chest, a furnace) is decoded and dropped: those
screens are the next slice. `ctest -R client-inventory` (stack codecs, the menu,
the HUD's pixels) and `ctest -R inventory-stream` (a real creative session's four
seeded slots echoed by the server, then drawn) are the tests. Details:
`docs/PHASE14.md` §2j.

**Status (14C-4):** a block menu the server opens is a window the client keeps and
draws. `client/inventory.{h,cpp}` reads `open_screen` in its own field order —
the container id before the menu id — and takes its title from the NBT component,
rendering a known `translate` key as its label and an unknown one as itself;
`ContainerWindow` holds the window's id, menu type, title, state id and slots,
the content packet fills it (a chest is 27 slots then the player's 36, 63 in
all) without touching the player menu, a slot update rewrites it, and
`container_close` clears it. `client/container_screen.{h,cpp}` draws the screen:
a centred titled panel, the window's own 9-wide grid, then the player's main rows
and hotbar, every stack's icon from the prepared-cache atlas. `LiveSession`
counts the opens and closes and sends the serverbound `container_close` on
Escape. A click inside the window is a serverbound `container_click` carrying the
window's state id and pre-click cursor (`write_container_click`: PICKUP,
QUICK_MOVE, the three clicks of a QUICK_CRAFT drag and PICKUP_ALL), and
`set_cursor_item` keeps that cursor current after a click.
`--world-container` is the end-to-end run: a chest is placed through the real
click path, right-clicked, and the frame drawn is the server's window; it also
picks seven stone out of the window's hotbar slot 57 and then puts it back with a
second click — the pair that only works when the cursor packet was decoded. A
`--world-furnace` run places a furnace, feeds it coal and cobblestone through
menu clicks, and draws the four `container_set_data` timers as a flame meter and
a cooking meter under the furnace's three slots. A `--world-drag` run opens a
chest and uses the click types that need state: a right drag places three stone
one per slot, a left drag divides seven more over three slots as 2/2/2 with the
odd one left on the cursor, and a double-click gathers every stone in the menu
onto the cursor. `ctest -R client-container` (the packet layouts including the
click, drag and gather bodies, the store, the screen's pixels) and `ctest -R
container-stream` (window 1 'Chest', menu 2, 63 slots, a click answered, 63
frames, >60k screen pixels, plus the furnace band and the drag's 2/2/2 and
15-stone gather) are the tests.
**Status (14C-5):** the server's `player_position` is the authority the client
reconciles to. `client/player.{h,cpp}` keeps 64 ticks of applied input
(`PositionHistory`, `record_tick`) and `apply_server_position` rewinds to the
state recorded for the server's tick, replays the client's own input after it
through `step_player`, and keeps the local state within `kPositionTolerance` or
adopts the replay; a tick the history does not hold snaps. Yaw, pitch and the
ground flag always come from the server. `LiveSession` now parses the whole 777
body into a `PositionSnapshot` (position, velocity, look, `u32` relative flags —
the old parser read yaw/pitch out of the velocity fields, which only agreed
because this server sends zeros), `fold_relative_position` folds the relatives,
and the frame loop records each frame's pre-step state and reconciles a
`teleported` poll at `last_sent_tick + 1`, the first tick after its last 20 Hz
report — the packet describes the position after that tick, so resuming at the
tick itself would re-apply a step the server had already seen. A tick the
history has dropped snaps and drops the velocity carried into the correction (a
fall's 78 blocks/s is not motion). 777 has no tick field, so `last_sent_tick` is
the newest tick the server can be answering; it has no ground flag either, so
`on_ground` stays predicted. `LiveSession::send_chat` lets a run ask the
server's own `/tp` to move it mid-play. `ctest -R client-player` pins the three
outcomes, the trim, the relative fold and the snap's velocity reset;
`world_stream_test.py` is the parser's wire half (spawn teleport accepted
through the full parser, 249 reports sent), and `position-reconcile`
(`position_reconcile_test.py`) runs the frame loop itself (`--world-reconcile`)
against a real server: the
first mid-play `/tp` is folded and replayed over (2.36 blocks of the client's own
input on top of the server's position), the second, 150 ticks after the reports
stopped, snaps the carried 78.5 blocks/s to zero. plus-mc's teleport writer
sends an empty relative set, so the relative arithmetic is only the unit test's;
history entries are frames, not a fixed 20 Hz tick. Details: `docs/PHASE14.md`
§2l.
**Status (14C-6):** collision asks a cell for its boxes instead of one solid
flag. `BlockShape`/`block_shape` build a slab's half and a stair's
`BlockStairs.getCollisionBoxList` composition (the full half, the quarter on the
facing side, and the eighth an inner corner adds, for all four facings and both
halves) from the block state's name and properties, so no asset or server call
is needed; `ShapeQuery` replaces the bool query in `step_player` and
`apply_server_position`, and `block_solid_at` is “has any box”. Working the
check exposed a store bug: a section the server sends as one palette entry had
no cell buffer, so a block update into it — a block placed in open air — was
dropped; the store now materialises the section and reads a uniform one as its
single palette id. `ctest -R client-player` pins the boxes (every stair variant
rasterised against masks taken from 26.3's `blockstates/oak_stairs.json` and the
three stair models, inner and outer top corners included, plus the three slab
types) and a walk that lands on
a slab's top, stops at a stair's step face at 2.2 mid-cell where the same walk
over a cube stops at 1.7; `block-shapes` (`block_shapes_test.py`,
`--world-shapes`) does it against a real server: `/setblock` puts a slab and a
default stair in the air, the loop falls onto the slab's top (0.5, not the
cube's 1.0) and walks backwards into the step, stopping 0.8 into the stair's
cell where a cube would stop it at 1.3. Fences, walls and the rest are still
cubes. Details: `docs/PHASE14.md` §2m.
**Status (14C-7):** a grounded walk auto-steps up to vanilla's 0.6
(`kPlayerStepHeight`): a blocked horizontal sweep retries the same move lifted
by the step height, then settles onto the shape's own top, so a slab's half and
a stair's step are walked up while a full cube or anything over 0.6 still stops
the walk. It runs inside `step_player`, on the same `ShapeQuery`, so a replayed
input and a live frame step alike, and only from the ground: the same face
taken in mid-air is not a step. `check_shapes` pins a slab climb, the stair's
base-then-step climb to 65.0, an airborne walk refusing that slab face, and the
cube and a 0.65 box stopping at the face with the feet unmoved; `block-shapes`
now ends when the shape smoke's walk stands on the stair's own step top — feet
1.0 above the stair's base at 0.78 into the cell, where 14C-6 stopped at the
face with the feet at 0.5 — and a climb that never completes fails at 90 ticks
with its own message instead of the 900-tick ceiling. Details:
`docs/PHASE14.md` §2n.
**Status (14C-8):** fences and walls have their own boxes, taken from the game's
collision data rather than its models: a fence is a 0.375..0.625 post plus a
4-px arm per connected side, a wall a 0.25..0.75 post while `up` plus a 6-px arm
per side that is not `none` (a post-less arm reaches 11 px in), and both stand
1.5 tall — the invisible half above the rail that keeps them from being jumped,
which also means `low` and `tall` walls collide alike. `check_shapes` samples
twelve states on a 1/16 grid against vanilla's own boxes and walks into a fence
post (stops at 1.075, where a cube stopped at 0.7) and a wall post (0.95),
neither climbed; `block-shapes` now continues off the stair's step onto a stone
block and into a fence, stopping 0.925 into the fence's cell with the feet at
the step's height where a cube would have stopped at 1.3. Details:
`docs/PHASE14.md` §2o.
**Status (14C-9):** panes and fence gates have their own boxes. A pane —
glass, stained glass, iron bars or copper bars — is `CrossCollisionBlock`'s
7..9 px post and one 7..9 px arm per connected side, one block tall (the model
*is* the collision, so there is no invisible half and the 0.6 step does not
climb it). A closed gate is a 4-px plane across the whole cell and 1.5 tall,
thin in the axis it faces; an open gate has no collision at all (`in_wall` and
`powered` change only the model). `check_shapes` samples both on the 1/16 grid
against vanilla's boxes and pins the walks: a pane's post stops the box at
1.1375, a closed gate at 1.075, neither climbed, while an open gate lets the
walk through.
`block-shapes` now continues past the fence: the loop removes it, lays two more
stones and a pane, records the stop 0.8625 into the pane's cell, swaps it for a
closed gate and records the stop 0.925 into the gate's cell with the feet still
at the step's height. Details: `docs/PHASE14.md` §2p.

**Status (14C-10):** doors have their own boxes. `DoorBlock` is one 3-px plane,
full height in both halves and blind to `half` and `powered`: shut it stands
flush against the edge opposite `facing` (a door facing east occupies the west
part of its cell), and open the leaf has swung a quarter turn — clockwise for a
left hinge, the other way for a right one — and still collides, unlike an open
gate. `check_shapes` samples the four facings, both halves, both hinges and
`powered` against vanilla's boxes and pins the walks: a shut north door stops
the box at 1.5125, past where a cube's face would, and an open north door's
swung plane is out of the walk's way.
`block-shapes` now continues past the gate: the loop takes it away, lays the
door's stones, teleports behind the door (the command can set only its default
state) and walks south into the panel, recording the stop 0.5125 into the cell —
across the boundary a cube would have stopped it at. Details:
`docs/PHASE14.md` §2q.

**Status (14C-11):** chests have their own boxes. `ChestBlock.SHAPE` is 1..15 px
on both horizontal axes and 0..14 px high, so the box is inset 1 px from every
side but the floor; `facing`, `type` and `waterlogged` change only the model, and
the trapped and ender chests share the box. `check_shapes` samples all three
kinds on the 1/16 grid against vanilla's box and pins a walk that stops 0.7625
in — 1 px past a cube's 0.7 — with the feet still on the floor, since 14 px is
above the 0.6 step. `block-shapes` takes the shut door away, stands a chest in
the cell beyond it and walks on: the stop is 1.2375 into the chest's cell where
a cube's face would have stopped it at 1.3. Details: `docs/PHASE14.md` §2r.

A window's content or slot packet touches the window's own state id and slots,
never the player menu's. Details: `docs/PHASE14.md` §2k.

**Gate:** the native client can place and break a block, pick up an item, see another
player and reconnect without a protocol or renderer crash.

### 14D — Presentation and parity

**Goal:** a client that feels like Minecraft rather than a debug viewer.

- Menus, tooltips, fonts, chat formatting, sound and particles.
- Mobs, animations, equipment, damage/health/effects and day/night.
- Resource/data-pack driven assets, not hardcoded ids.
- Performance and memory budgets; startup and join measurements in the benchmark suite.

**Gate:** the Tier A client loop is playable and the screenshot/protocol suite is green.

### 14E — Mods, launcher and packaging

**Goal:** a shippable native product.

- Local native C++ mod ABI (trusted, locally installed) and the WASM/data client-pack
  host from Phase 13.
- Launcher profile integration; the native executable is launched directly.
- Signed installers for macOS, Linux and Windows; crash reports and logs.
- No server-supplied native code; the wire rules in `MOD_DISTRIBUTION.md` stay unchanged.

**Gate:** install → launch → join a server → load a client pack → exit, with no Java
runtime present.

## 8. Performance targets

These are targets, not measurements. The native client has no JVM startup, but a world
still has to be loaded and a server still has to send chunks.

- **Launcher/window:** native UI visible in under 100 ms on the development machine.
- **Warm client start:** under 1 second to the title/connection screen with a prepared
  cache; no jar scan on the critical path.
- **Join:** bounded by network and server chunk production, not by Java class loading.
- **Frame:** 60 fps at the normal view distance on the reference machine; frame-time
  spikes are measured, not inferred.
- **Memory:** prepared assets are mapped, not duplicated; chunk meshes have a bounded
  budget and are evicted with the chunk window.

Do not market "milliseconds" for the game as a whole. The honest claim is: no JVM, a fast
native launcher, and a measured warm-start budget.

## 9. Mods and security

- **Java mods do not run.** Fabric/Forge/NeoForge jars require a JVM and Minecraft
  classes; the native client deliberately has neither.
- **Local native mods** are trusted executables installed by the player, analogous to
  server-side native plugins. They use a frozen C ABI and are never downloaded from a
  server.
- **Server-delivered client content** remains signed WASM plus data assets, as specified
  in `MOD_DISTRIBUTION.md`. The native client is the host, not a native-code loader for
  servers.
- **No executable payloads over the wire.** The existing rule is unchanged: a malicious
  server must not be able to run code on the client.

## 10. Risks and open questions

1. **Renderer scope.** Chunk meshing, entity models, animation and shaders are the long
   pole. Start with terrain and a fixed renderer interface; no custom shader language.
2. **Asset conversion.** Vanilla JSON models and blockstates need a prepared, validated
   intermediate format. The existing asset tooling is the base, but it is not a client
   asset pipeline yet.
3. **Protocol coverage.** The client must implement every packet the server sends, not
   only the ones the socket test reads. Generated tables plus a strict unknown-packet
   policy keep this honest.
4. **Online authentication.** Microsoft/Xbox auth without Java needs a native HTTPS/TLS
   flow and secure token storage. Offline mode is the first gate; online mode is a later
   security milestone.
5. **Platform graphics.** macOS caps OpenGL at 4.1 and is deprecating it. The renderer
   abstraction must leave room for Metal/Vulkan/D3D12 without rewriting the game.
6. **Maintenance.** A client is a second product with its own release cadence. It should
   share generators and data contracts with the server, not fork them.
7. **Legal.** Assets remain the player's own copy; the repository ships code and tools,
   not Mojang assets. The clean-room rules in `PLAN.md` §2.3 apply.

## 11. Acceptance for the first public preview

- No JVM is started or required at runtime; the process check is part of CI.
- Native 777 client joins, renders terrain, moves, chats and disconnects cleanly.
- T1 774 connects and reaches play.
- A prepared cache can be rebuilt from a documented vanilla release and verified.
- The launcher starts the native binary directly, with no Java launcher in the path.
- The security review confirms that no server-supplied native code path exists.
