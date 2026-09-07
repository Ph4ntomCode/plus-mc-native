# Phase 2 — World & blocks (tracker)

Phase-2 outcome (PLAN §11): modern Anvil read/write round-trips (sections /
palettes / heightmaps), world loads/saves, chunk streaming, block place/break
with states, day/night, drops, basic commands, hosting-panel compatibility, and
the start of "survival loop A".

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
  `u16 block_count` (non-air), `u16 fluid_count`, then the block paletted
  container, then the biome container. Container: `u8 bits`; bits = 0 →
  singleton (one value varint follows, the global network id); bits > 0 →
  varint palette size + entries (global ids, varints) + the packed longs with
  **no count on the wire** (implied: ceil(4096·bits/64) longs for blocks,
  ceil(64·bits/64) for biomes). Longs are written big-endian; bit packing is
  LSB-first within each long. A 26.2 all-air section in the the_void biome is
  exactly 8 bytes: `00 00 00 00 00 00 00 3a` (count 0, fluid 0, air singleton
  0, the_void singleton 0x3a=58).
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
- **B — Block-state registry.** Network block-state id table (registry order +
  per-block states) sourced from minecraft-data 26.1 (protocol 775) or a
  generated extract; wire palette entries emitted as ids; covers place/break.
- **C — Block place/break.** Serverbound `use_item_on` / `player_action`
  (digging) → validate against the world model → mutate → broadcast
  `block_update` (+ multi-block/ack to the actor), byte-validated with a
  two-player vanilla capture.
- **D — Commands.** `/gamemode`, `/tp`, `/give`, `/time` + parser routed through
  chat; server.properties parity comes with world lifecycle.
- **E — Anvil write.** Region writer: place/break persistence + autosave +
  `level.dat` handling; world load/save CLI (`--world` create/load).
- **F — Hosting-panel files + survival loop A start.** `server.properties` /
  `eula.txt` / `whitelist.json` / `ops.json`; day/night; drops.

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
- `tools/chunk_decode.py` — the independent decoder used by tests to
  double-check the encoder output.
