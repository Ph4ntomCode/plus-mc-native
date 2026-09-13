# Phase 2 — World & blocks (tracker)

Phase-2 outcome (PLAN §11): modern Anvil read/write round-trips (sections /
palettes / heightmaps), world loads/saves, chunk streaming, block place/break
with states, day/night, drops, basic commands, hosting-panel compatibility, and
the start of "survival loop A".

> **Status: complete.** Milestones A (Anvil read + real chunk stream), A.5 (real
> overworld byte-faithfully), B (full 32 366-state block registry), C (block
> place/break), D (commands), E (Anvil write + persistence) and F
> (hosting-panel files, day/night, drops) are all done. **17/17 ctest green**
> in Release and ASan. What is left for Phase 3 is content depth
> (inventories, containers, crafting, XP, combat), not a Phase-2 item.

The phase is delivered as milestones, each byte-verified against a **live
vanilla 26.2 server** and/or an **independent decoder** before it counts.

## Ground truth established (26.2 / dataVersion 4903)

- **Overworld height is min_y −64, height 384 → sections Y −4..19 (24).**
  Confirmed three ways: the shipped `data/vanilla/26.2/.../dimension_type/
  overworld.json` (`min_y: -64, height: 384`), a freshly generated 26.2 void
  world (24 sections), and Phase 1's byte-validated 24-section void chunk. A
  leftover world with a Y −5 section turned out to be a pre-existing world
  upgraded in place (terrain kept, DataVersion bumped) — a good reminder that
  the *format* we implement must follow the dimension type, not any world dir.
- **World layout**: 26.2 keeps worlds under `dimensions/<namespace>/<path>/`
  (e.g. `dimensions/minecraft/overworld/`) with separate `region/`, `poi/` and
  `entities/` subfolders (region files are per dimension, not at the world
  root). `level.dat` (gzip NBT) sits at the world root.
- **Region file (`.mca`)**: 4 KiB header = 1024 × u32 location
  (`sector_offset << 8 | sector_count`, 0 = absent) + 1024 × u32 timestamps.
  Chunk record: `u32 length`, `u8 compression` (1 = gzip, 2 = zlib, 3 = none;
  26.2 writes zlib), then the NBT.
- **Chunk NBT root** (26.2, confirmed from a live 26.2 flat world's disk):
  `DataVersion`(4903), `Status` `"minecraft:full"`, `xPos/zPos` (int),
  `sections`: list of `{Y (byte, signed), block_states?, biomes?,
  SkyLight?, BlockLight?}` — a section **omits** `block_states` when all-air
  and omits `biomes` when absent; `SkyLight`/`BlockLight` are 2048-byte u8
  arrays present only where the light engine retains data; **no `block_count`**
  is stored (the sender computes it). `block_states`/`biomes` are paletted
  containers: `palette` (list; block entries are `{Name, Properties?}`
  compounds, biome entries are strings) + optional `data` (long[]) when more
  than one palette entry. `Heightmaps`: compound of long[] (`WORLD_SURFACE`,
  `MOTION_BLOCKING`, `MOTION_BLOCKING_NO_LEAVES`, `OCEAN_FLOOR`).
  `block_entities`/`entities`: lists. (Observed: a fresh flat column is one
  terrain section at Y −4 — bedrock/dirt/grass palette — with SkyLight arrays
  at Y −4 (mixed) and Y −3 (all 0xFF); biome plains everywhere.)
- **Clientbound chunk packet (776, play 0x2d `level_chunk_with_light`)**:
  `x i32, z i32`, then heightmaps as **varint-counted array of
  {type varint, data: varint-counted i64[]}** (NOT raw NBT): ids 1=world_surface,
  4=motion_blocking, 5=motion_blocking_no_leaves (OCEAN_FLOOR id 3 exists on
  disk but is Usage.LIVE_WORLD and is **filtered out** of the packet via
  `sendToClient()`), then `chunkData` (varint length + sections), `blockEntities`
  (varint count), four **light masks** (each varint-counted i64[]), then
  skyLight/blockLight arrays (varint count of 2048-byte arrays).
- **Heightmap emission order is NONDETERMINISTIC in vanilla.**
  `ClientboundLevelChunkPacketData` collects heightmaps into a `HashMap`
  (from `Collectors.toMap`), so the wire order varies per JVM run: orders
  (4,5,1), (4,1,5) and (1,4,5) were all captured from real 26.2 servers. The
  client decodes into an EnumMap keyed by type varint, so any order is valid;
  **byte-fidelity checks must normalize heightmap order** (sort by type) before
  comparing against a capture.
- **Chunk sections on the wire** (decompiled 26.2 writer + byte-verified):
  `u16 non_air`, `u16 fluid`, then the block paletted container, then the
  biome container. The two counts come from `LevelChunkSection
  .recalcBlockCounts()`: `non_air` counts every cell whose state is not
  air-like (fluids are non-air; air/cave_air/void_air are not), `fluid`
  counts cells whose state carries a fluid (water/lava states and
  waterlogged blocks). Container: `u8 bits`; bits = 0 → singleton (one value
  varint follows, the global network id); otherwise a varint palette size +
  entries (global ids, varints) *only when the palette is listed*, then the
  packed longs with **no count on the wire**. Bit widths follow the
  decompiled strategies: block containers list palettes at 1–8 bits but
  force 2..16-entry palettes to 4 bits; biomes list at 1–3 bits; above that
  both use *direct* mode (GlobalPalette: no palette list at all, cells are
  raw global ids). Longs are written big-endian.
- **Packed-long geometry (SimpleBitStorage) — the bug that ate real
  chunks.** Values are NOT a contiguous bit stream: each long holds
  `floor(64 / bits)` values LSB-first (value k at bits [k·bits, k·bits+bits))
  with the remainder of the long unused. So the long count is
  `ceil(cells / floor(64 / bits))`, NOT `ceil(cells·bits / 64)` whenever
  64 % bits ≠ 0: a 5-bit 4096-cell container is 342 longs (12 values/long),
  not 320; 6-bit is 410 (10/long), not 384. Milestone A only exercised
  single/2/4-bit containers (which divide 64 evenly — and its terrain words
  were uniform, so byte order was never really tested), so this lay dormant
  until a real overworld chunk with 5- and 6-bit sections desynced every
  decoder/encoder. Fixed in `unpack_cells`/`pack_cells` (chunk.cpp) and in
  `chunk_decode.py`; verified byte-identical against live 26.2 chunks with
  5- and 6-bit containers.
- **Wire palette order == disk palette order**, with duplicate-id entries
  collapsed: the NBT `unpack` path rebuilds the container from the disk
  palette list (Linear/HashMap both preserve insertion order), so a freshly
  loaded stable chunk is sent in disk order. A 26.2 save can list the same
  state twice (observed: air at two palette entries); the wire lists it once
  and cells keep pointing at the retained first entry. (Sections that were
  ticked/resized in memory can reorder or grow extra dead entries — the
  save-vs-send drift below.)
- **Save-vs-send drift**: a live vanilla server ticks blocks between sending
  a chunk and its next save, so the wire body and the on-disk chunk NBT of
  the *same* world can differ in a handful of cells (grass→dirt, vines,
  dripleaf waterlogging…). Any disk→wire state mapper must therefore pair
  **per cell** and require cross-section consensus, not whole-section
  palette alignment. A 26.2 all-air section in the the_void biome is exactly
  8 bytes: `00 00 00 00 00 00 00 3a` (count 0, fluid 0, air singleton 0,
  the_void singleton 0x3a=58).
- **Light masks**: each mask is a varint-counted i64 array (BitSet
  `toLongArray`, big-endian longs). A mask bit at index i means light section
  `Y = minLightSection + i`, where `minLightSection = minSectionY − 1` (−5 for
  the overworld) and the range spans `sectionsCount + 2` = 26 slots (Y −5..20).
  Per section a layer is: absent (no bit), all-zero (bit in the *empty* mask),
  or data (bit in the *real* mask + a 2048-byte array). Disk arrays map 1:1 to
  real (non-zero) / empty (all-zero) bits; the engine additionally retains
  all-zero layers over the column's lit range (the below-world section and the
  terrain sections) when the column has any light content — a fully air column
  (void world) has **no masks at all**, which is what our void emitter sends.
- **Recon artifact worlds** (regenerable, not committed): a seed-42 flat world
  is byte-reproducible across runs (only the heightmap *order* differs), so the
  committed fixtures under `tests/fixtures/` (the trimmed `r.0.0.mca` +
  captured chunk bodies) stay valid ground truth. `tools/vanilla_capture.py`
  (compression-aware, offline mode) regenerates fresh captures from a live
  26.2 server.

## Phase-1 void emitter fix (this session)

The Phase-1 void air-section constant ended `…00 3a 00` — the biome value
0x3a (= 58 = the_void in the clientconfig registry order) sat one byte early.
A live 26.2 void-world capture proves vanilla emits `…00 00 00 3a` (a
singleton container is `[bits 0x00][value varint]`, so the value is the last
byte of the 8-byte section). The stale constant would have desynced any real
client parsing the chunk (bots never parse payloads, so tests stayed green).
Fixed in `src/server/void_chunk.cpp`; our (0,0) chunk now byte-matches a live
vanilla void chunk after heightmap normalization (7/7 pure-void chunks;
vanilla's two remaining spawn-platform chunks carry extra worldgen content).

## Milestones

- **A — Anvil read + real chunk stream (done).** NBT reader
  (`src/world/nbt.*`), region reader (`src/world/anvil.*`), in-memory chunk
  model + wire encoder (`src/world/chunk.*` + `src/world/registry.*`), and
  `--world <dir>` server flag (default stays the Phase-1 void world so
  existing tests are untouched). **Verify (all green)**: the encoder
  reproduces the captured vanilla chunk (0,0) body byte-for-byte from the
  same world's `.mca` (`plusmc-encode-test`, 7280 bytes identical); the
  `world-join` integration test streams that chunk through a real join and
  the independent Python decoder agrees; full ctest matrix + ASan pass.

## Milestone A — implementation notes

- `AnvilWorld::open_world(dir)` resolves the 26.2 dimension folder
  (`dimensions/minecraft/overworld/region`, legacy `region/` fallback) and
  serves chunk loads from region files (lazy open, whole-file read, chunk +
  region caches behind one mutex; region records zlib/gzip/raw). Missing or
  corrupt chunks return nullopt — the session falls back to the byte-validated
  void body for those, so a world with ungenerated surroundings still joins.
  `world_spawn()` reads level.dat (gzip NBT, root or `Data` compound) so
  `--world` spawns at the world's real spawn; without level.dat the defaults
  (inside chunk (0,0)) stand.
- `parse_chunk_nbt` (chunk.h) fills a full-height column from the disk
  sections: paletted containers are expanded to per-cell indices (LSB-first
  big-endian longs, y-major), heightmaps kept verbatim, sky/block light
  arrays kept. Every absent-tag path is guarded (a malformed world file must
  never crash the server).
- `encode_chunk_body` re-encodes disk state to the exact clientbound bytes:
  sections as `u16 non-air + u16 fluid + states container + biomes
  container`; containers `[bits][palette][packed longs]` with vanilla bit
  widths; heightmaps in the committed capture order (5,4,1); light per the
  engine rule above (lit range = [min_section_y-1, highest-block-section+1];
  real bits for non-zero disk arrays, empty bits for the all-zero retained
  slots — a fully air column emits nothing).
- Registry lookups are interfaces (`BlockStateTable` / `BiomeNameTable`);
  milestone A ships `milestone_a_block_states()` (air/dirt/grass/bedrock —
  ids 0/10/9/85, cross-verified against minecraft-data 26.1 and the capture)
  and `NameListBiomeTable` over the advertised worldgen/biome listing.
  Milestone B replaces the block table with the full generated registry; the
  biome listing is selected by content (plains + the_void present) because
  the clientconfig registry-id naming (`worldgen_biome` file stem) is not
  guaranteed stable — a config-phase naming follow-up is tracked there.
- The milestone-A block table deliberately covers only the fixture states: a
  chunk holding anything else encodes to nullopt and the session falls back
  to the void body with a warning (correct behavior until milestone B).
- **B — Block-state registry (done).** Full 26.2 block-state table (32366
  states, 1196 blocks) generated from the vanilla jar's own data-generator
  report (`reports/blocks.json`), validated against the 146 byte-verified
  observed/milestone-A ids. `src/world/block_states.h` is a generated header
  (32k entries); `HashBlockStateTable` in `registry.cpp` provides O(1) lookup.
  Encoder supports direct/global containers (>256 distinct block states → 15-bit
  no-palette mode, >8 distinct biomes → ceil-log2 bits) so no chunk falls back
  to void regardless of state diversity. `encode-global` unit test constructs a
  257-state section and verifies the wire format. CI guard: `encode-ow3` pins
  38945 byte-identical bytes for the real overworld chunk, `encode-global` pins
  the direct-mode section encoding.
- **C — Block place/break (done).** Serverbound `use_item_on` (0x42) / `player_action`
  (0x29) → validate world/y bounds → mutate the in-memory world model
  (`WorldInterface::set_block_state` atomic under the world's mutex;
  `AnvilWorld` LRU + `MemoryWorld` LRU 4096; biome `the_void` so void/flat match)
  → broadcast `block_update` (0x08) + `block_changed_ack` (0x04) to all viewers.
  Creative inventory via `set_creative_slot` (0x38) maps item id → block name for
  the held item; `held_item_slot` consumed. Position decode is sign-correct on
  x/z (26-bit) and y (12-bit) and `Chunk::set_block_state` is bounds-safe.
  Creative breaks instantly on START_DESTROY (vanilla behavior). **Verify**:
  two-bot integration test `block-interact` — bot1 places stone at (0,4,1) (ack
  seq 1 + update state!=0), bot2 breaks it (ack seq 2 + update state 0, and
  bot1 sees the break update); `join_test` ping/pong drains the post-teleport
  chunk burst. 12/12 ctest green (was flaking on pong behind the teleport burst;
  fixed by draining 0x0C/0x0B/0x2D/0x46/0x01 before expecting 0x3E). Full audit in
  commit 739422a (WorldInterface atomicity, y sign-extension, MemoryWorld LRU,
  biome consistency, Chunk bounds).
- **D — Commands (done).** `/gamemode`, `/tp`, `/give`, `/time` dispatched
  from both `chat_message` (slash) and `chat_command` / `chat_command_signed`
  (modern command entry). Helpers in `src/server/commands.*` (`split_ws`,
  `parse_gamemode_token`, `parse_coord`/`parse_angle` for `~`, `normalize_id`,
  `parse_time_value` with `_`/`,` + `day/night/noon/midnight`, `parse_count`).
  Per-player `gamemode` (PlayerInfoUpdate 0x46 bit 0x04 + GameEvent 0x26 +
  Abilities 0x40), `SetTime` (0x71, gameTime + 1-holder varint 0 + varlong
  totalTicks + partial/rate f32, verified against the jar's
  `ClientboundSetTimePacket`/`ClockNetworkState` + `reports/packets.json` +
  `DataComponentPatch` STREAM_CODEC — world-clock 0 is overworld, initial
  `SetTime` now on join), `/tp` absolute + relative (`~`/`~N`) + yaw/pitch
  with `PlayerPosition` (0x48, `u32` relatives = `ByteBufCodecs.INT` + chunks
  on boundary), `/give` via `src/world/item_registry.h` (1537 items, full
  26.2 `minecraft:item` order) feeding `held_item` so creative place works
  without an inventory DB, and `commands_test.py` proving each branch
  (`/time set/add/query`, `/gamemode`, `/tp`, `/give`, unknown-command and
  multi-bot SetTime broadcast).
  `block_place`/`block_dig` now key off the per-player gamemode, not the
  global `settings.gamemode`; `handle_set_creative_slot` decodes the
  26.2 ItemStack shape (count varint + holder varint + opaque patch, full
  registry, legacy bot fallback); `ids.h` `kPlayUpdateTagsId` corrected
  0x85→0x86 per the jar reports. **Verify:** `commands` integration (30s)+
  full 13/13 matrix green.
- **E — Anvil write (done).** Full read/write round-trip: NBT writer
  (`nbt::serialize`, big-endian binary inverse of `nbt::parse`), chunk → NBT
  (`serialize_chunk_nbt`, palettes expanded ↔ linearised with
  SimpleBitStorage, `data` longs + heightmaps + light, validated by a
  parse → serialize → parse identity sweep), region writer (`AnvilWorld`
  dirty tracking per chunk + per-region rebuild: header location/timestamps
  preserved, zlib-compressed records, atomic temp+rename, sector allocation),
  `level.dat` gzip creation (`ensure_level_dat`), world-dir bootstrap
  (`open_world` creating the 26.2 `dimensions/minecraft/overworld/region`
  layout when `--world` points at a fresh dir), autosave (`PLUSMC_AUTOSAVE_SECS`,
  default 60 s / vanilla autosave cadence) + shutdown flush (`save_all` on
  SIGTERM, both paths logged). **Premium is now the default** (`--offline-mode`
  for LAN/cracked) so `plusmc --world <dir>` behaves like a vanilla server.
  **Verify:** `persistence` integration (14/14 green): boot a fresh world,
  place stone, SIGTERM → flush → region file appears, reboot on the same
  dir, decompress the record and assert `minecraft:stone` in the NBT — plus
  all prior milestone tests still green (`join`, `block-interact`, `commands`
  now exercise `--offline-mode`).
- **F — Hosting-panel files + survival loop A start (done).** The files a host
  writes and expects the server to honour, plus the first survival mechanics.
  - **`server.properties`** (`src/server/hosting.*`, `ServerProperties`):
    `#`/`!` comments, `\:`/`\=`/`\uXXXX` escapes (java.util.Properties shape),
    typed accessors. `main.cpp` reads it from `--config-dir` (default `.`,
    pre-scanned before arg parsing so CLI flags still win) and maps
    `server-port`, `motd`, `max-players`, `online-mode`, `gamemode`,
    `view-distance` (view+simulation), `network-compression-threshold`,
    `white-list`, `op-permission-level`, and `level-name` (default "world",
    created + bootstrapped in the 26.2 layout when missing, exactly like a
    vanilla first start; `--world` still overrides). Missing file == today's
    CLI-only behaviour.
  - **`eula.txt`** — the gate is live whenever a hosting config is present (a
    `server.properties` or an existing `eula.txt`), so bare CLI/dev runs are
    unaffected; a missing file is bootstrapped with `eula=false` and the
    server refuses to start (vanilla message) until it says `true`.
    `--accept-eula` bypasses it for automated hosts.
  - **`whitelist.json` / `ops.json`** — tolerant flat-object scanner (a
    malformed file degrades to "no entries", never a crash). `white-list=true`
    rejects a name at login (after encryption is up, before Login Success, so
    the client's login screen shows "You are not whitelisted on this
    server!"). Once `ops.json` has entries the milestone-D commands become
    operator-only; an empty list keeps a fresh world administrable.
    (Bug found here: the scanner assumed whitespace between `:` and the value
    quote, so `"name": "Notch"` parsed as empty — fixed.)
  - **Day/night** — `main.cpp` runs a 50 ms tick loop advancing the overworld
    clock at 20 TPS (`advance_world_time`), which re-syncs clients with
    SetTime (0x71, holder 0) about once a second (vanilla cadence).
    `PLUSMC_DAY_CYCLE=0` freezes it for deterministic tests (the `commands`
    test uses this since it asserts exact `/time` values).
  - **Drops** (`src/world/loot.*`, generated `src/world/block_drops.h` +
    `tools/gen_block_drops.py`): every vanilla 26.2 `loot_table/blocks/*.json`
    is flattened into an ordered rule list under a documented bare-hands model
    (no enchantments/shears; one drop per pool; chance rules only in the
    block's first pool; property-conditional rules resolved at break time, so
    mature wheat yields wheat + seeds and a double slab yields 2). The tool
    gate uses the *code-side* `requiresCorrectToolForDrops` flag, dumped
    exactly by the new `tools/gen_tool_requirements.py` (compiles a tiny Java
    probe against the server jar and bootstraps the registries) — the
    `needs_{stone,iron,diamond}_tool` tags alone only encode the tier, so
    stone/cobblestone/stairs/concrete would otherwise drop bare-handed. 439
    blocks are gated; blocks needing a tool we do not model (snow, cobweb,
    command blocks) never drop. Breaking a block resolves the target state
    through the new `WorldInterface::get_block_state`, which `MemoryWorld` and
    `AnvilWorld` override with a direct cached/dirty-store read instead of the
    default (which copies the whole column just to inspect one cell).
  - **Verify:** `loot` (C++ unit: tool gate, tiers, property rules, chance
    pools) + `hosting` (integration: a temp config dir with
    `server.properties`/`eula.txt`/`whitelist.json`/`ops.json` drives a real
    boot — motd/max-players/server-port/gamemode honoured, the clock advances,
    eula=false refuses to start and bootstraps the file, a non-whitelisted name
    is rejected while a listed one joins, and a non-op is denied `/time query
    daytime` while the listed op is allowed). Full 16/16 matrix green
    (Release and ASan).

## Fixtures for tests

Tests must run without a live vanilla server, so byte-verification fixtures are
committed under `tests/fixtures/`:
- `r.0.0.mca` — a trimmed region holding only chunk (0,0) of the seed-42 flat
  world (8 KiB; chunk record at sector 1 under the vanilla file name,
  exactly as a real region file is laid out), taken from the same live world
  whose wire bodies were captured into
- `chunk_capture_26_flat.json` — the 9 captured clientbound bodies (hex) for
  that world's spawn batch, keyed "cx,cz"; chunk (0,0) is 7280 bytes.
- `chunk000_0_0_body.hex` — just chunk (0,0)'s body, for the C++ encoder
  test. All three are regenerated together by `tools/vanilla_capture.py`
  against a live 26.2 server; only the heightmap order in the captures varies
  run-to-run (the C++ test compares strictly against our canonical 5,4,1
  order, so a regenerated capture needs its reference hex re-extracted).
- `ow3region/r.-1.-1.mca` + `ow3_chunk_n2m1_body.hex` — the real-overworld
  fixture: chunk (-2,-1) of a fresh seed-42 26.2 overworld (amethyst geode +
  lush cave + surface terrain), trimmed from its region and its captured
  body normalized to our heightmap order. `plusmc-encode-ow3-test` re-encodes
  it and requires byte equality (38945 bytes) — this is the regression that
  guards the 5/6-bit SimpleBitStorage packing, fluid/non-air counts,
  duplicate-palette collapse and multi-biome sections that the flat fixture
  never exercised.
- `tools/chunk_decode.py` — the independent decoder used by tests to
  double-check the encoder output. Its container reader implements the
  SimpleBitStorage geometry above, direct-vs-listed thresholds (blocks > 8,
  biomes > 3 bits), and 64-cell biome sizing.
- `tools/map_states.py` — maps on-disk block-state names to their exact
  clientbound network ids by decoding both sides per 4096-cell position
  (`storage_cells`), accepting only names whose own cells agree and whose id
  is consistent across sections, and discarding id-0 observations for
  non-air names (drift artifacts). Regenerates
  `src/world/observed_block_states.h`. Run against a capture + that world's
  region folder from the same boot (the capture client and the save must be
  near-identical; see `build/_dl/boot/run_ow3.sh` for the gen → save →
  reboot → capture recipe).

## Milestone A.5 — real overworld served byte-faithfully (done)

Extends milestone A from the flat fixture to a real 26.2 overworld:

- **Encoder fixes for real chunks** (`src/world/chunk.cpp`): SimpleBitStorage
  per-long packing in both directions, disk bit width derived from the
  palette size (save-time configuration) with the long count validated,
  non-air/fluid counts matching `recalcBlockCounts` (air-like names; fluids
  by name/waterlogged), duplicate palette ids collapsed with cells remapped
  to the retained entry, and cave_air/void_air treated as air for the light
  range.
- **State table**: `tools/map_states.py` cell-aligns disk palettes (names)
  with the clientbound palettes (ids) of the same chunks; the generated
  `src/world/observed_block_states.h` (146 states incl. water/lava levels,
  leaves, vines, ores — ids byte-verified from the live capture) plus the
  milestone-A entries (bedrock) is what `--world` sessions resolve through
  (`observed_block_states()` in registry.cpp).
- **Verify (all green)**: boot vanilla 26.2 on a fresh seed-42 overworld,
  capture 9 spawn chunks, reboot the saved world, capture again with a
  ~4 s send→save window; serve the same world with `--world` and capture
  ours. After heightmap-order normalization, 3 of 4 overlapping chunks are
  **byte-identical** (up to 43 KB each); the 4th differs in exactly one cell
  (a grass block the vanilla server itself ticked to dirt between its send
  and save). The C++ `encode-ow3` fixture test pins chunk (-2,-1) at 38945
  byte-identical bytes in CI.

## Milestone B — full 26.2 block-state registry (done)

Replaces the hand-picked milestone-A/observed tables with the **complete**
26.2 block-state registry so every world's blocks encode — not just the 146
states found in one spawn area.

- **Source**: the vanilla 26.2 server jar's own `BlockListReport` data-generator
  emits `reports/blocks.json` with all 1196 blocks × their states in
  registration order (32366 contiguous ids 0..32365). `tools/gen_block_registry.py`
  converts this into `src/world/block_states.h` (a constexpr array of
  `{name, props, id}` triples) and validates every entry against the 146
  byte-verified observed/milestone-A pairs. The same report marks exactly one
  state of each block `"default": true`; `tools/gen_default_states.py` turns
  those into `src/world/default_block_states.h`, which is what **placement**
  starts from (see docs/PHASE3.md § placed blocks start from their default
  state — the id-table fallback put down waterlogged chests).
- **Lookup**: `HashBlockStateTable` (unordered_map over 32k name+props keys)
  backs `full_block_states()`, replacing the linear-scan `StaticBlockStateTable`
  for runtime use. The observed and milestone-A tables remain for the encode
  fixtures.
- **Direct/global containers**: the encoder now handles sections with >256
  distinct block states (promoted to 15-bit direct mode with no palette list)
  and >8 distinct biomes (promoted to ceil-log2(registry_size) bits). A
  synthetic C++ unit test (`encode-global`) constructs a 257-state section and
  verifies the wire format: bits header 15, no palette, 1024 longs, all cell
  values valid network ids.
- **Verify (11/11 green, ASan-clean)**: all existing encode fixtures
  (flat 7280 B, overworld 38945 B) remain byte-identical; the new
  `encode-global` test passes; full ctest matrix including integration
  (join, world-join, churn) under both Release and ASan.

## Post-milestone-F correctness pass (done)

Two wire/persistence bugs found by re-deriving the codecs from the vanilla jar
rather than trusting the tests, plus a regression lock for each.

- **Dropped-item packet had a spurious byte.** The Set Entity Data payload for
  an item stack wrote an extra `0x00` between the count and the item registry
  id. Vanilla's `ItemStack.OPTIONAL_STREAM_CODEC` is
  `[varint count][varint item id][patch added][patch removed]` — the pre-1.20.5
  "present" flag is gone, and empty is simply `count == 0`. With the extra byte
  the client read item id `0` (air) and then misparsed the rest of the
  synched-data list, so breaks produced no visible drop.
  - The builders now live in `src/server/entity_packets.h` so they are
    unit-testable, and the new **`drop-packet`** test pins both packets
    byte-for-byte: it decodes the Set Entity Data body the way the client does
    and asserts it consumes exactly to the `0xFF` terminator (no trailing
    bytes, item id never decodes as air), and checks Add Entity's type id (71 =
    `minecraft:item`), doubles and zero LpVec3 velocity.
  - `kItemEntityTypeId` (71) and `kPlayerEntityTypeId` (156) were re-derived
    from the 26.2 `EntityTypes` registration order and both confirmed.
- **Region writer could emit a corrupt header.** The Anvil location word packs
  the sector count in its low 8 bits, but `kMaxRecordBytes` allowed 4 MiB
  (1024 sectors). A record over 255 sectors wrapped the count to `0` — the
  chunk then read back as *absent* and the next record overlapped it.
  `kMaxRecordSectors = 255` now bounds reads and writes, and the rebuild path
  refuses to write a region whose record would overflow instead of silently
  corrupting it.
- **`inflate_payload` no longer leaks partial output** on a failed decode. The
  level.dat reader chains zlib→gzip, so a half-decompressed first attempt used
  to be concatenated onto the second.
- **The server brand packet was rejected by a real client.** This one only a
  live client could find: `ClientboundCustomPayloadPacket` writes the payload
  Identifier followed by the registered payload codec's body, and for
  `minecraft:brand` that is `BrandPayload.STREAM_CODEC` =
  `FriendlyByteBuf.writeUtf` — a **VarInt-length-prefixed** string. We wrote the
  raw bytes, so the client read the first character (`'p'`, 0x70 = 112) as the
  string length and raised
  `DecoderException: Failed to decode packet 'clientbound/minecraft:custom_payload'`
  before the configuration phase could start.
  - Root cause of the miss: the tests asserted only the **channel name**, never
    the payload body we construct ourselves. `join` and `join-online` now fully
    decode the brand payload, the feature-flag list and the known-packs list and
    assert each consumes its packet exactly. Reintroducing the raw write makes
    `join` fail with `brand payload has -107 trailing byte(s)`.
  - The other self-constructed configuration packets were re-checked against the
    decompiled codecs and are correct: `ClientboundUpdateEnabledFeatures` =
    `[varint count][Identifier...]`, `ClientboundSelectKnownPacks` =
    `[varint count][namespace,id,version...]`, `ClientboundFinishConfiguration`
    = empty body. Registry data and tags are byte-blobs captured from vanilla.
- **Verify:** `drop-packet` + full matrix green in **Release (17/17)** and
  **ASan (17/17)**; the `format` gate (clang-format 21.1.1) exits 0.

## Post-milestone-F correctness pass 2: the join burst (done)

Found with a real 26.2 client, which reached play and then hung on the
"Loading terrain" screen forever.

- **The initial chunk burst did not cover the advertised view distance.** The
  server told the client `chunkRadius = view-distance` in Login and then sent a
  hard-coded 3x3 seed. Chunks beyond that arrive only from `stream_chunks`,
  which runs on a *chunk-boundary crossing* — and a client behind the loading
  screen cannot move, so the crossing never happens and the client waits for
  chunks that can never arrive. The burst is now `(2*view_distance + 1)^2`
  chunks around the spawn column (289 at the default 8), i.e. exactly what
  vanilla sends, and `PlayState::sent_chunks` is seeded to match so the first
  real movement only streams genuinely new chunks.
- **`Set Chunk Cache Radius` was never sent.** The client sizes its chunk cache
  from this and *drops* any chunk outside it. Now sent (id `0x5f`) with the same
  radius as the burst, so what the client keeps matches what the server sends.
  `kPlaySetChunkCacheRadiusId` was derived from the vanilla 26.2
  `GameProtocols` registration order and cross-checked against every
  capture-validated constant we already had (all agree, offset 0).
- **Verified:** 289 chunks + `set_chunk_cache_radius = 8` + `batch_finished =
  289` observed on a real stream from `--world` in 1.7 s. `world-join` now pins
  `burst == (2*vd+1)^2` at `--view-distance 2` (25 chunks, then 10 more after
  moving two chunks east); `join` and `join-online` pin the 3x3 case at
  `--view-distance 1`. Release **17/17**, ASan **17/17**, format gate exit 0.

## Post-milestone-F correctness pass 3: the loading screen (done)

Pass 2 was necessary but **not sufficient** — with the full burst the real client
still sat on "Loading terrain" and eventually dropped with a join timeout, then
retried in a loop. The actual blocker was a missing packet.

- **`ClientboundGameEventPacket(LEVEL_CHUNKS_LOAD_START = 13)` was never sent.**
  Vanilla sends it from `PlayerList.sendLevelInfo()` right after the default
  spawn position, and the client's loading screen is gated on it *alone*:
  `ClientPacketListener.handleGameEvent` calls
  `this.levelLoadTracker.loadingPacketsReceived()` for that event and for nothing
  else. `LevelLoadTracker` is a three-state machine —
  `WaitingForServer -> WaitingForPlayerChunk -> ClientLevelReady` — and
  `WaitingForServer` overrides neither `tick()` nor anything else, so without the
  packet the tracker can never advance no matter how many chunks arrive. The
  client parks on the loading screen until `CLIENT_WAIT_TIMEOUT_MS` (30 s) ends
  the join, which is exactly the retry loop observed.
  - Evidence, from the 26.2 client jar (`LevelLoadingScreen` carries the
    `multiplayer.downloadingTerrain` string; `LevelLoadTracker` and its
    `WaitingForServer` / `WaitingForPlayerChunk` / `ClientLevelReady` states are
    shipped deobfuscated, so the state machine above is read, not inferred).
  - Packet body is `[u8 reason][f32 param]` (`ClientboundGameEventPacket.write`),
    so the fix is `0x26 0x0d 00 00 00 00`. Sent before `Set Center Chunk` /
    the chunk batch, matching vanilla's `sendLevelInfo`-before-chunk-tracking
    order. `kGameEventChangeGameMode` was added alongside it so the reason ids
    are named rather than magic.
- Once the tracker reaches `WaitingForPlayerChunk` it only needs the player's
  **own** chunk section to compile — which the burst already delivers for the
  spawn column, so no further packets were missing.
- **Login's `onlineMode` byte was hardcoded to 0.** `ClientboundLoginPacket`
  writes `server.usesAuthentication()` there, so an authenticated premium client
  was told it had joined an *offline* server immediately after completing the
  Yggdrasil handshake. Now sent from `settings.online_mode`.
- **Login is now decoded field-by-field in the tests.** `join_test.decode_login_body`
  walks every `ClientboundLoginPacket` / `CommonPlayerSpawnInfo` field in order
  and requires the buffer to be consumed *exactly*, so a field-order or width
  slip can no longer hide behind a prefix that happens to look sane; `join`,
  `join-online` and `world-join` all run it, and the two offline tests pin
  `online_mode == 0` while `join-online` pins `1`.
- **Also re-verified against the 26.2 client jar** (which ships readable class
  names, so this is read rather than inferred): every clientbound packet id we
  use matches the `GameProtocols` registration order (`0x01 ADD_ENTITY` …
  `0x86 UPDATE_TAGS`), and the self-built bodies match their codecs —
  `set_time` is already the post-1.21.2 world-clock form
  (`[i64 gameTime][varint n][varint clock][VarLong totalTicks][f32 partial][f32 rate]`
  with holder 0 = `minecraft:overworld`, confirmed against
  `clientconfig/registries/world_clock.txt`), `synchronize_player_position` uses
  `PositionMoveRotation` + a 4-byte `Relative` bitfield, and the entity move /
  position-sync / look packets use the short-delta and `[PositionMoveRotation]`
  layouts. `kPlayEntityTeleportId = 0x23` is `ENTITY_POSITION_SYNC`, which is
  what its body already matches — the name is misleading, not the encoding.
- **Regression lock:** `world-join` asserts a `(reason=13, param=0.0)` game event
  arrives before the chunk batch finishes. Flipping the reason to 12 fails it
  with `no LEVEL_CHUNKS_LOAD_START game event: the client can never leave the
  loading screen`.

### Chat kicked the player: text components are NBT, not JSON strings

Reported from a real 26.2 client: joining worked, but the first chat message
dropped the connection. The cause was the encoding of every Component we build
ourselves.

Almost every Component field on the wire is written by `NbtIo.writeAnyTag`
(`FriendlyByteBuf.writeNbt`): a **tag-id byte followed by the payload, with the
root name omitted**. The client decodes it through
`ComponentSerialization.CODEC` on `NbtOps`. We wrote `varint(len) + UTF-8` — a
length-prefixed JSON string — so the client read the *length* as a tag id
(chat is 23 characters, so it saw tag id 23) and threw
`DecoderException: Failed to decode packet 'clientbound/minecraft:system_chat'`.

- `Writer::component_text(text, color)` now emits the correct shapes: a bare
  `TAG_String` for a plain literal and `TAG_Compound {text, color}` (with
  `TAG_End`) when a colour is needed.
- Applied to `system_chat` (both the chat broadcast and command feedback) and
  to the **play-state disconnect** (`ClientboundDisconnectPacket` uses
  `ComponentSerialization.TRUSTED_CONTEXT_FREE_STREAM_CODEC`, so "The server is
  full" / "Timed out" were malformed too).
- The **login-state** disconnect is genuinely different: 
  `ClientboundLoginDisconnectPacket` uses `ByteBufCodecs.lenientJson`, so it
  stays a VarInt-prefixed JSON string — that is why the earlier "unsupported
  protocol version 774" message rendered correctly, and why the fix had to be
  selective rather than global.
- **Regression locks:** `component` (C++ unit: literal / coloured / empty
  byte-exact, plus the login JSON form) and a new plain-chat case in `commands`
  that decodes the echo through the shared `tests/nbt_component.py`. `join` and
  `hosting` now decode their chat assertions the same way. Reverting
  `broadcast_system_chat` to the string form fails `commands` with
  `tag 23 is not a component (a length byte? that is the length-prefixed-string bug)`.

### The cache center was never re-sent while walking

`set_chunk_cache_center` was only sent in the join sequence. The client's chunk
cache is a fixed grid sized by `set_chunk_cache_radius` and **centered** by that
packet; anything outside `center ± radius` is dropped on arrival. Vanilla sends
it from `ChunkMap` whenever the player's chunk changes, so without it a walking
player's freshly streamed chunks are silently rejected and the world stops
loading. `stream_chunks` now sends it on every center change, before the batch;
`world-join` asserts `set_chunk_cache_center = (2,0)` on the crossing.

- **Verify:** Release **18/18**, ASan **18/18**, format gate exit 0.

## Post-milestone-F correctness pass 4: skins, capes and registry lifetime (done)

### Skins and capes: the player model-customisation byte was never sent

A real client rendered every player with **no cape and no outer skin layer** —
no hat/hair, jacket, sleeves or trouser overlay — which is what prompted this
pass. The cause is a single entity-metadata value we never sent.

- `Avatar.defineSynchedData` initialises `DATA_PLAYER_MODE_CUSTOMISATION` to
  `(byte)0`, and `Avatar.isModelPartShown(part)` is exactly
  `(customisation & part.getMask()) == part.getMask()`. `PlayerModelPart` masks
  by enum ordinal — CAPE 0, JACKET 1, LEFT_SLEEVE 2, RIGHT_SLEEVE 3,
  LEFT_PANTS_LEG 4, RIGHT_PANTS_LEG 5, HAT 6 — so **0 hides every layer**.
- We sent no `Set Entity Data` (0x63) for player entities at all, so the client
  kept the default and drew the flat, cape-less model. Fix: one packet per
  player with index **16**, serializer **0** and value **0x7F**:
  - index 16 is the accessor id. Synched-data ids are a running count up the
    class hierarchy (`SynchedEntityData.defineId` -> `ClassTreeIdRegistry`):
    Entity defines 8 (ids 0-7), LivingEntity 7 more (8-14), then
    `Avatar.DATA_PLAYER_MAIN_HAND` takes 15.
  - serializer 0 is BYTE — `EntityDataSerializers` registration order.
  - 0x7F is all seven layers, which is what a stock client reports.
- Sent three ways, matching vanilla's pairing data: for each existing player to
  the newcomer (after its Add Entity), for the newcomer to everyone else, and
  for the newcomer's **own** entity id to itself. That last one has no Add
  Entity — the client creates the local player — but without it the local
  player's own layers (and cape) stay hidden too.
- Vanilla is more precise than us here: it stores whatever the client sends in
  its `Client Information` packet (`ServerPlayer.updateOptions` sets the data
  value from `information.modelCustomisation()`) and then syncs that. We have no
  configuration-state handling yet, so 0x7F is hardcoded; a player who turned
  off individual layers locally will still show them until we parse that packet.
- **Regression lock:** `join` decodes Set Entity Data strictly (BYTE values
  only, and the stream must end on the 0xFF terminator) and requires
  `{16: (0, 0x7F)}` for the local player *and* for the other player in the
  two-player phase. Removing the self-send fails with `A: no Set Entity Data for
  the local player (entity 1)`.

### Player Info ordering: corrected, and an earlier claim retracted

The tab entries now go out **before** `sendLevelInfo` and the chunk batch, which
is vanilla's `PlayerList.placeNewPlayer` order. The rationale recorded when this
was first changed was wrong, so it is corrected here rather than left on record:

- ~~`AbstractClientPlayer.getPlayerInfo()` caches a null lookup for the rest of
  the session~~ — **false**. The bytecode only short-circuits when the cached
  value is *non-null* (`getfield playerInfo; ifnonnull 24`), so a late tab entry
  is picked up on the next call; until then `getSkin()` falls back to
  `DefaultPlayerSkin.get(uuid)` (Steve/Alex). Ordering therefore avoids a
  default-skin flash on the first frames; it was never a permanent break.
- The `UPDATE_HAT` bit (0x80) *was* genuinely wrong — we sent 0 — but the blast
  radius was also overstated: `PlayerInfo.showHat()` is consumed by
  `PlayerTabOverlay` alone (the tab-list head), not by in-world rendering, which
  reads the entity metadata above. Vanilla sends
  `isModelPartShown(PlayerModelPart.HAT)`, i.e. 1 for a normal player.

### The registry could hold a dangling transport (real crash)

Sending the tab entries before the chunk batch means `g_players.push_back(me)`
now happens **before** the ~289-write seed burst, and every one of those writes
is followed by `if (!write(...)) return false;`. A client that drops mid-burst
(a) failed a write, (b) returned `false` from `run_play`, and (c) **skipped the
tail block that erased it from the registry** — leaving a raw `Stream*` to a
connection whose owning thread had already exited, since `TcpServer::accept_loop`
puts the `Connection` on the detached session thread's stack. The next
broadcaster wrote into freed thread memory (`SEGV ... in write_frame <- write <-
run_play`, `frame.data()`/stream pointer holding an unmapped stack address).

- Removal is now **RAII**: a `RegistryEntry presence{&io, me}` guard is
  constructed once registration succeeds and its destructor erases the player
  and broadcasts the leave burst (Remove Entities, then Player Info Remove)
  under the registry lock. Every exit path — including a mid-join write failure
  — now runs it, so the registry can never hold a dead transport.
- The tail removal block was deleted in favour of the guard, so the leave burst
  happens exactly once.
- **Regression lock:** the pre-existing `join-churn` test. With the guard
  disabled it fails deterministically (`plusmc rc=-11`, and the next client gets
  `Connection refused` because the server is gone).

- **Verify:** Release **20/20**, ASan **20/20**, format gate exit 0.

## Serving cost measured (client reported 2-17 FPS)

A real client reported **2-17 FPS with the world visible but 40-50 FPS in a
void**, which localises the cost to chunk *rendering*, not to the connection. A
probe bot (offline join, `--view-distance 8`, the client's own `run-local/world`)
measured the server side of that:

| phase | clientbound chunk-data packets |
|---|---|
| spawn burst | **289** (17x17, one batch) |
| standing still | **0** |
| movement inside one chunk (55 position packets) | **0** |
| walking 223 blocks east (14 chunk crossings), 12 s | **221** (one 17-chunk column per crossing, ~18/s) |

So the server is **not** re-sending chunks: `stream_chunks` only fires on a chunk
boundary crossing (`if (cx == st.chunk_cx && cz == st.chunk_cz) return;`), the
spawn batch seeds `sent_chunks`, and the prune keeps that set bounded. Idle and
in-chunk movement are silent.

The served terrain was then decoded independently (`tools/chunk_decode.py`, 289/289
chunks parsed cleanly, no trailing bytes). Body sizes 24.5-53.4 KB (median 38.6 KB)
are in the vanilla range, and the palette is an ordinary overworld: air ~67%,
deepslate, stone, water, tuff, clay, dirt, andesite, bedrock, granite, gravel,
grass_block, dark oak logs/leaves, coal ore. 83-92 distinct states per chunk. Light
is read from the region's own `SkyLight`/`BlockLight` (not synthesised) and the
four masks are self-consistent with the arrays that follow them.

Two further probes were run after the client reported the low FPS again:

- **Idle is silent.** A bot that joins and stands still receives **0 packets in
  6 s** (keep-alives are every 10 s). Nothing the server sends can explain a
  sustained frame cost.
- **The burst is not slow either.** Login + the whole 289-chunk burst completes
  in **~1.1 s**, so the client is not waiting on the server for terrain.
- **Our own movement is not echoed back.** The relay loop skips the sender
  (`if (p.io != st.io)`), so the client is not fighting corrections of its own
  player.

Conclusion: this is a **client-side rendering load**, not server packet traffic.
The world does not need a fix here; a client at view distance 8 in that terrain
is doing the meshing. Two things are worth trying to confirm, both client-side:
`--view-distance 4` (81 chunks instead of 289) should scale FPS roughly with the
chunk *area*, and the F3 chunk counter (`C: n/m`) says whether the client holds
more chunks than the server sent.

One real divergence did come out of it and is fixed: the burst used to be
written in a **single tick**, where vanilla paces chunks by the client's reported
`desiredChunksPerTick` (see docs/PHASE3.md § chunk delivery is paced). That makes
the first seconds of a session smoother; it does not change a steady-state frame
cost.
