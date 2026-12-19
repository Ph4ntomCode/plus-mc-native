# Phase 4 — Mechanics depth (tracker)

Phase-4 outcome (PLAN §11): the mechanics a survival server is judged on —
redstone, fluids, pistons, projectiles, full combat, mob spawning and breeding,
villagers and trading, advancements/statistics/scoreboards, and a world
generator that reads vanilla's own JSON. **Gate: Tier B green, Tier C ≥ 90%
measured.** It is the long pole of the whole plan (PLAN §11 guardrails), so
nothing here is allowed to be "close enough to look at": each milestone is
validated the same way Phases 1–3 were — against the **decompiled 26.2
server/client codecs** for wire layouts, against the vanilla **data generator's
reports** for registries, and against a real vanilla **fixture** wherever a
fixture can be the judge.

Light is the first milestone because everything else in the phase reads it: mob
spawning, crop growth, weather's rain, mob AI's "is it dark in here", and the
client's own rendering of every chunk this server sends.

## Ground truth established (26.2 / protocol 776)

Read out of `build/_decomp/net/minecraft` and verified against the fixture chunk
(`tests/fixtures/ow3region`, a real overworld chunk with the light its own
server computed):

- **`BlockState.getLightDampening()` is shape-derived**, not a property:

      protected int getLightDampening(BlockState state) {
          if (state.isSolidRender()) return 15;      // isShapeFullBlock(occlusionShape)
          return state.propagatesSkylightDown() ? 0 : 1;
      }
      protected boolean propagatesSkylightDown(BlockState state) {
          return !Block.isShapeFullBlock(state.getShape(..)) && state.getFluidState().isEmpty();
      }

  with `occlusionShape = canOcclude ? getOcclusionShape(state) : Shapes.empty()`.
  Two overrides matter in practice: `LeavesBlock` is 1 (a full shape that lets
  light through) and `TintedGlassBlock` is 15.

- **A step costs the *entered* cell**, and the face rule is separate:

      getLightDampeningInto(from, to, direction, simpleOpacity):
          simpleOpacity = max(1, to.getLightDampening())
          if both shapes empty            -> simpleOpacity
          if mergedFaceOccludes(from, to, direction) -> 16   // blocked
          else                            -> simpleOpacity

  where `isEmptyShape(state) = !canOcclude() || !useShapeForLightOcclusion()`.
  `useShapeForLightOcclusion()` is `false` by default and true for only a
  handful of classes (stairs, farmland, dirt path, snow layers, lectern,
  stonecutter, enchanting table, daylight detector, end portal frame, sculk
  sensor/shrieker, shelf, piston head).

- **Sky light does not decrement on the way down.** `ChunkSkyLightSources` finds,
  per column, the lowest y from which the sky is unbroken, and every cell at or
  above it is a full 15; below it, the flood does the work. That single rule is
  what makes a shaft lit to its floor and a covered column dark at its ceiling.

- **The propagation region is the 3x3 chunks around the one being computed** —
  15 cells of reach fit inside it — and the levels are flooded in descending
  order (`LightEngine.propagateIncrease` walks one queue per level, so a cell is
  only expanded once it cannot be out-shadowed).

- **`Level.getRawBrightness(pos, skyDarken)` is `max(blockLight, skyLight -
  skyDarken)`**, and `skyDarken` is the level's own time-of-day term.

- **The storage is the one already on disk**: `DataLayer.getIndex(x, y, z)` is
  `y << 8 | z << 4 | x`, one nibble per cell, 2048 bytes per 16³ section, empty
  and all-zero identical on the wire and in the region file.

- **Emission is not one table.** `Blocks.java` registers five kinds of
  `lightLevel`: a constant (`state -> n`), `Blocks.litBlockEmission(n)` (only
  while `LIT`), and state-shaped forms — `CandleBlock.LIGHT_EMISSION`
  (`lit ? 3 * candles : 0`), `SeaPickleBlock` (`dead ? 0 : 3 + 3 * pickles`),
  `LightBlock.LIGHT_EMISSION` (its `level` property),
  `RespawnAnchorBlock.getScaledChargeLevel(state, 15)`, `CaveVines.emission(14)`
  (`berries ? 14 : 0`), `GlowLichenBlock.emission(7)` (`hasAnyFace ? 7 : 0`),
  `TrialSpawnerState.lightLevel()` (0 / 4 / 8), `VaultState.LightLevel`
  (6 inactive, 12 working) and the copper bulbs' four weathering levels.

## Milestones

| # | Milestone | What it means | State |
|---|---|---|---|
| A | **The light engine** | `getLightDampening`/`getLightEmission` as generated tables + the state-shaped forms, the nibble packing, the sky column search and block-light flood over a 3x3 read region, writing into the chunk's own arrays — verified cell-by-cell against a real vanilla chunk's stored light | **done** |
| B | **Light in the world** | The engine wired into the session: a chunk gets light when it has none, every block write marks what it can move light in, the tick relights a bounded number of those chunks and broadcasts `light_update`, and the crop gate asks `chunk_raw_brightness` instead of the heightmap stand-in | **done** |
| C | **Mob spawning rules** | `NaturalSpawner`: the per-chunk attempt budget, the light gate (`getRawBrightness`), biome spawn lists, pack sizes, despawn radius, `mob_cap` — the reason milestone B has to land first | **done** |
| D | **Fluids** | Water and lava spread with vanilla's flow distances and `FluidState` shapes, `level` on the wire, waterlogging, source blocks, the fluid-tick queue and bucket fill/empty | **done** |
| E | **Redstone** | The bounded live signal graph: power sources, wire attenuation, rising/falling recomputation, powered lamps, and mutation/client-update wiring | **done (core)** |
| F | **Pistons** | Bounded push/pull with sticky retraction, the slime/honey side-chain rules, twelve-block limit, immovable-block rejection, state preservation, and live mutation/client wiring | **done (core)** |
| G | **Combat depth** | Criticals, shields and blocking, the attack cooldown's damage curve, the sword sweep landing on nearby mobs, knockback resistance, and the melee enchantment hooks (`minecraft:damage`, `minecraft:knockback`, Sweeping Edge's attribute) the Phase-3 enchantment table left open — plus `minecraft:post_attack` on both sides: its victim-facing entries (Fire Aspect's ignite, Bane of Arthropods' Slowness IV) and its attacker-facing one (Thorns, from the victim's own equipment) | **done (core)** |
| H | **Projectiles** | Arrows (bow charge, velocity, drag, piercing), snowballs, eggs, ender pearls, TNT-adjacent throwables — all on the trajectory model the thrown potions already use | **done (core)** |
| I | **Mob breeding** | `Animal.mobInteract`'s food branch (feeding starts a love, or ages a baby up), `BreedGoal`'s pairing and the birth, `FollowParentGoal`'s follow-up (the child walks to its nearest parent, asserted on the wire against two parents at different distances), `DATA_BABY_ID` on the wire, and the natural age that ends a childhood — the child's entity creation and every packet left to the session | **done** |
| J | **The full mob roster** | Every living entity type the 26.2 server registers — 90 of the 93; the player, armour stand and mannequin are not mobs — with the game's own dimensions, attributes, category, XP, baby boxes, food tags and loot tables, generated from a Java probe of the server jar and the vanilla data rather than written by hand, plus `HurtByTargetGoal` for the non-hostiles that retaliate | **done** |
| K | **The world generator (noise, biome and surface stages)** | `noise_settings/overworld.json`'s density router **compiled from the pack's own JSON** into a generated table, and the `NoiseChunk` evaluator (the wrap/caches, the aquifer, the ore veinifier) ported beside it, so that seed 42 reproduces the real 26.2 server's own noise-stage chunks **byte-for-byte** — both reference chunks' 98,304 cells matching cell-for-cell under `ctest -R worldgen` — then the biome stage from the multi-noise preset, and the **surface stage** (`world/worldgen_surface.cpp`) reproducing the real server's post-surface chunks for twelve biome-shaped chunks (1,179,648 cells state-identical under the same test); wired into chunk streaming (`--worldgen <seed>` serves the post-carver column; `ctest -R worldgen-wire` judges the streamed chunks against the post-carver dumps). The carver stage landed after the feature stage: `world/worldgen_carver.cpp` ports `CaveWorldCarver` and `CanyonWorldCarver` and the 17 x 17 source-chunk driver, and reproduces the real server's `applyCarvers` output for both carved fixture chunks (196,608 cells state-identical, `ctest -R worldgen`), which `MemoryWorld::generate_chunk` now serves. The **feature stage** followed: the pack's configured features (226, plus 16 inline definitions hoisted out of the selectors), 262 placed features, 4 carvers and 54 structures/sets are carried as generated registries (`tools/gen_worldgen_registry_table.py`), and `src/world/worldgen_feature.cpp` **applies every configured feature kind in the pack** — ore, scattered-ore, block-column, monster-room, freeze-top-layer, seagrass, fallen-tree, simple-block, block-pile, disk, spring, tree, the three selectors, ice spike, geode, the two template-based fossils (`world/worldgen_fossil.cpp`, over the sixteen `structure/fossil/*.nbt` templates the generator resolves into `worldgen_fossil_table.h`) and the remaining structural kinds — the eleven decoration steps, every placement modifier those kinds use (`count`, `count_on_every_layer`, `rarity_filter`, `in_square`, `height_range`, `heightmap`, `biome`, `random_offset`, `surface_water_depth_filter`, `block_predicate_filter` over all nine predicate kinds, and `noise_threshold_count`) and the trunk/foliage shapes of all ten placers — pinned by `ctest -R worldgen-feature` (2261 checks: 3,448 changed cells in one chunk, 284 leaves and logs, the block-column, monster-room, freeze-top-layer and seagrass kinds' own dispatch counters seen in the sample chunk, the fallen-tree kind pinned on a constructed `wooded_badlands` chunk because no generated chunk carries the soil its `would_survive` child needs, two seed-42 monster rooms built and footprint-checked, the two cold chunks' snow layers and ice, the `snowy=true` write pinned by a constructed column because no generated chunk reaches it, the two river chunks' cells planted with one- and two-block seagrass (the sample chunk is dispatched but plants nothing, its river being underground), the fossils pinned against the 26.2 server's own `StructureTemplate` transform table and a constructed desert column whose rarity draw lets both configured features run, **589,824 decorated cells compared against a checked-in golden dump of this runtime's own output**, deterministic, every changed cell's state one an applied kind names). The fossils keep vanilla's draw order (rotation, template pick, depth, one integrity roll per template block per pass) and both processor passes' rules. The placement half of every structure set is carried and pinned, and the **piece** kinds are applied: `world/worldgen_structure.cpp` carries each set's placement config, the candidate-chunk math, the frequency gate, the exclusion zone, the resolved biome sets, the start-chunk biome test and the stronghold ring list, and `world/worldgen_structure_piece.cpp` builds the two shipwreck types from the twenty `structure/shipwreck/*.nbt` templates. Ocean monuments joined the applied families (the 49-room graph and its twelve piece kinds); woodland mansions followed (73 templates, the 514-piece seed-42 start, its cobblestone foundation and all four start rotations), and all three remaining families now build pieces too — the hand-coded nether fortress, the bastion's size-6 nether jigsaw and the recursive end-city graph are pinned against the server's own `StructurePiece` rows; they are not in the applied path because this engine generates the overworld only (three sections below). The checked-in dumps and generated tables are 26.2 ground truth only; the open 26.3 re-dump (mapped server jar, ported probe, regenerated fixtures and tables, re-pinned tests) is scoped in `convo/request_All_worldgen_263_redump.json` | **done (noise/biome/surface/feature kinds)** |
| L | **Villagers and trading** | The data pack's `villager_trade` registry as generated data, `MerchantOffer`'s uses/demand/special-price arithmetic and the trade-set pick, and the merchant screen end to end: the offers packet, the 39-slot layout, `select_trade`'s payment move, the derived result, and taking it as the trade (payment spent, uses up, trade xp paid) — `ctest -R trade` and `ctest -R villager-wire` | **done** |
| M | **Statistics and scoreboards** | The stat registry in vanilla's own order (9 `StatType`s, 77 custom stats) and a player's counter streamed as `award_stats`, awarded by mining, crafting, kills and deaths; objectives, scores, display slots and teams with `ServerScoreboard`'s tracking-and-broadcast decisions behind a change log — `ctest -R stats`, `-R scoreboard`, `-R scoreboard-packets`, `-R scoreboard-wire`. M's "other half", advancements, is milestone N | **done** |
| N | **Advancements** | every `advancement/**/*.json` in the pack as generated data (1,688 advancements, 3,689 criteria, 126 displays) with `AdvancementProgress`'s OR-of-AND requirement sets, `PlayerAdvancements`' dirty sets and one-shot `reset` flush, and `AdvancementVisibilityEvaluator` ported verbatim; the two packets (`update_advancements`, `select_advancements_tab`) and the serverbound `seen_advancements`; the trigger events wired to the gameplay that raises them; and the store's save file (`<world>/advancements.dat`), so a player's progress and known recipes survive a disconnect *and* a restart — `ctest -R advancement`, `-R advancement-packets`, `-R advancement-wire`, `-R advancement-save`, `-R advancement-persistence-wire` | **done** |

## Milestone A — the light engine (done)

### The two rules the engine is built on

`src/world/light.{h,cpp}` is written to vanilla's shape, not to a convenient
one:

- **`compute_chunk_light(chunk, env)`** reads the world through a
  `LightEnvironment` (`get_block`, `height`, `min_y`/`max_y`) and writes the
  result into the chunk's **own** `Section::sky_light` / `block_light` nibble
  arrays. That is deliberate: those arrays are exactly what the chunk packet and
  the Anvil writer already carry, so a lit chunk is saved lit and sent lit with
  no translation.
- **The sky pass is the column rule**, and the block pass is a level-ordered
  flood from the emitters. Both use the same `RegionStore` — nine chunk-shaped
  stores, the centre one written out and the ring read and written, because a
  torch one block outside the border lights this chunk.

### What the fixture comparison found

The strongest check available without a live client is a real chunk: the fixture
carries the light vanilla's own server computed, so the engine is asked to
reproduce it cell by cell. It found three things, all fixed:

1. **A real table bug: a picked cave vine was a 14 emitter.** `CaveVines.emission(14)`
   is `berries ? 14 : 0`, for both the head (`cave_vines`) and the body
   (`cave_vines_plant`), and the table had both as constants. The fixture caught
   it in the cells it does *not* reach: unberried vines the disk holds 8..13 in
   (received light) were seeded at 14 and lit the whole lush cave. Block light
   went **97,444 → 98,060** of 98,304 with that one fix.
2. **A test bug, and the reason two rounds of this work chased a phantom.** The
   fixture chunk sits at (-2, -1), so it spans world x ∈ [-32, -16) — and the
   comparison's halo test wrote `x >= 0` where it meant the chunk's own bound.
   The nearest 16 columns of "halo" therefore read the chunk's own blocks: a
   wrapped copy of the chunk, including a copy of its own light sources one block
   outside the border, which then lit the very border cells they were being
   measured against. The sky numbers only ever made sense because of it.
   `in_chunk` now derives the bounds from `chunk->x`/`chunk->z`.
3. **Three emission rows the source audit added** while checking `Blocks.java`
   row by row: `GlowLichenBlock.emission(7)` is `hasAnyFace ? 7 : 0` (the
   faceless state is 0), `LAVA_CAULDRON` is 15 (`ofLegacyCopy(CAULDRON)` plus a
   `lightLevel`), and `TrialSpawnerState.lightLevel()` / `VaultState.LightLevel`
   are 0/4/8 and 6/12.

### Verified

- **Unit** (`ctest -R light`, which is also `tests/light_test.cpp` by hand with
  `tests/fixtures`): the emission and dampening tables against the `Blocks.java`
  rows they came from — including the five state-shaped families — the nibble
  layout (`y << 8 | z << 4 | x`, low nibble even), a shaft that keeps 15 to its
  floor, a wrapped fixture's sky decay (`15 - wrapped Manhattan distance`), a
  roof, a torch's 14, glass passing 15 through, leaves costing 1, and
  `chunk_raw_brightness` at dusk.
- **The fixture chunk, cell by cell.** 16,384 sky cells and 98,304 block cells
  against the light on disk: **sky 15,852/16,384 (96.7%), block
  98,208/98,304 (99.9%)**, and — the claim with teeth — **every cell six or more
  in from the chunk's own edge matches exactly on both layers**
  (1,024/1,024 sky, 6,144/6,144 block). A wrong emission level, a wrong
  dampening or a wrong flood order moves cells out there and fails the check.
  The test prints the differences by distance from the edge, so a failure says
  *where* before it says *what*:

      sky    0:253  1:138  2:98  3:38  4:5
      block  0:73   1:11   2:6   3:4   4:1   5:1

- **The residue inside that ring is measured, and has two named causes.** The
  fixture region holds *this one chunk*, so the engine's halo read finds air
  where vanilla's own pass saw the real neighbours: a chunk-sized trench of sky
  (and a trench light can travel along). The same run with an **opaque** halo
  leaves 31 sky differences, all in the outermost cells, and none anywhere else,
  which is what pins that cause; the block side adds 2 water cells where light
  tunnels out and back in. What is *not* the halo is the engine's own shape
  approximation, below: this chunk's ten `moss_carpet` cells, where the disk
  holds 4..6 and the engine holds 0.

### Honest limitations

- **The shape approximation, stated exactly.** Vanilla decides both dampening and
  face occlusion from a block's *shape* (`isShapeFullBlock(occlusionShape)`,
  `mergedFaceOccludes`), and shapes are code, not data: the generated tables know
  `canOcclude` (`occlusion_table.h`) and "collides" (`collision_table.h`, whose
  own header names the assumption) but not the box. So the engine folds both
  halves into one rule — a block that collides and can occlude is opaque (15) —
  which *over*-blocks: a bottom slab, a fence, a carpet are all floors or fences
  light should be able to slip past in vanilla, and here light stops at their
  cell. The fixture prices it: **ten cells of 98,304**. This is the milestone's
  one deliberate approximation, it is why a slab roof reads dark (which is the
  case it was chosen for), and undoing it means the shape data, not a tweak.
- **`moss_carpet` is a cell you stand in**, so the approximation is not purely
  cosmetic: the cell reads 0 where vanilla reads 4..6, and brightness is what
  the crop and spawn gates ask next milestone. The fix is the same shape data.
- **No sky-darken term is applied by the engine.** `Level.getRawBrightness(pos,
  skyDarken)` is what the game asks, so nothing *here* dims at night; a caller
  passes its own `sky_darken` to `chunk_raw_brightness`. Milestone B's
  `sky_darken_for` is where the level's own time-of-day and weather term comes
  from (`world/world_light.h`), and it is what the session's crop gate passes.
- **Emitters that are entities or block entities with state this engine does not
  carry read as 0**: a beacon's beam, an active sculk sensor, a lit trial
  spawner's cycle (its *state* does emit, above, but nothing here lights one),
  a moving piston. None of them is in a fixture chunk, so none is verified.
- **A recompute is a whole chunk, and that is the cost model milestone B
  budgets around.** There is no incremental relight — no `LightEngine` section
  queues, no `checkBlock`/`checkBlockInSection` — so the price of an edit is the
  price of the chunk it landed in (measured on the fixture overworld column at
  ~9 ms after the per-palette memo, against ~120 ms before it). The session
  therefore drains a *bounded* number of the chunks a tick's writes reached
  (`kLightChunksPerTick`) and carries the rest to the next tick, rather than
  relighting on the write.

## Milestone B — light in the world (done)

### The wiring

`world/world_light.{h,cpp}` is the bridge the engine needed: it loads the 3x3 the
engine reads, hands it a `LightRegion` so the read is an array index rather than a
lock and a virtual call per cell, writes the result into the world's own column,
and reports what moved in *packet* terms.

- **Every write marks what it can move.** `LightWorld` wraps the world once, in
  `main.cpp`, so a placement, a break, a fire spreading, a leaf decaying and a
  blast all go through it without any of those call sites knowing light exists. A
  write marks the chunk it landed in and the neighbours within 14 cells of the
  edit — `kMaxLightLevel - 1`, past which a cell can only hold 0 — and a write
  that changes neither the cell's dampening nor its emission marks nothing at all
  (a floor of dirt over a floor of stone is free).
- **The tick drains it under a budget.** `tick_light` relights at most two of the
  marked chunks per tick and carries the rest, so a player digging through a wall
  cannot put a multiple of a chunk's cost inside one tick; light lands within a
  few ticks of an edit. The set is deduplicated, so a chunk written twenty times
  in a tick costs one relight.
- **A chunk is lit before it is sent.** `ensure_chunk_light` on the chunk-send
  path recomputes a column that has no light of its own — a chunk this server
  generated, materialised or edited — and the result *is* the world's own arrays,
  so the region file saves it, the chunk packet carries it with no translation,
  and every later send is free. A column read from disk is left exactly as
  vanilla wrote it.
- **The client is told.** `make_light_update` (0x30) is built from the relight's
  own diff: the four masks name only the sections whose light moved, an
  all-zero section is named in the *empty* mask instead of riding along, and the
  arrays are copies of the world's, not a second computation. It goes to every
  player whose view distance covers the chunk. `chunk_light_section_range` is the
  single place the index base is decided, so the packet's slot `i` and the chunk
  body's light section `i` mean the same section — which matters, because a chunk
  body carries only the sections the level holds a layer for while an update may
  name any section in the engine's range.
- **The gates ask the real thing.** `WorldInterface::raw_brightness` is
  `max(blockLight, skyLight - skyDarken)` out of the chunk's own arrays, with
  `sky_darken_for` supplying the level's term: the overworld day timeline's
  multiply track (period 24000, keyframes at 133/11867 of 1.0 and 13670/22330 of
  0.26666668) followed by `WeatherAttributes`' rain and thunder layers. The
  in-memory and Anvil worlds override it to answer from their own column cache
  rather than copying the column per sampled cell, and `has_chunk_light` answers
  "does this column hold light of its own" from the same place.
- **The engine got fast enough to be called every tick.** `light.cpp` memoizes
  the per-cell table lookups per *palette index* (a section has a few dozen
  entries and 4096 cells, so the two binary searches per cell were the whole
  cost), which took a full-height overworld column from ~120 ms to ~9 ms and made
  a per-tick relight budget a real choice rather than a hope.

### What the wiring found

1. **A real bug in `AnvilWorld::modify_chunk`: it handed back a reference to a
   copy.** A dirty column is held twice — the LRU entry is a *mirror* of
   `dirty_store`, and `cached_chunk_locked`/`load_locked` both answer with
   `dirty_store`. `modify_chunk` returned a reference into the mirror, so the
   relight wrote its light where no reader would ever look: the next resync
   overwrote it, `has_chunk_light` stayed false, and every relight reported a
   change it never delivered. The random-tick wire test found it from the far
   end — a crop in open air at y = 101 read `raw_brightness` 0 and never grew,
   on a world whose in-memory twin passes the same check. (The in-memory world
   keeps one copy per chunk, which is why every unit test was green.) It now
   returns the `dirty_store` node — a `std::map`, so the reference survives later
   insertions — which is the rule the reader path already followed.
2. **The crop gate is now the real one, so a one-block roof is not dark.** The
   wire test's light-gate control was written against the stand-in it replaces:
   "under a stone roof the column's motion-blocking height is above the crop, so
   it is dark". With real light, sky light walks in from the open columns beside
   a single stone block and leaves **13** in the cell under it, so the control
   crop grew. The gate was right and the control was wrong: it now seals the crop
   in a pocket (stone above and on all four sides, hydrated farmland below, which
   keeps `getGrowthSpeed`'s gate out of the way so the cell is refused by the
   *light* and never by the soil). The same change is why crops stop growing at
   night — `getRawBrightness` there is 4, below the gate of 9 — which is vanilla’s
   own behaviour and the reason the test pins the clock.
3. **The join test pinned the unlit chunk body.** 1104 bytes was the
   byte-validated all-air body of a server with no light engine. The test now
   *decodes* the body instead: the spawn chunks must carry full sky (one 2048-byte
   0xFF array per section, slot 0 and every block layer empty) and the total is
   the same 1104 bytes plus the light data, 50,328.

### Verified

- **Unit.** `ctest -R light` (the engine and its tables, unchanged) plus
  `ctest -R world_light`: the section range a packet indexes into, the recorder's
  marking rules (five chunks for a mid-chunk write, four at a corner, none for a
  write that cannot move light), `sky_darken_for` across noon/night/the dusk ramp
  and both weather layers, the world's own `raw_brightness` before and after a
  relight, the fixture column's relight (idempotent when nothing changed), and
  **the packet byte for byte**: a real relight's diff decoded back the way a
  client reads it, requiring the walk to consume the payload exactly, the
  glowstone's section named on both layers with the array the world holds (15 in
  its own cell, 14 beside it), and — after the glowstone is broken — the *same*
  slot named in the empty mask with no array riding along.
- **Wire.** `join` decodes every spawn chunk's light and requires the exact
  all-air answer; `random-tick-wire` grows a crop through a *file-backed* world,
  which can only happen if the computed light reached the world's own column;
  `world-join` still holds the Phase-2 byte fixtures (the void fallback body and
  the real chunk's stored light) unchanged. Full suite: **62/62**.

### Honest limitations

- **A relight is still a whole chunk (~9 ms on a full-height overworld column),
  and the tick spends a budget of two per tick.** Deep edits therefore lag light
  by a few ticks, and a burst of writes in one chunk (a blast) shows the client
  the dark cell before the light lands. An incremental engine (vanilla's
  `checkBlock` queues) is the fix, not a bigger budget.
- **The halo is still unmodelled.** A relight reads the 3x3 around the chunk;
  a neighbour the world does not hold reads as *air*, so at the edge of what is
  loaded light can read a level or two bright. Milestone A priced this on the
  fixture; nothing in B changes it.
- **The shape approximation is unchanged** (a slab, a fence, a carpet are opaque
  to light here where vanilla slips light past them). It is now also what the
  crop and — next milestone — the spawn gates inherit.
- **Emitters that are entities or state this server does not carry still read
  0**: a beacon's beam, an active sculk sensor, a moving piston.
- **Mob spawning does not ask yet.** `getRawBrightness` is wired where the phase
  already had a gate (the crop's) and where a packet needs it; `NaturalSpawner`'s
  own light gate is milestone C's first job — **closed by milestone C**, which
  reads both layers per candidate cell through `WorldInterface::light_level`.

## Milestone C — mob spawning rules (done)

### The shape

`src/world/mob_spawn.{h,cpp}` is `NaturalSpawner`, written the way the rest of
`world/` is: the world arrives as a set of predicates (`SpawnEnvironment`), the
population is a plain vector, the randomness is two injected draws, and the
result is a list of positions to create. The *caller* makes the entity, places
it and tells the clients, so the caps, the light gate, the biome pick and the
pack sizes are unit-testable with no session in sight.

Everything data-shaped is generated, and generated from 26.2:

- **`data/vanilla/26.2/biome_spawns.tsv`** — 795 spawner entries over 66 biomes
  plus the five spawn-cost rows — out of the worldgen biome data pack, by
  `tools/gen_biome_spawn_table.py`. The runtime drops entries whose type
  `world/mob_table.h` has no row for and renormalizes the rest, so a list is
  weighted over what can actually spawn.
- **`spawn_placements.tsv` / `spawn_rules.tsv`** (83 registrations) out of
  `SpawnPlacements.java`, by `tools/gen_spawn_rule_table.py`, which also carries
  the `MobCategory` vocabulary and the placement types.
- **`signal_source_blocks.tsv`** out of `BlockBehaviour.isSignalSource`, for
  `isValidEmptySpawnBlock`, and two new block tags (`animals_spawnable_on`,
  `prevent_mob_spawning_inside`) added to `tools/gen_block_tags.py`.

The mob table gained the two columns the spawner reads: `category` (the
generated `MobSpawnCategory`, so the two tables cannot drift) and
`kMobNoFarDespawn` (`Animal.removeWhenFarAway` is false, which is what keeps a
farm animal from vanishing).

The session half is the driver `ServerChunkCache.tickChunks` is: per tick, the
candidate chunks (`collectSpawningChunks`' geometric square around each player,
kept where the world holds the column and a non-spectator player is within 128
blocks of its middle, shuffled), one `SpawnState` built from every registered
mob, the categories filtered by the difficulty and the 400-tick persistent pass,
then `spawnForChunk` per candidate, `mob_place` plus the spawn packet and the
health update per spawn, and one `remove_entities` for everything
`Mob.checkDespawn` discarded. `WorldInterface` gained `light_level` (one layer's
own value) for the gate, with the `AnvilWorld`/`MemoryWorld` overrides the other
cached reads have and the `LightWorld` forward. `main.cpp` publishes the world
spawn and reads `PLUSMC_MOB_SPAWNING` (on by default).

Despawning is the other half: `Mob.checkDespawn` — the instant 128-block branch,
the 600-tick 1-in-800 roll beyond 32 blocks, the animals `removeWhenFarAway`
keeps, the persistence flag — runs from `tick_mobs` before the AI, and its
discards are reported as `despawned`: a bare entity id, never a death, so no
loot, no experience and no death event.

### What the tests found

1. **The local mob cap is per *player*, and the first port had it per chunk.**
   `LocalMobCapCalculator.MobCounts` is one running total per player per
   category — every mob of that category within the player's own spawning range,
   whatever chunk it stands in — and a candidate chunk is refused only when
   *every* player near it is at the cap. Keyed by (player, chunk) instead, a
   player with 70 monsters spread over their range could still spawn more in a
   chunk that held none and the cap was mostly decorative. The unit test's "70
   monsters block the category in every chunk that player watches" is what
   caught it; the fix is one `std::array` per player, not a map per player and
   chunk.
2. **Midnight spawned animals too, which looked wrong and is right.**
   `Animal.isBrightEnoughToSpawn` is `getRawBrightness(pos, 0) > 8` — darken
   *zero*, not the level's `skyDarken` — so an animal cares about open sky rather
   than daylight, and `CREATURE` rides only the 400-tick pass (which midnight,
   `18000 % 400 == 0`, happens to be). The wire test's assertion was narrowed to
   monsters rather than the engine changed.
3. **The daylight control is a guarantee, not a probability.** No draw can make
   a monster spawn in daylight: `raw_brightness` 15 is above any `nextInt(8)`, so
   the gate refuses it whatever the sequence. The gate's first draw (the sky
   layer against `nextInt(32)`) decides something else — whether an attempt that
   is *already* dark enough proceeds — and the unit test pins both directions
   separately, including the thundering branch's `getMaxLocalRawBrightness(pos,
   10)`, which lets a sky-lit cell through where noon does not.
4. **The interface's null-means-permissive convention hides a gate if a test
   forgets it.** `right_distance_to_player_and_spawn_point` treats an *absent*
   `can_spawn_entities_in_chunk` as "this chunk can tick", so the first draft of
   that test got `true` where it expected a refusal. That is the documented
   convention (an empty predicate is the permissive world) — the test was wrong,
   and it now supplies one.
5. **The y an attempt is drawn at was read off the wrong heightmap.** Not a test
   finding — a re-read of `getRandomPosWithin` against the wiring: it is
   `chunk.getHeight(Heightmap.Types.WORLD_SURFACE, x, z) + 1`, and the first
   session wired `WorldInterface::motion_blocking_height` to it with a note that
   the two agree "for the blocks that matter here". They do not: WORLD_SURFACE
   counts any non-air block, so a column topped by a flower, a torch, a fire or a
   rail is one or more blocks taller there, and the attempt's y span (and
   therefore the draw) was short by exactly that. `chunk_world_surface_height`
   and `WorldInterface::world_surface_height` now read the heightmap the engine
   already keeps on disk and refreshes on every write, and `weather_test` pins
   the two answers side by side on one chunk — the motion-blocking map looking
   past a fire and a torch, the surface map topping out at them.
6. **Two more defaults the re-read corrected, both in `SpawnPlacements`'
   fallbacks.** The unoverridden `isValidSpawn` is `isFaceSturdy(UP) &&
   getLightEmission() < 14`; only the shape half was approximated, so a
   glowstone *floor* — which collides, and glows 15 — accepted a monster vanilla
   refuses. The emission half now reads the light engine's own table, which makes
   it exact while the shape half stays the documented approximation. And
   `SpawnPlacements.checkSpawnRules` for a type with *no* registration is
   `data == null || predicate(...)`: a **pass**, not `Mob::checkMobSpawnRules`,
   which is what the first draft applied to that case. Neither is reachable
   through this engine's own six mobs (all registered, none of them a glowing
   floor), so both were found by reading rather than by a test, and both are now
   pinned by unit cases that distinguish the two behaviours — a glowstone and a
   bare-stone floor, and an unregistered type over an all-air world against a
   registered one.

### Verified

- **Unit** (`ctest -R mob_spawn`): the generated tables (plains' nine-entry
  monster list renormalized over spiders + zombies = weights 100 + 90, the
  creature list's 40, the two spawn costs, the placement and rule registration of
  all six mobs, the block rules and the tags, plus a glowstone floor's refusal
  and an unregistered type's pass through the two fallbacks finding 6 names),
  `SpawnState`'s caps (the global
  `70 * 289 / 289` in integer arithmetic, the per-player local total, a spectator
  who is not a player), the charged path (`after_spawn` banking a charge only for
  a type the biome names), the light gate's two draws against a scripted
  generator, `Animal`'s ground tag plus brightness, the placement predicates, the
  24-block player and spawn-point distances, and `check_despawn` branch by
  branch — plus two tick-loop cases that require a discard to appear as a
  *despawn* and never as a death.
- **The pass, over synthetic worlds**: a dark sealed platform produces monsters
  (and only monsters, on the floor's first free cell); the same platform lit
  produces nothing in 400 passes; a `minecraft:the_void` platform produces
  nothing; the player's own 24 blocks refuse everything; the persistent pass is
  what adds `CREATURE`; the global cap holds *within* a tick; and a collision
  shape at the attempt's start position refuses the whole attempt.
- **The cost, measured** (the test prints it, so the number cannot quietly
  drift):  289 chunk attempts — one player's `SPAWN_DISTANCE_CHUNK` square, the
  shape `getNaturalSpawnChunkCount` counts — in **0.4 ms** against the pass's own
  predicates and **~20 ms against a `MemoryWorld`** (three runs, 19.9/20.4/20.5;
  every cell there is a locked column read and a palette lookup, and the added
  heightmap and emission reads are part of that bill). The arithmetic is free;
  the world's reads are the bill, and that is what the candidate set and the
  biome's empty spawn lists are for.
- **Wire** (`ctest -R spawn-wire`): the committed flat capture (`r.0.0.mca` — a
  real chunk with vanilla's terrain, light and `minecraft:plains` biome) with a
  bot standing 25 blocks west, outside the 24-block minimum and inside the
  128-block radius. Nothing spawns in four seconds of daylight; `/time set
  midnight` moves only the clock and monsters (zombie and spider) spawn on the
  platform's first free cell (y = -60), inside the chunk and at least 24 blocks
  from the player; `/time set noon` closes the gate again; `/mobs` reports the
  population; `/mobs kill`'s `remove_entities` is a subset of the ids the session
  saw spawn; and with the player standing *on* the platform, midnight spawns
  nothing.
- **The golden dump** (`tools/gen_mob_spawn_dump.cpp`, built as
  `plusmc-mob-spawn-dump`) — `tests/fixtures/mob_spawn/`: `mob_spawn_meta.tsv`,
  `mob_spawn_scene.tsv` and one interaction trace per run
  (`mob_spawn_seed42_{dark_monster,lit_monster,lit_creature,valley_monster,unwatched,
  capped}.tsv`; 3,712 rows compared). `ctest -R mob_spawn` replays all six runs
  through the real `SpawnState::build` / `filtered_spawning_categories` /
  `spawn_for_chunk` and compares each trace row for row, and every row carries the
  tick it happened in. What that pins is the half the scripted-draw assertions
  above cannot: they hold each *branch* (which gate refuses, which list is drawn
  from, where a mob may stand), while this holds the sequence a real stream
  produces through the pick/walk/pack/cost chain.

  **A run is `ticks` passes over one chunk through one `SpawnState`**, which is
  what a caller does — the state carries the charges a spawn banks and the counts
  the caps are read against, so tick 9 both draws differently and is allowed a
  different mob than tick 0. That is also why the run shape had to be a loop: a
  candidate's y is drawn from the whole world column
  (`getRandomPosWithin`), so on a platform at the bottom of the world only one
  draw in five lands on it, and the single-pass shape this fixture started as
  could not reach a spawn at all — the tool's own invariants refused to write it
  (`dark_monster: 0 spawns, and this run exists for at least 1`). The six runs
  are 32/8/32/16/8/8 passes over `dark_monster` (the ordinary tick, 21 spawns),
  `lit_monster` (the light gate refusing every column, 0 spawns but 135 draws —
  the gate is still consulted), `lit_creature` (the persistent pass over
  daylight grass, which spawns 12 and then stops logging at tick 14 because the
  local cap is full — a trace that ends early is itself the assertion),
  `valley_monster` (the soul-sand-valley spawn costs, 1 spawn in 16 ticks), and
  the two ways a chunk is skipped before the random source is touched:
  `unwatched` (no player within 128 blocks — a zero-row trace) and `capped` (the
  monster cap already spent, so the filter's own answer in the meta drops the
  category and nothing draws). The meta pins `categories`, the two draw counts,
  the spawn count and the row count beside the environmental terms each predicate
  read (`minY`, `skyDarken`, `thundering`, the spawn point), so a gate that stops
  consulting the world fails even where it creates the same mobs.
- **It was red-checked** by swapping the two `nextInt(16)` draws that pick the
  attempt's x and z — a pure reorder of the stream, the same distribution and the
  same legal outcomes. `dark_monster` replayed 1,761 rows against 1,484 on disk,
  763 draws against 719 and 29 spawns against 21, and the report names the first
  drifted rows (`surface 0 11 0` on disk, `surface 0 0 11` replayed) while every
  check *outside* the golden half — the branch assertions, the tick-loop cases,
  the measured cost — stayed green, so before this fixture the swap moved no
  assertion in the unit test at all. Steady state: 3,712 rows replayed, `--diff`
  in sync (`exit 0`).

### Honest limitations

- **Block shapes, again.** The placement's `isCollisionShapeFullBlock` and the
  default `isValidSpawn`'s `isFaceSturdy(UP)` are shape questions, and the
  engine's block data has no shapes, so both are answered by "the block
  collides" — the same approximation milestone A's light engine documents. It
  cuts both ways: a slab refuses a spawn vanilla allows, and a carpet allows one
  vanilla refuses. The *other* clause of that default (`getLightEmission() < 14`)
  is exact, since the light engine carries every block's emission.
- **There are no structures**, so `isInNetherFortressBounds` — which replaces a
  monster's spawn list with the fortress's — has no analogue; a nether fortress
  spawns from its biome.
- **The difficulty is fixed at normal** (the world tick has no session settings;
  the same `kDifficultyNormal` its fire odds read), so
  `SpawnPlacements.checkSpawnRules`' PEACEFUL gate and `checkDespawn`'s PEACEFUL
  branch are unreachable.
- **Only the table's rows can spawn** — all 90 since the roster expansion
  below. At the time of this milestone that was six rows, and 207 of the data
  pack's 795 spawner entries named a type the engine had then; the rest are
  dropped and the weights renormalized over what the table carries. The
  `EntityType` flags with no column were fixed at vanilla's values for the six
  (`canSummon` true, `canSpawnFarFromPlayer` false, `fireImmune` false,
  `isAllowedInPeaceful` true). The expansion gave `fireImmune` its own column,
  which is why a magma block now admits a magma cube and refuses a zombie;
  `canSpawnFarFromPlayer` (the pillager and the shulker) is still unmodelled.
- **A chunk this server created is `minecraft:the_void`, and that biome lists
  nothing at all.** Natural spawning is therefore a feature of a served Anvil
  world: the void/flat test modes, and any column the engine materialises from
  nothing, spawn nothing. The unit test's `MemoryWorld` benchmark shows it — 289
  attempts, zero spawns.
- **The candidate filter is "the world holds the column", not vanilla's
  ticking-chunk ticket state**, since this engine has no tickets. A chunk the
  world has but the distance manager would not be ticking can still be
  attempted; a group that walks across a border into a column the world does not
  hold is refused by the ordinary placement predicates, which read it as air.
- **`Mob.finalizeSpawn`'s group data is not modelled** (a zombie's
  reinforcements, a slime's size), nor riders, nor `isMaxGroupSizeReached`, nor
  `WeightedList`'s `REDUCED_WATER_AMBIENT_SPAWNS` 0.98 draw, nor the water
  placements (`IN_WATER` / `IN_LAVA` / `NO_RESTRICTIONS` types the mob table has
  no rows for), nor `MobCategory.MISC`.
- **The entity half of `Mob.checkSpawnObstruction` is not modelled.** Vanilla's
  is `!containsAnyLiquid(box) && level.isUnobstructed(this)`, and
  `isUnobstructed` refuses a box overlapping another entity — the player
  included. The population here carries positions but no boxes, so two mobs can
  be placed into one cell where vanilla keeps the second out; the fluid half is
  modelled.
- **The biome is the chunk's stored 4x4x4 biome container** — the same
  resolution `getRoughBiome`'s `QuartPos` conversion reads, but the stored biome
  rather than a fresh noise sample.
- **The pass runs once per `tick_world` call, not once per catch-up tick.**
  Vanilla drops lost ticks outright; running a lag batch's twenty ticks of
  spawning back to back would dump twenty times the population into the world in
  one step.
- **`checkDespawn`'s roll is a uniform draw against 1/800**, not
  `nextInt(800) == 0` on the same stream: the same distribution, a different
  sequence, so a byte-for-byte replay against a vanilla server would diverge.
- **Sunlight burns the `minecraft:burn_in_daylight` tag's ten types.** `Mob.aiStep`
  calls `burnUndead` for that tag (bogged, drowned, phantom, skeleton, stray,
  wither skeleton, zombie, zombie horse, zombie nautilus and zombie villager).
  The session reads the pack's generated tag from `world/tag_members.h` and hands
  the mob tick a membership predicate, so the ten names have one owner. The gate
  is vanilla's: `f = (15 - skyDarken) / 15` from the clear-sky clock, `f > 0.5`,
  an eye under sky light 15, no rain at the feet or top, no water (a waterlogged
  cell counts) at the feet or eye, then `nextFloat() * 30 < (f - 0.4) * 2` —
  0.04 at the full f = 1, less at dawn and dusk — which ignites for eight seconds
  and lets the existing `on_fire` countdown do the damage. `mob_test.cpp` pins
  the ignition, the 160-tick countdown, the eight `on_fire` points and every
  refusal (night, a roofed eye, rain, water, a waterlogged cell, a chicken, a
  fire-immune wither skeleton, a dim f = 0.4 and a high roll); `fire-wire`
  summons a zombie in the open at noon and waits for the on-fire shared flag.
  The helmet branch (a head item wears instead of the mob catching) is not
  modelled, because a mob here carries no equipment.

## Milestone D — fluids (done)

`src/world/fluid.{h,cpp}` adds a compact `FluidState` over the existing level
block states. Sources are level 0; flowing levels use vanilla's amount mapping
(7 down to 1); falling fluids use level 8; and `fluid_shape` returns the same
full-cube/surface-height distinction as `FlowingFluid.getShape`.

The tick implementation follows the important `FlowingFluid` order: update the
new liquid from horizontal neighbours, flow downward as a falling state before
considering sides, reduce horizontal amount by one for water and two for lava,
water converts to a source with two source neighbours over a solid support, and
only the earliest pending tick for a fluid position is retained. A chunk already
loaded for a client queues its existing fluid cells, while placement queues a
new source, so old worlds and newly placed fluids both become live without a
per-tick full-world scan.

Placement now preserves water in every block state that exposes
`waterlogged=false`, not just chests. Fluid writes use the same block update and
light recorder path as ordinary edits, and the queue is separate from block
 ticks because vanilla's scheduled entry carries the fluid type. The unit test
covers conversion, exact heights, water/lava drop-off, downward and lateral
flow, waterlogging, and earliest-tick deduplication; the focused fire/weather,
spawn and fluid tests pass after the integration.

### The golden dump (`tools/gen_fluid_tick_dump.cpp`, built as `plusmc-fluid-tick-dump`)

The unit test above holds each branch of `fluid_tick` one call at a time and the
queue's own dedupe rule; nothing held the *loop*. `tests/fixtures/fluid_tick/`
now does — `fluid_tick_meta.tsv`, `fluid_tick_scene.tsv`,
`fluid_tick_actions.tsv` (the caller's own placements and breaks, its own file
because a scene serves more than one run) and one interaction trace per run,
**11 runs and 16,200 rows compared** by `ctest -R fluid_tick` through the real
queue and the real dispatch (`run_fluid_tick_position`'s shape: the schedule
callback rebound to the entry's own kind, then the rule):

- `spread`, `fall` — a source on flat ground, and the same floor under a
  one-cell shaft so the source falls three levels first (the falling ladder: a
  falling cell writes the cell below as falling, five ticks per level);
- `fall_cut` — the same shaft with the source cut *mid-fall* (after tick 9, while
  the column is still descending): the falling cell whose cell below is still dry
  pours into it and then retracts in the same tick, so the retract's neighbour
  fan-out reads a cell that very tick wrote. Nothing else here reaches that
  shape, and it is the one a per-tick read cache can get wrong — see the read
  budget below;
- `two_chunks` — two pools 20 blocks apart in x, so both chunk buckets come due
  in one tick;
- `lava` — the other constants (`fluid_drop_off` 2, `fluid_tick_delay` 30), which
  is a four-ring fan rather than a seven-ring one;
- `cut` — a stream in a walled channel with its source removed at tick 120: the
  whole channel retracts one cell per tick through `retract_to_air`'s fan-out;
- `waterlog` — a spread into `minecraft:rail[waterlogged=false]`, which keeps its
  name and flips the property instead of writing a water block
  (`placed_state`'s waterlogged arm);
- `resume` — a source settled against a wall, with the wall broken at tick 80:
  the break's neighbour fan-out is what schedules the fluid into the opening;
- `stale` — the source removed before its own entry comes due, so the dispatch
  finds air;
- `reschedule` — the same cell placed twice, which must keep the *earliest* tick
  rather than let the second placement push the pending entry back;
- `mixed` — water and then lava at one cell, the only way this queue holds two
  entries for one position (its key is the cell **and** the fluid), with the water
  entry stale by the time it comes due.

**This is the one pin that needs no seed**, and that is a property of the
subsystem rather than an omission: `fluid_tick` takes no draw at all — its whole
stream is the world plus those two constants — so unlike the fire dump there is
no level stream whose state belongs to the server, and what is checked in is the
entire stream rather than the shape of one. What *is* deliberately not pinned is
the queue's return order: `advance()` walks a `std::map` of per-chunk buckets, so
its order is portable but not canonical, and the two session paths disagree about
it (the serial arm dispatches it raw, the region arm sorts). Each tick's `due`
rows are therefore written in the canonical order the region path dispatches —
position, then fluid kind, the kind last because two entries at one cell tie on
the position and `std::sort` is not stable — and what the fixture holds is *which*
entries are due in which tick, plus everything each of them did. Every drain is
checked against the arithmetic of the schedules behind it before the file is
written (a schedule taken in tick N with delay D drains in N+D, and a repeat
schedule for a live entry is a `min`), so the tool refuses to pin a drain that
landed a tick late.

**The red checks.** Two mutations of `src/world/fluid.cpp`, each built and run,
each reverted with the source restored byte-identical (`git diff` empty):

| mutation | property half (`ctest -R fluid`) | golden half (`ctest -R fluid_tick`) |
| --- | --- | --- |
| the `!fed_from_above(above, kind)` guard dropped from both retract arms | **green**, every check | 8 checks fail: `fall` collapses 2,628 rows to 956 and the queue never drains (the tool prints `invariant: run 'fall': the queue still holds 4 entries` and `--diff` exits 1) |
| `retract_to_air` reschedules the air cell instead of its same-kind neighbours | **green**, every check | 11 checks fail, naming `fall` (2,628 rows against 2,458) and `cut` (788 against 736) |
| `spread_to` stops refreshing the caller's cached read of the cell it wrote | **red**: the new read-budget check (a decaying cell over a hole must schedule the cell it just wrote — once by the write, once by the fan-out that has to see the write) | **green** when it was first run, which is the coverage gap that produced `fall_cut`; with that run in the fixture the same mutation fails 3 checks, the missing row being `schedule 10 0 -59 0 water 5 15` |

The second is the interesting one: a maintainer reading `retract_to_air` could
plausibly decide the cell that just went to air is the one that should keep
ticking, and the unit test — which never runs a cascade — says nothing either
way.

### The read budget: one read per cell per tick (`fall_cut` and the A/B)

The pin above holds the loop's shape; it also made visible what the loop pays. A
settled cell was asked about three times over — the supply scan, the fan-out
after a recomputed cell rewrites itself, and the spread loop, whose write path
read its target twice more (`spread_to`'s own read of it and `placed_state`'s) —
so the ten traces held 10.0 `read` rows per cell per dispatch where the rule
needs 7. `fluid_tick` now reads its own cell, the two vertical neighbours and the
four sides **once each** (`read_cell`), hands the write path the target it has
already read (`spread_to` takes a `CellRead&` and puts the new state back into
it, because the retract's fan-out reads a neighbour the same tick may just have
written), and the retract's six-neighbour fan-out takes that same cache. Nothing
else in the rule moved.

The regeneration was reviewed row by row rather than just re-run. Adding the
cache to the checked-in fixture (same ten runs) changed **only** `read` rows and
the two meta counts that count them: every non-`read` row of every trace —
`due`, `state`, `schedule`, `write`, `action`, `stale` — is byte-identical in the
same order (checked file by file), the new `read` rows are a subsequence of the
old ones, and `schedules`/`due`/`stales`/`writes`/`endNow`/`endPending` in
`fluid_tick_meta.tsv` are untouched. 23,163 rows → 16,200; the `spread` run's own
read rows 2,290 → 1,386. The one run the revision could not have covered is
`fall_cut`, added with it: the red check above is what found that the shape was
unreached, and the trace now holds the pair of `schedule` rows (one from the
write, one from the fan-out reading it) that makes a stale cache visible.

The property half gained the matching budget, so the shape is pinned at one call
as well as in the loop: a tick reads at most its seven cells and reads each of
them exactly once (per cell, not in total, so a tick that reads one cell twice
and skips another still fails), and the decaying-droplet case above asserts the
fan-out's schedule *and* the write's.

The matched A/B comes from `tools/bench_world_reads.cpp`'s `fluidtick` mode (a
scratch benchmark, not part of the build; its header has the recipe) — the same
harness compiled against a `plusmc-core` built from the previous `fluid.cpp` and
against the new one, run back to back in one session, on a 113-cell settled pool
plus a source-pouring probe:

| window | before | after |
| --- | --- | --- |
| one settled pool dispatch (113 cells) | 1,131 reads (10.01 per cell), 1.881 µs/cell | 791 reads (7.00 per cell), 1.666 µs/cell |
| a source pouring into air, one tick | 9 reads, 2 schedules | 7 reads, 2 schedules |
| the scene's state hash after both windows | `6615965827942160709` | `6615965827942160709` |

The read counts are exact and the scene hash is the correctness half: the before
side ran the same ticks and left the same world. The timings are best-of-3 from
one session on a shared machine, so the ~11% wall-clock drop on the settled
window is the honest number, not the ratio of the read counts — the reads are
cheap here (short strings, no allocation) and much of the rest of the saving is
that `fluid_state_of`'s parse is cached with the state instead of repeated per
question.

### Buckets (the fluid follow-up)

`BucketItem.use` landed on the block-interaction path (`handle_block_place`),
not on the generic placement path: a bucket is not a block item, and an empty
one *reads* the world before it writes it. The two halves follow the decompiled
26.2 rules:

- **Empty bucket — pickup.** `BucketItem.getFluidContext` is `SOURCE_ONLY` for
  an empty bucket and `LiquidBlock.pickupBlock` refuses a flowing cell, so only
  a source (`level=0`, not falling) is taken: the cell becomes air, the ordinary
  neighbour fan-out runs (water beside the opening flows in on its next tick),
  and the held stack becomes `minecraft:water_bucket` or
  `minecraft:lava_bucket`.
- **Filled bucket — placement.** `BucketItem.emptyContents` puts the fluid in
  the cell past the clicked face when that cell can be replaced (air, cave air,
  void air, or the other fluid), writes a source (`level=0`), schedules its
  fluid tick, and runs the redstone/neighbour hooks every block write runs. The
  held stack becomes `minecraft:bucket`.
- **`ItemUtils.createFilledResult` decides what the hand holds.** In creative
  the used stack is kept and the new item is added only when the inventory does
  not already contain one. Otherwise one is consumed from the used stack; if
  that empties it the new item takes the slot, and if it does not (buckets stack
  to sixteen in 26.2) the new item is added beside it, or dropped at the
  player's feet when there is no room. `Stats.ITEM_USED` is awarded in both
  modes.

**Verified.** `ctest -R tier-b-gate` walks four cases in the fluid step's basin:
empty bucket on a source (cell -> air, slot -> water bucket), water bucket on
stone (source placed, slot -> bucket), the creative arm (source placed, slot
still the water bucket), and a stack of two buckets (one bucket stays in the
used slot and a filled one appears beside it). The basin is walled for the same
reason the fluid step's is: an unwalled source would spread off the platform and
leak block updates into every later step.

### Honest limitations

- Collision and occlusion are still represented by the engine's generated
  full-block predicate; vanilla's shape-aware diagonal slope search is therefore
  reduced to the equally open horizontal neighbours. This is deterministic and
  avoids a recursive scan on every source, but slabs and stairs are not yet
  exact fluid occlusion shapes.
- Buckets are the water/lava pair only. `LiquidBlockContainer` behaviours
  (cauldrons, bubble columns, and the four fish buckets' entity content) are not
  modelled; a click on one is the same FAIL the placement path gives. The Nether's
  `WATER_EVAPORATES` branch has nothing to run in a world with one dimension.
- Lava uses the overworld delays and source rules represented by this server;
  dimension-specific lava speed and Nether source conversion belong with the
  dimension settings milestone.

Milestone E's core is complete: `world/redstone.{h,cpp}` now provides 0..15 clamping, one-edge wire attenuation, direct/side signal separation, bounded rising/falling recomputation, powered-lamp updates, and live mutation wiring for placement, breaking, TNT, and scheduled block changes. The remaining parity work is explicitly split out: repeater/comparator timing and `block_event` fan-out are follow-up mechanics, not hidden behind the core milestone.

## Milestone F — pistons (core done)

`world/piston.{h,cpp}` plans and applies bounded piston movement through injected
world callbacks. It handles normal and sticky pistons in all six directions,
redstone-block/wire/lever-style power detection, the vanilla twelve-block push
limit, immovable-block rejection, far-to-near movement ordering, sticky pulls,
and preservation of every moved block state. The session calls the piston wave
from the same post-mutation hook as redstone, so placement, breaking, TNT, fire,
fluid and scheduled mutations can activate pistons and every moved state uses
the ordinary block-update/light/persistence path.

**Slime and honey attachment landed with it.** `plan_piston_move` now carries a
port of `PistonStructureResolver`: a sticky block drags the movable blocks on its
four perpendicular faces, a run of sticky blocks drags the run behind it, and the
`addBlockLine` collision reorder handles a branch that meets a line already
collected. `canStickToEachOther` is reproduced too — slime and honey do **not**
stick to each other, while either sticks to an ordinary block. Retraction goes
through the same resolver, so a sticky piston now pulls the whole sticky run in
front of the head rather than only the cell adjacent to it; `PistonStructureResolver`'s
retracting arm starts at `piston + 2 * facing` and walks toward the piston, which
is why the list applies nearest-first instead of far-to-near. `isPushable` also
learned the one state rule the name-only immovable check missed: an extended
piston is immovable, an unextended one is an ordinary movable block.

The unit test covers extension, a sticky retraction, obsidian rejection, a
slime push chain (with a perpendicular branch), the slime/honey non-stick rule,
the twelve-block limit at both sides of the boundary, a full sticky pull chain,
and the extended-piston immovable case. It was red-checked by making
`is_sticky` always false, which aborts on the push chain's expected three
blocks.

The remaining parity work is explicitly separated from this core milestone:
piston block-entity movement, one-tick `moving_piston` interpolation (and the
`piston_head` cell the current direct-swap model does not place), and client
`block_destruction` animation. They require block-shape/block-entity event
infrastructure rather than being silently approximated as ordinary block swaps.

## Milestone G — combat depth (core done)

Phase-3 milestone I landed the player's melee swing in `world/combat.{h,cpp}`
(Player.attack's charge curve `0.2 + scale^2 * 0.8`, the 1.5 critical, the shield
gate, the sprint knockback) with the Phase-3 table's hooks stubbed and the sweep
branch empty. This milestone closes those two:

- **The melee enchantment hooks are applied, not merely recorded.**
  `world/enchantment.h`'s `item_melee_enchantments` resolves
  EnchantmentHelper.modifyDamage/modifyKnockback and Sweeping Edge's attribute out
  of the generated table against *the victim of this hit*: Sharpness' unconditional
  linear add, Smite's and Bane of Arthropods' gated on the victim's own
  `minecraft:entity_type` being in `#minecraft:sensitive_to_*`, Impaling's, and
  Knockback's `knockback_add`. Power's and Punch's are the same components gated on
  `direct_attacker`, which a player's melee swing never is — they read as 0 for
  vanilla's own reason rather than by omission. The entity-type tags are generated
  too (`world/entity_type_tags.h`, nested `#tag` references resolved), which is
  what makes a requirement evaluable without a registry this engine does not have.
- **The sweep is real.** `Player.isSweepAttack` — full charge, no critical, no
  sprint knockback, on the ground, a sword in the main hand (`#minecraft:swords`,
  a new generated item flag) — and then Player.doSweepAttack lands on every living
  entity whose box meets the target's own box inflated by `(1.0, 0.25, 1.0)` within
  three blocks, for the flat `1.0 + ratio * baseDamage` (Sweeping Edge's
  `sweeping_damage_ratio`, the fraction `level / (level + 1)`), enchanted for each
  victim and scaled by the swing's charge. The session resolves the victim list and
  raises the same damage-event/hurt/health packets the primary hit gets.
- **The knockback's two terms are separate.** getKnockback's enchantment add
  (halved) and Player.attack's sprint 0.5, factored by the victim's resistance.

### Verified

- **Unit** (`ctest -R combat`): the charge curve, the critical and sprint
  branches, the sweep gate in both directions, `sweeping_damage(7.0, 0, 0, 1.0)`'s
  flat 1.0 that the intuitive `ratio * base` would make 0, Sharpness V's 3.0,
  Smite V's 12.5 against a zombie and 0.0 against a pig (Bane's spider and
  Impaling's turtle likewise, and the `direct_attacker` side of Punch/Power), and
  Sweeping Edge III's 3/4.
- **Wire** (`ctest -R mobs`): against the 6.888 a full-charge diamond sword takes
  off a zombie (already pinned), `/enchant MobBot sharpness 5` moves it to
  **9.84**; and a second zombie sharing the target's box is swept in the same
  packet handler for **0.94** with the bare sword (the flat 1.0 through ARMOR 2.0)
  and **3.936** once the Sharpness is on the weapon.
- **Wire, the critical gate** (`ctest -R mobs`, step 8b): the same sword swung in
  a *real* fall — the downward move packet's own `dy` accumulated by
  Entity.checkFallDamage, and its `ground=0` — takes **10.332** (the standing
  6.888 × the 1.5, since the crit lands on the weapon's damage before the armour
  step), and the identical airborne swing with `/effect give MobBot blindness
  infinite` takes the plain **6.888**: the critical is simply gone. That is
  `Player.canCriticalAttack`'s `!isMobilityRestricted()`, whose whole body is
  `hasEffect(BLINDNESS)`. The assertion was red-checked by removing the clause
  from the crit line, where the blinded swing reads 10.332 like the unblinded
  one.
- **Wire, the sweep's other population and the fall reset** (`ctest -R mobs`,
  steps 8e and 8f): a second client joins, is parked a block from the smashed
  victim, and is sent its own `set_entity_motion` — `vy` 0.700, the flat lift,
  with the horizontal bounded by the 3.5-block factor; the same client then
  sends `ServerboundPlayerAbilitiesPacket` with the flying bit set and is sent
  no motion packet at all, and clearing the bit brings the push back. The fall
  reset is only visible on a *survival* landing (a creative player takes no fall
  damage at all), so the smasher drops the same six blocks twice — 3 damage a
  landing, `floor(6 + 1e-6 - 3)`, with the twelve-tick gap that LivingEntity's
  invulnerability window needs — and then a third time with a smash thrown in
  the middle of the descent: no `minecraft:fall` event, and the health the
  landing starts from is the health it ends on. Every assertion was red-checked
  against its own path: skipping the player sweep loses the motion packet,
  dropping the flying clause pushes the player who is flying, and removing
  `resetFallDistance` gives the landing its 3 damage back.

### Honest limitations

- **`minecraft:post_attack` is applied on both sides.** The victim-facing
  entries (Fire Aspect's ignite, Bane of Arthropods' Slowness IV) land on the
  struck mob and on every swept one — `world/enchantment.h`'s `PostAttackEffect`
  list, resolved by `item_melee_enchantments` for the level the weapon carries
  and rolled by the session. The attacker-facing entries — Thorns, the only one
  in the 26.2 data — belong to the *victim's* equipment:
  `victim_post_attack_effects` resolves the entry (a `0.15 x level` chance, 1..5
  damage of `minecraft:thorns`, 2 durability) and the session damages the mob
  that hit the player, with the source *caused by* the wearer, behind
  `LivingEntity.hurt`'s `if (dealtDamage)` gate. Both of the entry's halves are
  applied now — `change_item_damage` needed the armour durability model, which
  landed afterwards (the section appended below) — and the branch is reached by a
  live test: `ctest -R mobs` wears a Thorns III chestplate and reads the zone's
  own `minecraft:thorns` damage event off the wire. Wind Burst's attacker-side
  entry still needs an explosion and stays carried only as the `effects` bit.
- **Power and Punch are modelled but inert until a projectile swings a bow** —
  the `direct_attacker` half of the requirement has no caller before milestone H.
- **One clause of the sweep gate is not evaluated**: Player.isSweepAttack also
  wants the attacker's horizontal movement under 2.5x its own walk speed, and
  this server applies the client's positions rather than asking what they were.
  What that leaves out is a sweep by an attacker already moving faster than it
  walks (Speed, ice) that is not sprinting; a sprinting attacker fails the gate
  earlier.
- **No mob this engine can spawn resists knockback**, so the resistance factor is
  1.0 on every live path; `attack_knockback` takes it because the value is the
  victim's attribute rather than a constant.
- **The sweep's particle and sound are not sent** (there is no particle packet in
  this engine yet); the damage is, which is what the client's bar and its hurt
  animation show.
- **Three of `Player.canCriticalAttack`'s eight clauses are not evaluated**,
  though none of them can fire in play. Five are read: the fall distance, not on
  the ground, not sprinting, not mobility-restricted (Blindness — the effect
  table carries it and `/effect give` applies it, which is what made the missing
  clause a live defect rather than a nitpick), and
  `entity instanceof LivingEntity`, which every victim a melee swing reaches is.
  The other three are absent because this server has no model for them:
  `!onClimbable()` needs climbing, `!isPassenger()` needs riding, and
  `!isInWater()` needs the attacker's eye-in-fluid state (world/survival.h's
  `eye_in_water` is a test-only input with no fluid model behind it).
- **The mace's smash is implemented; what it still leaves out is named rather
  than approximated.** `getAttackDamageBonus` is the one line of Player.attack's
  sequence every other item answers with 0.0f, and the mace answers with a
  whole attack. A smash — `fallDistance > 1.5` and not fall-flying — now swaps
  the damage type to `minecraft:mace_smash` (so the damage event the client
  draws and `death.attack.mace_smash` change with it), adds the fall-distance
  curve (`4d` to three blocks, then `12 + 2(d - 3)` to eight, then `22 + d - 8`)
  plus Density's `smash_damage_per_fallen_block * d` (the generator emits that
  component as a value column now), has the critical's 1.5 land on the *sum*
  (Player.attack's order, line 910 before line 913), pushes every living entity
  within 3.5 blocks of the victim by `(3.5 - distance) * 0.7 * (d > 5 ? 2 : 1)`
  away from it, and resets the smasher's fall distance so the drop the blow came
  out of is not charged on landing.
  The push itself is two functions in `world/combat.{h,cpp}` and no session-side
  geometry: `smash_knockback_candidate` is MaceItem.knockbackPredicate's
  answerable clauses (not the victim, not the attacker, no spectator, no
  creative-flying player) and `smash_push` is the power along the unit direction
  with the flat 0.7 vertical, refusing exactly where the power has reached zero
  — which is the 3.5-block radius as well, since the factor is zero there. Both
  the mob sweep and the player sweep call both, so the only thing that differs
  between them is where the answer lands: a mob's velocity belongs to the server,
  a player's to its own client, so that half is `set_entity_motion`. The
  creative-flight half of the predicate is now real rather than named:
  `ServerboundPlayerAbilitiesPacket` (0x28) is handled and mirrored into the
  session registry as `Player.flying` the way vanilla mirrors it
  (`flying && mayfly`, and GameType.updatePlayerAbilities on a gamemode change).
  Three things are still out, and all three are visible in play rather than
  rounding errors: **Breach's `armor_effectiveness`**, which lands inside
  `CombatRules.getDamageAfterAbsorb` and wants the armour step to see the weapon
  (`damage_after_absorb(damage, armor, toughness)` has no parameter for it), so
  a Breached mace keeps the ordinary armour penetration; the smash's **sounds
  and particle** (there is no particle packet in this engine, and the level
  events are not sent); and **`setDeltaMovement(y, 0.01f)`** plus
  **`setIgnoreFallDamageFromCurrentImpulse`**, which need an impulse model — the
  fall-distance reset covers the landing they exist to protect.

## Milestone H — projectiles (core done)

Phase-3's thrown potions already had a flight (`world/potion_projectile.{h,cpp}`:
the gravity, the 0.99 drag, the block clip) but nothing that *launched* one and
nothing that measured an impact. `world/projectile.{h,cpp}` is that half —
written against the shots the decompiled 26.2 code takes rather than against the
shape of the potion's tick:

- **The bow is a clock, not a timer.** `ProjectileWeaponItem.getUseDuration` is
  72000 and `BowItem.releaseUsing` measures the drawn time itself, so the session
  opens a draw on `SB_USE_ITEM` and advances it one tick per recognized
  serverbound packet (`advance_bow_draw`) — the same clock the thrown potions'
  flight already runs on. `getPowerForTime` is `u = t / 20; (u * u + 2u) / 3`,
  exactly 1.0 at twenty ticks and *not* clamped, which is what makes
  `pow == 1.0f` a usable critical test; `releaseUsing` returns false below
  `pow < 0.1` and spawns nothing at all. The shot is
  `shootFromRotation(shooter, xRot, yRot + 0, 0.0f, pow * 3.0f, 1.0f)`, aimed by
  the shooter's own angles (`xd = -sin(yaw)cos(xRot)`,
  `yd = -sin(xRot + yOffset)`, `zd = cos(yaw)cos(xRot)`) plus
  `source.getKnownMovement()`, whose y term is gated on `!source.onGround()`. `ProjectileWeaponItem.useAmmo` spends
  one arrow per release, and a refused release spends none.
- **The launch is `Projectile.getMovementToShoot`, spread and all.**
  `normalize(aim).add(triangle(0, 0.0172275 * uncertainty) x3).scale(pow)`, where
  `RandomSource.triangle(mean, spread)` is
  `mean + spread * (nextDouble() - nextDouble())` — a *triangle* per component,
  not a uniform jitter, and bounded by vanilla's own 0.0172275 rather than by
  anything fitted.
- **The arrow's tick order is what the wire can see.** `AbstractArrow.tick` runs
  `stepMoveAndHit` (`position += velocity`, from the velocity the tick *started*
  with) and only then `applyInertia` (0.99) and `applyGravity` (0.05, while not in
  ground), and the session sends a position sync per tick — so one packet carries
  the position advance of the old velocity beside the already-damped new one. On
  a block the arrow steps back 0.05 along the sign of the velocity it hit with,
  zeroes it, sets the in-ground flag, and starts counting the 1200 ticks a buried
  arrow lives.
- **An impact is measured, not assumed.** `ProjectileUtil.computeMargin` is
  `max(0, min(0.3, (tickCount - 2) / 20))`, so a freshly spawned arrow has margin
  zero and the exact box clip is the whole test on its first tick; the target
  search is the two-stage clip (inflate by the margin, then re-clip toward the
  box's centre with a block clip in the way). The damage is
  `ceil(|v| * ARROW_BASE_DAMAGE)`, Power's `minecraft:damage` added out of the
  Phase-3 enchantment table, the critical's `nextInt(damage / 2 + 2)` roll on top
  of that, Punch's `minecraft:knockback` push, Piercing's budget of
  `pierce_level + 1` victims (the *next* one discarding the arrow), and the
  deflect branch that reverses a hitting arrow at 0.2 of its velocity.
- **The three throwables are one path with three heads.**
  `SnowballItem`/`EggItem`/`EnderpearlItem` all spawn through
  `spawnProjectileFromRotation(type, ..., 0.0f, 1.5f, 1.0f)` — the throw's own
  1.5 and *no* pitch offset, unlike the potions' -20 degrees — at
  `owner.getEyeY() - 0.1f`, with `ThrowableProjectile`'s 0.03 gravity and 0.99
  drag. The snowball is 3.0 against a blaze and nothing otherwise, the egg's
  `nextInt(8) == 0` then `nextInt(32) == 0` chicken rolls are there, and the ender
  pearl lands with `Player.teleport` to the pearl's own `oldPosition()` and the
  flat 5.0 of `minecraft:ender_pearl`.
- **The session surface is the ordinary one.** A launch spawns its entity, sends
  the arrow's synched data (`make_arrow_data`: the critical bit and the in-ground
  flag) and then a position sync per tick; mob impacts raise the same
  damage-event/hurt/health triplet the melee path does; and a landed pearl's
  teleport is queued and drained (`drain_pearl_teleports`) so its position packet
  follows the damage event instead of racing it.
- **A defect the wire found: a mob impact had no damage event.**
  `LivingEntity.hurtServer` goes through `ServerLevel.broadcastDamageEvent` for
  *any* living entity, not just a player, and the melee path already sent it —
  but a projectile impact on a mob sent only the hurt animation and the health,
  so the one packet the client draws a damage number from was missing. It now
  sends `make_damage_event(mob, type, shooter, arrow)`, which is where
  `damageSources().arrow(arrow, owner)` puts the two entities.

### Verified

- **Unit** (`ctest -R projectile`): the charge curve's whole shape, including the
  unclamped 1.0 at twenty ticks and the 0.1 refusal in both directions; the
  launch's aim and its triangle over six draws; the box, margin and rotation
  geometry; the tick order; burying, the fall and the despawn counter; the
  damage/`ceil`/Power/critical/pierce budget and the tick an arrow spawns on
  (age 0, margin 0); the piercing and deflect branches; the snowball's 3.0 on a
  blaze and 0.0 on anything else; the egg's rolls; and the kind tables.
- **Wire, the charge curve's two ends** (`projectile-wire`): a two-tick draw is
  power 0.0700 and **refuses** — no spawn at all — and a three-tick draw (0.1075)
  fires exactly one arrow at **0.3225** straight down, the whole speed along `-y`
  because a bow has no pitch offset.
- **Wire, the flight law**: a twenty-tick draw fires at **3.0000** with the
  critical bit set in the arrow's synched data; the spawn point is the firer's own
  x/z and `eyeY - 0.1`; the first sync is the **undamped** launch — the position
  step implies the pre-drag velocity while the velocity field beside it is the
  damped one, to f64 exactness, and a server that damped before moving is
  `0.05 - 0.01|v|` out on the first step, 0.02 of a block at a full draw — and
  every later sync advances by the previous sync's velocity and damps it by the
  0.99 and the 0.05. The last sync has zero velocity, is within the previous
  tick's travel plus the 0.05 back-off of its face, has resent the in-ground flag
  and has **not** been removed (a buried arrow lives 1200 ticks). Eight to ten
  flight ticks across runs, because the spread decides which face the arrow finds,
  and the arrow stack goes 32 -> **30** for those two shots: one per release and
  none for the refusal.
- **Wire, the arrow's damage on a living entity**: a creative firer (so the
  `NO_CREATIVE_OR_SPECTATOR` target scan leaves the zombie alone and it stays
  where the ring put it), the aim taken from the mob's *own* last position sync
  once it has stopped, and then one `minecraft:arrow` damage event whose `cause`
  is the shooter and whose `direct` is the arrow entity, with the health that
  follows one of exactly `after_zombie_armor(6..11)` — `ceil(|v| * 2)` plus the
  critical's `nextInt(damage / 2 + 2)`, through the zombie's two armour points.
  Read out as 5.904, 6.888, 7.872 and 8.856 on different runs: the roll, not
  noise.
- **Wire, the three throwables**: a snowball (type 120) and an egg (type 39) each
  launch at 1.5 along +z — measured through the spread rather than against a
  widened tolerance — from the thrower's eye minus 0.1, and each is consumed out
  of the inventory.
- **Wire, the ender pearl**: `minecraft:ender_pearl` on the *thrower*, with the
  bar either side of the hit exactly 5.0 apart (18.5 -> 13.5, 19.0 -> 14.0 and
  20.0 -> 15.0 on different runs) and the thrower then moved to where the pearl
  was.
- **Red checks** — every assertion above was broken against its own code path and
  restored: the LpVec3 decoder's scale nibble ignored (a scale-5 LpVec3 read as
  six bytes, not seven); the zombie's armour zeroed (5.904 against a 6.0..11.0
  allowance); `kBowVelocityMultiplier` 3.0 -> 1.0 (the three-tick shot off its
  aim); `kProjectileSpread` 0.0172275 -> 0.5 (deviations of 0.0602 and 0.2038);
  the 0.1 gate -> 0.01 (the two-tick draw fired); the drag and gravity moved
  before the move (the first step off by 3.37e-4); the session's mob damage event
  disabled (no `minecraft:arrow` damage event at all); `kThrowableShootPower`
  1.5 -> 2.0 (the snowball's deviation -0.0221); `kEnderPearlOwnerDamage` 5.0 ->
  3.0 (18.5 -> 15.5); and the pearl's health pair forced to the throw's own value
  plus 0.5 (20.5 -> 15.0).

### Honest limitations

- **The spread is a *bound* on the wire, not a recovered draw.** A launch is
  three triangle draws folded into one velocity, and one packet cannot solve for
  two RNG samples that were already consumed. What the wire *can* pin is the aim,
  the power and the bound, so `assert_shot` undoes the power
  (`got / power - want`) and asserts the remainder is strictly under
  `PROJECTILE_SPREAD` = 0.0172275 — vanilla's own number from
  `getMovementToShoot`, never widened to make a run pass. The per-component
  triangle is asserted exactly in the unit test, which is the only place the
  draws are inputs rather than history.
- **Only the bow launches.** `CrossbowItem` (its charge, its 1.25 with Multishot,
  its rockets) and `DispenserBlock`'s projectile behaviour are not wired, so the
  launchers are the bow and the item throw.
- **Spectral arrows fly as spectral arrows now; their 200-tick Glowing still
  lands nowhere.** The entity type on the wire is the one the *item* creates
  (bugfix session #1 below fixed `make_arrow`'s hardcoded kind), but
  `SpectralArrow.doPostHurtEffects` wants a *lasting* effect on the victim: a mob
  has no effect set (world/effect.h's boundary), and the arrow-versus-player path
  has never been on the wire.
- **The shooter's own movement is not added.** `getMovementToShoot` adds
  `source.getKnownMovement()`; this server has no velocity for a player who is
  moved by their own client, so the term is passed as zero — an arrow fired out of
  a run does not carry the runner forward the way vanilla's does.
- **The other arrow branches are unit-tested, not live.** Power, Punch, Piercing
  and the deflect reversal are exercised against constructed targets; no wire step
  enchants a bow or gives a victim a shield, so those numbers have never been
  through the packet path.
- **A player is not a projectile target.** The PvP clause (`canHarmPlayer`) is
  not evaluated in the impact path, so arrows damage mobs and nothing else.
- **No launch or impact sounds, and no particles** — the same gap the smash has,
  for the same reason: this engine has no particle packet and does not send the
  level events. The flight is also one position sync per tick rather than
  vanilla's relative-move packets, and the projectile clock is the same bounded
  catch-up tick as the orb's and the mob's (twenty ticks a pass).

## Bugfix session #1 — after H

H is the last row this tracker's table carries, so the campaign's next step is a
bugfix session rather than an invented milestone. Every defect below is real
(decompiled ground truth or a test's own framing), each was broken on its own
code path and restored before being claimed, and the whole suite is 76/76 green
on the final state.

### Defect 1 — a spectral arrow fired as a plain arrow

`BowItem.releaseUsing` hands the stack `ProjectileWeaponItem.useAmmo` drew to
`createProjectile`, and the *item* builds the entity: `SpectralArrowItem
.createArrow` makes a `minecraft:spectral_arrow` (type 123), while `ArrowItem
.createArrow` makes the plain arrow for the tag's other two members
(`minecraft:arrow` and `minecraft:tipped_arrow`). The session counted a spectral
arrow as ammunition and then called `make_arrow`, which hardcoded `kArrow` — so
the stack was consumed and the wrong entity flew.
`world/projectile.cpp`'s `arrow_kind_for_item` is that item-to-kind rule (unit-
tested), and `release_bow` reads the kind off the stack `arrow_ammo_slot` found.
`Player.getProjectile` is "the first arrow stack in the inventory", so the wire
step holds only the spectral kind: the bow is granted, one spectral arrow is
granted and fired, and only then does the ordinary stack arrive (which is also
what keeps the later steps on plain arrows).

**Verified (wire).** The shot spawns entity type **123** and the stack is empty.
Red check: the kind pinned back to `kArrow` in the session made the step fail on
its own summary — `(6, (-24.0, 101.52, -8.0), (0.0203, -2.9941, 0.0002))`, a
type-6 arrow at the same spawn point.

### Defect 2 — an arrow that un-stuck was never cleared on the client

`IN_GROUND` is a *synched datum*: `AbstractArrow.setInGround` goes through
`SynchedEntityData.set`, so `onHitBlock` setting it true **and** `startFalling`
— the branch a buried arrow takes when the cell it is stuck in stops colliding —
setting it false are each a packet. The session only ever sent the bury, and it
guessed even that from `in_ground_time == 0`; an arrow freed by the block under
it disappearing therefore kept drawing itself stuck on every client while the
server dropped it. `Projectile::in_ground_changed` now means "the value changed
on this tick" (cleared at the top of each projectile's tick, so the flag is the
tick's transition and not sticky), the two datum-only ticks (`startFalling`, and
burying by finding itself inside a solid cell — vanilla's `setInGround(true)`
reached without `onHitBlock`) report the arrow in the sync list, and the session
writes the data packet from the flag rather than the in-ground time.

**Verified (unit).** The bury tick sets the flag; the tick after it reports
nothing; the `shouldFall` tick reports the arrow with the flag set and
`in_ground` false.

**Verified (wire).** The full-draw arrow buries, the step breaks every cell of
its 0.06 probe cube's lowest layer (`shouldFall`'s
`noCollision(AABB(position, position).inflate(0.06))`: a 0.12 cube spans the
cell border on any axis the spread nudged the bury point across, and the red
run below is exactly that case — cells `(-25, 72, -9)` and `(-25, 72, -8)`),
and the next window carries a Set Entity Data for that arrow with the flag
**false** plus position syncs that fall (80.0500 -> 75.0500 in the observed run).
Red check: dropping `in_ground_changed = true` from `startFalling` failed the
unit CHECK and the wire assertion together, the wire showing only `{10: True}`
(the bury) and no false datum.

### Defect 3 — every entity impact was applied twice

`ProjectileTickReport.impacts` is documented as "already applied through `hurt`
for an entity hit — the list is the record", and `projectile_environment`'s
`hurt` *is* `apply_projectile_impact`. `tick_projectiles_world` applied each
`hit_entity` impact a second time anyway: two `hurt_mob` calls on one victim in
one tick, and two queued hits for a player. The wire never showed it — both
sinks gate a same-tick repeat on the victim's invulnerability window, so the
duplicate was swallowed rather than absent — which is also why no wire assertion
can be written for it. The loop now only queues the pearl teleport, whose
teleport is not a `hurt` and so still happens for a refused hit.

**Verified (unit).** The module's contract assertion — one `env.hurt` call per
entity impact, with the pierce budget on top of it — is what the red check
broke: a second `env.hurt` in `resolve_arrow_entity_hit` failed it at three
sites (`attempts == 2, want 1`; `spawn_attempts == 2, want 1`;
`attempts == 4, want 2`).

### What this session did not fix

- **The spectral arrow's 200-tick Glowing.** The entity is the right one now,
  but the effect needs a lasting effect set on the victim: a mob has none
  (world/effect.h's boundary), and the arrow-versus-player path is not on the
  wire anywhere yet.
- **The wall-clock-into-ticks sweep across the wire harnesses.**
  `wire_client.barrier` exists and consume/effects/fire/health/potion use it,
  but `mobs_test.py` and others still buy game ticks with `time.sleep`; that is
  its own pass, not this session's.
- The rest of H's list is unchanged: only the bow launches, the shooter's own
  movement is not added, no launch or impact sounds, one sync per tick.

## Bugfix session #2 — after H

Scoped the way session #1's own "did not fix" list asked: the spectral arrow's
200-tick Glowing, which had nowhere to live, and the wall-clock-into-ticks
assumption session #1 found in the projectile harness and suspected elsewhere.
Everything below was broken on its own code path and restored before being
claimed, the full suite is 76/76 green on the final state (40 + 22 + 14 slices),
and the projectile harness was re-run under deliberate three-way load, which is
what the second defect's evidence is.

### Defect 4 — a spectral arrow's Glowing had nowhere to live

`SpectralArrow.DEFAULT_DURATION` is 200 and its `doPostHurtEffects(mob)` is
`mob.addEffect(new MobEffectInstance(MobEffects.GLOWING, this.duration, 0))`,
called from `AbstractArrow.onHitEntity` **inside** the
`if (entity.hurt(damageSource, damage))` branch — so the effect lands exactly
when the damage does. This server had nowhere for it to land: a mob had no
effect set at all (`Mob` held fire, AI, damage attribution and nothing else),
and a mob has no `update_mob_effect` packet to carry one —
`ClientboundUpdateMobEffectPacket` is only ever sent to the effect's own owner
(`ServerPlayer.onEffectAdded`/`onEffectUpdated`) or to their passengers. What any
client can see of a mob's effects is the **shared-flags byte**: `Entity
.FLAG_GLOWING` (bit 6) written by `LivingEntity.updateGlowingStatus()` from
`hasEffect(GLOWING)`, which this session was only sending for the flame bit
(bit 0) — and because the two share one byte, a sender that carries one and
assumes the other clear erases it.

`Mob` now holds `ActiveEffects effects` and a `bool glowing`, the container the
players already use (so duration, amplifier, merge and expiry behave the same
for a mob as for a player), ticked on the mob's own clock: `mob_tick_effects`
runs where `LivingEntity.tick -> tickEffects` runs, `mob_add_effect` is
`addEffect` minus the side effects a mob cannot act on, and the flag is refreshed
from the set every tick. The tick's report is now `MobTickReport.flags_changed`
(was `caught_fire`, which is exactly the bug: one bit's name for a byte that
carries two) and the session resends both bits together. The impact states the
duration — `ProjectileImpact.glowing_ticks`, 200 for a spectral arrow and 0 for
every other kind, stated the same way the damage is because vanilla's branch is
the sink's answer — and `apply_projectile_impact` applies it only after its own
`hurt_mob` landed, pushing the flags byte only when the bit actually moved (an
arrow into an already-glowing mob changes nothing on the wire).

**Verified (unit).** `tests/mob_test.cpp`'s `test_spectral_glow_on_a_mob`: the
add sets the bit and reports nothing (the bit moved *outside* the tick and the
impact sink is what sends it), the next 199 ticks hold it with no byte resent at
all (duration 1 at the end of them), and the two-hundredth tick drops the
instance, clears the bit and reports the mob exactly once. `test_packets` pins
the byte's framing and its four states: `make_shared_flags(7, true, true)` is
`[0x00, 0x41]` after index/type, and the single-bit forms are 0x40/0x01/0x00.
`tests/projectile_test.cpp` pins `kSpectralArrowGlowTicks == 200`, that only a
`kSpectralArrow` states it, and that a refused hit still states the duration
without claiming it landed.

**Verified (wire).** `projectile_wire_test.py`'s step 6b writes a spectral stack
*over* the plain one with the creative slot write (the ammunition decides the
entity type, and `Player.getProjectile` is "the first arrow stack", so leaving
two kinds would make the shot a race), fires at the zombie step 6 already hit,
and reads the mob's own Set Entity Data: the arrow spawns as type **123**, a
`minecraft:arrow` damage event lands on the zombie, and two ticks later the
zombie is sent shared flags **0x40** — the glowing bit, the on-fire bit clear.
Red check: dropping the glowing bit from `make_shared_flags` failed this
assertion with `[0]` — the byte arriving with the bit erased, which is the
defect's own signature — and failed the packet-level unit checks with it. The
other two red checks: removing `mob_tick_effects`' bit refresh left the mob
failing exactly at the expiry (`glow_reports == 0, want 1`;
`!mobs[0].glowing`), and pinning `glowing_ticks` to 0 failed the three projectile
unit checks (`want 200`).

### Defect 5 — a flight was waited on in the wrong clock

The projectile harness's own docstring claimed a flight "is counted in *ticks*,
never in wall time", and under `PLUSMC_SURVIVAL_CLOCK=packet` a packet **is** a
tick — but only a *survival* tick. A shot's flight, the damage it lands and the
block it buries itself in are the **world** loop's work (`tick_world` runs off
the 50 ms clock in `src/main.cpp`), so a budget counted in packets counts the
load the machine happened to be under. With the world busy, sixty packets can go
by with the arrow barely ticking, and the wait then reports "nothing happened"
for a flight that is still in the air — indistinguishable, inside the assertions
that follow, from one that landed and was never reported.

Reproduced by running three copies of the harness at once: the same three-way
load that is green below failed at three different places before the fix — step
5's "the last sync is the bury tick" (the arrow still falling at y **76.8066**,
`vy -3.174`), step 5b's cleared in-ground flag (`advance(bot, 6)` returning no
metadata at all for the arrow), and step 6's `the mob never reported a position`.
The waits now name the clock they are waiting on: `fly_until_buried` budgets the
arrow's **own world ticks** (one position sync is one tick it moved) with a
packet guard of eight times that for a server that has stopped ticking,
`advance_until`'s bound is wall time — the clock the world itself runs on — with
the condition (not the bound) ending the wait, and step 5b waits for the cleared
flag instead of six packets.

Two more real landmines came out of the same runs. `wait_settled` returned None
for a mob that was *already* standing still (a mob that reports no movement sends
nothing, so there was nothing for the wait to see) — it now takes a seed position,
and both callers pass one: step 6 the summon's own position, step 6b the position
step 6 left the mob at. And step 5b's excavation broke only the lowest layer of
the arrow's 0.06 probe cube, which is all the cube spans when the arrow buries on
top of the surface — but the shot's spread decides the column, and a couple of
tenths to the side the terrain has a pocket, so the arrow can bury several blocks
deeper (y **73.05** in a run observed here) and then the cells that were broken
are not the ones holding it: it now breaks all eight cells of the cube.

**Verified (load-reproduced).** Three concurrent runs of the harness pass 3/3 on
the fixed state (glowing bit 0x40 in each, flights of 8 and 10 world ticks, both
the shallow y 80.05 and the deep y 73.05 burials) where the same 3-way load
failed 2 of 3 before it. That reproduction *is* the red check for a harness fix:
the defect is in the clock the wait is counted on and its failure mode is
load-dependent, so the evidence is the same load failing on the old code and
passing on the new one. It was also shown deterministically by temporarily
speeding the packet clock (a `drain` of 0.001 s instead of 0.08): the old packet
budget gave up 0.3 s into a flight that had barely ticked, while the new one kept
advancing until the arrow reported its own landing.

### What this session did not fix

- **A player's Glowing never sets the shared flag either.** The mob side is now
  right, but the two player-side `make_shared_flags` callers pass only
  `on_fire` (the spectators' view of a burning player, and the player's own
  flag), so `/effect give glowing` on a player still has no outline — and a
  fire-flag resend would clear a bit that was set. Provable, untouched here
  because it is the player survival path rather than the projectile path.
- **A mob still does nothing with an effect but hold it.** Effect *events*
  (poison, regeneration, hunger) on a mob would have to travel world/mob.h's own
  `hurt_mob` rather than a player's survival sink, and a mob's attribute
  modifiers are not read by the AI; `world/effect.h`'s boundary now says exactly
  this instead of "mobs have no effect ticking".
- **The rest of the harnesses' wall-clock waits were read, not converted.**
  `mobs_test.py` documents the split itself (the survival clock is this test's
  packets, the fight loops are paced by `time.sleep(0.4)` because mobs are the
  world's), and `spawn_wire_test.py`'s 30 s positive budget is a bound on a
  world-driven spawn pass, which is the honest clock for it. No packet-counted
  budget for a world-driven event was left in the projectile harness.
- **Step 5's flight assertion is still sensitive to *which* bury path the arrow
  takes** — `onHitBlock` syncs the bury tick, vanilla's "found itself inside a
  solid cell" branch may not — and the deep-pocket landing above is a property
  of the fixture's terrain rather than of the server. The load runs did not fail
  on it after the fix; it is not proven impossible.
- The rest of H's list is unchanged: only the bow launches, no launch or impact
  sounds or particles, one position sync per tick.

## Bugfix session #3 — after H

Scoped the way session #2's "did not fix" list asked: the player-side half of
the shared-flags byte, "the same defect, one writer over". What that list got
right was that a player's Glowing never set the bit; what it got wrong is where
the writers are. The call it took for "the spectators' view of a burning
player" is the *mob* broadcast — a player's byte had exactly one sender, its own
stream, and no publication to anyone else at all. So this session is three
defects in one byte: the bit had no owner for a player, the respawn left the old
byte standing, and no other client was ever sent it. Each was broken on its own
code path and restored before being claimed; the full suite is 76/76 green on
the final state (40 + 22 + 14 slices).

Ground truth, all from the decompiled 26.2 sources. `Entity.FLAG_GLOWING` is bit
6 of `DATA_SHARED_FLAGS_ID`, written by `LivingEntity.updateGlowingStatus()` from
`hasEffect(MobEffects.GLOWING)` and gated by `effectsDirty`. `ServerEntity
.sendDirtyEntityData()` sends the changed byte with
`sendToTrackingPlayersAndSelf` — *everyone* tracking the entity, which is how one
player sees another's flames or outline at all — and `ServerEntity`'s own
`trackedDataValues` (`SynchedEntityData.getNonDefaultValues()`, the lobby-loop
constructor at line 99) is what `sendPairingData` hands a player who has just
started tracking the entity, add-entity packet first. A player has no
`update_mob_effect` to anyone but themselves (`ServerPlayer.onEffectAdded`), so
this one byte is the whole of what an observer can be told.

### Defect 6 — a player's Glowing never reached the wire, and a flame-flag resend could erase it

The bit is `hasEffect(GLOWING)` over the player's effect set, and this server
had no derivation for it: the byte was built from `burning.on_fire()` alone, so
`/effect give <player> glowing` sent nothing, and the potion-extinguish path's
`make_shared_flags(eid, false)` — one bit, the other assumed clear — would wipe
an outline that had been set. The fix is one owner rather than a second
parallel mechanism, shaped like the mob side session #2 built:
`mc::world::effects_glow(ActiveEffects)` in `world/effect.h` is the single
`updateGlowingStatus` reading, used by the mob tick and by the player; the
player's `PlayState` remembers the two *sent* bits
(`flags_on_fire`/`flags_glowing`) and `sync_player_flags` is the one writer of
the byte. It is called from three places, each the point where vanilla's value
changes: the end of the survival tick, after every writer of that tick (the fire
block, the effects a splash potion drained at the top of it, the effect set's
own `tick`) so the byte that goes out is the tick's final answer;
the extinguish path, which has to write immediately because the registry's copy
of `isOnFire` is read by that same tick's other potions; and the respawn (below).
Because it is one comparison over both bits, each bit is sent at most once per
change — a Glowing that landed and one that just expired both go through it —
which is `SynchedEntityData.set`'s write-on-change rule and not a new one.

**Verified (unit).** `tests/effect_test.cpp`'s `test_glowing_bit`:
`glowing_effect_id()` resolves `minecraft:glowing` from the generated table once
and agrees with `mob_effect_by_name`; `effects_glow` is false for an empty set
and for a set holding a *different* effect, turns true when the instance is
added, stays true when a repeat only refreshes its duration, falls when the
instance is removed while the rest of the set (Speed) stays, and falls on the
tick a duration-1 instance expires — the same point of a tick a mob and a
packet-driven player both read it at. The wire framing stays pinned by session
#2's `test_packets`: `make_shared_flags(7, true, true)` is `[0x00, 0x41]` after
index and serializer, and the single-bit forms are 0x40/0x01/0x00.

**Verified (wire).** `effects_test.py`'s step 9b: `/effect give EffBot glowing
10` is 200 ticks (`SpectralArrow.DEFAULT_DURATION`) and the player's own stream
carries shared flags **0x40** once the tick that reads the new set has run, the
fire bit clear; `/effect clear EffBot glowing` sends remove_mob_effect for 23 and
the byte back to **0x00** — bit 6 leaving with the effect, bit 0 never spoofed.
Red check: `sync_player_flags` passing only `on_fire` (the defect's own shape)
failed this step with `[0]` — a byte that says "no glow" rather than the missing
byte, which is exactly how the outline was lost. Red check for the derivation:
`effects_glow` forced to `false` failed exactly the three unit truths
(effect_test.cpp:182, 186, 200) and nothing else.

### Defect 7 — the respawn left the outline (and the flames) up

`respawn_player` announces the effects it drops (`send_all_effects_removed`) and
then replaces the whole `SurvivalState`, including the `lastSent*` sentinels —
but the respawn keeps the player's entity id, so the client's copy of the byte is
still the one sent before the death. The fresh sentinels say "nothing sent yet",
which is true of a joining player and false of this one, so the two states agree
that there is nothing to say and a player who died glowing or burning is drawn
that way indefinitely. Fixed the way the extinguish path is: an explicit
`sync_player_flags(st)` where the effects go away, in the respawn's own tick.
(That one call covers both bits; the wire step proves it with the glow bit,
whose effect a test can grant.)

**Verified (wire).** Step 10 gives the player Strength *and* Glowing before
`/kill`: the respawn drain carries remove_mob_effect for 23 as well as for 4 (the
removals still precede the respawn packet, as session #1 left it) and the last
shared-flags byte in it has bit 6 clear. Red check: with the respawn's sync
removed, the same step failed with `[64]` — the outline standing after the
respawn. A second red check pins the other half of the contract: removing the
change gate in `sync_player_flags` (`on_fire == sent && glowing == sent`)
resends on every tick and failed step 10's refresh assertion with `[64, 64]`;
with the gate in place a refresh of the same instance resends nothing (`[]`),
which is what the step asserts.

### Defect 8 — no other client was ever sent the byte

Vanilla's change goes to `sendToTrackingPlayersAndSelf`; this server wrote the
byte to its own session only, so a burning or glowing player was invisible as
such to every other client — and a client that joins *after* the change was
never told either, since `sendPairingData`'s non-default values are what covers
that case. Both now hang off the same owner: `sync_player_flags` writes the
packet to every other registry entry (one byte holds one value, so it is one
write to the list, sender excluded because it has just had it) and keeps the
registry's `glowing` beside its long-standing `on_fire`, which
`make_player_entity_data` packs into the join burst — only when a bit is up,
which is `getNonDefaultValues`' rule; a player neither burning nor glowing costs
the newcomer nothing.

**Verified (wire).** Step 9c gives EffBot Glowing and only *then* joins
OtherBot: the newcomer's own join burst (read out of the login, which the test's
harness now keeps in `join_packets` instead of dropping) carries shared flags
**0x40** for EffBot's entity id. Then the two change paths, both observed on a
client that was already connected and had been told nothing about EffBot's
flags: `/effect clear` arrives as **0x00** and giving it again as **0x40**. Red
checks: dropping the broadcast write failed the change assertions with `[]`, and
gating the join burst on `false` failed the newcomer's with `[]` as well.

### What this session did not fix

- **A spectral arrow into a *player* still does not glow them.**
  `apply_projectile_impact`'s player branch queues a `PendingProjectileHit`
  carrying damage, push, owner and damage type — no duration — so the sink's
  `glowing_ticks` is dropped for that victim where the mob branch applies it. It
  is provable in code and would need a two-bot PvP step (aimed arrow, victim's
  shared flags) rather than the mob-damage shape this session's harness has; one
  more field on the queued hit plus that step is the whole fix.
- **A mob still does nothing with an effect but hold it.** Unchanged from
  session #2's list, and now with one concrete consequence recorded: a mob whose
  health changes without a damage event — a Regeneration instance, say — never
  syncs `DATA_HEALTH_ID`, because the mob tick's report carries no health
  (`make_mob_health` exists and is sent on damage). Nothing in the game can give
  a mob such an effect yet (the only mob effect path is the spectral arrow's
  Glowing, which is `kEffectPlain` with no outcome and no modifiers), so this is
  an unreachable edge rather than a bug a client can see; the potion-on-a-mob
  path is where it will become reachable, and those files are the other thread's.
- **The potion and fluid files were left alone apart from one call site.** The
  extinguish branch now writes through the owner (`sync_player_flags`) instead of
  hand-building a byte — a one-line change in `session.cpp`'s potion section —
  and nothing else there, nothing in `potion_projectile.cpp`, brewing, fluid,
  piston or redstone was edited. Whether a splash potion reaches a mob at all is
  that thread's state to keep right.
- **Session #2's remaining items stand as it wrote them**: the other harnesses'
  wall-clock waits are the honest clock for world-driven events, and step 5's
  burial-path sensitivity is a property of the fixture's terrain. The second
  client this session added to `effects_test.py` and the join packets its
  harness now keeps are test scaffolding, not server behaviour.

## Bugfix session #4 — after H

Scoped by session #3's own list: a spectral arrow into a *player* still landed
no Glowing, because the hit is queued for the victim's session thread and the
queue carried damage, push, owner and damage type and nothing else. Fixing it
surfaced one more harness defect in the same test (the mob shot's aim was a stale
report), which is the second half of this session. The full suite is 76/76 green
on the final state (40 + 22 + 14 slices), with two flakes seen under load and
re-run green — one of them the very defect below, before its fix.

### Defect 9 — a spectral arrow's Glowing was dropped for a player victim

Vanilla's `AbstractArrow.onHitEntity` runs `doPostHurtEffects(victim)` inside the
`if (entity.hurt(damageSource, damage))` branch for **any** LivingEntity, and
`SpectralArrow`'s answer is 200 ticks of Glowing (session #2's ground truth). The
mob branch of this server's impact sink applies it; a *player's* hit is queued
for that player's own session thread instead — `PlayState::survival` belongs to
it — and `PendingProjectileHit` carried damage, push, owner and damage type and
nothing else, so the effect was dropped for the one victim kind a player can
shoot at. A player is also the one victim that *is* sent `update_mob_effect`
(`ServerPlayer.onEffectAdded`), so the same effect was visible to nobody.

The queue now carries `glowing_ticks` (from `ProjectileImpact.glowing_ticks`,
which the arrow states the way it states the damage), `damage_player` answers
with `hurtServer`'s verdict — which *is* the branch's condition — and the drain
applies the instance through `add_player_effect`, the one owner a player's
effects have, so it lands in the same `ActiveEffects` set the tick runs and
announces through `apply_effect_outcome` (blend bit and all), while the glowing
bit reaches the shared flags through session #3's `sync_player_flags`. It is
applied inside the hurt branch and *before* the corpse check, because vanilla
reaches `doPostHurtEffects` whatever `hurt` decided beyond landing — a killing
blow carries it too (no test drives a lethal player shot; the placement is a
reading, not a proof).

**Verified (wire, two clients).** `projectile_wire_test.py`'s step 9 joins a
second client, stands it two blocks along +x from the firer in the air at y 100
(where the join and step 7's throws proved nothing else is on the line), writes a
spectral stack *over* the plain one with the creative slot write (the ammunition
decides the entity type and `Player.getProjectile` is "the first arrow stack")
and fires a survival shot at its chest from a full draw — driving **both** clocks
at once, because the flight is the world loop's work while the queued hit is
drained on the victim's own survival clock, which is the packets the victim
sends. The arrow lands on the victim (`minecraft:arrow` damage event on its
entity id), the victim is sent `update_mob_effect` **effect 23 for 200 ticks**
with flags **0x0e** (visible | show_icon | blend), its own shared-flags byte is
**0x40** and the *shooter* is sent the same byte for it — and the damage event
precedes the effect on the victim's stream, which is the branch's order. Red
checks, one per new line of the fix: pinning the queued duration to 0 failed the
step with the victim's stream showing `0x19/0x2a/0x68` (damage, hurt, health) and
no effect packet, and dropping the drain's `add_player_effect` failed the same
assertion the same way — both are the defect's own signature, the damage landing
and the effect not.

### Defect 10 — the mob shot's aim was a position the world clock had moved (harness)

Step 6b aimed at the zombie from two and a half blocks away, from a position
`wait_settled` had just reported — and then spent 20 packets drawing. Those
packets advance only the session's clock, so the *mob's* tick kept running and a
wandering mob walked off the line: under load all four retries missed and the
suite run failed on it ("the spectral arrow never landed on the zombie"). The
firer now teleports to a **1.5-block stand-off** from the mob's own report, where
the arrow's three-block sweep crosses the whole of the mob's box instead of
asking the aim to be dead on. Verified by the failing suite run, then 2/2 green
runs of the test and 14/14 in the slice.

### What this session did not fix

- **Step 5's wait can still run out its guard.** Twice under load its 480-
  iteration guard was exhausted with the arrow's last sync mid-fall (y 77.1, vy
  -3.14 — no in-ground datum ever seen for that arrow, no despawn either). The
  mechanism is *not* established: both bury paths in `world/projectile.cpp` do
  report the datum, so the next session needs data, not another guess — the shape
  to re-add is the guard-exit print of `fly_until_buried` (eid, tick count,
  whether the arrow was ever removed, every `set_entity_data` for it, and the
  first/last syncs). Re-keying the wait on the arrow's *settle* was considered
  and left alone, because step 5b's `/setblock` argument is written around the
  position step 5's arrow reported.
- **A tnt-wire flake seen under load**: "4.5 blocks away is not lethal" with the
  health bar untouched. It passed on its own immediately afterwards, and both
  `tests/tnt_wire_test.py` and `src/world/survival.cpp` are the other thread's
  in-flight files, so it is named as observed and not diagnosed here.
- Session #3's remaining items stand: the mob effect sink is still hold-and-show
  (nothing can give a mob an effect with an outcome yet), the shared flags' other
  bits (invisible, silent, no-gravity, pose) are still unmodelled, and the
  potion, fluid, piston and redstone files are the other thread's.
- The player-side `PendingProjectileHit` has no unit test: the queue and the
  effect application are session-local, so the two-client wire step is the whole
  proof, and `damage_player`'s new verdict is exercised only through it.

H is still the last row this tracker's table carries, and bugfix sessions #1,
#2, #3 and #4 are recorded above. What the phase's outcome (PLAN §11) still asks for
after it: mob breeding and villagers/trading, advancements/statistics/
scoreboards, and the structure and worldgen engine that reads vanilla's own JSON
— with the phase's gate (Tier B green, Tier C >= 90% measured) behind all of it.

## Bugfix session #5 — after H

Session #4 left one thing named and one thing unproven. The named thing was step
5's wait, which could spend its whole guard with the arrow still mid-fall; the
instruction was to re-add the diagnostic it recorded and get real evidence
*before* changing anything, and not to reach for a longer timer. Re-adding it
produced the answer, and the answer was not a clock at all: the flight had ended,
the world had already said so, and the wait had no way to hear it. A second,
product-side defect fell out of proving the thing session #4 had recorded as a
reading. This session also classifies every remaining known gap as product or
harness, which the last two sessions' drift into clocks and stand-offs made worth
doing. The suite is 76/76 green on the final state (40 + 22 + 14 slices), with
one flake seen under load on the way: `join-churn` failed once with a
`ConnectionRefusedError` on server startup and passed on its own in 16s
immediately afterwards, and the slice it lives in re-ran 22/22 green — nothing in
this session touches joining.

### Defect 11 — the wait had no answer for an arrow the world had already removed (harness)

The guard-exit print session #4 asked for was re-added to `fly_until_buried` (eid,
tick count, removal, every `set_entity_data` for the arrow, first/last syncs) and
a loaded run reproduced its exact signature: `packets=4734 iterations=480
elapsed=50.33s arrow_ticks=6 removed=True in_ground_datum=False`, the arrow's
`entity_data` pegged at the spawn's own `{8: 1, 10: False}` — the critical flag
and **in-ground false** — and its last sync at `(-24.13, 77.16, -8.18)` with
`vy -3.13`, the same numbers session #4 recorded. The same window's spawn list is
what identified it: an item entity (type 71) and an experience orb (type 49) at
`(-24.5, 74.5, -8.5)`, in the arrow's own column, three blocks under where its
syncs stopped — a mob that the natural spawn pass had left standing in the line
of fire and that the arrow killed.

The mechanism is vanilla's, and it is not a timer. `AbstractArrow.onHitEntity`'s
accepted branch ends `if (this.getPierceLevel() <= 0) this.discard()` (the decomp's
own lines), which `resolve_arrow_entity_hit` mirrors and `projectile_test.cpp`
pins (`CHECK_EQ(projectiles.size(), 0u)`), so a plain bow shot that damages
anything alive is *gone* a tick or two into its arc and no in-ground datum is
ever coming for it. The wait then spent its 480-packet guard on a bury that could
not happen and handed step 5 a mid-flight position to read a landing off. And the
guard itself is not the problem: measured here, one `advance(bot, 1)` costs ~0.1s
of wall time (the drain's own 0.08s window plus overhead) and buys ~1.75 world
ticks — four packets covered seven arrow ticks, five covered eight — so 480
packets is worth 40-50s of world time against the ~0.4s an eight-tick flight
needs. A world that is merely slow cannot exhaust it. **Nothing about the guard's
size or kind was changed.**

**The fix** has three parts, all harness. The wait ends on the arrow's removal as
well as on its in-ground flag (`arrow_gone`, order-aware because entity ids are
recycled — a removal only counts after this arrow's own spawn packet); step 5
asserts its own premise — that nothing living was in the arc — with a message
instead of mis-reading a mid-flight arrow; and the test turns the natural spawn
pass off (`PLUSMC_MOB_SPAWNING=0`, the documented test knob: "a test that wants to
observe a spawn pass without the rest of the world's mob traffic turns it off
elsewhere"), because a step that reads a flight's landing must not have whatever
the spawner felt like putting under it. A new step **5c** puts a mob in an arc on
purpose, and is the permanent proof of both halves.

**Verified (wire).** Step 5c summons a mob, takes its aim the way step 6b takes
its own (a 1.5-block stand-off off the mob's newest report, the `/tp`'s rotation
and the release sent back to back so the aim cannot go stale in a drain that is
not there, and three bounded attempts because the step is about the removal and
not the archery), and asserts: the arrow's damage lands on *that* mob, the arrow
is **removed**, it never reports in-ground, and the wait ended in **0.17-0.24s**
against the ~50s its guard is worth in this test's packet pace. Steps 5 and 6b
still pass unchanged. Red checks, one per new line: with the removal terminal
taken back out of the wait, 5c failed its own assertion — "the wait spent 53.2s
on an arrow the world had already removed" — and with a mob staged in step 5's own
arc (the ring is two blocks, so standing two blocks off the column and coming
back), the new premise assertion fired with "the arrow was consumed before it
buried", the deterministic reproduction of the flake's failure mode.

### Defect 12 — a lethal hit's outline was never published (product)

Session #4 applied the queued Glowing inside the `landed` branch and before the
corpse skip, and recorded that as a **reading** of the decomp rather than a proof,
because no test drove a lethal player shot. Step **9b** now drives it. The
victim's Glowing is cleared first (`/effect clear`, so the bit really does go
0 -> 1 and not 1 -> 1), the victim is cut to one health through its own session
(`/damage` is self-targeted), and the second spectral arrow is the blow that kills
it — with the victim's own clock driven in between, because a blow leaves
`invulnerable_time = 20` that only the amount past `last_hurt` lands through while
it is above 10, and a player's clock is the packets it sends.

What it found is that half of session #4's placement was wrong. The effect *does*
land on a killing blow — `update_mob_effect`, effect 23, 200 ticks, after the
damage event — so the placement inside the hurt branch and before the corpse skip
is now proven and not read. But the *outline* was never sent: `shared_flags` for
the victim's byte was **empty** for the whole window. `step_survival`'s corpse
branch (`if (st.death_announced)`, "nothing ticks but the clock") returns before
`sync_player_flags` — session #3's one writer of that byte — and every sink that
can add an effect on the tick a player dies runs *before* that guard (the arrow,
potion and explosion drains). So the victim's own client got the effect packet
and no other client ever got the byte: a player killed by a spectral arrow glowed
for nobody, and the respawn's resend (which reports the emptied set) was the next
thing anyone heard of it.

**The fix** is one line and the same owner, not a second mechanism: the corpse
branch runs `sync_player_flags(st)` with the clock it keeps.

**Verified (wire, two clients).** The victim's stream shows the byte go **0x40 ->
0x00** (the clear, which is also why the first version of the assertion was wrong:
a bit that has not changed is not resent, so a second Glowing on an already-glowing
victim publishes nothing and *should* publish nothing), then **0x00 -> 0x40** on
the tick it dies — `health 0, outline 0x40` — with the damage event still preceding
the effect. Red check: with that one call commented back out, step 9b failed with
the defect's own signature (`[]`), and the temporary `log::info` that recorded the
three syncs (`glowing 1 was 0` / `glowing 0 was 1` / `glowing 1 was 0`, the last
one `dead 1`) lost its third line. The log line and the RED CHECK are gone.

### The remaining known gaps, classified (product defect or test harness)

Asked for by this session's brief, and worth having written down: the last two
sessions' work drifted toward harness clocks and aim stand-offs, and the next
session should pick on the strength of this list rather than inherit a queue.

- **Step 5's wait** — *harness*, fixed here (defect 11). It was never a clock bug:
the trigger was correct product behaviour (a non-piercing arrow is discarded when
its hit lands), and only the wait was wrong about it.
- **Step 6b's aim** — *harness*, and seen again this session: one run failed with
"the spectral arrow never landed on the zombie" because the mob walked off the
line during the twenty-packet draw. Its four bounded retries from a fresh report
are a mitigation *inside* the step; the boundary fix is what step 6b and 5c now
both do (aim taken at the release, stand-off off the mob's own newest sync), and
6b still takes its first aim before the draw.
- **`tnt-wire`'s "4.5 blocks away is not lethal"** — *harness*, most likely, and
left unsettled on purpose: both `tests/tnt_wire_test.py` and
`src/world/survival.cpp` are the other thread's in-flight files in this checkout.
- **The mob effect sink is still hold-and-show** — *product gap*, not a defect:
nothing can yet give a mob an effect that has an outcome (the only mob-effect path
is a plain Glowing).
- **The shared flags' other bits** (invisible, silent, no-gravity, pose) —
*product gap*, and unreachable from this server's own commands: nothing sets them.
- **The mob tick-health asymmetry** — *product gap*, and still unreachable;
session #4's instruction (do not force it without exhibiting a path that reaches
it) stands, and nothing this session touched does.
- **The player-side `PendingProjectileHit`'s coverage** — *harness/coverage*: the
queue and its application are session-local, so the two-client wire step is the
whole proof, and step 9b is now a second one.
- **Splash potions on mobs** — *product*, in the potion files, the other thread's.
- **`/damage` and `/effect` are self-targeted** (`target_is_self`, "Damaging other
players is not yet supported") — *product gap* in the commands, not in the damage
path. It is why step 9b cuts the victim down through its *own* session.

### What this session did not fix

- **Step 6b's aim first-aim window.** It still draws before it takes its stand-off,
and a mob that walks off the line during that draw is only covered by its retries.
Left alone because it is the other half of a step this session did not otherwise
need to touch.
- The `join-churn` flake: a `ConnectionRefusedError` on server startup under load,
passing on its own in 16s immediately afterwards, in a test this session's changes
do not reach.
- The gaps listed above that are product work rather than defects: the mob effect
sink, the unmodelled shared-flag bits, the mob tick-health asymmetry, splash
potions on mobs, and the entity-target forms of `/damage` and `/effect`.- Step 9b's own shape is worth knowing: it drives the victim's clock by hand
(`tick_victim`), because a victim's byte is published on its own tick and a
player's clock is the packets it sends. That is the harness model of this
server's survival clock, not a property of the game.

## Bugfix session #6 — after H

Session #5's classification list is what this session was pointed at, because it
named four harness items and one product defect: five sessions in, the cadence
was mostly paying for its own proof. The product list was `/damage` and
`/effect`'s other-player targets, the shared-flags bits this server never
modelled, and the mob effect sink — each to be grounded in the decomp *before*
anything was touched, with the rule that a command which silently ignores a target
it advertises is a defect while a capability this server never claimed is scope
the brief did not ask for, and gets named rather than built.

Grounding them split the three items, and not the way session #5's list guessed.
The flag bits turned out to be a real defect, and a bigger one than "extra bits":
the byte was already being published, and the server already held the state for
three more of its bits, while session #5's note ("nothing sets them") was wrong on
the facts — the sneak and sprint bits are set by the server's own packet handlers,
and invisibility is an effect this server's own `/effect` accepts. The other two
items came out as gaps, but only after the decomp said so: `/damage` takes
`EntityArgument.entity()` and `/effect` takes `EntityArgument.entities()`, so both
really are advertised as taking any target — but the refusals here are *explicit*
and name the form, which is not the silent ignore the rule is about, and the step
that proves it is now on the wire instead of in a reading (step 9e). The mob
effect sink is a gap that has since become narrower (mobs hold an `ActiveEffects`
now) and is still a gap: nothing reads a lasting instance on a mob beyond the
byte, and nothing outside a spectral arrow can put one there.

The suite is 76/76 green on the final state. The slices were run a little finer
than usual because the machine was loaded and one whole-slice command hit its own
ten-minute budget without a failure in it: 1-40 (4.0s), 41-52 (232s), 53-62
(253s), 63-70 (289s), 71-76 (254s on the re-run, whose first attempt the command
timeout killed mid-slice).

### Defect 13 — the shared-flags byte published two of the five bits the server already knew (product)

`Entity.DATA_SHARED_FLAGS_ID` is one byte and this server had been writing two of
its bits: on-fire (0) since burning became real, and Glowing (6) since session #3.
The decomp's own numbering (`Entity.java` 303-309) is `FLAG_ONFIRE` 0,
`FLAG_SHIFT_KEY_DOWN` 1, `FLAG_SPRINTING` 3, `FLAG_SWIMMING` 4, `FLAG_INVISIBLE`
5, `FLAG_GLOWING` 6, `FLAG_FALL_FLYING` 7, and the byte is written by exactly one
accessor — `setSharedFlag` (2684-2690), which ORs or AND-NOTs the bit — from
every one of those derivations: `setShiftKeyDown` (2564), `setSprinting` (2596),
`setInvisible` (2676), and `updateGlowingStatus` / `updateInvisibilityStatus`
(`LivingEntity.java` 862-876, both run from `updateDirtyEffects` when
`effectsDirty`). Three of them were reachable here and simply never sent:

- **Invisibility.** `LivingEntity.updateInvisibilityStatus` is
  `setInvisible(hasEffect(MobEffects.INVISIBILITY))`, with an empty effect set
  taking the bit down. This server's `/effect` accepts `minecraft:invisibility`
  (it is a registered effect, `effect_table.h:150`, and it is what the brewing
  table's fermented spider eye produces), puts the instance in the set, and
  published nothing — so `/effect give <self> invisibility` was a HUD icon and no
  more, for anyone else. It is the same derivation shape as the glow bit, which
  is what made it a defect rather than a missing feature: the mechanism existed,
  one of its two answers was wired up.
- **Sneak (flag 1) and sprint (flag 3).** Both are written by
  `ServerGamePacketListenerImpl` from the packet itself — `handlePlayerInput`
  (444-452) is `player.setShiftKeyDown(packet.input().shift())`, and
  `handlePlayerCommand`'s START/STOP_SPRINTING (1666-1671) is
  `player.setSprinting(true/false)` — and this server already reads both packets
  into state it uses: `st.sneaking` tells "open the chest" from "place a block
  against the chest" (`session.cpp:5881`), and `st.sprinting` is what makes
  moving cost exhaustion (`apply_movement_effects`, and `swing.sprinting` for the
  sweep). Neither ever reached the byte, so no other client could see a crouch
  (`Player.updatePlayerPose`, `Player.java:335-364`, is the crouch pose, and it
  reads `isShiftKeyDown()`) or a sprint.

**The fix** is in the one owner, not a second mechanism. `make_shared_flags` now
takes the packed byte instead of two bools, and a new `shared_flags_byte` builds
it from all five derivations at once — one builder, because the historical bug
was a sender carrying one bit and assuming the others clear. `sync_player_flags`
computes that byte, compares it to the one byte the client holds
(`PlayState::flags_sent`, replacing the two named bools it used to compare
separately), and
sends it when it moves; the registry mirror is now the byte itself
(`Player::shared_flags`), so the join burst can carry any of the bits and the
world tick's `Entity.isOnFire` question is a bit test. `effects_invisible` sits
beside `effects_glow` in `world/effect.h`.

**Verified (wire, `tests/effects_test.py`).** A new step 9d drives each bit and
reads it back off the stream: `/effect give EffBot invisibility 10` sends 200
ticks of the effect and the byte becomes **0x20**; `/effect clear` takes it back to
**0x00**; `player_command` START_SPRINTING (action 1) takes the byte to **0x08**
and STOP_SPRINTING (action 2) back to **0x00**; `player_input` with the sneak bit
(0x20) takes it to **0x02** and releasing it back to **0x00**. Step 9c — the
two-client step — now gives EffBot Glowing *and* invisibility before the second
client joins, and the newcomer's join burst is **0x60** (outline and invisibility
packed by the server's own default-vs-value rule), then **0x20** when the glow is
cleared under it, then **0x60** again, then **0x40** when the invisibility is
cleared and only the outline is left — the evidence that the registry mirror is
the whole byte and not the two bits it used to pack by hand.

Red checks, one per new line. With `effects_invisible` forced to `false`, the unit
test failed on exactly its own four checks (`effect_test.cpp:227`, `231`, `242`,
`252`) and nothing else. With the invisibility argument dropped from
`sync_player_flags`, step 9d failed with "an invisible player's shared flags must
carry bit 5: **[]**" — the defect's own signature, no byte at all — and the same
shape held for the sprint argument ("bit 3: []") and the sneak argument ("bit 1:
[]"), each on its own line. With the registry mirror (`p.shared_flags = flags;`)
commented out, step 9c failed at its first join assertion ("a joining client must
be sent the outline: []"). All five were restored, and `grep -rn "RED CHECK"` over
`src/ tests/ tools/` is empty.

### The brief's three product items, adjudicated

- **The shared-flag bits** — *defect*, fixed above. Two sub-verdicts inside it are
  gaps and stay that way. Bits 4 (swimming) and 7 (fall flying) have no writer
  here for a reason: there is no fluid-swim model and no elytra, so the bits are
  honest zeros rather than a silent ignore. And the sprint bit's companion —
  `LivingEntity.setSprinting` (2193-2200) also removes and installs
  `SPEED_MODIFIER_SPRINTING` on `minecraft:movement_speed` — is not modelled at
  all, so what this session fixed is the *pose*, not the pace; whether the pace is
  wrong depends on how a client resolves its own sprint state against the
  attributes this server syncs, and that is a movement-model question this
  session deliberately did not open.
- **`/damage`, `/kill` and `/effect` on another player** — *gap*, and the
  classification session #5 wrote ("product gap in the commands") was right,
  though not for the reason it gave. The decomp says the opposite of a silent
  ignore: `DamageCommand` registers `EntityArgument.entity()` and applies with
  `target.hurtServer(...)` on the calling thread, and `EffectCommands.giveEffect`
  takes `EntityArgument.entities()` (so vanilla's `/effect give` even reaches
  mobs). This server's player state lives on the *target's own session*, so it
  refuses anything but the sender — explicitly, and with the form named
  ("Damaging other players is not yet supported", "Changing another player's
  effects is not yet supported", or "Player 'X' not found"). Step 9e puts that
  on the wire: with a second client connected, `/damage OtherBot 5` and `/effect
  give OtherBot speed 10` both answer "not yet supported", and OtherBot's stream
  carries no `set_health` and no `update_mob_effect`. Nothing was silently
  ignored, so there was nothing here to fix under this session's own rule; the
  shape of a fix would be the cross-session queue this file already uses for
  arrows and potions, which is a design change and not a bug fix. One sharpening
  worth recording: `target_is_self` (`commands.cpp:183-186`) also accepts `@p`,
  which is defensible (`@p` is normally the executor, at distance zero) and
  wrong only in the tie nobody can see; `@a`, `@e` and a mob's name are refused
  as "not found", which is the honest refusal of a target form the usage text
  prints.
- **The mob effect sink** — *gap*, narrower than when session #5 wrote it down.
  A mob now holds the players' own `ActiveEffects` and ticks it
  (`Mob::effects`, `mob_add_effect` / `mob_tick_effects`, called from
  `tick_mobs`), so a spectral arrow's 200 ticks of Glowing are real state on the
  mob and are aged by the mob's own clock. What is still missing is everything
  that would make a lasting instance *do* something there: a mob's effect events
  (poison, regeneration) would have to travel `world/mob.h`'s own `hurt_mob`, its
  attribute modifiers are not read by the AI, and the only writer of the set is
  the spectral arrow — a lasting splash potion on a mob is dropped in
  `apply_potion_to_mob_locked`, with the potion path in flight in the other
  thread. Left alone, exactly as the brief asked. The one thing repaired there is
  a comment that had gone false (it still claimed a mob has no effect set); the
  behaviour is untouched.

### What this session did not fix

- **The sprint speed modifier** (`SPEED_MODIFIER_SPRINTING`) and bits 4/7, per
  the adjudication above: no state, or no movement model, behind them.
- **Splash potions on mobs, including lasting effects.** The set exists, the
  sink does not, and the file that would hold it (`potion_projectile.cpp`) and
  its tests are the other thread's in-flight work — session #5 said the same.
- **Step 6b's first-aim window.** Not observed costing anything this session; the
  brief said to clear it only if it was still producing false reds, and it did
  not. Its four bounded retries remain the mitigation.
- **The `join-churn` startup flake** (`ConnectionRefusedError` under load): not
  seen on this session's runs — `tier-a-gate` and the slices that contain it were
  green — so it stays named as harness startup and is still unproven either way.
- **The mob tick-health asymmetry** and the rest of session #5's list: nothing
  this session touched reaches them, and session #4's instruction (do not force it
  without exhibiting a path) still stands.

## Bugfix session #7 — after H

Session #6 ended on a defect *class* rather than a list: a mechanism already
exists, one of its answers is on the wire, and the other is silently dropped (the
shared-flags byte had been missing three bits the server already knew). This
session hunted that class under a bound — state the server already models **and**
already publishes something for, each candidate checked against the wire before
anything was touched. One candidate proved out and is fixed below; the rest
resolved into named gaps rather than work, which is the honest outcome for a hunt
this late in the effort.

### Defect 14 — the item-use byte was published to nobody (product)

`LivingEntity.DATA_LIVING_ENTITY_FLAGS` is the *other* byte of a player's synched
data: index 8, because Entity defines values 0..7 and this is LivingEntity's first
(`LivingEntity.java` 221, default `(byte)0` at 359). Its bits are `isUsingItem`
0x01 (3198), `getUsedItemHand` 0x02 (3202) and the mace's `isAutoSpinAttack` 0x04
(3060); `setLivingEntityFlag` ORs the *mask* in (3255-3258), `startUsingItem` sets
1 and 2 (3263-3272), `stopUsingItem` clears 1 (3383-3393), and `LivingEntity.die`
runs `stopUsingItem` (1406). **That byte is how every client but the actor learns
that a use is running** — the actor's own client animates itself.

This server models the same three states and acts on all three: a raised shield
(`st.shield_blocking`, which the damage pipeline blocks with), a consumable being
eaten (`st.use_ticks_left`, whose expiry is what feeds you) and a bow being drawn
(`st.bow_draw_slot`, which the release fires). The byte's sibling — the shared
flags — was already being written to every client, and this one was written to
none of them: no other player saw a shield come up, a bite start or a bow bend.
Same class as session #6's invisibility, one byte over.

**The fix** is the one-owner shape session #3 established, applied to the second
byte rather than a new mechanism. `sync_player_use_flags` derives the byte from
the three states, compares it to the one the client holds
(`PlayState::use_flags_sent`), sends it on a change to the actor *and* to every
other client, and mirrors it into the registry (`Player::use_flags`) so the join
burst can carry it — `make_player_entity_data` now writes index 8 as well as index
0, in ascending index order, from one builder
(`living_entity_flags_byte`/`make_living_entity_flags`). It is synced at the same
points the shared flags are (the end of the survival tick, a corpse's branch, a
respawn). And because `LivingEntity.die` stops the use, `kill_player` now runs a
new `stop_item_use`, which clears all three states at once (and a respawn uses it
in place of the bare `st.use_ticks_left = 0` it had): the three fields are one
state in vanilla, so ending one of them without the others is how a draw or a
shield would have survived a death in this file's own bookkeeping.

**Verified (wire, two clients, step 10b in `tests/effects_test.py`).** `/give
EffBot minecraft:shield 1` fills the held slot, `use_item` raises the shield and
the byte goes to **0x01**; a client that joins *while it is up* is sent **0x01**
in its join burst; `player_action RELEASE_USE_ITEM` (action 5) takes it to
**0x00**, and the other client's stream carries that too; raising it again and
`/kill`-ing the player sends **0x00** — the byte goes down with the corpse — and
the respawn publishes nothing at all (there is nothing left to say). The unit
side: `mob_test.cpp` checks the index (8, one ahead of health's 9), the builder's
bytes and the packet's six bytes. The effects wire test is ~77s now (65s at
session #6, ~56s at session #5).

Red checks, one per new line. With the index set to 9, exactly the two new unit
checks failed (`mob_test.cpp:815`, `817`); with the shield dropped from the
derivation, the wire step failed with "a raised shield is the item-use byte's bit
0: **[]**"; with the registry mirror removed, "a joining client must be told about
the use: []"; and with the death clear removed, "a death ends the use
(`LivingEntity.die` -> `stopUsingItem`): **[1]**" — a corpse still holding a
shield. All four were restored, and `grep -rn "RED CHECK"` over `src/ tests/
tools/` is empty.

### Candidates checked and left

- **A player's hurt animation is already right**, and was checked because it is
the same "published to whom?" question: `damage_player` broadcasts the damage
event to everyone and writes the hurt animation to the victim alone, which is
`ServerPlayer.indicateDamage`'s own split.
- **The item-use byte's other two bits** — 0x02 (which hand: `handle_use_item`
  refuses an offhand use outright) and 0x04 (the mace's spin: there is no kinetic
  weapon here) — *gap*: no writer, so nothing to publish. The builder packs them
  anyway, so a future writer cannot get them wrong.
- **`DATA_EFFECT_PARTICLES` (index 10) and `DATA_ARROW_COUNT_ID` (11)**, the two
  sibling bytes this session did not open: *gap*. The first is the family's only
  *list* serializer and this server publishes no effect particles at all; the
  second has no state here (nothing keeps a count of arrows in a body).
- **The arm-swing relay**: `handle_arm_animation` still says "we don't relay arm
  swings yet" — an *explicit*, documented omission rather than a silent drop
  (vanilla's `Entity.swing` broadcasts entity event 0/3 to tracking players, and
  this file already has `broadcast_entity_event`). Named, not built.

### What this session did not fix

- **Step 6b's first-aim window was seen again**, which is worth recording rather
  than assuming: the 63-70 slice failed once with session #5's exact signature
  ("the spectral arrow never landed on the zombie") after all four retries, and
  the test passed alone immediately afterwards in 76.9s. Nothing in this session
  can move a mob, and the aim is still taken before the draw with only the retries
  covering a mob that walks off the line.
- The `join-churn` startup flake: not seen this session (its slice was green).
- Every gap in the standing summary below.

### Standing summary — what is left, classified

Written so the next session (or the user) can pick from a list instead of
inheriting one. **There are no known-and-unfixed product defects**: all fourteen
this campaign found are fixed and each carries a wire or unit red check. What
remains is capability this server never claimed, plus harness debt.

**Unclaimed capabilities (gaps).** Product work by choice, not bug fixes:

- *The sprint's pace.* The item-use/pose side is done; the
  `SPEED_MODIFIER_SPRINTING` (+30% on `minecraft:movement_speed`) that
  `LivingEntity.setSprinting` installs beside the flag is not modelled. Whether
  that is visible depends on how a client resolves its own sprint against the
  attributes this server syncs — a movement-model question.
- *Bits with no writer anywhere here*: swimming (flag 4), fall flying (7), the
  offhand use (0x02) and the mace's spin (0x04).
- *Effect particles on other clients* (`DATA_EFFECT_PARTICLES`, index 10): vanilla
  shows your potion swirls to everyone; this server has no such byte.
- *The arm-swing relay* (entity event 0/3), documented as "not yet".
- *Mobs and effects.* A mob holds and ages an `ActiveEffects`, but nothing reads a
  lasting instance on one (no effect event, no attribute modifiers) and no path
  but a spectral arrow can put one there; a lasting splash potion on a mob is
  dropped in `apply_potion_to_mob_locked`. The potion path is the other thread's
  in-flight work.
- *Cross-session commands*: `/damage`, `/kill`, `/effect`, `/give`, `/xp`,
  `/gamemode` and `/tp` all refuse another player explicitly ("not yet
  supported"), because a player's state lives on their own session. A fix is a
  cross-session queue like the projectile one — a design change.
- *The mob tick-health asymmetry*: still unreachable, and session #4's instruction
  (do not force it without exhibiting a path) still stands.
- *Sleeping, riding and vehicles, swimming, elytra*: not modelled at all.

**Harness debt.** The things that cost false reds:

- *Step 6b's first aim* (`tests/projectile_wire_test.py`): the one confirmed
  source of suite flakes, mitigated by four bounded retries, still taken before
  the draw.
- *`join-churn`'s startup `ConnectionRefusedError`* under load: seen in sessions
  #5 and #6, not in #7; unproven either way.
- *`tnt-wire`'s "4.5 blocks away is not lethal"*: unsettled on purpose — both the
  test and `survival.cpp` are the other thread's in-flight files.
- *`PendingProjectileHit`'s coverage*: the queue and its application are
  session-local, so the two-client wire steps are the whole proof (steps 9b and
  9c/9e/10b are now four of them).

The suite is 76/76 green on the final state (40 + 12 + 10 + 7 + 1 + 6: the
63-70 slice minus `projectile-wire`, which was re-run alone after its 6b flake),
with `grep -rn "RED CHECK|DIAG|DBG"` empty. Nothing is committed.

## Bugfix session #8 — after H

Session #7's standing summary named one reproducible defect: **step 6b's first aim**
in `tests/projectile_wire_test.py`, which had produced session #5's exact false red
again inside the 63-70 slice ("the spectral arrow never landed on the zombie",
after all four retries) and then passed alone in 76.9 s. It was taken with the
instruction step 5's wait got — instrument, reproduce under load, establish the
mechanism before changing anything — and the first honest sentence of this record
is that **it did not reproduce**. Five attempts went into it, the last one with the
whole old aim restored and eight CPU burners on a box already sitting at load 6.3;
every one was green. So the mechanism below is a *code-path* mechanism supported by
the recorded signature, by the step's own debug logs and by a measurement of
`Mob.hurt`'s window, not a captured reproduction. The session's second finding
arrived on its own: **step 6, the step just before 6b, failed the same way once**
while the suite was being re-verified, and its evidence is good enough to name the
mechanism exactly. It is recorded below and left unfixed, with the reason.

### Step 6b: what the loop was actually doing

The retry loop drained three windows per attempt — `pre` (a 0.25 s drain), `drawn`
(the full 19-packet draw) and `waited` (`wait_settled`) — and read them only to
print a debug line. The aim (`still`) was seeded from step 6's `settled` and
updated only if `wait_settled` returned a *new* sync (`fresh`). The two clocks this
test straddles make that fragile: the draw advances the **survival** clock (a
packet is a survival tick, `PLUSMC_SURVIVAL_CLOCK=packet`), while a mob's movement
and an arrow's flight are the **world** loop's work off the 50 ms clock in
`src/main.cpp`. A mob that walks while the firer draws and is then *standing still*
sends no further position sync at all, so `wait_settled` returns the seed, the aim
stays on the ghost, and the retry is seeded from the same place and fires at the
same ghost. One discarded window becomes one repeated miss, four times over —
which is exactly the recorded shape ("never landed" after all four retries).

The step's own debug logs, left in `build/` by the earlier attempt, say the same
thing from the other side:

```
build/dbg_r1.txt:   [dbg] seed=(-21.60,-6.81) pre=0 drawn=0 waited=0 drawn_last=[] aim=(-21.60,-6.81) newest=[] hit=True
build/dbg_r2.txt:   … (same shape)
build/dbg_r3.txt:   … (same shape)
build/dbg_fast1.txt:[dbg] seed=(-20.18,-9.50) pre=0 drawn=0 waited=0 drawn_last=[] aim=(-20.18,-9.50) newest=[] hit=True
```

`aim` equals `seed` in every run, and all three windows held **zero** syncs: the
mob did not move during the draw in any recorded run, so the stale-aim path never
fired there and the first attempt hit. Note that the seed itself differs between
logs (`-21.60,-6.81` and `-20.18,-9.50`) — step 6's zombie really does wander — so
the flake needs the one case the logs never caught: a draw window that is *not*
empty.

The second candidate mechanism was the target itself. 6b aimed at **step 6's
already-hit zombie**, and `Mob.hurt` can refuse a hit outright: a hit no larger
than `last_hurt` is dropped while `invulnerable_time > kMobInvulnerableThreshold`,
and that window counts down one per **world** tick, so how long it stays open is
the load's business. On this wire a refused hit and a miss are the same nothing.
The window was measured rather than guessed: weak (3-tick-draw) arrows at step 6's
zombie, first health word after **2.21 s** of wall time —
`[probe] [(2.21, [10.204000473022461])]`, the mob at health 10.204. So the window
clears well inside a full draw at this load, which makes the refusal an unlikely
sole cause but not an excluded one: a refused hit is invisible here.

### The fix — harness, `tests/projectile_wire_test.py` only

No product code was touched. Three things changed in step 6b, each aimed at one of
the two mechanisms, and one premise is now asserted on the wire:

1. **Its own mob.** 6b now `/mobs kill`s, `tp`s to the ring and summons a **fresh**
   zombie that no arrow has touched, so `Mob.hurt`'s window has nothing to refuse
   (mechanism two is removed by construction, not by timing). The premise is then
   *asserted*, not assumed: every health word the mob has sent — from the summon
   burst and from the settle window — must be `ZOMBIE_MAX_HEALTH` (20.0). A target
   that has already been hit fails with a message that says so and names the
   window, instead of failing as a mystery miss. The premise is re-asserted on every
   attempt.
2. **The windows are folded into the aim.** A new `newest_word(window, last)` folds
   every `CB_ENTITY_POSITION_SYNC` for the mob, in the order the server sent them,
   into the aim; the loop folds `pre`, `drawn` and `waited` before it re-aims, and
   on a miss folds the flight window too. The seed is kept (a mob that is standing
   still sends nothing, which is why `wait_settled` takes a `last`) but it is no
   longer the last word the loop listens to.
3. **A miss explains itself.** A new `miss(...)` renders what a failed attempt saw
   in the words of the things it waited on: the aim and the stand, the mob's own
   last four reports while the arrow flew, the arrow's own last four flight points
   (or "never moved (the world was not ticking)", which is the world clock's
   failure and not the mob's), removal, in-ground, the mob's health words and every
   damage event. The failure text is `the spectral arrow never landed on the
   zombie: …` followed by one line per attempt.

### What the red checks did and did not show

Three red checks were run against the new code, and **one of them never fired**:

- **The fold, neutralized** (all three `still = newest_word(...)` folds replaced by
  `still = still`), run with eight busy loops on a box at load 6.3: the test
  **passed**. The red check did **not** fire, so it does not demonstrate the fold's
  necessity. The reason is visible in the fix itself: the fresh, summoned zombie
  stands at its ring and does not drift between the settle and the shot, so in the
  current shape there is no stale word for the fold to correct. The fold is
  therefore a guard against the mechanism, not a demonstrated repair of it — and
  that is stated here rather than papered over. (Four earlier reproduction attempts
  — a clean step, the firer moved, the draw stretched to 120 packets — likewise all
  passed.)
- **A forced miss** (the aim's chest pushed six blocks along +x so all four attempts
  must miss): failed as designed, and the diagnostics named the cause without help
  — `[attempt 1] aimed at (-22.462, 80.000, -9.206) from (-22.462, 80.000, -7.706)
  in 10.4s; the mob reported [] while the arrow flew; arrow 10 flew [(232.85,
  -527.91, -71.5), (233.22, -532.3, -71.59), …]` for each of the four attempts. The
  arrow's own flight is the evidence that it went six blocks wide, which is the
  whole point of the message.
- **The health premise** (its expected value moved one point off 20.0): failed with
  `… may now refuse this one: health words [20.0]`, so the assertion is reading the
  real wire and not a constant it agrees with.

All three were restored; `grep -rn "RED CHECK" src/ tests/ tools/` is empty, as is
the same grep for `DIAG` and for `[dbg]`/`[probe]`. An earlier probe run also failed
step 9 (`the victim must be sent update_mob_effect`) — that was the probe's own
twelve extra arrows and elapsed time, and it is green with the probe gone (the
victim's step passes in every run since).

### Step 6 fails the same way, once — new, same class, left unfixed

Re-verifying the suite, **step 6** — not 6b — failed, once in nine runs of
`projectile_wire_test.py` today. It is the same defect class and the evidence is
unusually complete, because step 6's failure message prints the arrow's whole
flight:

```
[ 48.63s]   OK the zombie lands on (-22.000, 81.000, -8.000)
[ 50.59s]   OK it stopped at (-19.784, 81.000, -7.520); aiming yaw -83.50 pitch -6.45
[ 50.59s] -> /tp -24.0 80.0 -8.0 -83.5038298777434 -6.454293190367601
AssertionError: no minecraft:arrow damage event: []; the arrow flew [(-21.075, 81.888, -7.673),
  (-18.18, 82.203, -7.35), (-15.314, 82.464, -7.029), …]
```

The aim is not the problem: yaw -83.50°/pitch -6.45° from the eye at
`(-24, 81.52, -8)` is exactly the direction to the mob's reported chest
`(-19.784, 82, -7.52)`. The flight is not the problem either: interpolating between
the first two flight points puts the arrow at `x = -19.784` with `z ≈ -7.53`,
`y ≈ 82.03` — through the reported point, to within a centimetre in `z`. So the mob
must have left that point, and the reported `y = 81.000` says which way: 81 is the
summon's own *lift* height (the ring meets a block and `mob_place` lifts the mob),
not the ground it falls to — every passing run reports `y = 80.000` by the time it
settles. Aimed a block high at a mob that then dropped to the ground and kept
walking, the arrow skimmed about **0.08 blocks over its head** (the mob's box top
is 81.95 at `y = 80`; the arrow is at 82.03).

The step's own comment has claimed all along that the mob "walks at the firer …
and comes to rest inside its own attack reach" — and `MeleeAttackGoal`'s reach is
`(0.6 * 2)² + 0.6 = 2.04` in `perceived_distance_sqr`. At 4.27 blocks of horizontal
separation the mob had **not** come to rest in reach; it had paused for
`wait_settled`'s 0.45 s quiet window mid-approach. That premise has never been
checked, and `wait_settled`'s seeding (`last_seen = now` when a `last` is supplied)
is what lets a lull pass for a stop: a mob that is genuinely still and a mob that is
about to move again are the same silence.

**It is left unfixed on purpose, and the reason is the green signal itself.** The
remedy has to be one of two things — a stronger definition of "settled" (the mob's
own report inside its attack reach, and on the ground rather than the lift height),
or a bounded retry of the shot in 6b's shape — and the choice between them needs a
characterization this session does not have: one observation at ~1 in 9 runs, where
the discriminating condition (the mob's distance when the wait returned) is a
number I can read but not bound. Asserting the reach premise *alone* would be worse
than leaving it: a false premise does not guarantee a miss (a mob can pause and then
walk into the arrow), so an assertion would manufacture its own reds at a rate I
cannot measure. The evidence is written down here instead, with the exact premise to
assert and the exact metric (`perceived_distance_sqr <= 2.04`) so the next session
can act on a target rather than a symptom.

### The suite, and `mobs` flaking under load again

Re-verified in slices on the current build: **76/76 green** — 52 (236.7 s) + 10
(262.4 s) + 8 (281.3 s, `projectile-wire` 81.7 s in the slice, `tnt-wire` green) +
6 (225.3 s). One caveat, recorded rather than smoothed: the 71-76 slice failed
**`mobs`** on its first attempt and then passed on a re-run of the same slice
(106.1 s), alone (104.8 s), and 3/3 under the project's own harness
(`python3 tests/load_stability.py build --repeats 3 --filter '^mobs$'` — 104.6,
104.2, 104.4 s, 0 failures, 62 steps each, 9 step lines moving, which is the
wander's own numbers). The failing step is unknown: ctest's log had already been
overwritten by the single-test re-run by the time it was read, which is a lesson
about re-running a failed test before reading its log. `load_stability.py`'s own
docstring names `mobs` among the tests that flake under load, and `docs/PHASE3.md`
records the same test failing twice in a parallel run ("the zombie never finished
the player off"), retired once it moved onto the packet survival clock. So this is
the known load sensitivity, seen once more, not a regression from this work — but
it is a false red and it belongs on the debt list below.

### Standing summary after session #8 — what is left, classified

**There are no known-and-unfixed product defects.** All fourteen the campaign has
found are fixed, each with a wire or unit red check. No product code was touched
this session. What remains is capability this server never claimed, plus harness
debt — and the debt list now names a second aim defect, proven but unfixed.

**Unclaimed capabilities (gaps).** Product work by choice, not bug fixes:

- *The sprint's pace.* The `SPEED_MODIFIER_SPRINTING` (+30% on
  `minecraft:movement_speed`) that `LivingEntity.setSprinting` installs beside the
  flag is not modelled.
- *Bits with no writer anywhere here*: swimming (flag 4), fall flying (7), the
  offhand use (0x02) and the mace's spin (0x04).
- *Effect particles on other clients* (`DATA_EFFECT_PARTICLES`, index 10).
- *The arm-swing relay* (entity event 0/3), documented as "not yet".
- *Mobs and effects.* A mob holds and ages an `ActiveEffects`, but nothing reads a
  lasting instance on one, and no path but a spectral arrow can put one there; a
  lasting splash potion on a mob is dropped in `apply_potion_to_mob_locked`. The
  potion path is the other thread's in-flight work.
- *Cross-session commands*: `/damage`, `/kill`, `/effect`, `/give`, `/xp`,
  `/gamemode` and `/tp` all refuse another player explicitly, because a player's
  state lives on their own session.
- *The mob tick-health asymmetry*: still unreachable.
- *Sleeping, riding and vehicles, swimming, elytra*: not modelled at all.

**Harness debt.** The things that cost false reds, in the order they deserve:

- *Step 6's first aim* (`tests/projectile_wire_test.py`) — **new this session, and
  the one item here that is a proven defect rather than a suspicion**: one failure
  in nine runs, with the arrow's flight showing it flew exactly through the mob's
  reported position and the mob's reported `y` showing it was still at the
  summon's lift height. The premise to assert is that the mob has come to rest
  inside its attack reach (`perceived_distance_sqr <= 2.04`) and on the ground, and
  the choice between asserting it and retrying the shot (6b's shape) is the open
  decision.
- *Step 6b's first aim* — mechanism established, not reproduced; the aim now folds
  every window it drains and the target is a fresh mob at full health whose health
  words are checked, so a recurrence fails with its cause named. Mitigated, not
  proven fixed.
- *`mobs` under load* — seen once this session in the 71-76 slice, not reproduced
  in five subsequent runs including three under the load harness; the failing step
  was lost with ctest's log. Known load sensitivity, not a regression.
- *`join-churn`'s startup `ConnectionRefusedError`* under load: not seen in #7 or
  #8 (green in both slices).
- *`tnt-wire`'s "4.5 blocks away is not lethal"*: unsettled on purpose — both the
  test and `survival.cpp` are the other thread's in-flight files.
- *`PendingProjectileHit`'s coverage*: the queue and its application are
  session-local, so the two-client wire steps are the whole proof.

So the plain answer to "does anything provable remain": on session #7's list,
nothing provable remained and nothing was added there — the fourteen product
defects are still fixed. But this session *did* add one provable item, and it is a
harness defect rather than a product one: **step 6's aim can be taken at a mob that
has not settled, and it failed once in nine runs while this session was verifying
the suite.** It is proven, it is named, and it is not repaired — the repair needs a
characterization of "settled" that one observation at that rate cannot supply, and
the next session should take it as its lead.

The suite is 76/76 green on the final state (52 + 10 + 8 + 6), with
`grep -rn "RED CHECK|DIAG|DBG"` empty over `src/ tests/ tools/`. Nothing is
committed.

## Bugfix session #9 — after H

Session #8 left one proven defect on the board: **step 6's aim** in
`tests/projectile_wire_test.py` had failed once in nine runs, with the arrow's own
flight showing it had flown exactly through the position the mob reported while the
mob's reported `y` said it was still at the summon's lift height. The brief was to
characterize it first — its rate and the premise it assumes — and only then to
change anything. This session did that, and the first thing the measurement did was
demolish the premise the step had been written on.

### What was measured

A temporary probe (`tools/settle_probe.py`, deleted at the end of the session;
`build/src/plusmc`, the packet survival clock, mob spawning off) summons the same
zombie thirty times from the same ring and asks the two questions step 6 cannot ask
itself: where does the mob actually stop, and does it move again right after
`wait_settled` says it has?

- **The stop is not where the comment says.** The mob's resting place is anywhere
  from **0.9 to 4.4 blocks** from the firer, and `MeleeAttackGoal`'s own reach —
  `perceived_distance_sqr <= 2.04`, the number the step's comment has claimed all
  along ("comes to rest inside its own attack reach") — held in **7 of the 30**.
  The premise was not rarely true; it was usually false, and nothing checked it.
- **One answer in ten is not a stop.** 3 of the 30 summons moved again
  *immediately* after `wait_settled` returned, which is the same 1-in-10 the suite
  sees. One of those three came back from `wait_settled`'s own **6.0 s timeout**
  with the mob still in the air (`y = 81.849`, twelve further position packets as
  it fell) — a wait that gives up returns whatever it last saw, moving or not.
- The `y` in the recorded failure (81.000, where the passing runs rest at 80.000)
  is not a special case: a third of the stops are at that height.

### The remedy that measurement rejected

The obvious fix — wait for something stronger than "quiet for 0.45 s" — was built
and measured, and it is **worse**. A `wait_stopped` that wants `confirms`
consecutive quiet windows at the *same* coordinate:

- 7 of 20 answers followed by movement, against **4 of 20** for the plain
  `wait_settled` on the same alternating rounds, and
- **one give-up in twenty** (12.8 s of summons without the mob ever holding one
  position twice), which the old wait would have answered. That is not a fix; it is
  a rarer, louder failure — exactly the shape the brief warns against.

It was removed rather than adopted (`wait_stopped` survives only in the comment
that records the rejection). A longer wait does not help because the thing being
waited for is not reliably there.

### The mechanism that was found instead: the aim was stale by construction

Two stalenesses sit between the position the aim is computed from and the packet
that fires the arrow, and both are the test's own doing:

1. `wait_settled`'s answer is `quiet` (0.45 s) old the instant it is returned —
   that is what "no movement for 0.45 s" means; and
2. step 6 aimed with **`h.command("tp …")`, which drains for its 1.2 s timeout
   after sending**, before `release_use_item`. `wire_client.drain` waits its whole
   window out even when the server has already said everything it is going to say.

That is ~1.65 s — about 2.3 blocks of a walking zombie — against a 0.6-wide box.
Session #8 had already fixed exactly this in step **6b** (its own comment: "the aim
and the release go out back to back with nothing collected between them"); step 6
was never given the same treatment.

**The honest bound on what that explains.** A thirty-shot A/B at the same setup
fired the step-6 shot both ways — 1.2 s of drain between the aim and the release,
and the two packets back to back — and got **15/15 hits in both**. So the drain is a
real staleness *weakness*, provable by reading the code and by the wall time it
costs, but it did not produce a miss in the probe's thirty worlds; the observed
1-in-9 failure is the **mob**, not the sequencing. The probe could not manufacture
the failure at all, so no finer characterization was available at this session's
resolution.

### The fix (harness, `tests/projectile_wire_test.py` only)

No product code was touched. Three things:

- **The aim is taken from the mob's newest word.** `newest_word(window, last, eid)`
  moved up to module scope (step 6b had it as a closure; its four call sites now
  pass the entity id) and step 6 folds a 0.25 s window into the wait's answer
  before computing the rotation: a mob still walking answers with a fresher word,
  and a stopped mob says nothing, so the wait's word stands and the common path is
  unchanged.
- **The aim and the release go out back to back** — `send_chat_command` and
  `release_use_item` with nothing collected between them — and the premise is
  asserted at that line (`stale_by < 0.5`), so a drain creeping back in fails at
  its own line instead of becoming a mystery miss thirty seconds later.
- **A miss names its cause.** The failing assertion now prints the aim, the stand,
  the arrow's flight *and* the mob's own last four reports, and says which of the
  two it is: "the mob left the aim after the shot, so the mob and not the arrow is
  what moved" versus "the mob was still where it was aimed, so the arrow is what to
  look at, not the mob" — a harness flake and a product defect, told apart in the
  failure text.

The measurement lives in the step's own comment now (the 7-of-30 reach result, the
3-of-30 resumption, the rejected `wait_stopped`), so the next reader does not have
to re-derive it, and the old claim that the mob "comes to rest inside its own
attack reach" is gone.

### Red checks

- **The back-to-back premise is real and fires deterministically.** With
  `h.command("tp …")` put back between the aim and the release: `AssertionError:
  the aim and the release must go out back to back: 1.22s of drain between them is
  most of a block of a walking mob`. Restored.
- **The miss diagnostic fires and names the right cause.** Aimed six blocks to the
  side (perpendicular to the flight), the test failed with the full message ending
  "… while it flew — the mob left the aim after the shot, so the mob and not the
  arrow is what moved". Worth recording: the first attempt at this red check
  shifted the aim *along* the flight direction and the test **passed** — at four
  blocks of range a six-block offset along the aim is a four-degree turn. A red
  check can be too weak to be a red check, and the log is where that showed.
- **The fold itself has no deterministic red check**, and that is stated rather
  than implied: it does anything only when the mob moves inside the window it
  drains, which is the flake, and the thirty-shot A/B saw no miss for it to matter
  to.

### A second flake, found while verifying — step 9's victim effect

Re-running the test for confidence, step 9 failed on the first run with `the victim
must be sent update_mob_effect: ['0x23', '0x8', '0x8', …]` — **the same failure
session #8 saw in its probe run and attributed to the probe. That attribution was
wrong**: it reappears with no probe in the world, so it is its own flake. It is the
same class as everything else in this session — a wait on the wrong clock — and
this one was nailed down by a red check rather than by argument:

- The victim's effect does **not** ride the victim's own packets. A red check that
  stopped feeding the victim its own ticks while waiting still saw the packet
  arrive, so the effect is the victim's session applying the queued hit on the
  **world** clock. (Session #8's "the queue and its application are session-local"
  is true of the queue, not of the send.)
- The step then read the victim's stream for a fixed **0.8 s** (`drain(other,
  0.8)`) — a duration, not a wait, which is exactly what `advance_until`'s own
  docstring in this file warns about. Under load it came back with the victim's own
  position packets and nothing else.

**The fix**: read the victim's stream until the effect arrives, bounded. It returns
as soon as the packet lands — usually inside the first 0.3 s, so it is *faster* than
the fixed read on the common path — and still fails loudly if it never does.
**Red check**: with both reads set to zero (`drain(other, 0.0)`, a wait that reads
nothing) the assertion fires deterministically with `update_mob_effect: []`;
restored. Four consecutive full runs are green since.

### The dropped-answer hunt

**Not reached this session.** The time went into the step-6 characterization
(thirty summons, thirty shots, and the measured rejection of the obvious remedy),
the step-9 flake, and the suite. The hunt on state the server already models and
already publishes is carried forward unchanged rather than half-done; the standing
summary below is the list to pick from.

### Standing summary after session #9 — what is left, classified

**There are no known-and-unfixed product defects.** All fourteen the campaign has
found remain fixed, each with a wire or unit red check. Two harness defects were
fixed this session, and neither of them by waiting longer: the aim's staleness was
cut at the source, and the victim-effect wait was changed from a duration to a
wait.

**Unclaimed capabilities (gaps).** Product work by choice, not bug fixes:

- *The sprint's pace* — the `SPEED_MODIFIER_SPRINTING` (+30% on
  `minecraft:movement_speed`) that `LivingEntity.setSprinting` installs beside the
  flag is not modelled.
- *Bits with no writer anywhere here*: swimming (flag 4), fall flying (7), the
  offhand use (0x02) and the mace's spin (0x04).
- *Effect particles on other clients* (`DATA_EFFECT_PARTICLES`, index 10).
- *The arm-swing relay* (entity event 0/3), documented as "not yet".
- *Mobs and lasting effects.* A mob holds and ages an `ActiveEffects` but nothing
  reads a lasting instance on one, and no path but a spectral arrow can put one
  there; a lasting splash potion on a mob is dropped in
  `apply_potion_to_mob_locked` (the other thread's potion path).
- *Cross-session commands*: `/damage`, `/kill`, `/effect`, `/give`, `/xp`,
  `/gamemode` and `/tp` all refuse another player explicitly.
- *The mob tick-health asymmetry*: still unreachable.
- *Sleeping, riding and vehicles, swimming, elytra*: not modelled at all.

**Harness debt.** The things that cost false reds:

- *Step 6's aim* — characterized and hardened: a fresher word, a back-to-back
  aim/release with the premise asserted, and a failure that names its cause. What
  remains is the mob itself: thirty probe shots could not reproduce the failure, so
  the residual rate is unmeasured — unknown, not proven gone.
- *Step 9's victim effect* — fixed (a bounded wait on the world clock) with a
  deterministic red check; worth watching under load, where it was seen twice.
- *Step 6b's first aim* — unchanged since session #8: folds every window it drains,
  aims at a fresh unhurt mob, and checks the health premise. Mechanism established,
  never reproduced.
- *`mobs` under load* — seen once in session #8's 71-76 slice and 3/3 under the
  load harness; the failing step was lost with ctest's log.
- *`join-churn`'s startup `ConnectionRefusedError`* — not seen in #7, #8 or #9.
- *`tnt-wire`'s "4.5 blocks away is not lethal"* — unsettled on purpose; both the
  test and `survival.cpp` are the other thread's in-flight files.
- *`PendingProjectileHit`'s coverage* — the queue and its application are
  session-local, so the two-client wire steps are the whole proof.

So the plain answer to whether anything provable remains: **no product defect is
known and unfixed** — the fourteen are still fixed and nothing new was found in the
product this session. On the harness side, the one item that is *proven* rather than
suspected is step 6's aim, and it is now hardened with its residual rate honestly
unknown (the failure was never reproduced in thirty probe shots); the rest are the
named items above, and the dropped-answer hunt this session was meant to resume was
not reached.

The suite is **76/76 green** on the final state (52 at 239.3 s, 10 at 262.7 s, 8 at
288.1 s with `projectile-wire` at 84.9 s, 6 at 223.9 s), with
`grep -rn "RED CHECK|DIAG|DBG"` empty over `src/ tests/ tools/`, and the temporary
probe deleted. Nothing is committed.

## Bugfix session #10 — after H

Session #9 said plainly which half of its brief it had not reached, and this
session took it: the **dropped-answer hunt** — the class session #6 named, "a
mechanism already exists, one of its answers is on the wire, and the other is
silently dropped", with each candidate grounded in the 26.2 decomp *before*
anything was touched. **Six candidates were examined and one proved out**, and the
one that did is the most visible thing a client draws about another player.

### The rule that was applied

A candidate is *work* only if the server already models the state and already
publishes a sibling of the missing answer, so that what is missing is a
half-finished mechanism rather than a capability nobody claimed. Everything else —
movement pacing, elytra, a cross-session command queue, splash potions on mobs,
effect particles — is a gap, named and left. Each candidate below is recorded with
what the decomp said and why it was fixed or left, so the count is checkable
rather than asserted.

### Defect 15 — the item in a player's hand was published to nobody (product)

The equipment mechanism is here and it works: `make_set_equipment`
(`src/server/entity_packets.h`) has the 776 byte layout pinned by a unit test,
`diff_equipment` diffs against a mirror exactly like `ServerEntity` does, and
`health_test.py` step 2 already proves the *armour* half on the wire. What it
diffed was `sent_armor` — the four armour slots — and nothing else, so the two
slots every other client draws a player's *hand* from were never sent. The
constants for them were already written down and had no writer: `grep
"kEquipmentMainHand"` found the definition in `entity_packets.h` and nothing else
in the tree.

**The decomp.** `LivingEntity.detectEquipmentUpdates()` (`LivingEntity.java:2754`,
called every tick from 2628) walks `EquipmentSlot.VALUES` — **mainhand, offhand,
feet, legs, chest, head** — through `collectEquipmentChanges`, and
`handleEquipmentChanges` (2815-2825) sends the changed entries to the tracking
players as one `ClientboundSetEquipmentPacket`:
`sendToTrackingPlayers(this, new ClientboundSetEquipmentPacket(this.getId(),
itemsToSend))`. Nothing in that path is armour-specific. And
`ServerEntity.sendPairingData` (261-285) sends the same set to a *new* tracker,
skipping only the empty slots. The item a player holds is carried by that packet
and by nothing else: it is not in synched data (`Avatar.DATA_PLAYER_MAIN_HAND`,
index 15, is which *arm* is the main one, which is why the player entity-data
builder stops at 16). A hotbar switch is exactly a main-hand change, so on this
server it was invisible to everyone but the player who made it.

**The fix**, in `src/server/session.cpp`, is three edits and one push:

- `PlayState` gains `sent_mainhand` and `sent_offhand`, the same kind of mirror
  `sent_armor` is.
- `diff_equipment` now builds its entries in `EquipmentSlot.VALUES` order —
  mainhand, offhand, then the four armour slots — through one `diff` lambda, so the
  hands and the armour are one diff against one set of mirrors instead of two
  mechanisms.
- `publish_equipment_change` (the guard every item-moving path already calls) now asks
  the same question of the hands, and sends the attribute push only when the
  *armour* moved — a hand carries no attribute modifiers.
- `handle_set_carried_item` calls `publish_equipment_change` directly, because a hotbar
  switch moves no inventory and so fires no container path; in vanilla that is the
  tick whose `detectEquipmentUpdates` finds the main hand changed.

One function change also fixes the *pairing* direction it already handled: the
join path publishes a fresh diff with zeroed mirrors, so a joining player's
non-empty hands now go out with the armour (vanilla's pairing skips empty slots,
and an empty hand against an empty mirror is correctly not an entry).

**Verified on the real wire** (`tests/health_test.py`, new step 2b, two clients):
`/give HealthBot minecraft:cooked_beef 1` lands in hotbar 0 (menu slot 36, item
1140) and `/give HealthBot minecraft:diamond_chestplate 1` in hotbar 1 (menu slot
37, item 999); the bot then sends `set_carried_item` (0x35) with slot 1, which
moves the inventory not at all — and the **other** client's stream carries
`set_equipment` with the entity id of the bot and `(0, (999, 1))`: main hand,
diamond chestplate. The step's own log line is `OK the other player sees the held
item: (0, (999, 1))`.

**Red checks**, one per load-bearing changed line, each restored afterwards:

- With `publish_equipment_change(st)` removed from the carried-item handler, step 2b
  fails with `AssertionError: switching the held slot must tell the other player:
  []` — the viewer's stream is empty because nothing else can say it.
- With only the `diff(kEquipmentMainHand, ...)` line removed (the push still in
  place), the same assertion fails the same way, which is the proof that the
  main-hand line — not something incidental to the push — is what carries it.

A test-side detail worth recording, because it is a property of that file rather
than of this fix: the first run of step 2b **passed** and then broke step 7
(`after eating: []`). The eating steps use whatever is in the held slot without
selecting one, so a slot left on hotbar 1 had them "use" the chestplate. The step
now selects hotbar 0 again before it ends, and the file's assumption is written
down in the step's own comment.

### Candidates examined and left (five)

1. **The hurt animation on other players' screens.** Left: correct as it stands,
   and the decomp says the split is vanilla's own — `ServerPlayer.indicateDamage`
   (`ServerPlayer.java:2042-2045`) sends `ClientboundHurtAnimationPacket` to
   `this.connection` and nowhere else. The onlooker's flinch rides the damage
   event, which this server already broadcasts to everyone (session #7 recorded
   the same conclusion).
2. **A game-mode change on other clients.** Left: already published. `apply_gamemode`
   (`session.cpp:7299`) sends the GameEvent and the Abilities to the actor and the
   same `PlayerInfoUpdate` (action bit 0x04) to the actor *and* every other client,
   which is what `ServerPlayer.setGameMode` plus the player list does.
3. **Equipment pairing for a client that joins later (existing players' hands and
   armour to the newcomer).** Left as a *gap*, not a half-finished answer: vanilla's
   `ServerEntity.sendPairingData` (261-285) sends each tracked entity's equipment to
   the new tracker, and this server has no per-tracker pairing for equipment — the
   registry's `Player` entry carries `shared_flags` and `use_flags` mirrors but
   nothing for equipment, which is why the join burst can carry those two bytes and
   not these. Sending them is the same *kind* of change the flags bytes got in
   sessions #6 and #7 (a mirror on the registry entry), but it is a mechanism
   addition rather than a line in one that exists, and it is larger than this
   session's window; named with its shape.
4. **A player's health word (`DATA_HEALTH_ID`, index 9) to other clients.** Left as
   a *candidate*, with the grounding recorded because the reasoning is sound: a
   synched value goes to every client tracking the entity, `LivingEntity.getHealth()`
   is what `isDeadOrDying()` (`LivingEntity.java:1137`) is built on, and this server
   publishes the health word for **mobs** to everyone (`make_mob_health`, eight call
   sites, all of them broadcasts) while for a **player** it sends only the owner's
   `set_health` bar (health + food + saturation, `maybe_send_health`) — so a
   player's health word never leaves the server. It was not fixed because the rule
   is to ground a candidate before touching it and the decomp tree here is the
   server jar: there is no `net/minecraft/client` package, so the read that would
   make the absence *visible* could not be checked in this session, and a broadcast
   added on an ungrounded consequence is exactly the kind of change this campaign
   has been refusing. The shape is written down (a fourth mirror plus the
   join-burst entry, as session #7 did for the item-use byte) for whoever can ground
   the client side.
5. **`take_item_entity` on item pickups.** Left: not a dropped answer here. The one
   constructor in this server is the *experience orb* path
   (`session.cpp:1639`), and it is already sent to **every** player in the
   fan-out loop next to the sync and the despawn — the onlooker sees the orb fly to
   the collector. No `ClientboundTakeItemEntityPacket` construction exists in the
   decomp's `ItemEntity` or `LivingEntity` paths this session could find, so there is
   no sibling answer being withheld.

   **Closed later** by the Phase 4 follow-up below. The sibling is there: the
   touch ends in `player.take(this, orgCount)`, and `LivingEntity.take`
   (`LivingEntity.java:3101-3103`) broadcasts `ClientboundTakeItemEntityPacket`
   to the entity's tracking players, while `ServerPlayer.take`
   (`ServerPlayer.java:1163-1166`) adds `containerMenu.broadcastChanges()` — the
   take packet and the menu resync together. The session never sent it because
   it had no live `ItemEntity` to touch.

### Standing summary after session #10 — what is left, classified

**There are no known-and-unfixed product defects.** Fifteen have been found and
fixed across the campaign (this session's is the fifteenth), each with a wire or
unit red check. One candidate — the player's health word — is a *recorded
candidate*, not a fixed defect and not a refuted one: its grounding is in this file
with the reason it was left.

**Unclaimed capabilities (gaps).** Product work by choice, not bug fixes:

- *Equipment pairing for a joining client* — **narrowed to this**: a newcomer is
  told what every existing player is wearing and holding only when it next changes,
  because the registry has no equipment mirror. (Newly named this session; the
  *change* path is now complete.)
- *The sprint's pace* (the `SPEED_MODIFIER_SPRINTING` modifier), *bits with no
  writer here* (swimming 4, fall flying 7, offhand use 0x02, the mace's spin 0x04),
  *effect particles on other clients* (`DATA_EFFECT_PARTICLES`, index 10), *the
  arm-swing relay* (entity event 0/3, "not yet"), *mobs and lasting effects* (the
  potion path is the other thread's), *cross-session commands* (`/damage`, `/kill`,
  `/effect`, `/give`, `/xp`, `/gamemode`, `/tp` all refuse another player), *the mob
  tick-health asymmetry* (unreachable), and *sleeping, riding and vehicles,
  swimming, elytra* (not modelled at all).

**Harness debt.** Unchanged this session; listed so it stays visible:

- *Step 6's aim* (`tests/projectile_wire_test.py`) — hardened in session #9 (a
  fresher word, a back-to-back aim/release with the premise asserted, a failure that
  names its cause); its residual rate is unmeasured, since thirty probe shots could
  not reproduce the failure.
- *Step 6b's first aim* — mechanism established, never reproduced.
- *Step 9's victim effect* — fixed in session #9 (a bounded wait on the world clock)
  with a deterministic red check; seen twice under load.
- *`mobs` under load* — seen once, 3/3 under the load harness.
- *`join-churn`'s startup `ConnectionRefusedError`* — not seen in #7, #8, #9 or #10.
- *`tnt-wire`'s "4.5 blocks away is not lethal"* — unsettled on purpose, the other
  thread's files.
- *`PendingProjectileHit`'s coverage* — session-local, so the two-client wire steps
  are the whole proof.

So the plain answer to whether anything provable remains: **no product defect is
known and unfixed**, and the hunt found one more and closed it. What remains
provable-but-unclosed is exactly one thing, and it is named with its grounding
rather than guessed at — **a player's health word is never sent to another client**
(`DATA_HEALTH_ID`, index 9, published for mobs and not for players; candidate 4
above) — plus the harness items that were already on the list before this session.

The suite is **76/76 green** on the final state (52 at 237.6 s, 10 at 265.5 s, 14 at
509.8 s), with `grep -rn "RED CHECK" src/ tests/ tools/` empty. Nothing is
committed.


## Bugfix session #11 — after H

Session #10 left exactly one item recorded as *provable but unclosed*: **a
player's health word reaching only its owner, while mobs already publish that
same word to every client**. This session took it as its lead, grounded it in the
decomp, and closed it — and the scan that followed found a *second* answer of the
same class, absorbed away in plain sight: the **absorption word**, which moves
that player's damage arithmetic and reaches no client at all. Both are product
defects, both are fixed, and each has red checks against the exact lines that
carry it.

### The grounding: vanilla's own server sends the word

Session #10 withheld this fix because the decomp tree has no
`net/minecraft/client`. That was the wrong ground truth to need, and the brief
for this session said so: a synched value is broadcast by the *server's* entity
tracking, not by a client class. The server jar's own machinery is decisive, and
it has no player-shaped hole in it:

- **The health item is a synched value, players included.** `LivingEntity`
  declares `DATA_HEALTH_ID` (`LivingEntity.java:222`), defines it with the
  default `1.0f` in `defineSynchedData` (`:364`), and both
  `getHealth()` and `setHealth` are that item and nothing else (`:1128-1134` —
  there is no separate health field to fall out of sync with). The constructor
  writes it (`:325`, `setHealth(getMaxHealth())`), so it is dirty before the
  first tick, which is why the word goes out at spawn rather than waiting for a
  change. `Player.defineSynchedData` calls `super` and never removes it
  (`Player.java:223-229`).
- **The tracker flush is one method for every entity.**
  `ServerEntity.sendDirtyEntityData` (`ServerEntity.java:317-327`) packs
  `packDirty()` and sends `ClientboundSetEntityDataPacket` through
  `sendToTrackingPlayersAndSelf`; `sendPairingData` (`:261-285`) sends the
  non-default values (`trackedDataValues`, captured at `:99`) to a new tracker.
  Nothing in either path asks what kind of entity it is.
- **`AndSelf` really does mean self.** `ChunkMap.TrackedEntity
  .sendToTrackingPlayersAndSelf` (`ChunkMap.java:1274-1281`) sends to `seenBy`
  and then, for a `ServerPlayer`, to that player's own connection.
- **The owner-only bar is a second, additional packet.** `ServerPlayer.doTick`
  (`ServerPlayer.java:722-724`) sends `ClientboundSetHealthPacket` — health,
  food, saturation — to `this.connection` alone, behind the
  `lastSentHealth`/`lastSentFood`/`lastFoodSaturationZero` guard.
- **Entries ascend.** `SynchedEntityData.itemsById` is an array indexed by
  accessor id (`SynchedEntityData.java:36`), so `packDirty`/`getNonDefaultValues`
  walk it in id order.

So vanilla sends a player's health to the players tracking them **and** to the
player's own client, exactly as for a mob, and the owner-only bar is something it
sends *besides* that. On this server the mob half was already there (nine
`make_mob_health` call sites, all of them broadcasts); the player half was not a
single writer.

### Defect 16 — a player's health word was published to nobody (product)

What was missing is not a mechanism but one arm of one: this server already
models the number (`PlayState::survival.health`, the state every damage, food,
effect and respawn path writes) and already publishes the owner's copy of it
(`maybe_send_health` → `set_health`, on the exact guard vanilla's `doTick`
uses). Every other client heard nothing, ever.

**The fix**, in `src/server/session.cpp` and `src/server/entity_packets.h`:

- The registry's `Player` entry gains `float health` — the same kind of mirror
  `shared_flags` and `use_flags` are, kept in step by its one writer and read by
  the join burst. It starts at the full bar a fresh session has, which is also
  the number that session's first `set_health` carries.
- `PlayState` gains `float health_word_sent`: the diff's other half, one number
  sent on a change, exactly like the two flag bytes.
- `make_player_entity_data(p, viewer)` now writes its entries **in index order**
  (0, 8, 9, 16 — vanilla's own order) and carries the health word (index 9,
  FLOAT) for a `viewer` when `p.health != 1.0f`; that is the pairing send for a
  newcomer and for the clients already in the world when someone arrives. The
  player's *own* burst leaves it out: its copy is `set_health`, and index 9 as
  well would be a second writer of one number on one stream. `join_test.py`
  asserts both halves of that (B's view of A carries the word; A's own burst,
  and B's own, do not).
- `publish_player_health(st)` performs the diff, then sends one `set_entity_data`
  to every *other* player and moves the registry copy with it. It is called from
  `maybe_send_health` — every path that can move health already passes through
  the bar's call sites, so the bar's own breadth is the proof of coverage rather
  than a second list of places to remember. At join,
  `st.health_word_sent = st.survival.health` starts the diff level with the
  pairing burst, so a fresh join sends the number once.
- `make_mob_health` is renamed **`make_health_word`** (nine call sites, plus
  `tests/mob_test.cpp` and one comment in `tests/projectile_wire_test.py`): the
  builder is now the living entity's, and its name should not lie about its
  callers.

**Verified on the real wire.**

- `tests/health_test.py` (two clients) gained `float_words` / `health_words`
  (every FLOAT `set_entity_data` for an entity at a given index, in order) and
  three assertions: the arriving player's word reaches the client already there
  (`words == [20.0]`, the spawn packet naming the entity); the owner's own
  stream carries **no** word for itself (`[]`); and the watcher's copy moves with
  a hit (`[14.0]` after `/damage HealthBot 6 player_attack`).
- `tests/health_test.py`'s step 8 (hunger: food 20 → 18, health at the full bar)
  asserts the watcher's window carries **no** word: the diff, not a timer.
- `tests/join_test.py` (two clients) models the FLOAT serializer in its Set
  Entity Data decoder and now asserts B's view of A exactly:
  `[(s_eid, {9: (3, 20.0), 16: (0, 0x7F)})]` — the newcomer's pairing half, which
  `health_test`'s `Bot.join` consumes inside its own join burst and so cannot
  assert. A's own burst is asserted to stay `{16: (0, 0x7F)}`.

**Red checks**, each against one changed line and each restored afterwards:

- **R1** — `publish_player_health(st)` removed from `maybe_send_health`: the
  watcher's assertion fails, `the watcher must be sent the player's new health:
  []`.
- **R2** — the index-9 entry removed from `make_player_entity_data`: two tests
  fail, `health_test`'s `the arriving player's health word must reach the clients
  already here: []` and `join_test`'s `[(1, {16: (0, 127)})]` (no word for the
  newcomer). The pairing arm and the change arm are one mechanism, and this is
  the check that says so.
- **R3** — the diff guard removed: fired at the *first* duplicate rather than at
  the step-8 assertion, `[20.0, 20.0]` on the pairing assertion (the join's own
  `maybe_send_health` resending what the burst had just carried). Because that
  masked the later one, **R3b** re-ran the same removal with the test's pairing
  assertion temporarily tolerating a duplicate — and the food-only assertion then
  failed with `[20.0, 20.0, 20.0]`. Both halves of the guard are therefore
  demonstrated; the note is recorded because the first run did *not* demonstrate
  the second half on its own.

### Defect 17 — absorption, found by the scan that followed (product)

The dropped-answer class is "state the server already models *and* already
publishes a sibling for". Looking at the accessor list next to the one just
fixed turned up the sibling's neighbour: `Player.DATA_PLAYER_ABSORPTION_ID` is
declared at `Player.java:154`, defined with the default `0.0f` at `:225`, and
written and read through synched data by `setAbsorptionAmount`/`getAbsorptionAmount`
(`:1591`, `:1596`). It is index **17** — Entity 0..7, LivingEntity 8..14 (health
at 9), Avatar's main-hand arm 15 and skin-layer mask 16, then Player's own first
accessor.

This server models absorption end to end: the Absorption effect's `kAbsorb`
event raises it, clamped to the same effect's `MAX_ABSORPTION` modifier
(`session.cpp`'s effect sink), a hit spends it inside `apply_damage`
(`world/survival.cpp:194`), *and* the ceiling dropping when the effect expires
clamps it down. `consume_test.py` asserts the damage floor it creates ("4
absorption must eat 4 damage") and `weather_test.py` uses it to survive soul
fire. What no client ever heard was the number.

**Proven absent on the wire before anything was touched** (a temporary probe in
`tests/health_test.py`, removed afterwards): `/effect give HealthBot absorption
100 0` produced the server's own `HealthBot effect minecraft:absorption 2000t
amp 0`, and **no `set_entity_data` at all** arrived on either the owner's stream
or the watcher's (`PROBE bot 0x63: []`, `PROBE viewer 0x63: []`). The same run's
step 3 then failed — `the chestplate turned 10 into 8.4; landed 4.4` — because
the four absorption points ate four damage: the state was moving, the arithmetic
ever was, and the client was told nothing.

**The fix**: `make_absorption_word(eid, value)` (index 17, FLOAT) beside
`make_health_word`; `PlayState::absorption_word_sent` as its diff;
`publish_player_absorption(st)` sending one packet to **every** player — the
entity's own client included, because `set_health` cannot carry this number and
the yellow hearts are drawn from it alone — hooked in two places:
`maybe_send_health` (where the number falls: a hit spends it, the effect expiring
lowers its ceiling) and the end of the effect sink (where it is granted, which
`/effect give` reaches without moving health at all).

**Verified on the real wire** (`tests/health_test.py`, step 10):
`/effect give HealthBot absorption 100 0` → both the owner's and the watcher's
streams carry `[4.0]`; `/damage HealthBot 6 player_attack` → the bar takes the
remaining 2 (`18.0`) and the word follows the hearts down to `[0.0]`.

**Red checks**, each restored afterwards:

- **R4** — the grant site removed from the effect sink: `the owner's own
  absorption must reach its client: []`.
- **R5** — the spend site removed from `maybe_send_health`: `spending the hearts
  must move the word: []`.
- **R6** — the diff guard removed: `a food-only change must not move the
  absorption word either: [0.0, 0.0, … ]` — **thirty-seven** copies of an
  unchanged number in one hunger window, which is what a missing diff costs on a
  busy stream.

**Harness changes**: `tests/weather_test.py`'s `read_shared_flags` gained a FLOAT
arm (it skips rather than records) because that test grants itself Absorption to
survive soul fire and its model's own stream now carries the word;
`tests/health_test.py` gained `float_words`/`absorption_words` and step 10.

### Candidates examined and left

1. **The player's *own* health word** (index 9 sent to the player themselves).
   Left by design: vanilla's `sendToTrackingPlayersAndSelf` does include self,
   but this server's owner copy is `set_health` (vanilla's own owner-only packet,
   carrying the same number), and a second writer of one value on one stream is
   how the two drift. `join_test.py` asserts the omission, so a future session
   that changes its mind will hear about it.
2. **A tab-list health/absorption display.** Refuted: `ServerPlayer.java:728`,
   which reads `getHealth() + getAbsorptionAmount()`, feeds a *scoreboard*
   criteria update (`ObjectiveCriteria.HEALTH`) and constructs no packet. There
   is no tab health action in the decomp to send and none in this server's
   `PlayerInfoUpdate` to fill.
3. **The pairing half of the absorption word** (an existing player's absorption
   to a client that joins later). Left as a *narrow gap* with its shape: one
   registry mirror (`Player::absorption`, exactly what Defect 16 added for
   health) plus one entry in `make_player_entity_data` would carry it. It is not
   written because it cannot be red-checked here: `health_test`'s `Bot.join`
   consumes the joining client's burst, and `join_test`'s two clients both join
   before any effect exists. An unredchecked line is what this campaign has been
   refusing; the newcomer's copy catches up on the next change.
4. **Mob absorption.** Refuted as unreachable: `world/mob.cpp:871` passes
   `absorption = 0.0f` for every mob and nothing raises it (the Absorption
   effect's path here is the player one), so there is no value to publish. If a
   future session gives mobs effects, index 17 is the same word for them.
5. **Equipment pairing for a joining client** (session #10's gap). Unchanged and
   still a gap — but this session added, twice, exactly the registry-mirror
   pattern that gap needs.

### The suite

Before the absorption work, the ten wire tests most exposed to the join-burst
change (`join`, `join-online`, `world-join`, `spawn-wire`, `join-churn`,
`recipe-book-join`, `health`, `effects`, `fire-wire`, `weather-wire`) were run as
their own batch: **10/10 in 221.94 s**. The final state is **76/76 green** in the
usual slices (40 at 10.11 s, 12 at 238.97 s, 10 at 276.63 s, 8 at 279.38 s, 6 at
222.38 s), with `grep -rn "RED CHECK" src/ tests/ tools/` empty. One flake was
seen: **`join-online` (#45) failed once inside the 41–52 slice**, then passed
alone in 0.77 s and in the slice's re-run (12/12) — that test spawns a fake
Yggdrasil HTTP server and runs RSA/AES, and the failed run's detail was lost when
the re-run overwrote the log, so this is recorded as a flake rather than
diagnosed. Nothing is committed.

### Standing summary after session #11 — what is left, classified

**There are no known-and-unfixed product defects.** Seventeen have been found and
fixed across the campaign (this session's are the sixteenth and seventeenth,
both of them dropped answers), each with a wire proof and a red check against
the exact line that carries it. The one item session #10 left as *provable but
unclosed* — the player's health word — is closed, and the class it belonged to
turned up its neighbour (absorption) on the way past, which is also closed.

**Provable but unclosed: one, narrow, and named.** The absorption word's pairing
half (candidate 3 above): an existing player's absorption never reaches a client
that joins while it is up, until the number next changes. Its shape is a
registry mirror plus one entry in the join burst; the blocker is that no test in
this tree can see a late-join client's synched-data burst, so the line would be
unredchecked.

**Unclaimed capabilities (gaps).** Product work by choice, not bug fixes:

- *Equipment pairing for a joining client* — unchanged: a newcomer is told what
  every existing player is wearing and holding only when it next changes.
- *The sprint's pace*, *bits with no writer here* (swimming 4, fall flying 7,
  offhand use 0x02, the mace's spin 0x04), *effect particles on other clients*
  (`DATA_EFFECT_PARTICLES`, index 10), *the arm-swing relay* (entity event 0/3),
  *mobs and lasting effects*, *cross-session commands*, *the mob tick-health
  asymmetry* (unreachable), and *sleeping, riding and vehicles, swimming,
  elytra* (not modelled at all).

**Harness debt.** Unchanged except for the last line:

- *Step 6's aim* (`tests/projectile_wire_test.py`) — residual rate unmeasured.
- *Step 6b's first aim* — mechanism established, never reproduced.
- *Step 9's victim effect* — fixed in session #9, deterministic red check.
- *`mobs` under load* — seen once, 3/3 under the load harness.
- *`join-churn`'s startup `ConnectionRefusedError`* — not seen since #7.
- *`tnt-wire`'s "4.5 blocks away is not lethal"* — unsettled on purpose, the
  other thread's file.
- *`PendingProjectileHit`'s coverage* — the two-client wire steps are the whole
  proof.
- *`join-online` in a busy slice* — new this session: failed once inside 41–52,
  passed alone and in the re-run; a fake-Yggdrasil RSA/AES test whose failure
  detail was overwritten by the re-run.

So the plain answer to whether anything provable remains: **no product defect is
known and unfixed**, and the dropped-answer class that has produced three of the
last four fixes now has nothing left in it that this tree can prove — one narrow
pairing gap excepted, named above with its shape and its blocker.


## Bugfix session #12 — after H

Session #11 left one item standing as *provable but unclosed*: **the absorption
word's pairing half** — a player who already carries absorption is not described
with it to a client that arrives later. This session was scoped to that and
nothing else: one registry mirror, one entry in the join burst, one red check
each, suite green, no new hunts. It is closed, and closing it required correcting
what #11 said the blocker was.

### The blocker was not the harness — it was the state of the fixture

#11 recorded: "no test in this tree can see a late-join client's synched-data
burst, so the line would be unredchecked." Half of that is wrong, and the record
should say so. `tests/join_test.py` sees exactly such a burst: its `settle_play`
collects every Set Entity Data packet a *joining* client receives about every
other entity (`b_seen["other_data"]`), and session #11 used it to prove the
health word's pairing half. The real blocker was narrower: in that test **both
clients join before any effect exists**, so A had nothing to be described with —
and in `health_test.py`, the only test where absorption is granted, the grant
happens after the viewer's join (and `Bot.join` consumes a joining client's own
burst anyway).

The remedy is therefore not a new client shape at all: one command between A's
arrival and B's. That is what this session added, which is what makes the two
product lines below red-checkable rather than merely written.

### The fix (product, `src/server/session.cpp`)

- The registry's `Player` entry gains `float absorption`, the same kind of mirror
  `health` is (and the two flag bytes before it): the value every client holds,
  kept by `publish_player_absorption`, read by the join burst.
- `make_player_entity_data` writes the absorption word (index 17, FLOAT) after
  the skin-layer mask when `p.absorption != 0.0f` — vanilla's non-default packing
  (`ServerEntity.sendPairingData`), whose default is `0.0f`
  (`Player.defineSynchedData`), so a player with no hearts is no entry. Unlike
  the health word it is **not** gated on being read by a viewer: `set_health`
  cannot carry this number, so the owner's own client is a reader like any
  other, and a session that ever restores a saved absorption would need it there
  too.
- `publish_player_absorption`'s fan-out now writes the registry copy in the same
  loop as the packet, so the mirror and the wire move together — the same shape
  `sync_player_flags` and `sync_player_use_flags` have.

### The observation (`tests/join_test.py`)

Between A's settle and B's join, A sends `effect give PlayerA absorption 100 0`
as a chat *command* (`0x07`; this client already writes chat messages, `0x09`,
and the command packet is the same varint-prefixed string), and the test waits
for its *own* client to be told the number —
`(3, 4.0)` at index 17, keep-alives acked while it waits — before B connects.
B's assertion then becomes the pairing proof:

    [(s_eid, {9: (3, 20.0), 16: (0, 0x7F), 17: (3, 4.0)})]

— the existing player's bar and hearts in the one packet a newcomer is sent
about them, with the skin-layer mask that was already there. The step prints
`pairing: A carries 4.0 absorption before B joins`, so a failing run says which
half was in play.

### Red checks

Each against one changed line, each restored afterwards:

- **R1** — the index-17 entry removed from `make_player_entity_data`: `join_test`
  fails at B's assertion with `[(1, {9: (3, 20.0), 16: (0, 127)})]` — the bar and
  the mask, no hearts.
- **R2** — the registry mirror line removed (the packet still goes out
  unchanged): the same assertion fails with the same signature, because the
  entry's condition is read from a mirror that no longer moves. This is the
  check that separates the two halves: the step's *own* assertion (A is told its
  own 4.0) **still passes** under R2, since the fan-out does not depend on the
  mirror — so R2 fails on the pairing and only on the pairing.

### The suite

**76/76 green** on the finished state (40 at 5.54 s, 12 at 233.39 s, 10 at
271.99 s, 8 at 276.32 s, 6 at 222.10 s), with
`grep -rn "RED CHECK\|DIAG\|DBG\|TEMP PROBE" src/ tests/ tools/` empty. This is
the same suite #11 left green, re-run because the join burst is read by every
wire test in the tree. No flake was seen this session.

### Standing summary after session #12 — what is left, classified

**There are no known-and-unfixed product defects.** Seventeen have been found and
fixed across the campaign; this session closed the last item that was *provable
but unclosed* without adding an eighteenth, because there was nothing left to
find in the class it was scoped to. **The provable-but-unclosed list is now
empty**: the health word's pairing half (session #11) and the absorption word's
(session #12) are both on the wire and both pinned by tests.

**Unclaimed capabilities (gaps).** Product work by choice, not bug fixes:

- *Equipment pairing for a joining client* — unchanged: a newcomer is told what
  every existing player is wearing and holding only when it next changes. The
  pattern it needs (a registry mirror plus a join-burst entry) is now used three
  times over (shared flags, health, absorption), so the shape is no longer the
  open question — the work is.
- *The sprint's pace*, *bits with no writer here* (swimming 4, fall flying 7,
  offhand use 0x02, the mace's spin 0x04), *effect particles on other clients*
  (`DATA_EFFECT_PARTICLES`, index 10), *the arm-swing relay* (entity event 0/3),
  *mobs and lasting effects*, *cross-session commands*, *the mob tick-health
  asymmetry* (unreachable), and *sleeping, riding and vehicles, swimming,
  elytra* (not modelled at all).

**Harness debt.** Unchanged this session:

- *Step 6's aim* (`tests/projectile_wire_test.py`) — residual rate unmeasured.
- *Step 6b's first aim* — mechanism established, never reproduced.
- *Step 9's victim effect* — fixed in session #9, deterministic red check.
- *`mobs` under load* — seen once, 3/3 under the load harness.
- *`join-churn`'s startup `ConnectionRefusedError`* — not seen since #7.
- *`tnt-wire`'s "4.5 blocks away is not lethal"* — unsettled on purpose, the
  other thread's file.
- *`PendingProjectileHit`'s coverage* — the two-client wire steps are the whole
  proof.
- *`join-online` in a busy slice* — seen once (session #11), passed alone and in
  the re-run, not seen this session.

So the plain answer to whether anything provable remains: **nothing** — no product
defect is known and unfixed, the dropped-answer list is closed, and what is left
is the gap list above (work nobody has claimed) and the harness notes that were
already there. **Nothing is committed — committing and pushing remain the user's
call.**


## Bugfix session #13 — after H

Session #12 closed the last *provable-but-unclosed* item and said plainly that no
known product defect remained — and then listed the gaps, whose first entry was
**equipment pairing for a joining client**: "a newcomer is told what every
existing player is wearing and holding only when it next changes." That is not a
missing feature, it is the wire disagreeing with itself: a client that arrives
second is drawn every player already in the world empty-handed and unarmoured,
and stays that way until some slot happens to move. This session was scoped to
that and nothing else, and it is closed. It is the eighteenth defect, and the
first found by claiming a gap rather than by scanning for one.

### Defect 18 — the equipment of a player already in the world was published to nobody who arrived later (product)

`Set Equipment` (0x66) had exactly one writer: `publish_equipment`, the *change*
path. `LivingEntity.detectEquipmentUpdates` walks `EquipmentSlot.VALUES` every
tick, `handleEquipmentChanges` sends the entries that moved to the tracking
players, and `ServerEntity.sendPairingData` sends the same set to a **new**
tracker beside the non-default synched data. The second send was never
implemented here, and it is the only one that can describe an entity to a client
that was not present when the slots last changed — nothing moves for the
newcomer to be told about. Decompiled against the same server the rest of this
campaign used: the pairing send is not armour-specific (the hands go first), and
the held stack is **not** in synched data at all
(`Avatar.DATA_PLAYER_MAIN_HAND`, index 15, is which *arm* is the main one), so
`Set Equipment` is the only carrier of any of the six slots. The four armour
slots were visible to a later joiner only because a menu click or a `give` had
already moved them; the two hands, which had no writer here at all until session
#10, were invisible to everyone the newcomer's whole session.

### The fix (product, `src/server/session.cpp`)

- The registry's `Player` entry gains the six-slot mirror — `mainhand`,
  `offhand`, `armor[mc::world::kArmorSlots]` (inventory order: feet, legs, chest,
  head). This is the same kind of mirror `shared_flags`, `use_flags`, `health`
  and `absorption` already are: the registry's copy of what the wire has been
told, so the join burst describes a player the way everyone else already sees
  them.
- `make_pairing_equipment(const Player&)` builds the packet from those mirrors in
  `EquipmentSlot.VALUES` order — `kEquipmentMainHand`, `kEquipmentOffHand`, then
  the four armour slots through `kArmorSlotIds = {feet, legs, chest, head}` (the
  mirror is in inventory order, the wire is not) — **skipping the empty slots**,
  which is `sendPairingData`'s rule: an *absence* is not an entry. It returns
  empty when there is nothing to say, since vanilla sends no packet then.
- The join burst in `run_play` now writes it for every player already in the
  world, right after that player's tab entry, spawn and synched data — the four
  packets `placeNewPlayer` sends about each existing player, in order.
- `diff_equipment` already diffed all six slots (session #10 added the
  hands); what changed is that its self-branch now **updates the registry mirror**
  instead of merely skipping the owner's own packet. `diff` writes the
  PlayState mirrors (`sent_mainhand`/`sent_offhand`/`sent_armor`) for every slot,
  changed or not, so copying them across is what keeps the registry's copy equal
  to the wire. Without that line the join burst reads stale slots (red check R2).
- `publish_equipment_change` now asks whether the **hands** moved as well as the armour
  and skips the packet when neither did — the four armour slots carry attribute
  modifiers, the hands do not, so a hand that moves must move the equipment
  packet without moving the numbers.
- `handle_set_carried_item` calls `publish_equipment_change` explicitly: a hotbar
  switch moves no inventory stack, so the diff is the only thing that can tell
  anyone the held item changed.
- `PlayState` gained `sent_mainhand`/`sent_offhand` beside `sent_armor` — the
  diff's other side, without which a hand is pushed every time anything else is.

### The observation (`tests/health_test.py`)

`Bot.join` now keeps every packet it reads (handshake included) in
`join_packets` instead of discarding them, because the burst a newcomer is sent
about the world is consumed *by the join* — the next drain starts with the recipe
book and the player menu, which the server sends later. A test asserting on a
joining client's first view of an existing player has nowhere else to look; that
is also why session #12 had to put its absorption command between two joins
rather than add a third client.

Step 2c then does what the gap describes. After the existing viewer has seen the
chestplate and the held item move (the *change* path, already pinned), a third
client `HealthLatecomer` joins and the test reads the `Set Equipment` packets for
`bot.entity_id` **out of the join burst**:

    [ 17.38s]   OK the newcomer's burst carries the hands and the armour: [(0, (1140, 1)), (4, (999, 1))]

— the mainhand holding a cooked beef (1140) and the chest slot holding a diamond
chestplate (999), in one packet. A following drain asserts no *later* packet says
it again, so the burst above is the pairing path and not a change arriving late.

### Red checks

Each against one changed line, each restored afterwards (three were run in the
build that preceded the restart, and the decisive one was re-run on the finished
tree):

- **R1** — the join-burst write disabled (`if (false && !worn.empty())`):
  `AssertionError: the newcomer must be told the held item: []`. The change-path
  step **still passes** (`OK the other player sees the held item: (0, (999, 1))`),
  which is the whole point — the two sends are independent, and the new assertion
  fails on the pairing and only on the pairing.
- **R2** — the registry-mirror update removed from `publish_equipment`'s
  self-branch (the packet still goes out unchanged): the same `[]`, because the
  join burst reads a mirror that no longer moves.
- **R3** — only the mainhand entry disabled inside `make_pairing_equipment`:
  `AssertionError: the newcomer must be told the held item: [(4, (999, 1))]` —
  armour present, hands missing, exactly the half the entry is.

### The suite

**76/76 green** on the finished state (40 at 6.36 s, 12 at 232.44 s, 10 at
273.18 s, 8 at 280.23 s, 6 at 222.52 s), with
`grep -rn "RED CHECK\|DIAG\|DBG\|TEMP PROBE" src/ tests/ tools/` empty. The
standalone `health` run was 40.77 s wall; under ctest it was 36.35 s. No flake was
seen this session.

One honest note on the tree: the session's own post-restore build was blocked
for a while by `tests/mob_test.cpp`, which did not compile against the `mob.h` /
`mob_table.h` / `animal_food_table.h` around it (`no matching function for call
to 'mob_eats'`, an indirection on a `Mob`, an undeclared
`animal_speed_up_seconds`). That is the other thread's file mid-edit, not this
change — it was left alone, and by the time the suite was run it compiled again
and the full build was green. The server binary this session tested was relinked
from the restored source (`ninja plusmc`, 1/1 after the restore).

### Standing summary after session #13 — what is left, classified

**There are no known-and-unfixed product defects.** Eighteen have been found and
fixed across the campaign. This session did not scan for one — the mission's step
named the gap and the gap was claimed — so the count of *found* defects rose by
one rather than the count of *unfound* ones falling. **The
provable-but-unclosed list remains empty.**

**Unclaimed capabilities (gaps).** Product work by choice, not bug fixes. The
first entry from #12 is now closed, and the list is:

- *The sprint's pace*, *bits with no writer here* (swimming 4, fall flying 7,
  offhand use 0x02, the mace's spin 0x04), *effect particles on other clients*
  (`DATA_EFFECT_PARTICLES`, index 10), *the arm-swing relay* (entity event 0/3),
  *mobs and lasting effects*, *cross-session commands*, *the mob tick-health
  asymmetry* (unreachable), and *sleeping, riding and vehicles, swimming,
  elytra* (not modelled at all).

**Harness debt.** Unchanged this session:

- *Step 6's aim* (`tests/projectile_wire_test.py`) — residual rate unmeasured.
- *Step 6b's first aim* — mechanism established, never reproduced.
- *Step 9's victim effect* — fixed in session #9, deterministic red check.
- *`mobs` under load* — seen once, 3/3 under the load harness.
- *`join-churn`'s startup `ConnectionRefusedError`* — not seen since #7.
- *`tnt-wire`'s "4.5 blocks away is not lethal"* — unsettled on purpose, the
  other thread's file.
- *`PendingProjectileHit`'s coverage* — the two-client wire steps are the whole
  proof.
- *`join-online` in a busy slice* — seen once (session #11), passed alone and in
  the re-run, not seen this session.

So the plain answer to whether anything provable remains: **nothing** — no product
defect is known and unfixed, the dropped-answer list is closed, and what is left
is the gap list above (work nobody has claimed) and the harness notes that were
already there. The gap list has shrunk by one: equipment pairing now has a
writer, a pairing read, and a red check. **Nothing is committed — committing and
pushing remain the user's call.**


## Bugfix session #14 — after H

Session #13 closed the equipment gap and left the list's next entry
*effect particles on other clients* (`DATA_EFFECT_PARTICLES`, index 10). This
session was scoped to that and nothing else. It is closed, and it is the
nineteenth defect — and the second found by claiming a gap rather than by
scanning.

### Defect 19 — a player's status-effect swirls were published to nobody but that player (product)

The server already told a player's *own* client its effects: `update_mob_effect`
is `ServerPlayer.onEffectAdded` / `onEffectUpdated`, and `remove_mob_effect`
takes the icon away. Neither goes anywhere else, and that is not an omission in
vanilla: every other client learns about a player's effects from one synched
value, `LivingEntity.DATA_EFFECT_PARTICLES` (index 10 — Entity defines 0..7 and
this is LivingEntity's third value, after the flags at 8 and the health word at
9). Decompiled against the same server the rest of this campaign used:

    entityData.define(DATA_EFFECT_PARTICLES, List.of());
    private void updateSynchronizedMobEffectParticles() {
        this.entityData.set(DATA_EFFECT_PARTICLES, this.activeEffects.values()
            .stream().filter(MobEffectInstance::isVisible)
            .map(MobEffectInstance::getParticleOptions).toList());
    }

— set from `updateInvisibilityStatus` under the effects-dirty flag, and sent by
`ServerEntity.sendDirtyEntityData` -> `sendToTrackingPlayersAndSelf`, which is
how a new tracker gets it too. The *client* half is `LivingEntity.tick`'s client
branch: it reads that list and spawns `Util.getRandom(particles, random)` each
tick, so it is the list and not the instance that draws anything. The factory
behind each entry is `MobEffect.createParticleOptions`, and every effect in the
registry but two is built with MobEffect's two-argument constructor, whose
factory is

    ColorParticleOption.create(ParticleTypes.ENTITY_EFFECT,
                               ARGB.color(effectInstance.isAmbient() ? 38 : 255, color))

(`AMBIENT_ALPHA = Mth.floor(38.25f)`). The two exceptions are the omens
(`RaidOmenMobEffect` and trial_omen's own MobEffect), built with an explicit
`ParticleTypes.RAID_OMEN` / `TRIAL_OMEN`: a bare SimpleParticleType whose codec
carries no colour, and one that is not the effect's own colour. Nothing in this
server wrote index 10 at all, so **every effect was invisible on every client but
its owner's**, and a client that joined was told nothing about the effects of the
players already in the world — no packet had ever carried them.

### The fix

- `src/world/effect.h` / `.cpp` gain `EffectParticle` (a particle type id plus an
  optional u32 colour) and `effect_particles(const ActiveEffects&)`:
  `updateSynchronizedMobEffectParticles` over a set, skipping the *invisible*
  instances (`filter(isVisible)` — an effect given with `hideParticles` is no
  entry), tinting minecraft:entity_effect (28) with
  `(ambient ? 38 : 255) << 24 | color`, and giving the two omen effects their own
  bare particle (120, 121). The table already carried `color`; no generated file
  needed touching.
- `src/server/entity_packets.h` gains
  `kLivingEntityEffectParticlesIndex = 10`, `kParticlesSerializerId = 17`
  (EntityDataSerializers registers PARTICLE at 16, the cloud's, and PARTICLES at
  17), and `write_effect_particles_entry` — the entry's one writer, so the packet
  that carries the list alone and the one that carries it beside other values
  cannot disagree: a varint count, then each particle type id and its own payload.
  `make_effect_particles_data` wraps it in a Set Entity Data.
- `src/server/session.cpp`:
  - the registry's `Player` entry gains `effects`, the same kind of mirror
    `shared_flags`, `use_flags`, `health` and `absorption` already are, and the
    join burst reads it;
  - `PlayState` gains `effect_particles_sent`, the diff's other side. It is on
    the session and not in the survival state on purpose: a respawn replaces that
    struct wholesale (`Player.restoreFrom(old, false)`), and a sentinel that went
    with it would come back empty and read as "nothing to say" for a client still
    holding the dead player's list;
  - `publish_player_effects` computes the list, returns when it has not moved,
    and otherwise writes the packet to **every** client — the owner's own
    included, because no other packet carries the list and the local player's
    swirls are drawn from it too — while moving the registry's copy in the same
    loop;
  - it is called at the end of `apply_effect_outcome` (the one sink every effect
    *set* change passes through: `/effect`, a potion, a projectile, a tick's
    expiry), and explicitly where a path moves the set without going through it —
    the two `/effect clear` branches and the respawn. Because the survival tick
    calls `apply_effect_outcome` with an empty outcome every tick, that first call
    is also this list's *net*, which is what makes the explicit ones immediate
    rather than load-bearing (see R3 below);
  - `make_player_entity_data` packs index 10 for a viewer when the mirror is
    non-empty, in ascending index order beside the words that are already there.

### The observation (`tests/effects_test.py`, `tests/join_test.py`)

Step 9c already joins `OtherBot` while EffBot stands under Glowing and
Invisibility (that is how the *shared flags* pairing was pinned in session #7),
so the fixture was already the right one — what was missing was the packet.
Step 9d reads it out of `OtherBot`'s own **join burst** (`Bot.join`'s
`join_packets`, which is where a newcomer's first view of the world lives) and
then off the change path:

    OK the join burst carried both: [(28, 4294375158), (28, 4287930465)]
    OK OtherBot's list followed the change: [(28, 4281592831), (28, 4287930465)]
    OK OtherBot's list dropped to the survivor: [(28, 4287930465)]
    OK the empty list took the last swirl down

— `0xFFF6F6F6` (Invisibility 13), `0xFF94A061` (Glowing 23) and `0xFF33EBFF`
(Speed 0), each an entity_effect tinted with the effect's own colour. Step 10's
respawn then proves the *other* half of the same value — `removeEffectParticles`
— with `OK the respawn cleared both the effects and their particles`.
`tests/join_test.py`'s pairing expectation grew the same entry for the
absorption A is standing under when B joins:

    (s_eid, {9: (3, 20.0), 10: (17, [(28, 0xFF2552A5)]),
             16: (0, 0x7F), 17: (3, 4.0)})

### Red checks

Each against one changed line, each restored afterwards:

- **R1** — the pairing entry disabled in `make_player_entity_data`
  (`if (false && ...)`): `AssertionError: a joining client must be told which
  swirls to draw: []`. This is the one line whose removal leaves the change path
  intact, so it is what separates the two sends.
- **R2** — the registry-copy line removed from `publish_player_effects` (the
  packet still goes out unchanged): the same `[]`, because the join burst reads a
  mirror that no longer moves.
- **R3** — the broadcast put *back* to the owner only (`else continue;` in the
  loop — the defect itself): the pairing assertion **still passes** (the mirror
  is updated) and the change assertion fails with
  `AssertionError: a change must reach the other client's list: []`. That is the
  check that pins the claim the session is about.

One red check did **not** fire as first written, and the record should say so. R3
was first written as *"remove the `publish_player_effects(st)` call from the
`/effect clear` branch"* — and the test still passed, because the survival tick
calls `apply_effect_outcome` with an empty outcome every tick, so the list is
re-published within one tick anyway. The finding is that the explicit calls are
latency-reducing and self-documenting rather than load-bearing; the comments were
corrected to say that (the code was not). The red check was then rewritten as the
owner-only mutation above, which is both a real line and the defect being fixed.

### The blast radius (honest note)

Index 10 is new on the wire for every player who has a visible effect, and six
test files decode Set Entity Data with a whitelist of serializers rather than a
skip: `effects_test`, `join_test`, `health_test`, `thrown_potion_test`,
`weather_test` and `projectile_wire_test` each had to learn serializer 17 (and
`join_test` also had to grow its exact-expectation dict). That is mechanical —
four of them were a `elif` that consumes a varint count and each entry's payload
— but it is the cost of a new synched-data index and it should be visible. All
six are this campaign's own files; the other thread's `tnt_wire_test.py` needed
nothing, because a TNT fixture never holds an effect.

### The suite

**77/77 green** on the finished state (40 at 4.63 s, 12 at 232.21 s, 10 at
286.10 s, 8 at 284.40 s, 7 at 254.84 s), with
`grep -rn "RED CHECK\|DIAG\|DBG\|TEMP PROBE" src/ tests/ tools/` empty. The suite
is 77 rather than 76 because the other thread added `breeding-wire` this session;
it is green along with the rest. No flake was seen this session.

### Standing summary after session #14 — what is left, classified

**There are no known-and-unfixed product defects.** Nineteen have been found and
fixed across the campaign. **The provable-but-unclosed list remains empty.**

**Unclaimed capabilities (gaps).** The list is now:

- *`DATA_EFFECT_AMBIENCE_ID`* (index 11) — written beside the particle list by the
  same `updateSynchronizedMobEffectParticles`, and deliberately **not** modelled:
  it only divides the client's spawn rate for ambient effects, and vanilla leaves
  it where it was when the set empties (`removeEffectParticles` clears the list
  alone), so it is not the same kind of value. A player given `/effect give @s
  speed 30 0 true` (ambient) draws its swirls at the non-ambient rate here.
- *The arm-swing relay* (entity event 0/3), *mobs and lasting effects* (a mob's
  effect set ticks but has no synched-data writer of its own, so no client is
  told a mob's swirls either), *the sprint's pace*, *bits with no writer here*
  (swimming 4, fall flying 7, offhand use 0x02, the mace's spin 0x04), *the mob
  tick-health asymmetry* (unreachable), *cross-session commands*, and *sleeping,
  riding and vehicles, swimming, elytra* (not modelled at all).

**Harness debt.** Unchanged this session:

- *Step 6's aim* (`tests/projectile_wire_test.py`) — residual rate unmeasured.
- *Step 6b's first aim* — mechanism established, never reproduced.
- *Step 9's victim effect* — fixed in session #9, deterministic red check.
- *`mobs` under load* — seen once, 3/3 under the load harness.
- *`join-churn`'s startup `ConnectionRefusedError`* — not seen since #7.
- *`tnt-wire`'s "4.5 blocks away is not lethal"* — unsettled on purpose, the
  other thread's file.
- *`PendingProjectileHit`'s coverage* — the two-client wire steps are the whole
  proof.
- *`join-online` in a busy slice* — seen once (session #11); the `LastTestsFailed`
  file still names it from an older run, which is stale, not this session's.

So the plain answer to whether anything provable remains: **nothing** — no product
defect is known and unfixed, the dropped-answer list is closed, and what is left
is the gap list above (work nobody has claimed) and the harness notes that were
already there. The gap list has shrunk again: a player's effect particles now have
a writer, a pairing entry, and three red checks. **Nothing is committed —
committing and pushing remain the user's call.**

## Milestone I — mob breeding (done)

### What it means

An `Animal` is an `AgeableMob` with a food tag, and both halves of that are now
modelled end to end: the food interaction a player drives
(`Animal.mobInteract` — an adult at age 0 falls in love, a baby ages up), and the
breeding a pair drives on its own (`BreedGoal` — acquire a mate, walk to it,
breed once the goal has run long enough), with the child created by the session
and growing up on the natural tick. Every step of it is on the wire: the heart
burst, the item really spent, the child's Add Entity and `DATA_BABY_ID`, the
parents' 6000-tick age, the breeding orbs, and the bit cleared again at the
crossing. The child that arrives then follows its parent — `FollowParentGoal`,
added as the milestone's own follow-up at the end of this section.

### The shape

- `src/world/mob.h` / `mob.cpp` own the model, as pure as the rest of the mob
  layer. `Mob` gained `breed_age` (`AgeableMob.age`, deliberately not
  `Entity.tickCount`), `forced_age`, `in_love`, `love_time` and `mate_entity_id`,
  plus `mob_age_up` (`AgeableMob.ageUp`, exactly — including the
  `age == 0 -> setAge(forcedAge)` jump on its last line), `feed_mob`
  (`Animal.mobInteract`'s food branch) and `mob_eats` over a generated table.
- `tools/gen_animal_food_table.py` flattens the four vanilla `#*_food` item tags
  (`#cow_food`/`#sheep_food` are wheat, `#pig_food` is carrot/potato/beetroot,
  `#chicken_food` is the six seeds) into `src/world/animal_food_table.h` — 11
  rows — cross-checked against the item registry and the mob table, so a name
  that leaves either is a generator error rather than a silent no-op.
- The tick grew the `AgeableMob.aiStep`/`Animal.aiStep` block (a baby's `++age`,
  a parent's `--age`, love cleared whenever the age is not 0, `--inLove`) and the
  breed goal: acquisition inside `PARTNER_TARGETING`'s 8.0 `ignoreLineOfSight`
  box, the walk, `love_time` on the *goal* ticks, the breed check
  (`loveTime >= adjustedTickDelay(60)` **and** inside `distanceToSqr < 9.0`), and
  a `MobBirth` report the caller turns into an entity.
- The session (`src/server/session.cpp`) has the other half: `handle_use_entity`
  (0x1a — the reach gate, the spectator PASS, the food test, the item spent
  through `sync_slot`, the heart burst as entity event 18), `tick_mobs_world`
  creating each reported child (at the initiator's own position, at
  `kAnimalBabyStartAge`), and the packets a first appearance needs — Add Entity,
  then `DATA_BABY_ID`, then the health word, then the parents' heart burst — plus
  an orb of `nextInt(7) + 1` at the parent and a second set_entity_data clearing
  the bit when a mob's age crosses 0.
- `src/protocol/lp_vec.h` gained `read_lp_vec3`, the writer's own inverse, for
  the interaction location the packet carries (parsed and then ignored, which is
  what `Animal.mobInteract` does with it), and `mob_table.h` gained the
  `kMobAnimal` flag plus the four baby dimension pairs.

### What the work found

- **The feeding floor is two hundred ticks, not twenty.** `ageUp` takes
  `getSpeedUpSecondsWhenFeeding(-age) = (int)((-age / 20) * 0.1f)` seconds, so
  the integer division by 20 happens *before* the tenth-of-a-second floor: a
  feeding is worth `floor(remaining / 200)` seconds, and under ten seconds left
  it is worth nothing. Feeding a baby can therefore never reach adulthood — the
  age stalls below 200 ticks and the natural `++age` finishes it — which also
  makes the `setAge(forcedAge)` jump unreachable from play. Both are pinned in
  `tests/mob_test.cpp` rather than left as a comment.
- **`DATA_BABY_ID` is index 16, and field-declaration order is how to know.**
  `SynchedEntityData.defineId` assigns an id per accessor as the static field
  initializers run, so it is the *field declarations* — not the order of the
  `defineSynchedData` method that writes them — that decide indices: Entity
  0..7, LivingEntity 8..14 (health 9), Mob's `DATA_MOB_FLAGS_ID` at 15, and
  AgeableMob's `DATA_BABY_ID` at 16 with `AGE_LOCKED` at 17. (A player's `Avatar`
  occupies 15/16 the same way, which is why absorption is 17.) Reading the method
  order instead suggests 13 for health, which the health word would have caught
  as a live defect rather than a numbering curiosity.
- **The goal cadence is where the sixty ticks live.** `BreedGoal` does not
  `requiresUpdateEveryTick`, so `adjustedTickDelay(60)` is `reducedTickDelay(60)`
  = 30 *goal* ticks — and `Mob.serverAiStep` runs the selector's full tick only
  on `(tickCount + id) % 2 == 0 || tickCount <= 1`, so thirty goal ticks is sixty
  real ones. The model counts `love_time` in goal ticks behind the same parity
  gate, which is why a pair two blocks apart breeds on about the sixtieth tick.
- **Two test expectations were wrong before either the model or the test was
  trusted.** The first unit test asserted the feeding stall under twenty ticks
  (it is under two hundred) and expected the growth crossing a tick late; the
  arithmetic above and `setAge`'s own ordering settled both. The corrected
  assertions are what the suite carries now.
- The first wire run after wiring the birth died in the *test's* decoder, on
  index 0 serializer 0 — a mob's shared-flags byte, which the tracker sends the
  moment a mob is on fire or glowing. The decoder had only been taught the two
  serializers the health word and the baby bit use.

### Verified

- `tests/mob_test.cpp` (the `mob` unit binary): the 11-row food table, the
  feeding branches (adult, already-in-love, baby, the stall and its `forced_age`
  bookkeeping), the growth/love tick, and a breeding pair — one birth in 200
  ticks at the initiator's feet, both parents at 6000 with their loves cleared,
  no second birth, love expiring with distance, same-class only, and a zombie
  that cannot breed however it is marked up.
- `tests/mob_digest_test.cpp` (new, `ctest` name `mob-digest`): the tick's
  answer contract as one pinned digest. It landed with five deterministic scenes
  (`los`, `despawn`, `flee`, `still`, `mixed`; 1,800 ticks, 9,086 RNG draws); the
  grid slice later added a sixth, `pen` (120 animals, 2,100 ticks / 12,963 draws
  in total, pinned `6a0ddc0240aba893` — see `docs/PHASE5.md`). `ctest -R`
  `mob-grid-ab` re-checks that pin against the population scan: a second binary
  built with `world/mob.cpp` compiled for the scan (`PLUSMC_MOB_GRID_OFF`),
  where `pen` and the aggregate must read the same `bc6971e0f2d1d624` and
  `6a0ddc0240aba893`. That is what makes the grid's
  answers checked against the scan's rather than asserted. They mix every
  `MobTickReport` vector with its values, then every field of every surviving
  mob in population order — position, velocity, yaw, health, timers, goal and
  target state, the path with its waypoints *and* the follower's progress index,
  stuck detection, effects, burning, damage attribution, and the villager state
  down to the offer rows — then the number and values of the draws the tick
  consumed, into an FNV-1a digest pinned as `kExpectedDigest`. The corpus
  deliberately spawns several mobs inside the world's wall grid, so the
  collision-escape behaviour is part of the contract, not a side story.
  Red-checked both ways on the five-scene corpus: a build with the pre-escape
  `free_at` read `2c707c22abc7301c` against the then-pinned `a95145b12f6ea800`
  (and consumed 1,083 more draws), and dropping the near-branch despawn draw —
  the bug the earlier slice nearly shipped — read `c99e8e5786c99d42`. Doubles
  are mixed at a fixed
  1e-6 quantum and the draws come from the file's own xorshift, so the constant
  is not one libm's or one standard library's: -O0, -O2, -O3 and both
  `-ffp-contract` settings all read the same value.
- `tests/breeding_test.py` (new, `ctest` name `breeding-wire`) drives the whole
  loop over the real protocol against a void world with an 81-block stone floor
  the test lays itself with real `use_item_on` packets. A recorded run: a right
  click from 26 blocks up raises no heart event and spends nothing; a stone in
  the hand likewise; wheat on the first cow answers with exactly one entity
  event 18 and a `container_set_slot` that takes the stack 64 -> 63; the same
  click again is refused (`canFallInLove` is `inLove <= 0`); the second cow takes
  it to 62; the pair breeds about 2.7 s later, and the child (at the initiator's
  own feet, 0.25/64.00/1.34) arrives with its `DATA_BABY_ID` set, a 10.0 health
  word, two experience orbs and a parent's heart burst; a feeding on a parent a
  moment later is refused (its age is 6000, not 0); the baby's whole 62-wheat
  stack is spent and empties — every one of those feeds is consumed even when it
  is worth zero ticks — and 7.6 s later the natural tick crosses 0 and the server
  clears the bit with a second set_entity_data on the same index; the grown child
  takes the *other* branch of the same wheat (one heart burst, one item spent);
  and `/mobs` reports exactly three cows, never a fourth.
- Red check: with the food gate disabled in the handler (`mob_eats` replaced by
  `true`), the stone step fails with `AssertionError: [(2, 18)]` — a heart burst
  from a stone — while the positive steps still pass. Restored afterwards.
- The full suite: **77/77 green** (159 s wall at `-j8`, the new `breeding-wire`
  included), and the build is warning-clean.

### Honest limitations

- Only the four `#*_food` animals breed (cow, pig, sheep, chicken). There is no
  `Animal.eat`/grass or sleeping state, no love *cause*
  (`setInLove`'s `loveCause` reference has nowhere to live here), and no age lock
  (the golden dandelion) — `canAgeUp` is the baby test alone.
- The child is the type's own offspring with none of the bookkeeping:
  `loveCause`, `Stats.ANIMALS_BRED` and the `BRED_ANIMALS` criterion have no
  engines here, so a pair pays its orbs and nothing else. The orbs themselves
  are unconditional — this engine has no `MOB_DROPS` switch to read, the same way
  its death XP is unconditional.
- The child is created at the initiator's position with its yaw
  (`snapTo(this)`), not placed by `addFreshEntity`'s own rules: the population is
  a flat vector, so "the level" and "the caller" are the same thing.
- Nothing is heard and nothing swings: the eat sound, the breeding ambience and
  the baby's idle sounds have no packet path in this server, and the
  `SUCCESS_SERVER` arm swing `handleInteract` relays is not sent either (there is
  no animate relay; see `handle_arm_animation`).
- `use_entity`'s interaction location is parsed and ignored, the off hand is
  refused, and a spectator's press is a PASS. Item-on-entity models in general —
  leads, buckets, name tags, shears, trading — remain unmodelled, as does riding.
- Age itself is not synched data: the wire's only age state is the
  `DATA_BABY_ID` bit, so a client draws a child or an adult from that bit alone
  (true of vanilla too), and there is no way to `/summon` a baby directly — the
  command takes no entity tags.

### Follow-up — `FollowParentGoal`: the child follows its nearest parent

The limitation above used to open with "no `FollowParentGoal`", and that goal is
now in: the same four animals register it, at the priority vanilla registers it,
and both halves of its band are measured — in the unit binary and on the wire.

- **The goal, as 26.2 writes it.** `FollowParentGoal.canUse` refuses an adult
  (`age >= 0`) outright; for a baby it scans `getBoundingBox().inflate(8.0, 4.0,
  8.0)` for candidates of the animal's own class (`getClass()` equality), skips
  any candidate that is itself a baby (`parent.getAge() < 0` — a child is not a
  parent, and that skip is also what keeps the baby's own box, which intersects
  its own query, out of the running), keeps the nearest by `distanceToSqr` — the
  test is `distSqr > closestDistSqr` → skip, so a tie keeps the *later*
  candidate — and refuses the goal when that nearest is already inside
  `DONT_FOLLOW_IF_CLOSER_THAN` (distSqr < 9.0, three blocks), which is what
  hands a child standing next to its parent back to the stroll. `canContinueToUse`
  re-tests the band from the running side: a dead parent, a baby that grew up, a
  gap under three blocks, or one past the horizontal range squared (256.0 —
  sixteen blocks) all stop the run. Note the asymmetry: three blocks to *want* a
  parent, three blocks to *keep* one. `start` sets `timeToRecalcPath = 0`, so the
  run's first tick plans at once, and `tick` is `if (--timeToRecalcPath > 0)
  return; timeToRecalcPath = adjustedTickDelay(10);
  navigation.moveTo(parent, speedModifier)` — the goal does not
  `requiresUpdateEveryTick`, so its ten ticks are five *goal* ticks behind the
  same parity gate the breed goal counts on, and the early return skips only the
  re-plan: the path is walked every tick either way.
- **The registration's literal is the speed.** `Pig.addGoal(5, new
  FollowParentGoal(this, 1.1))` (Pig.java:97), `Sheep` (Sheep.java:88) and
  `Chicken` (Chicken.java:95) at priority 4 with 1.1, and `AbstractCow`
  (AbstractCow.java:51) at priority 4 with **1.25**. The speed is a goal
  registration constant, not an attribute this engine could read: `mob_table.h`
  grew a `follow_parent_speed` column, the four rows carry those literals with
  the Java line in the comment, and the zombie and spider stay 0.0 (they
  register no such goal). The priorities are also what fixes the selector order
  the tick uses — breed outranks follow (3 or 2 against 4/5), follow outranks the
  stroll (4/5 against 5/6).
- **The shape here.** `follow_parent_step` in `mob.cpp` holds the parent by
  entity id and mirrors `canContinueToUse` / `stop` / `canUse` / `start` /
  `tick`. Acquisition runs only on a goal tick, and its scan is the inflated box
  the way `breed_step`'s partner scan is, with the goal's own ranges and
  `AABB`-style strictness on every axis. The countdown advances only on goal
  ticks and re-plans at zero; that re-plan is the flag handed to `follow_path`,
  so the other ticks keep walking the path already taken. `follow_path` grew the
  speed it plans and walks with (the stride had been a fixed 1.0), and
  `move_mob` applies it to the walk step.
- **A deadlock the follow surfaced.** `stroll`'s branch tested `!at_target`
  before clearing `has_path_goal`: a mob whose stroll target was still away when
  its planner stopped — the state a breed, a chase, or the new follow leaves
  behind — kept that flag set forever and never moved again. The flag is now
  cleared unconditionally in that branch, and the `stray_cooldown` reset that had
  been duplicated inside it is gone.

**Verified.**

- `tests/mob_test.cpp` (`test_follow_parent`, called after the breeding checks):
  the speed column at each animal's value, acquisition on the run's first tick
  with the countdown at five, the `path_to_x` a follow plans, a 240-tick
  stop-inside-three / re-acquire cycle, the three-block refusal (the stroll owns
  that tick) beside a 4.5-block parent acquired when a 7.5-block adult is also a
  candidate, refused candidates that are the wrong type, a baby, or removed, the
  box bounds (a horizontal gap of 8.5 in, 8.8 out; an adult 4.0 above in, 4.8
  above out), the continue rules (a parent that stepped to 2.0 or 20.5, a parent
  killed — which also counts the death — and a baby grown up mid-run), the
  countdown (a parent moved to 9.5: the plan holds through ages 2..9 and
  re-plans at 10), and the distance each animal covers over ten ticks at its own
  registration speed.
- `tests/breeding_test.py` section 7 (`breeding-wire`): the child is watched
  for forty seconds against *two* adults at distances the test chose, not the
  merged pair it was born into. A wire test cannot move a mob, so the scene is
  built from what it can do. The parent the child is *not* with is killed with
  the test's own sword swings (two hits, the health word running 6.58 → 0.00,
  then the death event and its `remove_entities`), and the survivor's own head
  cell is buried with a real `setblock` chat command — the 1.4-high parent is
  stopped by a block inside its own box while the 0.7-high child, whose box is
  the floor cell below, still walks. The kill comes *before* the burial: a stone
  in one parent's head cell can sit on the line `handle_attack` walks to a
  second parent standing beside it (the pair breeds inside three blocks of each
  other and can share a head cell outright), and the swing is then a miss for
  every hit of the loop. A fresh adult is then *summoned* 7.5 blocks past the
  held one — `/summon`'s one-mob ring lands two blocks east of the player, so
  the player's own `/tp` is the placement tool — and its stone goes in one
  packet *after* the spawn, never before it: `mob_place`'s unstuck lift steps a
  mob out of a box that is already blocked, and a pre-placed stone was measured
  being climbed and strolled off. The child gets a `wait_for_candidate` pass
  first (both adults confirmed inside the inflated scan box at once), and the
  window then asserts the pickup, not just the band: the gap to the *nearer*
  parent never exceeds 4.2 blocks, the gap to the farther one never comes inside
  3.5, and the two means differ by at least 1.5 — a follow that picked the
  farther candidate would swap the two columns. A recorded run: 159 samples,
  nearer parent a mean of 1.08 and a maximum of 1.47, farther parent a mean of
  7.53 and a minimum of 6.43, the child covering 9.79 blocks of ground, and its
  last half still inside the same three-block ball (tail mean 1.07). The long window
  belongs to the test's reader thread (`bot.start_reader()`). It used to send a
  position packet every five seconds, because the server's own `SO_RCVTIMEO` was
  thirty seconds and a silently watching bot would be dropped before the window
  ended; the backstop is derived from the keep-alive now — 361 s under that
  test's 60 s/300 s — so the sampler sends nothing at all, and a still player's
  packet-driven survival clock ticks nothing for the whole window (see
  docs/PHASE1.md).
- Red check: with the follow branch disabled in the tick (`false &&`), the same
  window fails on the mean — `mean gap 2.61 over 159 samples (tail 2.80, max
  4.15)` — while the walk-only assertion and every scene-building step (the
  kill, the 0.00-block summon hold, both adults in scan) still pass; restored
  afterwards. The first attempt at this assertion was a maximum alone (`max <=
  4.5`), and it *passed red* at 3.66: a strolling child's legs do not run long,
  so only the averages separate the two behaviors — which is why the test
  asserts the window's mean and its second half as well.
- **The birth's scene precondition, and the flake it caused.**
  `BreedGoal.canUse` searches eight blocks for a partner, and a cow in love
  that finds none has no movement goal at all: the breed goal outranks the
  stroll, so `breed_step`'s early return stands it still while the love (600
  ticks) counts down. The three gate steps before the feeding — the 26-block-up
  right click, the stone, the refused second feeding — take about five seconds
  in which the freshly summoned pair roams the corridor on its own, so the two
  can be out of range before the second feeding lands, and then no later step
  can repair it. That is the shape of the flake this test carried (roughly one
  run in ten ended at the birth wait, the pair having never bred): the *scene*,
  not the tick. Three things came out of it. The birth's timeout now dumps
  `/mobs list` — age, love countdown, mate id, position per animal — into its
  failure message, so the three ways the wait can lose are separable from the
  log. The test measures the pair's gap (from that same listing) before the
  first feeding and prints it every run; a healthy run reads `OK pair 4.58
  blocks apart (the breed range is 8.0)`, and a second measurement is printed
  just before the second feeding. And a pair outside 7.0 blocks (one block of
  margin under the range, more than the sub-two-second window can close) is
  replaced with a fresh `/summon cow 2` after a `/mobs kill`, because the gates
  above are the thing under test, not two cows that happened to stroll. The
  repair was forced once (`if _ and …` in the check's first iteration) to prove
  it end to end: eids 4/5 replaced by a fresh pair measuring 4.63, and the
  birth from the repaired pair arriving with its orbs and hearts. Ten
  consecutive runs of the registered command on the final tree were green,
  measuring 0.99 to 5.83 blocks at the gate (the pair only sometimes strolling
  apart at all) and never needing the repair; a ten-run batch of the same test
  before this check lost one run at the birth wait, which is what set this off.
- `tests/breeding_scene_soak.py` (`breeding-scene-soak`, label `soak`,
  `RUN_SERIAL`, about two minutes): the number above, measured rather than
  inferred from a long test that failed once. Each of ten trials is a fresh
  `/summon cow 2` in the same walled corridor, the same 5.4 s of free strolling
  the gate steps take, `/mobs list` for the pair's gap, and — when the pair is
  inside the range — a feed from arm's length (`/tp` to each animal first,
  because a right click past `handleInteract`'s three blocks is refused for
  range, which is a different question) and the birth. The report separates
  three outcomes: `out of range` (the scene's fragility, printed as a rate, not
  failed), `births` (an in-range pair that does not breed fails the run — the
  tick's business, and what `breeding-wire` asserts), and `lost` (neither: the
  listing did not carry both cows). A recorded run: 10/10 measured, gaps 2.14 to
  8.43 (median 3.57), **1/10 outside the range** at 8.43 blocks, and 9/9
  in-range pairs bred, each about 3.4 s after the feed. The registered test
  repeated it exactly — 10/10 measured, gaps 0.73 to 8.30 (median 3.99), again
  **1/10 outside**, 9/9 bred, 122 s — so two ten-trial samples agree on one pair
  in ten drifting out, which is the same rate the pre-check test failed at and
  is what makes the 7.0-block repair threshold the right shape rather than a
  guess.
- **What the soak taught the scene, and what it got wrong the first time.**
  The earlier reading of the lost pairs — that a strolling cow climbed the
  two-block rim one jump at a time — is **wrong**, and measured wrong: the
  corridor's floor is at feet height 64 and the rim's top at 66, while
  `kMobJumpVelocity` (0.42 against an 0.08 gravity step) peaks under one block,
  so a stroll cannot land on the rim at all. Six trials of a fresh pair, each
  sampled every half second for twenty seconds, read feet **64.00 at every
  sample** (`tests/mob_test.cpp` now pins the same property in one process:
  six cows in a two-block pen for 2400 ticks, feet on the floor and feet cells
  interior throughout, with the strolls proved to have run).

  The real leak is the **summon ring**. `/summon cow 2` places the pair two
  blocks out along x at the summoner's own z (`session.cpp`'s `summon` branch),
  so a player left near an end row puts one cow past the rim, over the void, and
  one in the rim column, where `mob_place`'s unstuck loop lifts it a block at a
  time until its box is clear — which is the cow that was "measured standing on
  top of the rim" (the y=66 `mob_place` case this document already records for
  the follow section's second adult). The first ten-trial run without a reset
  lost five pairs in a row to exactly that chain, and the player was where the
  previous feed had left them: standing on the last interior row.

  `summon_cow_pair` now teleports the player back to the corridor's centre
  before every summon and asserts both landings (`assert_inside_corridor`: feet
  at 64, feet cell interior). The soak checks the invariant on every `/mobs
  list` it reads — any mob whose feet are not on the floor is a `leak`, reported
  and **failed**, never folded into the out-of-range count — so the scene can no
  longer quietly lose a pair to a placement. A twelve-trial run after the
  change: 12/12 measured, gaps 1.02 to 8.97 (median 3.57), 1/12 outside the
  range, 11/11 in-range pairs bred about 3.4 s after the feed, zero leaks and
  zero lost.

  What the rim buys, then, is exactly what it looks like: a closed wall. Nothing
  walks out of the corridor, and the only door — the summon — is now the one
  place that checks where it put them.

**Honest limitations of the follow.**

- The parent is held by entity id, and ids live only as long as the process (the
  population is a flat vector), so a follow cannot survive a restart — the same
  is true of the breeding love clock it grows out of.
- `PathNavigation` is not modelled: the re-plan is this engine's straight-step
  pathfinder, so the goal has no `reachRange 1`, no `canUpdatePath` bookkeeping,
  and no `stop()` on the navigation when the goal ends — the other mob goals
  share the omission.
- The wire's nearest-parent pick is asserted through the choice's *refusal*
  side: the held parent sits well inside `DONT_FOLLOW_IF_CLOSER_THAN` (a mean of
  1.08 blocks), so the live 7.5-block candidate is never walked to — which is
  what `min(far_gap)` watches. The walk *between* two out-of-band parents is the
  unit binary's (a 4.5-block parent acquired over a 7.5-block one, and a
  3.0-block candidate refused), and so is the tie rule (`<=` in the scan, which
  keeps the later candidate, matching the decomp's strict `>`).
- Nothing is heard: the child's and the parent's idle sounds have no packet path
  in this server, as with the rest of the milestone.

## Bugfix session #15 — after H

Session #14 left exactly one unclaimed row: `LivingEntity.DATA_EFFECT_AMBIENCE_ID`
(index 11), the value `updateSynchronizedMobEffectParticles` writes *beside* the
particle list it had just wired, and the last thing that method writes that this
server did not mirror. This session was scoped to that and nothing else. It is
closed, and it is the twentieth deviation from vanilla this campaign has found —
with one honest correction to the row that named it, below.

### Defect 20 — the ambience byte of the effect sync was never sent (product, wire fidelity)

The declaration and both sides of its use, from the same decomp tree the rest of
this campaign uses:

    private static final EntityDataAccessor<Boolean> DATA_EFFECT_AMBIENCE_ID =
        SynchedEntityData.defineId(LivingEntity.class, EntityDataSerializers.BOOLEAN);
    entityData.define(DATA_EFFECT_AMBIENCE_ID, false);   // the accessor's default

    private void updateSynchronizedMobEffectParticles() {
        List<ParticleOptions> visibleEffectParticles = this.activeEffects.values()
            .stream().filter(MobEffectInstance::isVisible)
            .map(MobEffectInstance::getParticleOptions).toList();
        this.entityData.set(DATA_EFFECT_PARTICLES, visibleEffectParticles);
        this.entityData.set(DATA_EFFECT_AMBIENCE_ID,
                            LivingEntity.areAllEffectsAmbient(this.activeEffects.values()));
    }

    public static boolean areAllEffectsAmbient(Collection<MobEffectInstance> effects) {
        for (MobEffectInstance effect : effects) {
            if (!effect.isVisible() || effect.isAmbient()) continue;
            return false;
        }
        return true;
    }

    protected void removeEffectParticles() {
        this.entityData.set(DATA_EFFECT_PARTICLES, List.of());
    }

Three things in that shape decided the implementation:

- **The predicate is not "every effect is ambient".** An instance that is not
  *visible* is skipped, so a set whose effects are all hidden answers `true`
  exactly as a set of ambient ones does. The value is `no visible, non-ambient
  effect`, and the empty set answers true too (the loop never runs).
- **The byte is only written while the set is non-empty.** Its only caller is
  `updateInvisibilityStatus`, whose empty branch calls `removeEffectParticles` —
  which sets the *list* alone. So the byte is **stale on purpose** once the set
  empties: it keeps the last answer a non-empty set gave. Matching that, rather
  than recomputing an answer for an empty set, is the whole reason the caller
  needs a sentinel for it.
- **A client reads it as a spawn-rate divisor.** `LivingEntity.tick`'s client
  branch is `nextInt((isInvisible() ? 15 : 4) * (ambient ? 5 : 1))` over that
  particle list, so the swirls of a set that answers true appear five times as
  sparsely. The index is 11 (Entity defines 0..7, LivingEntity's flags are 8, the
  health word 9, the particle list 10), and the serializer is BOOLEAN — the
  ninth registered (BYTE, INT, LONG, FLOAT, STRING, COMPONENT,
  OPTIONAL_COMPONENT, ITEM_STACK, BOOLEAN, …), whose codec `ByteBufCodecs.BOOL`
  writes `true` as one byte, 1.

Nothing in this server had ever written index 11, so a client whose own entity
data sits at the `false` default was never told otherwise.

### The fix

- `src/world/effect.h` / `.cpp` gain `effects_all_ambient(const ActiveEffects&)`:
  `areAllEffectsAmbient` over a set, spelled as the loop above spells it — a
  hidden or ambient instance is skipped, the first visible non-ambient one
  decides, and an all-hidden set answers true. The header's old note that index
  11 "is *not* modelled" is gone; the predicate's own doc says what an empty set
  answers and that vanilla never writes that answer.
- `src/server/entity_packets.h` gains
  `kLivingEntityEffectAmbienceIndex = 11`, the entry's one writer
  `write_effect_ambience_entry` (index, `kBooleanSerializerId` — already there for
  the area effect cloud — then `ambience ? 1 : 0`), and `make_effect_data`, which
  replaces `make_effect_particles_data`: the two values one
  `updateSynchronizedMobEffectParticles` call writes now travel in one Set Entity
  Data, each half optional because `SynchedEntityData.set`'s diff is.
- `src/server/session.cpp` mirrors it the way the list is mirrored. A registry
  copy (`Player::effect_ambience`) for the join burst's reader, a session-scoped
  sentinel (`PlayState::effect_ambience_sent`, next to the list's, so a respawn's
  whole-struct replacement can still see what the client holds), one new entry in
  `make_player_entity_data` (`if (p.effect_ambience)` — the default is false, so
  only an all-hidden set is an entry), and the one writer
  `publish_player_effects`, which now computes both values and gates each half of
  its packet separately:

      const bool send_ambience =
          !st.survival.effects.empty() && ambience != st.effect_ambience_sent;

  That `!empty()` is the semantics above, in code: an empty set is *no write*, not
  an answer of `true`.

### The observation (`tests/effects_test.py`, `tests/effect_test.cpp`)

Step 9f, after 9e has closed `OtherBot` and with a fresh `PairBot` as the
observer — it joins *after* the byte has already said yes, which is the only
shape in which the pairing burst can be the thing that tells it (the default is
false), and it is still connected for the change that takes the byte back down:

    OK EffBot's own client was sent the ambience byte 1
    OK PairBot was paired with the ambience byte 1, on its own
    OK the visible effect took the byte back to 0 with the list
    OK the list came back on its own, with no byte entry

The first is the owner arm (`sendToTrackingPlayersAndSelf` — the owner's client
is a reader like any other), the second is the join burst, and the third and
fourth are the two directions of the stale rule: a clear sends the list's
take-down and **no** byte, and the next non-empty set is what corrects it — with
an unchanged byte written by nothing at all (the list comes back alone).
`tests/effect_test.cpp` gains `test_all_ambient` for the predicate's own three
answers plus the pairing that makes it a value of its own: a set of hidden
effects has an *empty* particle list and still answers true.

### Red checks

Each against one changed line, each restored afterwards, each re-greened:

- **R1** — the predicate's `!instance.visible` half dropped from the skip test
  (`if (instance.ambient)`): `AssertionError: an all-hidden set must say so: []`.
  The reachable half of the predicate is the one the wire test pins.
- **R2** — the `!st.survival.effects.empty()` gate dropped from `send_ambience`:
  `AssertionError: an all-hidden set must say so: []`. The mechanism is worth
  recording: the emptying clear then asks the predicate, gets its `true`, and
  sends a byte vanilla never sends — which *also* consumes the sentinel change,
  so every later assertion is vacuous. The phantom write fires the first
  assertion rather than the one written for it.
- **R3** — the join-burst entry disabled (`if (false && p.effect_ambience)`):
  `AssertionError: a joining client must be paired with the byte: []`. One line,
  and it separates the pairing send from the change send.
- **R4** — the registry-copy line removed from `publish_player_effects` (the
  packet still goes out): the same `[]`, because the burst reads a mirror that no
  longer moves.
- **R5** — the entry's payload byte pinned to 0 (`w.u8(ambience ? 0 : 0)`):
  `AssertionError: an all-hidden set must say so: [0]` — a value where there
  should be none.
- **R6** — the builder's half disabled (`if (false && send_ambience)`): the same
  `[]` on the owner arm, while the pairing assertion still passes — which is
  exactly the split the two sends have.

One change is *not* independently red-checkable and should say so:
`st.effect_ambience_sent = ambience;`. A `true` byte implies an all-hidden set,
whose particle list is always empty — so the list can never move while the byte
stays true, and there is no reachable state in which a re-send without that line
would be observable. It is kept because the diff's other half has to be
remembered for the value to be a diff at all, not because a test can fail on it.

### The ambient half cannot be observed from a client here (honest note)

The row session #14 left claimed that "a player given `/effect give @s speed 30 0
true` (ambient) draws at the non-ambient rate". That conflated two flags: the
seventh `/effect give` argument is `hideParticles`, not ambience — vanilla's
command has no ambient argument either. Ambience enters through a *source*:
`BeaconBlockEntity`'s and `ConduitBlockEntity`'s `new MobEffectInstance(effect,
duration, amplifier, true, true)`. This server has neither, and every generated
consume row is `ambient = false` (`src/world/consume_effect_table.h`), so
`MobEffectInstance::ambient` is only ever *set* false on a real player here. What
the wire test therefore pins is the half that is reachable — the hidden half of
`areAllEffectsAmbient` — and the ambient half is pinned in
`tests/effect_test.cpp` instead, over a hand-built instance, which is the only
place it can be observed today. A beacon or a conduit, or one consume row with
`ambient = true`, is what would make a *client* able to tell the difference; it
would take exactly this path, the same predicate over the same set.

There is a second honest limit on top of that: for the sets this server can
produce, the byte has no *rendering* consequence at all. The client's spawn
branch runs only when the particle list is non-empty, and the only reachable
`true` states are all-hidden ones — whose list is empty by construction. So this
fix is fidelity, not a picture that changes: the wire now says what vanilla says,
for every state this server can reach, and the value is exercised on the wire in
all four reachable configurations.

### The suite

**77/77 green** on the finished state — 40 at 4.61 s, 12 at 231.54 s, 10 at
305.00 s, 8 at 288.71 s, 7 at 249.53 s — with one caveat, recorded rather than
smoothed: `breeding-wire` (the other thread's, added last session) failed twice
*inside* the loaded 71–77 slice and passed twice alone (96.48 s). It touches no
effect code, its file carries the other thread's `SPLIT-DIAG` timing probes, and
its own write-up already documents that a silently watching client is dropped by
the server's 30-second `SO_RCVTIMEO` — it is their in-flight work, not this
change, and it was left alone. No flake of this session's own files was seen.
`grep -rn "RED CHECK\|DIAG\|DBG\|TEMP PROBE" src/ tests/ tools/` finds only those
`SPLIT-DIAG` markers in `tests/breeding_test.py`; nothing of this session's.

A note that shaped the test and is worth keeping: the test's own
`PLUSMC_KEEPALIVE_MS=60000` is *longer* than the connection's 30-second read
timeout, so a client that sends nothing is dropped before the first keep-alive
would ever be due. (Fixed since: the socket timeout is derived from the
keep-alive pair — 60 s + 300 s gives 361 s — so this no longer happens; see
docs/PHASE1.md.) Session #14's `OtherBot` sat about five seconds inside that
window at step 9e; inserting a step into 9d pushed it over, which is how this
session found the fact (its session ended `errno 35`, EAGAIN, mid-test). The new
step is placed after `other.close()` for exactly that reason — a fresh observer
whose clock starts at its own join — and the other thread's follow-up already
documents the same trap for its sampler.

### Standing summary after session #15 — what is left, classified

**There are no known-and-unfixed product defects.** Twenty have been found and
fixed across the campaign. **The provable-but-unclosed list remains empty.**

**Unclaimed capabilities (gaps).** The `DATA_EFFECT_AMBIENCE_ID` row is now
closed, and the list is:

- *The arm-swing relay* (entity event 0/3), *mobs and lasting effects* (a mob's
  effect set ticks but has no synched-data writer, so no client is told a mob's
  swirls — and with it, no mob's ambience byte), *the sprint's pace*, *bits with
  no writer here* (swimming 4, fall flying 7, offhand use 0x02, the mace's spin
  0x04), *the mob tick-health asymmetry* (unreachable), *cross-session commands*,
  and *sleeping, riding and vehicles, swimming, elytra* (not modelled at all).
- *A source of ambient effects* — not a gap in the sync any more, but the one
  thing that would make index 11 observable to a client: a beacon, a conduit, or
  an `ambient = true` consume row.

**Harness debt.** Unchanged this session, plus one entry sharpened:

- *Step 6's aim* (`tests/projectile_wire_test.py`) — residual rate unmeasured.
- *Step 6b's first aim* — mechanism established, never reproduced.
- *Step 9's victim effect* — fixed in session #9, deterministic red check.
- *`mobs` under load* — seen once, 3/3 under the load harness. Session #15 adds
  `breeding-wire` to the same class: green alone, red inside a 250-second slice,
  twice.
- *`join-churn`'s startup `ConnectionRefusedError`* — not seen since #7.
- *`tnt-wire`'s "4.5 blocks away is not lethal"* — unsettled on purpose, the
  other thread's file.
- *`PendingProjectileHit`'s coverage* — the two-client wire steps are the whole
  proof.
- *`join-online` in a busy slice* — seen once (session #11); the `LastTestsFailed`
  file still names it from an older run, which is stale, not this session's.
- *The 30-second read timeout against a 60-second keep-alive interval* — no
  longer a suspicion: a test client that sends nothing for 30 s is dropped
  mid-test (EAGAIN on its next read), which is what killed session #14's
  `OtherBot` when this session's first placement of step 9f pushed it past the
  edge. Vanilla's own keep-alives are 15 s apart, so vanilla never meets the
  case; here the two knobs were independent and a long-running *silent* observer
  had to send something (or be replaced) to stay connected. **Resolved**: the
  read timeout is now derived from the pair (`keep_alive_ms +
  keep_alive_timeout_ms + 1 s`, floored at 30 s), so a silent observer survives
  a 60 s cadence (docs/PHASE1.md).

So the plain answer to whether anything provable remains: **nothing** — no product
defect is known and unfixed, the dropped-answer list is closed, and what is left
is the gap list above and the harness notes that were already there. The gap list
has shrunk again: the effect sync now has both of its values, each mirrored,
each paired, and each with red checks. **Nothing is committed — committing and
pushing remain the user's call.**

## Mob roster expansion — all 90 living entity types (done)

### What it means

Phase 3 and milestone I built the mob layer on six rows — zombie, spider, pig,
cow, sheep, chicken — hand-written beside the code. This work replaces those six
with **every living entity type the 26.2 server registers**: 93 types, minus the
player, the armour stand and the mannequin (living, with attributes, but no AI),
leaves **90 mob rows**. Every row carries the game's own numbers rather than a
citeable guess: the entity-type protocol id, the `MobCategory`, the box, the
health/movement/attack/follow attributes, the armour, the XP, and the derived
behaviour flags. A `/summon` of any name in the table now produces a real entity
with the right stats, and `/mobs` hints all ninety.

The reason this was not done with the six-row method is worth recording: **a
mob's stats are code, not data.** There is no data-generator report for
`EntityType.Builder.sized(...)` or `DefaultAttributes.getSupplier(type)` — they
live in the class files. The honest way to get them is to *ask the game*, which
is what `tools/gen_entity_types.py` does: it compiles a small Java probe against
the 26.2 server jar and the Bundler libraries, boots `BuiltInRegistries` and
dumps `entity_types.tsv` (16 columns for 93 living types).

### The shape

- **`tools/gen_entity_types.py` → `data/vanilla/26.2/entity_types.tsv`** — the
  Java probe: entity-type id, name, category, width, height, fire immunity,
  max health, movement speed, has/attack damage, armour, follow range, attack
  knockback, knockback resistance, jump strength, safe-fall distance. Compiled
  on demand with the local JDK against
  `build/_dl/boot/versions/26.2/server-26.2.jar` + `build/_dl/boot/libraries`.
- **`tools/gen_mob_table.py` → `src/world/mob_table.h`** — the 90 rows, sorted
  by name, with the flags derived from the decompiled classes and the data pack
  one rule each:
  - `kMobHostile` (1) — the chain contains `Monster`, **or** the class
    implements the `Enemy` marker. `Enemy` is the trap the first cut fell into:
    it is what makes a ghast, phantom, slime, magma cube, hoglin, shulker and
    the ender dragon hostile even though they are not `Monster`s, and it is
    what keeps `SulfurCube` (`EntityType` flags 0) out of the set. Zombie horse
    and camel husk are neither, and stay non-hostile.
  - `kMobMustSee` (2) — the first boolean in the `NearestAttackableTargetGoal`
    call, and `kMobFollowsUnseen` (4) — `MeleeAttackGoal`'s
    `followingTargetEvenIfNotSeen`, read from the call site or the goal class's
    own `super(...)` (the spider's nested `SpiderAttackGoal` is the live case).
  - `kMobInvertedHealAndHarm` (8) — membership of the
    `minecraft:inverted_healing_and_harm` entity-type tag, resolved recursively
    from the data pack (it is `#undead`).
  - `kMobNoFarDespawn` (16) — `removeWhenFarAway` returning false in the
    class's own chain (every `Animal`, the golems, an allay).
  - `kMobAnimal` (32) — the chain contains `Animal` (an `AgeableMob` with a food
    tag: breeding, babies, feeding).
  - `kMobRetaliates` (64) — the class registers `HurtByTargetGoal`.
  - baby boxes are the nearest `BABY_DIMENSIONS` initialiser, with one stated
    fallback for an `Animal` that declares none (half the adult box); XP is the
    nearest `this.xpReward = N` with the ender dragon overridden to 0 and the
    slimes to 1..4. The generator **cross-checks the six rows Phase 3
    hand-verified, byte for byte, and fails rather than move one** — the probe
    reproduced all six exactly.
- **`fire_immune` is a column of its own** (`EntityType.fireImmune()`, already
  in the probe's dump but not in the first cut of the table). `mob.cpp` passes
  it to the burning tick and the fire-block path — a blaze or a magma cube is
  neither ignited nor hurt by flames (`Entity.isInvulnerableTo`'s `IS_FIRE`
  refusal) — and `mob_spawn.cpp` resolves `kSpawnRuleFireImmune` and
  `isBlockDangerous`'s burning-block rule off it, so a magma block admits a
  magma cube and refuses a zombie.
- **`HurtByTargetGoal` is now real**: `Mob::retaliates()`, `update_target` runs
  for `hostile() || retaliates()`, and the nearest-target scan stays off for
  the non-hostile half — a wolf, polar bear or iron golem acquires a target
  *only* by being hurt, with the goal's own 300-tick unseen memory. The melee
  branch also grew the `attack_damage > 0` gate: a mob whose type has no
  ATTACK_DAMAGE attribute (a ghast, shulker, the dragon, a sulfur cube) closes
  in and never swings, and the header says so.
- **`tools/gen_animal_food_table.py`** now derives its animal list from
  `mob_table.h`'s `kMobAnimal` rows and resolves each class's `isFood` to its
  item tag recursively: **137 (mob, item) rows over 32 of the 34 animals**
  (`#wolf_food`, `#horse_food`, `#camel_food`, …). Parrot and polar bear
  declare no food tag — that is vanilla's own answer, not a gap.
- **`tools/gen_mob_loot.py` → `src/world/mob_loot_table.h`**: the mob list now
  derives from the same header, **96 rules over 90 mobs**, including the
  multi-candidate pools (up to six — the witch's) and the witch's `rolls 1..3`.
  `resolve_mob_drops` grew the six-wide candidate pick and the rolls repetition.
- **`tests/mob_roster_test.py`** (new ctest `mob-roster`): it reads the roster
  out of the generated header — the header's `kMobTypeCount` must equal the
  parsed rows (90, unique by name and id) — then, over the real wire protocol,
  `/summon`s each one and asserts the Add Entity carries that row's own
  `entity_type_id`, at the summoning ring (two blocks out, the player's own y),
  with the health word (Set Entity Data index 9) equal to the row's
  `max_health`, then `/mobs kill`s it before moving on. A mixed batch proves
  `/mobs` tallies by name, and `/summon <nonsense>` proves the "known:" hint
  really is all 90 names. Whole test: ~17 s.

### What the work found

- **The six hand-written rows were exactly right** — the probe is what proves
  it, rather than the reverse. This is why the generator checks them instead of
  trusting them.
- **`Enemy` is not `Monster`**, and the difference is seven hostile mobs.
  Deriving `kMobHostile` from `Monster` alone would have made a ghast, phantom,
  slime, magma cube, hoglin, shulker and the ender dragon passive.
- **Fire immunity was the one stat left on the floor.** The probe dumped
  `fireImmune` from the start, but the table had no column for it, so every mob
  burned and a magma block refused every mob — both readers said so in
  comments. Carrying the column turned both honest (the fire tick and the
  spawn rules), and the `blaze`/`magma_cube`/`strider` probes plus the fire and
  spawn tests are what pin it.
- **Plains' spawn list has a total weight of 515, not 190** — the biome's
  monster list carries nine entries; only the six Phase-3 mobs were in the
  table before, so three quarters of the weight was being renormalised away.
  The spawn test now pins the real totals (monster 515, creature 46) and the
  biome's own entry list, and `SpawnPlacements` covers the expanded rules
  (slime/wolf/bat land on `kSpawnRuleUnmodelled`, stated rather than guessed).
- **A creeper drops gunpowder**, which the old test asserted it never did — the
  expansion turned that assertion red, which is the check doing its job. The
  loot test now pins creeper gunpowder and uses an allay for the genuinely
  empty case.
- **Thirty mobs still produce no drop rows**, and the reasons are different:
  twenty-seven of them (allay, bat, wolf, armadillo, ender dragon, piglin,
  wither, …) have **no pools at all** in vanilla's own entity tables — they
  really drop nothing in this model — while three (slime, magma cube, pillager)
  carry only conditional pools the documented model cannot evaluate
  (`type_specific/cube_mob.size`, `raider.is_captain`). The header records the
  model; it does not pretend the three are empty in play.
- **Thirty-four mob-specific abilities are named, not modelled** — creeper fuses
  and explodes, enderman teleports, skeleton fires arrows, evoker summons fangs,
  warden sonic-booms, wither is a boss fight, and so on. The list lives at the
  top of `mob_table.h` so no reader has to infer it; those rows exist, take
  damage, die and drop loot exactly as their type says, and their *signature
  behaviour* is what is missing.

### Verified

- `tests/mob_test.cpp` (ctest `mob`): the 90-row table and its invariants
  (`kMobTypeCount`, sorted rows, flag/value sanity), family probes (wolf,
  skeleton, iron golem, villager, warden, dragon, and the fire-immune set:
  blaze, magma cube, strider, dragon versus zombie, cow, golem), the 137-row
  food table with its probes, the creeper/allay loot checks, the fire test's
  immune half (a blaze in a fire is never lit, never hurt, no flag raised), and
  a new retaliation test — a wolf and an iron golem acquire a target only after
  `hurt_mob` and swing with their own attack damage, while a pig that is hit
  never targets at all.
- `tests/mob_spawn_test.cpp` (ctest `mob-spawn`): the real biome totals above,
  the biome entry list against the table, the expanded `SpawnPlacements`
  coverage, and the fire-immune spawn rules — a magma block admits a magma cube
  and refuses a zombie, a fire cell admits a blaze and refuses a zombie.
- `tests/mob_roster_test.py` (ctest `mob-roster`, new): all 90 summons, ids,
  ring positions, health words, `/mobs` tally, 90-name hint, empty-world end.
  Passes in ~17 s.
- The full suite: **78 tests**. On a machine carrying other work all afternoon
  (load average 4–8), the two long wire tests that already had that reputation
  flaked: `join-online` failed inside the `-j4` slice and passed alone;
  `breeding-wire` failed in four of five runs, at four different steps (a birth
  timeout, a follow-parent landing cell, and a kill that never landed) and
  passed once alone in 80.24 s. Neither exercises anything this change touches —
  they drive cows and a login, and the only behavioural delta here is the
  `fire_immune` read, which is false for a cow — so these are the documented
  load flakes, not regressions. The mob tests themselves — `mob`, `mob_spawn`,
  `mobs` (105 s), `spawn-wire`, `mob-roster` — are green in every run, loaded
  or not.

### Honest limitations

- The **abilities list** above is the honest boundary: a summoned warden is a
  warden's stats and box, not a warden's fight.
- No equipment, drop chances or picked-up items; no riders; no group data
  (zombie reinforcements, a slime's size); no `notInPeaceful`; no per-type
  `getMaxSpawnClusterSize`; no per-type `immuneTo` block tags (fox, polar bear,
  snow golem, stray, wither, wither skeleton); no `isSensitiveToWater` (the
  snow golem); `canSpawnFarFromPlayer` (the pillager and the shulker) is not
  carried. The header says all of it.
- Eye height is the `height * 0.85` default rather than each class's own
  `withEyeHeight`.
- The three conditional loot pools above are excluded rather than approximated.

### Standing summary after session #16 — what is left, classified

**There are no known-and-unfixed product defects** found by this work. The
roster expansion is a capability expansion; the defects it found were in its own
first-cut assumptions (the `Enemy` marker, the renormalised spawn weights, the
creeper-drop expectation) and are closed with red checks.

**Unclaimed capabilities (gaps).** Unchanged for the phase as a whole — the
world generator, villagers and trading, advancements/statistics/scoreboards —
and, at the mob layer, the thirty-four named ability families and the four
non-modelled row fields above.

**Harness debt.** Session #15's list stands, with its own note now confirmed
harder: **`breeding-wire` is load-sensitive** — red in four of five runs today
at four different steps, green alone in 80.24 s on the quietest window, and
`join-online` joins it inside loaded parallel slices (red in one, green alone).
Both are the other thread's files and were left alone.

**Nothing is committed — committing and pushing remain the user's call.**

## The skeleton family's bow — `RangedBowAttackGoal` (done)

The roster expansion gave every one of the 90 living types its real stats and
its family's generic goal, and named the abilities a row cannot express — among
them the five archers: `skeleton`, `stray`, `bogged`, `parched` and
`wither_skeleton` all said "fires arrows (the ranged goal is not modelled)".
They walked to the player and swung an empty hand.

`world/mob.cpp` now runs vanilla's `RangedBowAttackGoal` as the sixth goal:

- Inside **15 blocks** (`distanceToSqr`, the same perceived-distance measure the
  melee reach uses), with the target **visible** (`Mob::target_visible`, which
  the target selector already refreshes from `hasLineOfSight`), a bow-armed mob
  stands still (`Navigation.stop`), faces the player and looses one arrow every
  **20 ticks**. Losing the sight or leaving the radius turns the next tick back
  into a chase; the target itself is kept for the unseen memory.
- The aim is `AbstractSkeleton.performRangedAttack`'s: target the player's
  one-third height, add `horizontal * 0.2` (the lift that fights the arrow's
  drop), start at the shooter's eye, and shoot at **1.6**. The report carries
the yaw/pitch; `session.cpp` builds the arrow.

The arrow is *the same entity a player's bow spawns* — `shoot_arrow` with the
mob as owner, `loosed.power = 1.6 / 3.0`, an exact aim (the inaccuracy roll is
not modelled: this server carries no difficulty for `14 - difficulty * 4` to
read). That shares the flight, the tracking gate, the ground bury and the
impact; two things the owner id forced:
- the damage source's name is resolved through a mob as well as a player
  (`shooter_name_for_entity`), so a skeleton's kill reads "Skeleton";
- `hurt_mob` attributes every named attacker as a player kill, which is true
  for a player's arrow and false for a skeleton's: the projectile sink clears
  `killed_by_player` when the owner is not a player.

**Verified.** `tests/mob_test.cpp` (`test_ranged_attack`) pins the goal, the
first shot's eye origin, yaw and upward pitch, the twenty-tick interval, the
out-of-range chase, the sight break mid-fight and the pig negative control.
`tests/skeleton_arrow_test.py` (`ctest -R skeleton-arrow-wire`) proves the wire
half: a pig at the same distance never shoots, a summoned skeleton's Add Entity
of type 6 starts at its eye, the arrow's position syncs advance, and the hit
lands as a `set_health` drop after the player's packet clock applies it.

**Limits.** The five names are a hand list in `mob.cpp` (the generated table has
no "goal" column); the bow is not equipped as a visible item, so no client-side
arm animation accompanies the shot; and the inaccuracy spread above is the one
number the goal does not reproduce.

## Milestone K — the world generator (done)

### What it means

Milestone K is the **noise stage** of the overworld: `noise_settings/
overworld.json`'s density router, evaluated at seed 42 and made **byte-identical
to the 26.2 server** for two reference chunks. It is different in kind from
every milestone before it. Light, fluids, redstone and combat are ports of Java
classes with tests written beside them; here the *judge* is the game's own
output — a per-cell grid the server itself produced — and the port has to
reproduce it exactly, cell for cell. The plan's Phase-4 row asks for "structures
& worldgen engine reading vanilla JSON (density functions etc.)"; this is the
half of it that can be judged byte-for-byte without running the feature
decoration stages.

Nothing in the terrain pipeline is hand-transcribed arithmetic. The router is
**compiled from the pack** into a generated header, and the code around it is a
port of the classes that evaluate it (`NoiseChunk`,
`NoiseBasedChunkGenerator.doFill`, `Aquifer`, `OreVeinifier`).

### The generated table

`tools/gen_worldgen_table.py` reads the 26.2 data pack and emits
`src/world/worldgen_table.h` (a generated file, `clang-format off`):

- the **15 router entries** (`kWgRouter`), each an index into the node list;
- **330 density-function nodes** (`kWgDfs`) with a 32-kind `WgDfKind` tag, child
  indices and literal operands (`i0..i3`, `d0`, `d1`);
- the **19 named density functions** (`kWgNamed`), so a test can name a subtree
  (`minecraft:overworld/sloped_cheese`) and read its value at a point;
- **63 noise parameter sets** (`kWgNoiseParams`) and their **202 amplitudes**,
  each with its `firstOctave`/`amplitudes`/`legacyRandomSource` exactly as the
  pack spells them;
- **118 cubic splines** and their **430 points**, with the spline's coordinate
  functions as graph nodes — so a spline is *walked*, not special-cased.

Constants are emitted as **C++ hex float literals**, not decimal prints, so a
literal like `0x1.5bf0a8b145769p+1` carries the pack's exact double rather than a
rounded one.

### The seed stack

`src/world/worldgen_random.{h,cpp}` is the whole "what does this seed mean"
chain, pinned by the fixture's primitive rows:

- `Xoroshiro128PlusPlus` with vanilla's golden-ratio seeds
  (`0x9E3779B97F4A7C15` / `0x6A09E667F3BCC909`);
- the **Stafford-13 mix** (`0xBF58476D1CE4E5B9`, `0x94D049BB133111EB`) and
  `upgradeSeedTo128bit`, both mixed and unmixed;
- `seedFromHashOf`, which is **MD5 of the name** with the two halves read
  big-endian — the one place the engine's existing OpenSSL dependency is used for
  something other than TLS;
- `PositionalRandomFactory`/`forkPositional`, `RandomSource.create`'s mix, and
  the sampled widths the game actually consumes: `nextDouble` = `nextBits(53) *
  1.110223e-16`, `nextFloat` = `nextBits(24) * 5.9604645e-8`.

### The evaluator, and where the faithfulness lives

`src/world/worldgen_density.{h,cpp}` does not evaluate the router as written:
`NoiseChunk` rewrites it first, and the port mirrors the rewrite. The five
stateful markers become real caches keyed as vanilla keys them — `interpolated`
(a `(cellCountXZ+1) × (cellCountY+1)` lattice with a lerp), `flat_cache` (an
eagerly filled `(noiseSizeXZ+1)²` grid at y = 0), `cache_2d` (a one-entry x/z
memo), `cache_once` (a counter memo plus a whole filled array keyed on the array
counter), and `cache_all_in_cell` (the 4 × 4 × 8 cell the fill loop reads back)
— while `blend_density`/`blend_alpha`/`blend_offset`/`beardifier` collapse to the
empty-world values. A wrapped node answers from its cache only when the context
is the chunk; asked a bare point it falls straight through to its child, which
is exactly how the aquifer's own noise reads stay uncached.

`src/world/worldgen_chunk.{h,cpp}` is then `NoiseBasedChunkGenerator.doFill` plus
its two `BlockStateFiller`s: the per-chunk aquifer (a lattice of aquifer centres,
the four nearest kept, their pressure difference compared against local density)
and the ore veinifier (copper above y 0, iron below y -8). It writes the layout
the fixture holds — `blocks[(x*16 + z) * 384 + (y + 64)]`, one `WgNoiseBlock`
code per cell.

The numerically sensitive translation units (`worldgen_noise.cpp`,
`worldgen_density.cpp`, `worldgen_chunk.cpp`, and later the biome stage's
`worldgen_biome.cpp`) are compiled with `-ffp-contract=off`. Java evaluates
`a * b + c` as two rounded operations; a compiler free to fuse them into one FMA
would break the bit-exactness, so contraction is pinned off for exactly those
files.

### How it is verified

The judge is a Java probe, `tools/gen_worldgen_dump.py`, which compiles a small
program against the 26.2 `server-26.2.jar` and the Bundler libraries, boots the
real `RandomState` and dumps the files now committed to
`tests/fixtures/worldgen/` (the biome artifacts are described in the biome
stage's own section below):

| fixture | what it pins |
|---|---|
| `primitives.tsv` | 373 lines: the random primitives, the positional factories, the double/float conversions |
| `named.tsv` | all **35 named functions** in the density registry (the 16 `minecraft:overworld/*` ones, plus the amplified and large-biomes variants, `end`, `nether`, `shift_x`, `shift_z`, `y`, `zero`) at 99 points each |
| `router.tsv` | **2,640 rows**: all twelve router entries at 5 × 11 × 4 points, seed 42 |
| `interpolated_seed42_c{0_0,-1_-1}.tsv` | 1,664 rows each: `getInterpolatedNoiseValue` at 8 × 26 × 8 points |
| `noise_seed42_c{0_0,-1_-1}.bin.gz` | the whole 16 × 16 × 384 cell grid, one byte per cell — 98,304 cells each |
| `noise_meta.tsv` | the state-code map (0 = air … 9 = raw iron) |
| `biome_parameters.tsv` | the overworld multi-noise preset: 7,594 parameter points in the game's own order |
| `biomes_seed42_c{0_0,-1_-1}.tsv` | 1,536 biome cells per chunk: the six quantized climate coordinates, the game's biome answer and a brute-force cross-check |
| `biome_meta.tsv` | the per-chunk cell and RTree-vs-brute-force counts |

`tests/worldgen_test.cpp` (ctest `worldgen`) checks all of it: the noise-stage
cases below plus the biome stage's own cases (added later; the suite is
**151,413 checks** now), ending the noise part with

```
noise_seed42_c0_0.bin.gz: 98304 cells byte-identical
noise_seed42_c-1_-1.bin.gz: 98304 cells byte-identical
```

Two chunks, chosen so the comparison is not flattering: `(0, 0)` and `(-1, -1)`
straddle the origin, so their chunk-local bounds differ and the two covered
regions sample different aquifer lattices and different ore-vein phases.

### The bugs the byte-exactness found

Two, and both were in the harness or the graph rather than in the arithmetic:

1. **The probe dumped every named function with an unwired noise.** Vanilla's
   registry functions are *unwired*: a `NoiseHolder` carries a null
   `NormalNoise` and `getValue` answers 0.0. Only the `mapAll` copy `RandomState`
   builds for the router has its noises attached. The first `named.tsv`
   therefore had every noise evaluating as 0 and still looked "plausible". The
   probe now wires the functions the same way `RandomState`/`NoiseWiringHelper`
   does.
2. **`IntervalSelect` handed out children the wrapper memo never saw — the real
   root cause of everything.** In the wrapped graph, an atomic that returns
   child references was indexing the *wrapped* node vector with *raw table*
   indices instead of resolving them through the memo. One bug, three symptoms:
   81 `final_density` low-Y router rows, the named-function mismatches
   (`caves/entrances` at all 99 points, `caves/spaghetti_2d` at 3), and both
   chunk fills (3,557 and 1,957 wrong cells of 98,304). Fixing the child
   resolution fixed all three at once. (A drafted theory about a shared
   `CacheOnce` slot around nodes 124–126/188/268 was superseded by this.)

### Honest limitations

- **This is the noise stage only.** No biome placement, no surface rules
  (`SurfaceSystem`), no carvers, no features, no structure placement or
  `Beardifier`. The `beardifier` node is wired to 0.0 because with no structures
  it *is* 0.0 in this stage; a world with structures would need it.
- **The two `legacy_random` nether noise sets are not built.** They come from
  data-pack parameters and need a `LegacyRandomSource` port the engine does not
  have. They are unreachable from the overworld router, so no test can judge
  them; `worldgen_state.h` says so at the construction site.
- **`preliminarySurfaceLevel`'s memo is omitted.** Vanilla keeps it in a
  `Long2IntOpenHashMap`; every input to it is pure, so the memo is a performance
  detail and not a semantic one, and the port computes the value straight
  through.
- **One seed, two chunks.** The fixture is seed 42 and the two chunks above.
  That is a strong check — 196,608 cells agree — but it is one seed.

### The integration — generated terrain for a joining player (done)

The milestone above ends at a byte grid. This connects it to a live session:

- **`--worldgen <seed>`** (`src/main.cpp`) serves the generator through the
  in-memory store. `MemoryWorld` gained an optional `WgOverworldGenerator`, and
  `world/generated_chunk.{h,cpp}` is the bridge from the stages' ten codes and
  per-cell biomes to a `Chunk` — a per-section palette from what the section
  really holds, heightmaps and ticking counts. `--world` and `--worldgen` are
  mutually exclusive, and a generated world reports `is_flat=false` on join.
- **A miss is terrain, not nothing.** With a generator, `load_chunk` fabricates
  the column (a read does not store it), `modify_chunk`/`set_block_state`
  materialise it — built *outside* the world lock, since one column is tens of
  milliseconds of noise (the noise fill measured ~21 ms/chunk; the bridge adds
  the palette/cells pass and the ~5 ms derived-store rebuild) and the lock is
  every connection's — and `has_chunk` answers true even before that. That last
  one is what makes the light ring build the eight
  neighbours of a relight instead of skipping them as air: correct edge light
  needs their blocks. Each neighbour is generated once and stored; the ring then
  relights from real columns.
- **Spawn without a level.dat.** A generated world has no level.dat to read a
  spawn from, so `generated_world_spawn` walks chunks in rings from the origin
  and takes the first dry column above sea level — seed 42's spawn is
  **-12, 64, -16**, on the shore of an origin chunk that is open ocean.
- **The read-side edge.** The per-tick reads that must not force a
  tens-of-milliseconds generation for every chunk in view
  (`random_tick_sections`, the light-level reads, the height reads for a column
  nobody has stored) keep the void world's answers until the column is
  materialised, which streaming does. The one read
  that cannot lie about terrain, `biome_name_at`, answers the biome source's
  own answer for the cell (climate only — it does not depend on the column yet)
  without materialising.
- **Verified.** The `worldgen` C++ test grew the bridge and world-store cases,
  and a new wire test, `worldgen-wire`, joins `--worldgen 42` and judges the
  *streamed* chunks against the same vanilla dumps the milestone was accepted
  on: 98,304 cells per chunk mapped from network block-state ids back to the
  game's own canonical state names (name and properties), each chunk's 768
  heightmap entries against the blocks, per-cell biomes, plus computed sky
  light (and no block light on those two chunks, whose carved terrain holds no
  emitter). `(0,0)` and `(-1,-1)` both match, and the join takes ~2 s.

**The served column is the decorated one.** `MemoryWorld::generate_chunk`
bridges `fill_generated_decorated_chunk`, so what a joining client receives is
vanilla's `buildSurface` output with `applyCarvers` over it and this engine's
feature stage on top: grass and dirt where the biome rules put them, sand and
sandstone on beaches, snow and ice in the cold, deepslate below y 0, the cave
and canyon systems — and the biome's own ores, trees, lakes and vegetation.
Both light layers are computed from the decorated cells, so a lava lake the
feature stage leaves reaches a client lit rather than dark.
The C++ parity test still re-runs all twelve `surface_seed42_c*` dumps through
`fill_generated_surface_chunk` (1,179,648 blocks and 18,432 biome cells
state-identical) and both `carved_seed42_c*` dumps through
`fill_generated_carved_chunk` (196,608 blocks and 3,072 biome cells). The wire
test compares the two chunks the spawn batch carries against the carved dumps,
which is why it asks the same binary for the carved arm
(`PLUSMC_WORLDGEN_STAGE=carved`): the decoration stream is this port's own, so
a decorated chunk has no vanilla dump to be compared against.
`docs/WORLDGEN_PARITY.md` records what that boundary does and does not include.

Honest limits of the integration: only the shipwreck pieces are applied to a
served column (so no villages, temples or mineshafts yet), the decoration
stage's random stream is this
port's own (so the ores and trees are shaped by the same rules but are not
byte-identical to the game's), no disk persistence (mutations live in the
process, like the void world's), and
a relight's first look at a chunk generates its eight neighbours — bounded
work, once per chunk, but the reason a fresh join's first seconds are
generation-bound. A chunk that came in only as a relight neighbour carries
terrain before it carries light; the send path lights it when it is sent,
which leaves a tick or two in which the spawn pass can see real, unlit surface
terrain.

### Verified

- `tests/worldgen_test.cpp` (ctest `worldgen`): **152,191 checks**, both
  reference chunks byte-identical, the biome parameter/search/fill fixtures,
  all twelve post-surface dumps through the stage *and* through the server's
  chunk bridge, both post-carver dumps through the carve stage *and* through
  the bridge the served column uses, and the store cases. Registered in the root `CMakeLists.txt`;
  the CI `ctest` run picks it up with no label filter.
- Ctest `worldgen-wire`: a raw 26.2 client joins `--worldgen 42` at
  `--view-distance 1`, the 9-chunk spawn batch is decoded with
  `tools/chunk_decode.py`, and `(0,0)`/`(-1,-1)` agree cell for cell.
- The four numerically sensitive translation units build with
  `-ffp-contract=off` (`src/CMakeLists.txt`).
- Nothing else in the suite changed; `worldgen` is deterministic (no wire, no
  threads, no time).

### The biome stage — placement, not plains (done)

The noise stage ended with a byte grid whose every column carried the same
biome; the streaming milestone inherited that as "plains everywhere". This is
the stage that actually places biomes: `MultiNoiseBiomeSource` over the
`minecraft:overworld` multi-noise preset.

**The search space is dumped, not transcribed.** `OverworldBiomeBuilder` emits
**7,594 parameter points** (five temperature bands × five humidity bands, the
weirdness slices, the erosion/continentalness wilderness, and the underground
additions). Re-implementing that builder in C++ would be a second chance to get
a boundary wrong, so `tools/gen_worldgen_dump.py` now reads the preset out of
the game's own registry into `biome_parameters.tsv`, and
`tools/gen_biome_parameter_table.py` transcribes that into the generated
`src/world/worldgen_biome_table.h` (the same pattern as `worldgen_table.h`).
The rows cross-check against the advertised `worldgen/biome` listing: all 55
biomes the preset names are in the client's registry, and the 11 advertised
biomes it does not use are reported, not silently dropped.

**Selection.** `World.wg_climate_target` is `Climate.target`: each of the six
climate router entries (temperature, vegetation, continents, erosion, depth,
ridges) is narrowed to float and multiplied by 10,000 in binary32, truncating to
a long — the tiny rounding detail is pinned by the fixture. `wg_select_biome`
minimizes `Climate.ParameterPoint.fitness` (the squared interval distance over
the six coordinates, plus the offset's square) over the 7,594 points.

**The search is vanilla's RTree, minus its warm start.** A linear scan would be
~45k interval distances per biome cell and 1,536 cells per chunk, so
`worldgen_biome.cpp` ports `Climate.RTree` — `CHILDREN_PER_NODE = 6`, the
per-dimension center sorts, the `6^floor(log6(n − 0.01))` bucket size (written
as the integer "largest power of six below n", which is the same value without
libm rounding), the min-total-cost dimension pick, and the branch-and-bound
search. The one thing not ported is `RTree.lastResult`, the thread-local
warm-start candidate: it is an accelerator that can only decide *which* of
several tied points wins, and vanilla's own answer then depends on which chunks
a worker thread happened to fill before. Searching cold is deterministic, and
the fixture says the difference does not show up here: `biome_meta.tsv` records
**0 disagreements** between the game's RTree and a linear scan over both
chunks' 3,072 cells.

**Sampling goes through the chunk's caches.** `Climate.Sampler.sample` in the
game's biome fill reads `NoiseChunk.cachedClimateSampler`, whose functions are
the router's wrapped with the chunk-local caches — not the bare algebra. The
port samples the same way: `WgOverworldGenerator::fill_biome_chunk` builds one
wrapped graph per chunk and answers all 1,536 cells through it, and the six
climate functions only contain `flat_cache`/`cache_2d` markers (plus shared
shift functions), whose lookups are exact at a quart-aligned point; the
`cache_once`/`cache_all_in_cell`/`interpolated` markers fall through for a
non-chunk context exactly as vanilla's do. That the two paths agree is not
assumed: the dump's climate coordinates came from the bare router, and the test
compares the wrapped path against them for all 3,072 fixture cells.

**Where it lands.** `fill_generated_chunk` fills each section's 4 × 4 × 4 biome
cells (64 per section, indexed the way `chunk_biome_at` reads them) and builds a
first-appearance palette from the names the section really holds — usually one
to three, and the encoder's biome container handles the multi-biome case
because the bit width is chosen from the palette size.
`MemoryWorld::biome_name_at` for an unstored column now answers
`biome_at_quart(x >> 2, y >> 2, z >> 2)` — the real biome, from the climate
alone, with no column materialised.

**How it is verified.** `tests/worldgen_test.cpp` gained three groups:
`biome_parameters.tsv` against the generated table (7,594 rows), the RTree
search against a linear-scan minimum on 512 deterministic targets (so the tree
is judged off the fixture too), and `biomes_seed42_c*_*.tsv` cell for cell:
each row's six quantized coordinates against `climate_target_at_quart`, its
biome against `wg_select_biome`, its cell against the bulk `fill_biome_chunk`
path, and the first few cells against the single-cell wrapper. The suite is
**151,413 checks** now; the two fixture chunks and the two noise byte grids are
unchanged. `worldgen-wire` decodes each streamed section's biome container and
compares all 64 cells per section against the same dump (so the wire assertions
now cover 1,536 biome cells per chunk instead of "one plains entry").

Regenerate the biome artifacts with:

```
python3 tools/gen_worldgen_dump.py --jar build/_dl/boot/versions/26.2/server-26.2.jar \\
    --libraries build/_dl/boot/libraries --out tests/fixtures/worldgen \\
    --seed 42 --chunk 0 0 --chunk -1 -1
python3 tools/gen_biome_parameter_table.py
```

Honest limits of the biome stage: the preset is the overworld's only (no
amplified/large-biomes presets, no nether), the spawn-target list is carried
only as the preset's data (the spawn search itself is not ported), and the
search's tie order is a documented deterministic choice rather than a
reproduction of vanilla's history-dependent one.

### Standing summary after the world generator — what is left, classified

**There are no known-and-unfixed product defects** found by this work. It is a
capability expansion, and the two defects it found were in its own harness and
graph (the unwired named-function probe, and the `IntervalSelect` child-index
bug — which is this milestone's one bug worth remembering, since a single index
error explained 81 router rows, three named-function mismatches, and both chunk
fills). Both are closed, with red checks before the fix and a byte-identical
chunk after it.

**Unclaimed capabilities (gaps).** The phase-wide list shrinks by the generator:
what remains is — *within* the generator — the *application* of the carried
feature kinds other than ore, and of the carvers and structure pieces (the
surface stage and the feature-stage registries landed with this milestone and
the work appended to it; see the phase status at the end of this file). Advancements, the last of the phase-wide names,
landed as milestone N, and statistics and scoreboards as milestone M before it;
villagers/trading as milestone L. The three earlier lists (the mob layer's
thirty-four ability families; light/redstone/pistons/combat/projectile gaps)
stand as written above.

**Honest limits of the milestone itself.** One seed (42) and two chunks; the two
`legacy_random` nether noise sets are not built; `preliminarySurfaceLevel`'s
memo is omitted as pure performance. All four are in the section above.

**Harness debt.** Unchanged and not this work's files: `breeding-wire` remains
load-sensitive (`join-online` joins it under loaded parallel slices). Nothing
here touches either — `worldgen` opens no socket and uses no thread.

**Nothing is committed — committing and pushing remain the user's call.**

## The mob population across a restart — entity ids that survive a save (done)

### What it means

Milestone I made animals breed, and the references a breeding pair and a
following baby hold are **entity ids**: `BreedGoal.partner` / `mate_entity_id`
and `FollowParentGoal.parent` / `parent_entity_id`. Ids are issued by the run's
counter, and until now the population lived only in the process: a restart
re-issued ids from 1 and dropped every love clock, every post-breeding age and
every parent/partner pointer with them. This work makes the *population* a
saved thing, so an id one goal holds still names the same mob after a boot.

Vanilla's shape is not available to copy here. It gives each entity a UUID and
stores living entities in the world's per-chunk `entities/` region files; this
engine has no entity region writer and no per-chunk entity store at all (the
population is one vector on the tick thread). What the rest of the engine
treats as stable is the numeric id, so that is what the file preserves, in the
only container this world already writes: NBT, gzipped, at the world root.

**The file.** `<world>/mobs.dat`, one unnamed root compound (the same container
level.dat uses, with the same `DataVersion` stamp):

| field | meaning |
| --- | --- |
| `DataVersion` | 4903 — the version `ensure_level_dat` stamps level.dat with |
| `NextEntityId` | the run's entity counter at save time |
| `Mobs` | a list of compounds, one per live mob |

Each row carries `Id` (the point of the file), `Type` (a generated-table name),
`Pos`/`Yaw`/`Health`, the animal clocks (`Age`, `ForcedAge`, `InLove`,
`LoveTime`), the two cross-mob references (`Mate`, `Parent`), `NoActionTime`,
`PersistenceRequired`, and — for a `minecraft:villager` — a `Villager`
compound (type, profession, level, xp, and whether its offers had been built).

**What is deliberately not in it.** Velocity; the AI's target, path and goal
bookkeeping (a target names a *player*, whose entity id is session-scoped, and a
restored goal would chase a stranger); burning and active effects; and the live
per-offer fields of a villager's trade screen (uses, demand, special-price
diff). A villager's offer *list* is rebuilt from its profession and level, and
because the per-entity RNG that picks the rows is deterministic, the rebuilt
rows are the same trades — only the uses reset.

**Where it is wired.** `world/mob_save.{h,cpp}` is the codec and the file: pure
NBT in and out (`mob_population_to_nbt` / `mob_population_from_nbt`) plus the
gzip and the atomic temp+rename that level.dat's writer uses, so a crash never
leaves a torn file. `server/session.cpp` owns the population, so its
`save_mob_population` / `load_mob_population` copy in and out under
`g_mobs_mutex` (the file I/O holds no lock); the load also raises
`g_next_entity_id` above every id the file holds, so a restored reference can
never be re-pointed at a mob that spawns later. `main.cpp` loads once, between
`set_server_world` and the listener (nothing has spawned yet, so the file is
adopted whole), and saves on the same autosave cadence as the chunks and once
more on shutdown. That side of the listener is a contract, not a convenience —
a join served before the load adopts nothing (see the advancement store's "The
race the load was on the wrong side of") — and `ctest -R startup-order` pins
this file and `<world>/advancements.dat` to it from the server's own log. Only a disk-backed `--world` has a save file: the void and
`--worldgen` worlds live for the process.

`/mobs` gained `/mobs list` for this: one line per mob —
`minecraft:cow#3 at 1.90,64.00,0.50 age=0 love=587 mate=4 parent=-1`, plus a
villager's `profession= level= xp=` — which is how the state is read back off
the wire (the default tally is unchanged).

### How it is verified

- `tests/mob_save_test.cpp` (`ctest -R mob_save`) pins the codec: a full
  population round-trips through `nbt::serialize` → `nbt::parse` with ids, the
  love clocks and the reciprocal `Mate`/`Parent` references intact, a stale
  `NextEntityId` is raised above the file's own ids, the villager's offers
  rebuild to the *same rows* the live level-ups built, a row missing its id,
  type or position (or with an unknown type name, or not a compound) is skipped
  rather than failing the population, and only a root that is not this file at
  all is rejected.
- `tests/mob_persistence_test.py` (`ctest -R mob-persistence-wire`) drives the
  real wire: two cows are summoned six blocks apart, each walled into a stone
  pen (so they pair — the partner scan is a distance test — but can never close
  the three blocks the breed itself needs), fed to `setInLove`, and read back
  through `/mobs list`; the server is shut down and
  rebooted on the same world directory, and the second boot shows the *same two
  ids*, the same types, the same positions, a still-running love clock
  (`0 < love <= before`) and the same reciprocal `mate` links; a cow summoned
  after the restart takes a brand-new id (the player's own session id is
  allocated from the same restored counter, which is why the fresh cow lands
  two above the saved maximum).
- The persistence pen is deliberately two cells thick (a 3x3 interior): the
  save/load round trip reads the position back, and a mob whose box overlapped a
  wall at the save instant would be unstuck by the load (measured: a 1-cell pen
  put the cow at y=66 after the restart). The hold check is therefore
  containment inside the ring, not stillness — an in-love cow keeps a live path
  to the partner outside and paces the interior — and the position clause is a
  few-block neighbourhood, which a fresh spawn or a fall-through still fails.

### Honest limits

The file is this engine's own: a vanilla server does not read `mobs.dat` and
this server does not read vanilla's `entities/` regions, so a world round-tripped
through vanilla loses the population either way (`docs/PHASE4.md` records the
schema precisely so a converter could bridge it later). Only *mobs* are saved
here: experience orbs, arrows, thrown potions and primed TNT are gone on restart
(they are short-lived by design), and a player's own id, inventory and position
still start fresh — the player-scope save file this engine does have is
milestone N's advancement store (`<world>/advancements.dat`, a separate file
with its own schema). `mobs.dat` and the
region files are written independently and each atomically, so a crash between
the two saves can leave blocks and mobs from different instants; there is no
single transaction across them. Transient state listed above (velocity, AI
targets, effects, villager offer uses) is documented loss, not a bug.

**Harness debt.** `breeding-wire` remains load-sensitive: it was red inside a
`ctest -j8` slice and green alone in 100.27 s. Unrelated to this change (it
never reads `mobs.dat`), and left alone.

## Milestone L — villagers and trading (done)

### The model

`world/trade_table.h` is generated from the pack's own `villager_trade` registry
and its profession/level sets, and `world/trade.{h,cpp}` is the arithmetic on
top of it: `MerchantOffer` (its two costs, result, uses, max uses, xp, demand
and special-price diff), `MerchantOffers.getRecipeFor` with vanilla's
`selectionHint` first and the swapped-cost retry, `addOffersFromTradeSet`'s
weighted pick for a profession's level-up, and `MerchantOffer.take`'s
shrink-the-payment rule. The displayed cost is
`base + max(0, floor(base * demand * priceMultiplier)) + specialPriceDiff`,
clamped to the stack size; cost B is never demand-modified.

### The screen

`server/session.cpp` owns the merchant menu the way it owns every other one:
`open_merchant_window` checks `Villager.startTrading`'s two gates (this player
is the villager's `trading_player`, and the villager has offers), sends the
screen, the 39 slots and then the offers packet; right-clicking the same
villager again opens nothing. `select_trade` records the selection hint and
moves that offer's cost out of the player's inventory into the payment slot;
`update_merchant_result` mirrors `MerchantContainer.updateSellItem` (including
the swapped-cost retry and the out-of-stock skip); taking the result is the
trade — `MerchantResultSlot.onTake` consumes the payments, `notifyTrade` ticks
the uses, raises the villager's xp and arms the level-up clock, which is held
while the screen is open (`AbstractVillager` only ticks it for a non-trading
player). Closing returns the payments (`MerchantMenu.removed`) and releases the
villager through `stopTrading`.

### How it is verified

- `tests/trade_test.cpp` (`ctest -R trade`): the generated rows and their
  registration order, the offer arithmetic (demand, special price diff, both
  cost slots), `getRecipeFor`'s hint/swap/out-of-stock branches, the trade-set
  pick's weights and duplicates rule, `take`, and the profession/level-up
  tables.
- `tests/villager_test.py` (`ctest -R villager-wire`): summons a
  `profession=farmer` villager, opens the screen over the real wire and checks
  the menu type, title, the two farmer/1 rows and every offer field; selects a
  trade and watches the cost move; takes the result and reads the trade back —
  the payment 64 -> 63, the offer's uses 1, the villager's xp 1 — then runs the
  same trade again; closes the window and requires the payments back in the
  player menu; and summons a `profession=none` villager that answers with the
  unhappy counter and no screen.

### Honest limits

- **No job sites.** Workstations are not modelled, so `MerchantOffer.updateDemand`
  has no caller and no offer ever restocks; a villager levels up from trade xp
  and sells the new level's rows, but its demand and stock only ever climb in
  one direction.
- **No gossip.** The special-price-diff plumbing exists (a failed trade can
  move it), but the gossip/reputation events that set it in vanilla are not
  modelled.
- Screen titles are plain strings (the profession's English name), not
  components.

## Milestone M — statistics and scoreboards (done)

### Statistics

`world/stats.{h,cpp}` is the registry and the counter, written to vanilla's
orders because the wire is made of them: the nine `StatType` ids in `Stats`'s
field order, the 77 custom stats in `CustomStat`'s, and the stat's value half as
that type's own registry id (item, block, entity type, custom-stat id). Block
ids are the block registry's rank in `block_states.h`'s first-appearance order
(verified against the registry head: air 0, stone 1, dirt 9, cobblestone 12).
`Stat.buildName` produces the criterion names a scoreboard objective can track
(`minecraft.mined:minecraft.stone`), and `award_stats` streams a player's
changed counters exactly as `ClientboundAwardStatsPacket` lays them out.
Mining, crafting, item pickup/drop, entity kills, deaths and play time award
through it.

### The scoreboard

`world/scoreboard.{h,cpp}` is the model: objectives (criteria, display
name/format, render type, display slots), scores with their display/locked
number formats, and teams. Two behaviours are ported deliberately: an objective
is only *tracked* once a display slot shows it, and tracking starts by sending
the objective, its slots and every score it already carries; and every mutation
is mirrored into a change log whose entries are the packet decisions
`ServerScoreboard` would make, so the session can fan out the same packets
without the model knowing a socket exists. `server/scoreboard_packets.h` builds
them; `/scoreboard objectives|players|teams` drives the model.

### How it is verified

- `ctest -R stats`: the registry orders, the counter's clamping, `buildName`,
  and the `award_stats` entry encoding.
- `ctest -R scoreboard` / `-R scoreboard-packets`: criteria parsing (including
  the 77 * 3 + 2 stat criteria), the tracked-objective rules, display-slot
  transitions, score add/set/remove/reset, team membership and options, and the
  packet bytes for each change kind.
- `ctest -R scoreboard-wire`: two clients over the real protocol — an objective
  and its scores appear on a client only once displayed, the scoreboard packets
  decode, and a stat award moves the objective that tracks its criterion.

### Honest limits

- **Advancements are milestone N**, not this one: this milestone's model knows
  nothing about them (see the section appended below). The recipe-book grant
  that vanilla rides on advancements is a documented gap, not a silent one —
  and when milestone N landed it became the per-player *known set* below.
- Display names, prefixes and suffixes are plain literal text, not components.
- **Teams are model-and-packets only**: nothing in gameplay reads a team yet,
  so friendly fire, collision and visibility rules are not enforced.
- **Scoreboard persistence is written** (`<world>/scoreboard.dat`,
  world/scoreboard_save.h): the objectives (criteria, display name, render
  type, display-auto-update), every score with its lock, the display slots and
  the teams with their members are saved on the autosave, the backup and the
  shutdown, and a joining client is handed the restored board by
  `send_initial_scoreboard` (`ctest -R scoreboard-persistence-wire`). Display
  names, prefixes and suffixes are still plain strings in the file, matching
  the model's own limitation above.

## Phase 4 follow-up — dropped items as real entities (done)

### The defect

A block's drop was *spawn-and-forget*: `spawn_item_drop` built an Add Entity and
a Set Entity Data packet, broadcast them and kept nothing on the server. The
client drew an item that did not exist — it never fell, never merged, never
expired, and, the one a survival player meets at once, **could never be picked
up**. Break stone and the cobblestone sat where it was drawn; the user's live
acceptance found this before any test did, because every wire test had asserted
the spawn packets and let the rest go.

### The model

`src/world/item_entity.{h,cpp}` is a port of vanilla's `ItemEntity`, on the same
terms the orbs and projectiles were ported — every constant and branch named to
its decompiled source:

- gravity 0.04 (`getDefaultGravity`) and air drag 0.98 (`Entity.getAirDrag`),
  with the ground friction (0.98 * 0.6, the default block's) while it rests;
- the move gate (`ItemEntity.tick`, line 149): only an airborne, still-sliding
  or every-fourth-tick item runs `move`, which is what keeps a field of drops
  cheap;
- the ground bounce (`movement.y < 0 -> multiply(1, -0.5, 1)`) and the
  6000-tick lifetime;
- the merge scan (`mergeWithNeighbours`): the box inflated by (0.5, 0, 0.5),
  due every 2 ticks while the item has just crossed a block boundary and every
  40 otherwise, `areMergable` = the same item with the same modelled components
  and both counts fitting the stack's *own* `getMaxStackSize()`;
- the pickup (`playerTouch`, line 337): the delay, the overlap against the
  player's box inflated by (1.0, 0.5, 1.0) — `Player.aiStep`'s touch area, not
  the item's own box — the inventory accepting the stack first, and only then
  the entity shrinking (`setItem`) or vanishing (`discard`).

`setItem` marks `DATA_ITEM` dirty, so a merge's survivor and a partial pickup's
remainder are re-sent to every viewer from the next tick's report.

### The three starting delays

`spawn_item_drop` started every source with the same delay. The decomp splits
them, and the split is user-visible, so the code now does too:

| source | vanilla | delay |
| --- | --- | --- |
| a block's drop (`Block.popResource`) | `setDefaultPickUpDelay()` | 10 |
| a player's or mob's drop, incl. death loot (`LivingEntity.createItemStackToDrop`) | `setPickUpDelay(40)` | 40 |
| a container's spill, e.g. the brewing stand's remainder (`Containers.dropItemStack`) | none | 0 |

The nine drop call sites are classified by which vanilla function they model:
four block-drop sites keep 10, the mob-death, player-death, hand-throw and
full-inventory-overflow sites take 40, and the brewing remainder takes 0.

### The wiring

`session.cpp` keeps the registry (`g_items`, under the same hand-over-hand lock
rule as the mobs and orbs), ticks it in `tick_world` right after the orbs and
before the mobs, and fans out each batch's position syncs, DATA_ITEM updates and
despawns. A pickup is *queued*, not applied: the world tick can see a touch but
the inventory belongs to a session, so the touch travels as two ids and lands in
`drain_item_pickups` on the survival tick — re-reading the live entity under the
registry lock, adding to the inventory first, and only then broadcasting
`take_item_entity` and the menu resync, exactly `ServerPlayer.take`'s two halves.
A joining client gets the live drops in its join burst (`send_live_items`), the
way `ServerEntity.sendPairingData` pairs a new viewer with the entities around
it.

### How it is verified

- `tests/item_entity_test.cpp` (`ctest -R item_entity`, 72 checks) pins the
  simulation: the fall and landing, the merge rates and the per-stack limit, the
  lifetime, the delay countdown, a partial pickup's dirty DATA_ITEM.
- `tests/item_pickup_test.py` (`ctest -R item-pickup-wire`) drives the real
  wire: a destroyed block's drop spawns and falls, a second drop merges into it
  (DATA_ITEM counts and the despawn), the bot standing three blocks away
  collects nothing, and walking into the cell drains the touch, sends
  `take_item_entity` naming the drop and the bot, and resyncs the hotbar.
- The Tier-A gate walks into its drop before leaving it and asserts the same
  packet, which is the hole that let the defect ship.

### The creative drop

`set_creative_slot`'s negative slot is the creative screen's "throw this stack
out" and it used to be discarded: the handler's range check returned before the
slot could be read as anything but a write, so a creative client that dragged an
item out of its inventory lost it. Vanilla's
`ServerGamePacketListenerImpl.handleSetCreativeModeSlot` calls
`player.drop(stack, true)` for `slot < 0`, and that is a real `ItemEntity` — the
same body the block drops already spawn through.

The throw keeps the whole stack (components included; a dropped enchanted book
or potion is not a renamed plain one), starts at `getEyeY() - 0.3` rather than a
block's centre, takes `Player.drop`'s scattered launch (a direction drawn from
the full circle, a speed up to 0.5, a constant 0.2 up) and the 40-tick pickup
delay every player drop gets. A negative slot writes no inventory slot, so no
`container_set_slot` follows it. `spawn_stack_drop` is the new seam: an exact
position, an explicit velocity and a whole `ItemStack`, with `spawn_item_drop`
as its name/count block-drop shorthand.

`ctest -R item-pickup-wire` now throws a three-dirt stack at slot -1 and pins
the spawn's position (the eye height less 0.3, not a block centre), its
DATA_ITEM (all three, not one), the absence of a slot write, and the fall and
rest that follow — the same entity path the block drop takes.

### What it changed in older tests

Drops being real entities means no test can treat a drop as decoration:

- `brewing-wire`: the surplus dragon's breath's glass-bottle remainder is a
  `Containers.dropItemStack` spill (delay 0), so the bot walks it into its stack
  on the way to the second stand — seven bottles, not six.
- `health`: the death's drop is real too, but that test's world is an empty
  Anvil world and its scripted bot hovers at the spawn point; by the time the
  40-tick delay is up the drop has fallen out of the inflated player box, so the
  `/give`'d beef still stands alone. Its expectations are the pre-feature ones,
  now with the reason written down.
- `effects`: `/give`'s shield lands wherever the hotbar has room (the death drop
  may or may not be back yet), so the step selects the shield's actual slot
  instead of assuming hotbar 0.

**Harness debt.** `villager-wire` and `breeding-wire` remain load-sensitive
(seen red under a loaded run, green alone); neither assertion touches items.

## Phase status at the surface stage

The worldgen surface pass is now verified the way the noise stage is: seed 42's
`surface_seed42_c*` fixtures — twelve biome-shaped chunks, 1,179,648 cells —
compare **state-identical**, and `ctest -R worldgen` reports all 152,191 checks
green. Three defects came out of it, all fixed:

1. **`WgSimplexNoise` read its permutation table unmasked.** Vanilla's
   `p(int)` is `p[x & 0xFF]`; the port indexed the 512-entry array directly, so
   the `ii + p(jj)` indices (which really do reach past 255) read the zero
   half. Six rows of `surface_noise.tsv` pinned it, and the same table's wrong
   values were feeding `Biome`'s frozen-modifier temperature, which is why the
   fix also moved the iceberg edges.
2. **The ore veinifier ran with a point context.** Fixed in the previous
   session: the `Interpolated` wrapper needs the chunk's interpolated context,
   not a fresh point context (see the noise-stage notes).
3. **`frozenOceanExtension`'s water branch was inverted.** The decompiled guard
   is `if (<air place> && (!water || y <= bottom || y >= sea || bottom == 0 ||
   !(rnd > 0.15))) continue;`, so a water cell is placed only when *every*
   disjunct is false — strictly inside the iceberg's vertical span and inside
   the 85% draw. The port had the first two terms as placement conditions and
   glazed the iceberg's submerged skirt (262 cells at first, 200 after the noise
   fix). With the chain written as vanilla writes it, `surface_seed42_c201_442`
   is byte-identical and the whole fixture set passes.

The wire suite was corrected in the same pass:

- `villager-wire` asserted the result slot **empties** after a trade. Vanilla
  does not: `MerchantResultSlot.onTake` writes the shrunken payment back
  (`slots.setItem(0, buyA)`), and `MerchantContainer.setItem` re-runs
  `updateSellItem` for a payment slot, so the same click re-derives the next
  result whenever the payment still covers it. The test now asserts the
  re-derivation (and its close step reads the player-menu
  `container_set_content` resync `close_open_window` sends, rather than a
  per-slot update). The earlier reading that `menu_has_result` blocked merchant
  takes was wrong: the trade executed; the refill merely looked like a
  non-consumed slot.
- `mobs`'s second-client smash steps re-park the bystander against the victim's
  freshest synced position immediately before the blow and retry only when the
  victim strolled out of the attacker's reach — a setup miss, not a result.
- `fluid-resume-wire`, `redstone-wire` and `fluid-retract-wire` read their
  first `/setblock`'s reply out of a fixed 0.5 s window. In the sanitizer build
  the server can take seconds to reach the command, so the window collected
  silence and the assert fired on a command that had not run yet. Their
  `setblock` helpers now poll in 0.1 s slices until the cell's own update
  arrives (a 10 s deadline), which removes the sanitizer failure and lets a
  Release run return as soon as the broadcast lands rather than waiting the
  window out.

**Phase 4's named raid/boss gaps are closed.** The wither's
encounter (spawn shield, skull volley, side heads, passive regeneration and
half-health armour), the dragon's (crystals, healing, perch and phase AI) and
the raid (an omen, a villager trigger, three waves and hero of the village)
each have their own wire test —
`wither-fight`, `dragon-fight` and `raid` — and are described at the end of this
file. `tier-b-gate` walks only the boss-bar HUD rather than re-walking those
encounters, which is a test-scope choice, not a missing feature. The
carvers are applied and served, every configured feature kind including the
fossils is applied, and every structure family now has a piece builder — the
bastion, end city and nether fortress are pinned but not applied, because this
engine generates the overworld only — see *"The phase gate"* at the end of
this file.
(The phase's own gate —
`tier-b-gate` and the Tier-C coverage ledger — is in place.)
Advancements — milestone M's other half — landed as milestone N (the section
appended to this file) and are no longer open. **Verified state at this point:**
the Release suite is 93/93 (`ctest -j4`). **Harness
debt:** the wire tests remain timing-sensitive under a fully loaded
`ctest -j4`; the failures seen there were worked test-by-test (the item-entity
pickup changes changed what several older tests can assume about dropped
items, and the three fluid/redstone tests now wait for their command's reply
instead of a fixed window).

## Milestone N — advancements (done)

Milestone M's other half, and the last phase-wide name on the list. Vanilla's
advancement system is three things — a registry the pack supplies, a per-player
progress model, and a client that draws the tree — and all three are here.

### The registry is data, not code

`tools/gen_advancement_table.py` compiles every `advancement/**/*.json` in the
26.2 pack (1,688 files) into `src/world/advancement_table.h`: **3,689 criteria**
and **126 displays**. The generator resolves what the runtime must not: `#tag`
references are expanded to concrete item and entity keys, a recipe id is carried
as the pack wrote it, and a criterion whose *conditions* this engine cannot
evaluate is emitted with the `kAdvConditionUnsupported` flag. Such a criterion
stays in its advancement (the client decodes its name) but never matches. There
are **137** of them — the criteria of the trigger families this engine cannot
see happen (`tame_animal`, `placed_block`, `item_used_on_block`,
`player_generates_container_loot`, ...) plus the condition shapes the modelled
triggers drop (a `location` predicate that is anything but a bare `biomes` list,
an `effects_changed` criterion whose only field is a `source` entity, ...) — and
the unit test counts the number, so a regeneration that changes it fails here
rather than on a client. The display coordinates are
vanilla's own: a port of `TreeNodePosition` lays the tree out at generation
time.

### The model

`src/world/advancement.{h,cpp}` is `ServerAdvancementManager` /
`PlayerAdvancements` / `AdvancementProgress` / `AdvancementVisibilityEvaluator`,
written as the pure model the session drives:

- **`AdvancementProgress`** is one advancement's criteria and the requirements
test over them. A requirement *set* is OR (any member completes it) and the sets
are AND (`AdvancementRequirements.test`), which is why the table carries sets
and not a flat list. `grant`/`revoke` are idempotent and keep the obtained
instant the packet writes as a nullable `long`.
- **`PlayerAdvancements`** is a player's progress map plus vanilla's dirty sets
and flush rule. `flush` answers the `added` / `removed` / `progress` the packet
needs, and only the caller owns the socket. `reset` is true exactly on the first
packet that has anything to say, which is what makes a rejoining client drop its
tree (`PlayerAdvancements.flushDirty`'s `isFirstPacket`).
- **Visibility is the evaluator verbatim**: a node with a display is visible when
it is done, when a descendant is done, or when its parent or grandparent is done
— the three-deep ascendant stack — and a node whose display is hidden or missing
is only ever visible through the done test. That is why a fresh player's screen
is empty and why earning one advancement reveals its branch.

### The packets, and the serverbound half

`src/server/advancement_packets.h` builds `update_advancements` (0x82:
`[bool reset][varint added]{id, Advancement}[varint removed]{id}`
`[varint progress]{id, criterion→nullable instant}[bool show]`) and
`select_advancements_tab`. `tests/advancement_packets_test.cpp` pins both byte
for byte against the 26.2 codecs, the way `scoreboard_packets.h` is pinned. The
client's `seen_advancements` (0x32) is handled: a tab names the displayed root
it selected, the model answers with `select_advancements_tab` only when the
selection actually *changed*, and a null tab is the screen closing.

### The trigger events, and the gameplay that raises them

Twelve events, each with a call site on the gameplay that produces it:

| trigger | vanilla site | this engine's site |
| --- | --- | --- |
| `inventory_changed` | the inventory listener on a changed stack | a result slot's take, `/give`, the item-pickup drain, an equipment change |
| `consume_item` | `Player.eat` on the finishing tick | the eating completion |
| `player_killed_entity` | `Player.killedEntity` | a mob's death with a player killer |
| `entity_killed_player` | `ServerPlayer.die` | a player's death |
| `recipe_crafted` | `ResultSlot.checkTakeAchievements` → `awardUsedRecipes` → `triggerRecipeCrafted` | the craft result slot's take (crafting grid, smithing table, stonecutter) |
| `recipe_unlocked` | `ServerRecipeBook.addRecipes` | the same take, and each `rewards.recipes` key when a completion is drained |
| `bred_animals` | `finalizeSpawnChildFromBreeding`'s love cause | the world tick's newborn loop |
| `villager_trade` | `MerchantResultSlot`'s take | the merchant result slot's take |
| `tick` | `CriteriaTriggers.TICK`, once per player tick | the survival tick |
| `location` | `CriteriaTriggers.LOCATION`, every twentieth player tick | the survival tick's own `tickCount % 20 == 0`, against the biome at the player's position |
| `enter_block` | `ServerPlayer.onInsideBlock`, once per non-air block `Entity.checkInsideBlocks` walks | the survival tick's own cell walk over the player's box, handed over as one set when that set changes |
| `effects_changed` | `ServerPlayer.onEffectAdded` / `onEffectUpdated` / `onEffectsRemoved` | `apply_effect_outcome`, the one sink those three changes converge on |

`tame_animal` is the eleventh name in the enum and has no handler, because every
one of its criteria is `kAdvConditionUnsupported` (taming is not modelled) — so
no advancement depends on a call.

A completion does not pay itself. The event queues the advancement on
`Player::advancement_pending`, and the survival tick drains it: `reward_experience`
is given as points (never orbs), each `rewards.recipes` key is unlocked, the
display is announced in chat when it asks to be (see *the announcement* below),
and then the model's own flush becomes the packet. That split is why the kill and
death events — raised by the *world* tick — can reach a session's socket at all.

### What this session changed

Milestone N shipped with six of the nine wired and **three inert**:
`handle_recipe_crafted`, `handle_recipe_unlocked` and `handle_bred_animals`
were implemented in the model and never called from anywhere, so every
advancement gated on them was unreachable. Closing them needed the state they
read, and that state is what most of this session's diff is:

1. **`bred_animals`, and the `animals_bred` stat beside it.** `Mob::love_cause`
is `Animal.loveCause`: the name of the player whose feeding started the current
love, written by `feed_mob` (the `setInLove(player)` branch, which is why the
function grew a `love_cause` argument) and cleared by `resetLove()`. `MobBirth`
carries it out of `breed_step`, and the newborn loop awards both of
`finalizeSpawnChildFromBreeding`'s cause-bound payouts: `Stats.ANIMALS_BRED`
(the `animals_bred` custom stat, which the registry had a name for and nothing
ever awarded) and the `bred_animals` trigger. Both parents of a birth share an
entity type (`Animal.canMate` compares classes), so the child's type fills all
three of the trigger's entity slots. The cause rides `mobs.dat` beside `InLove`,
as `Animal.addAdditionalSaveData` does — vanilla stores an `EntityReference`
(UUID), and this engine names players, so the field is a name.
2. **`recipe_crafted` / `recipe_unlocked`.** `PlayState::craft_recipe_id` is
`RecipeCraftingHolder.getRecipeUsed()`: the full id of whichever recipe derived
the result slot, written where the result is recomputed (crafting grid,
smithing table, stonecutter — it is cleared with the slot) and read on the take
by `take_recipe_achievements`, which is vanilla's `awardUsedRecipes`: the
`recipe_crafted` trigger, and for a recipe that is not `isSpecial` the
`recipe_unlocked` one through `awardRecipes`. The unlock also rides the reward
path — a drained completion fires it for each `rewards.recipes` key, which is
`AdvancementRewards.grant` → `awardRecipesByKey` → `addRecipes`.
`Player::known_recipes` is `ServerRecipeBook.known`, so a recipe fires the
trigger the first time it is unlocked rather than on every later craft of it. It
gates no packet: this engine's recipe book stays global, every recipe pushed to
every client at join (docs/PHASE3.md), so the set exists for the trigger's
one-shot rule and the join burst's own comment now says that instead of claiming
advancements do not exist.

3. **The trigger counts are counts again.** The public handlers promise "how
many criteria it granted" (`std::size_t`), but the private `grant_matching`
behind them was declared `bool`, so every multi-criterion event reported 1: a
trim's craft grants two criteria (one in each trim advancement) and reported
one, and a cow's birth grants `bred_all_animals`' cow criterion beside
`breed_an_animal`'s `bred` and reported one. No gameplay read the value — the
session's wrappers return void — so nothing behaved differently; the contract
was simply false, and the unit test's `>= 1u` idiom could not see it.
`grant_matching` returns `std::size_t` now, and `ctest -R advancement` pins the
exact counts (1 for `crafting_table`'s one `has_the_recipe`, 2 for the rib trim,
2 for a cow, 1 for a kind no criterion names) — the regression guard for a
count that is collapsed back into a flag.
4. **`animals_bred` is checked over the wire.** The trigger's unit test pins the
model; the counter's award is session code, so the only place it can be seen is
`breeding-wire`, which now asks with `client_command` REQUEST_STATS and asserts
the `award_stats` reply carries `(stat type 8, custom id 34)` with a non-zero
value — the same two registry ids the statistics screen decodes.

### The `location` trigger's biome predicate

The registry carried the pack's 66 `location` criteria as data and matched none
of them. Sixty of those 66 name **one thing**: a `biomes` list, which is the one
`LocationPredicate` field the engine can answer — 55 of them are
`adventure/adventuring_time`'s one-criterion-per-biome challenge and 5 are
`nether/explore_nether`'s. Those 60 are modelled now, end to end:

- **The generator** emits a bare-biome `location` criterion as its own
  `kAdvTriggerLocation` carrying the list (an interned `const char*` array plus
  its count, one array per criterion, so two criteria naming the same biome
  share the string and nothing else); a `location` criterion that names a
  structure, a dimension, a light level or an equipment predicate still carries
  `kAdvConditionUnsupported` and never matches. These sixty are the difference
  between the 137 the registry section above counts and the 210 it counted
  before.
- **The model** is `PlayerAdvancements::handle_location(biome)`:
  `CriteriaTriggers.LOCATION`'s handler with vanilla's predicate step reduced to
  `LocationPredicate.matches`' biome test — `biomes.contains(level.getBiome(pos))`
  — so a criterion matches when its list holds this server's own name for the
  biome the player stands in, and a criterion of this trigger with no list stays
  unmatched rather than matching anything.
- **The session** fires it from `step_survival`, right where the tick trigger
  already is, behind `ServerPlayer.tick`'s own cadence
  (`if (this.tickCount % 20 == 0) CriteriaTriggers.LOCATION.trigger(this)`). The
  position is the registry's (a movement packet and a teleport both write it),
  and the biome comes from `WorldInterface::biome_name_at` — for `--worldgen`
  that is the biome stage's own answer for the cell, the same one
  `worldgen-wire` checks against the dumps. A session with no world (the void)
  hands the handler an empty name, which matches nothing.
- **The tests.** `ctest -R advancement` pins the generated table's division (60
  bare-biome criteria, the six that stay unsupported) and the handler (a name in
  the list grants exactly its criterion, a repeated tick does not grant it
  twice, an unlisted or empty name grants none). The end-to-end half is the last
  phase of `advancement-wire`, which restarts the server over `--worldgen 42`:
  `/kill` completes `adventure/root` (`killed_by_something` is
  `entity_killed_player`, and the death's flush rides the respawn click because
  a corpse's ticks recognize no packet), the done root's SHOW rule reveals the
  challenge with its 55-criterion row, and a `/tp` into one of the committed
  dump's own cells makes the trigger complete that biome's criterion — asserted
  as a **progress-only** flush on the now-visible node.

  The phase teleports **twice**, because the world's spawn is the server's own
  choice rather than a dump row and the trigger tick runs *before* the packet's
  handler: the tick a teleport itself rides still reads the pre-teleport
  position, so a criterion for the spawn's own cell can arrive uninvited. The
  first teleport goes to the dump's first named cell — staged — and its window
  is waited out to a flush, so that flush's obtained set is the baseline; the
  second goes to the first dump cell whose biome is not in it (a cell of the
  same chunk, so no chunk batch is re-streamed), and the second window asserts
  the *delta*: the target's criterion, and nothing else. Every choice a replay
  has to repeat comes from the committed dump or from the recorded stream, so
  the phase replays with no server at all — `PLUSMC_REPLAY` on a recorded run
  reports 0 divergences on both connections.

### The `enter_block` and `effects_changed` triggers

The registry's flagged criteria count two families this engine had no handler for
at all. Both are modelled end to end now, and both are worth naming because
their vanilla sites are *sets*:

- **`enter_block`** (11 criteria) is `CriteriaTriggers.ENTER_BLOCK.trigger(player,
  state)`, fired by `ServerPlayer.onInsideBlock` — which
  `Entity.checkInsideBlocks` calls once per non-air block the entity's bounding
  box overlaps while it moves, with `visitedBlocks` deduping the positions inside
  one tick. The eleven criteria are one shape, a bare `block`: ten `in_water` on
  the boat recipe advancements and `entered_end_gateway`. All eleven are earnable
  — before this slice the ten boat advancements could not be completed at all.
  The generator keeps only that shape; a criterion naming a `state` property
  predicate stays flagged. The session's half is `probe_enter_block`
  (server/session.cpp), which walks the cells of the player's own 0.6 x 1.8 box
  on the survival tick and hands the model *one set per tick* — the same answer
  for a criterion, which can only compare block names — and only when that set
  changes: a criterion that matches a set of names matches on the first tick that
  set appears, and a grant is idempotent, so repeating the call could neither add
  nor lose one. Keeping it off the repeat path is what stops a per-tick trigger
  from re-scanning all 3,689 criteria twenty times a second per player.
- **`effects_changed`** (2 of its 3 criteria) is
  `CriteriaTriggers.EFFECTS_CHANGED.trigger(player, source)`, fired from
  `ServerPlayer.onEffectAdded` / `onEffectUpdated` / `onEffectsRemoved` — once per
  change, reading the effect set as that change left it. `nether/all_potions` and
  `nether/all_effects` are one criterion each whose `effects` map
  (`MobEffectsPredicate.matches`) names 17 and 34 effects, *every* one of which
  must be on the player; the generator keeps an effect only when its entry is an
  empty `{}` (any level), and the session fires the trigger from
  `apply_effect_outcome`, the sink all three of those vanilla methods converge on
  here. The trigger's third criterion, `husbandry/kill_axolotl_target`, names only
  a `source` entity — the entity an effect came from — which no sink in this
  engine is handed, so it stays flagged and never matches.

Both are pinned the way `location` is. `ctest -R advancement` counts the table's
division (11 enter_block criteria, ten of them naming water; 2 supported
`effects_changed` criteria and 1 flagged; 137 unsupported overall) and the
handler semantics (a water set grants exactly the ten boat criteria and nothing
else; sixteen of `all_potions`' effects grant nothing and the seventeenth
completes it). `advancement-wire` carries both over the wire in its
`--worldgen` server: `/setblock ~ ~1 ~ end_gateway` completes
`entered_end_gateway` with exactly the six nodes its completion reveals,
`/setblock ~ ~1 ~ water` completes the ten boat advancements, and the
seventeen `/effect give ... infinite` commands complete `nether/all_potions` on
the last one and on no earlier one.

### The store: progress that survives a restart

A player's tree lives in the registry entry, and the entry dies with the socket,
so milestone N's progress was process-scoped: a rejoin showed it (the entry was
the same one only for the length of the session) and a restart forgot it. The
store closes that, the way `mobs.dat` already closes it for the entity ids the
animal state references:

- **The file** is `<world>/advancements.dat` (world/advancement_save.{h,cpp}):
gzip NBT under the same root-compound + `DataVersion` 4903 container mobs.dat
uses, one row per player who has anything to remember. A row carries
`PlayerAdvancements.asData`'s progress — one entry per advancement with any
criterion obtained, each with the criteria that were (`AdvancementProgress.CODEC`'s
criteria map, only the done ones, each with its instant) — and
`ServerRecipeBook.known` (`Player::known_recipes`), which is the
`recipe_unlocked` trigger's one-shot rule and would otherwise make every already-
learned recipe fire again after a restart. Rows are keyed by **name**, because
that is what this engine's players are (vanilla keys `advancements/<uuid>.json`
by UUID and writes one file per player; a registry entry here lives only as long
as its session, so the store is one file and an offline player's rows are still
in it).
- **The three session paths.** A join adopts the player's rows into the fresh
entry before it is registered (`adopt_saved_advancements` →
`PlayerAdvancements::apply_saved_progress`, vanilla's `applyFrom`); a disconnect
copies the entry's rows back out before the erasure; and each save refreshes the
store from every *live* entry first, so a player still online when the autosave
fires is not saved behind their progress. The guards are the models' own:
`first_packet_` stays true through a reload, so the first flush after a join is
a `reset` packet carrying everything the restored progress shows. That flush is
the **join's own**: `run_play` runs it at the *start* of the join burst, ahead of
the spawn-chunk batch (a whole view-distance square of generated columns, and
the join's long pole — `advancement-wire` caught it arriving late once the
served world became the decorated one), so the restored tree is on the wire
before the client's first play packet — and whether
one ever arrives stops mattering, which it did: the survival clock is
packet-driven (`tick_survival_on_packet`), so a client that joined and then said
nothing more never ticked, never flushed, and never learned that its progress had
come back. A fresh player's join flush has nothing to say and writes nothing (the
`Update::empty` rule below), so nothing is pushed at a player who has no rows to
restore and the tick row is still the first packet they get. The adoption
is the reason the store is read **before the listener starts** — a join that
reaches it against an unloaded store adopts nothing (see "The race the load was
on the wrong side of" below, which is that ordering made explicit).
- **`apply_saved_progress` grants, it does not pay.** It writes the rows into the
dirty sets and marks their roots for the visibility walk, but never touches
`completed_` — a reload restores progress, it does not re-pay a completed
advancement's experience or recipes (vanilla's `applyFrom` has the same rule; the
session's reward queue is drained from `completed_`).
- **What is deliberately not in the file:** the selected tab (vanilla's
`lastSelectedTab` is session state — a rejoining client's screen is closed), the
dirty sets and the first-packet flag (rebuilt by the reload, which is exactly
what makes that first flush a reset), and any criterion this engine cannot raise
(a `location` criterion with a non-biome predicate, `tame_animal`) — a player
has no progress there to save. As
with mobs.dat, a vanilla server does not read this file and this server does not
read vanilla's `advancements/` folder.
- **The codec's skip rules** are mobs.dat's: a player row with no name, an
advancement row with no id, a criterion row with no name, and a row whose own
list field is present but malformed are skipped with a log line, while a root
that is not this file's shape at all (`Players` included) rejects the read and
leaves the caller's state untouched. A store with no rows writes a valid empty
file, so a fresh world's first autosave and fourth boot are the same path.

### The announcement — `announce_to_chat` in chat (done)

`PlayerAdvancements.award`, on the transition that finishes an advancement,
grants the rewards and then announces: `display.ifPresent(...)` — a
`shouldAnnounceChat()` display and the `SHOW_ADVANCEMENT_MESSAGES` gamerule —
`PlayerList.broadcastSystemMessage(display.getType().createAnnouncement(holder,
this.player), false)`. The message is `Component.translatable(
"chat.type.advancement.<task|challenge|goal>", player.getDisplayName(),
Advancement.name(holder))`, and `Advancement.name` is the display title wrapped
in square brackets and coloured by the frame (`task`/`goal` green, `challenge`
dark purple).

The one thing this server cannot do the vanilla way is print the words: it
ships no language file, so the title is a `advancements.<id>.title` key and
nothing here can turn it into "Stone Age". The announcement is therefore a
*translatable* component whose second argument is the title as its own
`{translate: ...}` child, nested inside the coloured bracket component — the one
shape the two flat component writers could not express, which is why
`mc::net::ComponentNode` and `Writer::component` exist. The client resolves
both the frame wording and the title from its own lang table, exactly as it
does for a death message.

The port itself:

- `make_advancement_announcement` (`server/advancement_packets.h`) builds the
  `system_chat` (0x79) packet from a display and the completer's name, its
  `with` list `[who, bracketed title]`.
- `drain_advancement_completions` calls it per completion, *after* the reward
  (`AdvancementRewards.grant` runs first, the announcement second — the same
  order as `award`), guarded by the display and `announce_chat`. A display-less
  advancement (the recipe helpers) has nothing to announce and is skipped.
- `broadcast_advancement_announcement` sends it to every player, like a death
  message, not to the completer alone.

### How the additions are verified

- `ctest -R advancement-packets` pins the announcement bytes: the task frame's
  `chat.type.advancement.task` with the player literal and a green `[`…`]`
  bracket holding the title as a translatable child, and the challenge frame's
  `chat.type.advancement.challenge` in dark purple.
- `ctest -R advancement-wire` watches the line on the wire: `/give cobblestone`
  completes `story/mine_stone` (a display) and the flush is followed by exactly
  one `system_chat` whose decoded tree is that announcement — while the
  display-less recipe helpers the same flush completes stay silent.
- `ctest -R advancement-save` pins the store itself: `saved_progress` keeps
exactly the advancements `hasProgress` sees (the empty entries a visibility walk
starts are not rows, only obtained criteria are, rows come out sorted by id), a
state round-trips through `nbt::serialize`/`nbt::parse` with every id, criterion
name and instant intact, a fresh model that adopts the rows is the model that
wrote them (same `saved_progress`, the open partner still open, the *file's*
instant, an empty reward queue, a first flush that resets and carries the
restored rows), an unknown advancement id is dropped by the model, and the
reader/writer skip rules above hold.
- `ctest -R advancement-persistence-wire` is the restart end to end, on a real
world dir: the tick-earned recipe helper and `/give cobblestone`'s story branch
are earned on the wire; a second player earns only the tick row and
disconnects (so *that* row's survival crosses a disconnect rather than only the
shutdown); an autosave writes the file with the players still online and the
shutdown save follows with one of them still connected (the refresh path);
the second boot hands each player back exactly their own rows — the instants
are the first run's, so they came from the file and not a re-grant at the
reload's clock — and AdvSaveA's rejoin is **silent** (`Bot.join(ack_chunks=
False)`: the handshake answers the config phase and the client then sends no
play packet at all, not even the chunk-batch ack), which is the assertion that
the tree is the join's to hand over: with the flush left to the player's first
survival tick the window stays empty and the step fails on "the restored tree is
the first thing the flush has to say" (checked by removing the join flush and
rebuilding: the failure is exactly that line, and the server's log for it shows
`adopt_saved_advancements` adopting all seventeen rows with no `rx` line in the
whole session) — the second player's tree has no `minecraft:story/` node in it,
and the same `/give` again produces no packet at all (the criterion came back
obtained). It also pins the *order* the second boot's rejoin depends on: the
boot's port line is read from the log, and the test fails if `advancements:
loaded` had not already been logged by then (`wait_listening`'s `before_port`) —
an ordering assertion rather than a timing one, so it holds on an idle box and a
loaded one alike. The first run's `/give cobblestone` also collects
`story/mine_stone`'s reward recipes, which fire `recipe_unlocked` in fifteen
more recipe advancements — so the store under test carries seventeen rows, not
two.
- `ctest -R advancement` also pins the three triggers directly now: a trim's
craft moves its own `armor_trimmed_*` criteria in *both* trim advancements and
completes the OR-of-eighteen one while leaving the AND-of-eight open; a recipe
id completes the matching `has_the_recipe`; and a cow's birth completes
`breed_an_animal` (its condition-less `bred` criterion) while
`bred_all_animals`' AND of twenty-six stays open, with the per-animal criterion
it did name checked on the progress itself. Each call's return is pinned to the
exact criterion count that call grants (1, 2, 2 and 1 in that order), so a
multi-match event that reports a single hit fails here instead of passing as
"at least one".
- `ctest -R mob` pins the feeding's love cause (set by `feed_mob`, empty when no
player is behind the feeding) and the birth's — including that `resetLove()`
clears it off both parents on the breeding tick.
- `ctest -R mob_save` pins the `LoveCause` round trip through the file.
- `ctest -R breeding-wire` is the end-to-end one, for *both* of
`finalizeSpawnChildFromBreeding`'s cause-bound payouts: the bot that fed the
pair must receive an `update_advancements` carrying
`minecraft:husbandry/breed_an_animal` on the birth tick, and its REQUEST_STATS
must answer `award_stats` with the `animals_bred` counter. The wait loop sends
the `SB_FLYING` that drives the survival clock, because that clock — not the
world's — is where the flush runs, and a wait that only drained would never see
the packet; the counter needs no tick, only the statistics screen's own
request.

### Honest limits

- **137 criteria can never match.** They are the conditions this engine cannot
evaluate — the unmodelled trigger families (`tame_animal`, `placed_block`,
`item_used_on_block`, `player_generates_container_loot`, ...), the `location`
criteria whose predicate is not a bare `biomes` list (a structure, a dimension,
a light level, an equipment predicate) and `effects_changed`'s one `source`
criterion — and they are flagged in the generated
table rather than silently approximated. An advancement that needs one can only
be earned through its other criteria; if it has none, it is unreachable. The
sixty bare-biome `location` criteria that *are* modelled have their own limits,
and they are the trigger's: the cadence is the survival clock's, so a client
that sends no packets fires no trigger, and the biome is whatever the world's
`biome_name_at` answers — for `--worldgen`, the biome stage's own cell for the
block under the player, which is also what the streamed chunk carries.
- **`recipe_crafted`'s `ingredients` predicate is not modelled.** Twenty-six
of its 27 criteria are the armor trims, and those are reachable in play now that
the smithing table applies trims: taking a trim's result runs
the vanilla path (`ResultSlot.checkTakeAchievements` -> `awardUsedRecipes` ->
`triggerRecipeCrafted`) with the trim's own recipe id, which completes that
pattern's `armor_trimmed_*` criterion in `trim_with_any_armor_pattern` (and, for
the eight patterns the challenge names, in
`trim_with_all_exclusive_armor_patterns`, whose criteria are one AND group
each). `craft` walks all eighteen over the wire, asserting each pattern's
criterion obtained in the `update_advancements` flush. The client-visible half
of all this — the trimmed render, the trim tooltip and the toast — is section E
of `MANUAL_ACCEPTANCE.md`. The 27th, `pot_crafted_using_only_sherds`, also names
an `ingredients` predicate — stacks the trigger is supposed to test — which the
model does not evaluate, so it is unsupported-flagged and never matches.
- **`recipe_unlocked` gates no packet.** The recipe book is global, so
"unlocking" a recipe changes nothing the client sees; the trigger and the
one-shot rule are what the model keeps. A client with a per-player book is the
follow-up.
- **`announce_to_chat` has no gamerule switch.** A completion *is* announced in
chat now (see *the announcement* below), but vanilla also gates the line on the
`show_advancements` gamerule, and this engine's gamerules have no switch — so it
does what the rule defaults to, on. The title's hover tooltip is not carried
either: the chat text is what the announcement is for.
- **The announcement is a translatable component, not rendered text.** The
server ships no language file, so `chat.type.advancement.<frame>` and the
title's `advancements.<id>.title` key go to the client, which resolves both from
its own lang table — which is also why a hand-rolled literal line was never an
option: the server has no English title to print.
- **Reward loot tables and functions are not modelled.** The generated table
carries `rewards.recipes` and `rewards.experience` only, which is what the drain
pays (`experience` as points, not orbs) and unlocks.- **Four stores are persisted, and only per world directory**:
  `<world>/advancements.dat`, `<world>/mobs.dat`, `<world>/stats.dat` and
  `<world>/scoreboard.dat`. A player's position, health, inventory and active
  effects still start fresh on every boot, and nothing is shared across two
  worlds. The player-keyed stores use the login name, so a player who renames is
  a new row (vanilla keys by UUID).
- **The selected tab is not persisted** (vanilla's `lastSelectedTab` is session
state too, and a rejoining client's screen is closed), and a reload's instants
are the ones the file holds — a save that was never written (no autosave, a
crash) loses whatever the process had.
- **`tame_animal` has no handler** (see above), and no engine feature raises it.

**Verified state at this point:** the Release suite is **95/95** serial
(`ctest -j1`), the advancement slice green (`advancement`, `advancement-packets`,
`advancement-wire`, `advancement-save`, `advancement-persistence-wire`), and
`breeding-wire` green with its assertion. Run with `-j4` the two socket-heavy
tests that sweep their own ports — `join-online` and `tier-a-gate` — can lose
packets to machine load and pass when re-run alone.

Verifying the suite turned up a fourth failure, and it was not load:
`villager-wire` failed four runs in six, always at section 7's refusal word.
`/summon` places its mob on a two-block ring around the **summoner**, and that
section summoned while the bot still stood where the trade above left it — past
the 7x7 platform's edge — so the villager spawned over the void and fell (the
engine never discards it: vanilla's `Entity.checkBelowWorld`, `discard()` below
`minY - 64` in `baseTick`, had no port then — a gap this notes rather than fixes;
it is closed below, in *the below-world discard*)
until the refusal click was outside the reach gate and the server dropped it in
silence. The test now walks back over the stone before summoning, and its
failure message reports where the villager stands; `ctest -R villager-wire`
passes **4/4** after that (1/6 before), and the suite is 95/95 with it.

## The below-world discard — a mob that falls past the world is removed (done)

Vanilla's `Entity.checkBelowWorld` runs at the top of every entity's `baseTick`,
just after the fire block: an entity whose feet fall more than 64 blocks under
the dimension's min build height is taken by `onBelowWorld()`, which is
`discard()`. The overworld's min build height is -64, so the line is y = -128 —
and `discard()` is a bare removal: no death event, no loot, no experience, the
same nothing that follows a despawn.

This server had no port, and the gap was load-bearing: a mob summoned over the
void fell *forever*, through the bottom of the world and out the other side,
so a run could leave an unreachable mob falling for its whole length (the
`villager-wire` note above is how that surfaced). A mob that falls out of the
world now goes at y = -128.

### The port

- `MobEnvironment` carries `min_y` (the world's `min_section_y() * 16`, -64 for
the overworld), and the session's `mob_environment()` sets it from the world, so
the line is `min_y - 64`, the same expression vanilla reads.
- `tick_mobs` checks it where `Entity.baseTick` does — after the burning
  countdown, before the AI — and reports a below-world mob through the same
  `despawned` bucket a `checkDespawn` discard uses. The caller turns that into
  the one `remove_entities` broadcast, with no death event and no reward path
  behind it.
- Nothing else reads `min_y`, and the check is one comparison per mob per tick.

### How it is verified

- `tests/mob_test.cpp`'s `test_below_world_discard`: a mob falling through a void
  world is gone within a bounded number of ticks, the tick that takes it is a
  discard with no death, the boundary is strict (y = -128 stays, the first cell
  under it goes), and a dimension whose min build height is 0 moves the line to
  -64 with it.
- `tests/mobs_test.py` step 8b, on the wire: a pig summoned off the 9x9 platform
  (over the void) is removed by a `remove_entities` about four seconds later —
  the fall from y 64 to -128 at the 3.0-block terminal velocity — with no death
  entity event and no item or orb spawned. That the world's only solid cells are
  the platform is what makes the fall the mob's only possible fate there.

### Honest limits

- **Only the mob tick carries the check.** A player's own below-world handling
  is the session's (it is not this change's), and no other entity kind is
  simulated here — items and orbs have their own clocks, and neither is ticked by
  `tick_mobs`.
- **The check runs at the top of the tick, not after the move.** Like vanilla —
  `checkBelowWorld` is in `baseTick`, ahead of `travel` — so a mob goes on the
  tick *after* the one that carried it below the line, and there is a single
  tick in which its y is under -128 and it still exists. Nothing observes that
  window.

**Verified state:** the suite is still **95/95** serial (`ctest -j1`) — this port
added no ctest (a case in `plusmc-mob-test` and a step in `mobs`), and the
`mobs` test is green with it (`ctest -R '^mobs$'`).

## The `-j4` gate: no natural mobs, and the long tests get the box (done)

The wire tests depended on two things outside the feature they exercise, and
both cost false reds on a loaded `ctest -j4`:

1. **Natural spawning.** A wire test's world started with vanilla's `SPAWN_MOBS`
   floor, so its population was whatever had wandered in while it ran — the cow
   under a splashed potion that moved its break one block up
   (`thrown-potion-wire`, diagnosed under Phase 3), or the extra mob that makes a
   `/mobs` count the test did not summon. `wire_client.start_server` now starts
   every wire test **mob-free by default**: it puts `PLUSMC_MOB_SPAWNING=0` in
   the child's environment — a **copy** of the caller's, with `setdefault`, so a
   test that set the variable itself keeps its value (`server_env`/`MOB_FREE`).
   `spawn_wire_test.py` is the only file that sets `=1`, and it is the file whose
   subject *is* the pass. This closes the class, not the one instance.
2. **The wall clock, in a wait nothing can turn into packets.** A mob walks,
   breeds and grows on the server's own 50 ms world tick, and
   `PLUSMC_SURVIVAL_CLOCK=packet` moves the *player's* clock only — so a starved
   box gives the world fewer ticks per real second and the same event takes
   longer. `breeding-wire`'s waits for a world event (a birth, the baby bit, the
   follow candidate) now share a documented `WORLD_EVENT_TIMEOUT` (90 s: a bound
   on a *failure*, not on the quiet case, which returns in seconds), and its
   kill section seeds each actor's position from its own spawn packet so a
   `position_sync` delayed by load cannot raise `KeyError` in the sort.
   `join-online`'s 10-second socket timeout — which a busy server could exceed
   while answering, reading as a transport failure rather than a slow success —
   is a named `READ_TIMEOUT` (60 s).

Neither of those absorbs **oversubscription**: four cores running four servers
(and their Python clients) starve the world tick whatever a deadline says. So
ctest is told which tests need the machine to themselves. `join-online`,
`tier-a-gate` and `breeding-wire` are `RUN_SERIAL`; the other ~93 tests still run
in parallel, so the gate as a whole stays a `-j4` gate.

**Verified, and the two things this paragraph first got wrong.** `ctest -j4` on
the settled tree is **96/96 in 362.94 s** (against the serial baseline's
1317.63 s; the suite held ninety-six tests then — `startup-order`, further down,
is newer) — but that run finished against a binary another writer **rebuilt
during it**, and the second "clean" run this paragraph used to quote (**421.45
s**) has the same defect, so it is withdrawn: neither says what one binary does.
Rerunning against the then-current binary — unchanged for the whole run, checked
before and after — reddened three tests, and all three run *alone* under
`RUN_SERIAL`, so ctest's own contention cannot be the shared cause. Two were the
classes above. The third was not load at all, and neither was the failure of the
next full run.

**Two steps depended on ground the served world does not have.** The wire tests
run in an **empty** world (a temp directory and no generator), so `GROUND_Y = 3`
in `tier-a-gate`'s step 8 — "the flat world's surface" its own comment promised —
was never there, and `breeding-wire`'s platform was the only floor it had. A
drop and a parent that left their ground therefore fell out of the world for
good: the item cleared the bot's pickup area in about four ticks (one failure in
three runs **solo, on an idle box** — the wall clock could never have fixed it,
the drop was gone, not late), and the parent came back from the burial as "That
position is outside the world", from a y below -65.

So both steps now build the ground they stand on. `tier-a-gate` lays a
five-by-five `/setblock` patch under its drop — wide enough for the destroy
launch's own sideways drift, which the syncs measure at up to a block (the drop
rested at x 0.62, 0.71 and 1.45 from a spawn at 0.5) — and waits for each cell's
own block update, never for seconds; the old six-second poll survives only as a named
`PICKUP_TIMEOUT` (30 s), its failure message now naming the drop's last known
position. `breeding-wire` walls its platform two blocks high
(`kMobJumpVelocity` climbs one, not two) so neither the stroll nor a push can
walk a parent off the edge.

**The negative-coordinate scare was the reader, not the wire.** The first cut of
that patch failed its own check — "the floor never landed: [(x, 3, -1) …]", four
cells short — and the tempting reading was a packet bug, because BlockPos packs
`x | z | y` into one long with z in the middle 26 bits and the cells that went
missing were the negative ones. A probe against the live server settled it the
other way: for `/setblock 0 3 -1 stone` the client receives
`0x0000003ffffff003`, which is `(0, 3, -1)` under `BlockPos.getZ`
(`(int)((l << 26) >> 38)`) and `67108863` only under the mask-without-sign-
extension the new test code had written. The server's own `decode_block_pos`
sign-extends x, z *and* y, so the wire was right throughout; the reader was
wrong — *this session's* reader, on both sides of the packet, because the 8-byte
encoder in `craft_test.position` packed `">q"` without the 64-bit mask and a
negative x therefore raised `struct.error` instead of encoding at all. Both now
go through one documented pair in `wire_client` (`pack_block_pos` /
`unpack_block_pos`, Java's semantics, either the signed or the unsigned read),
`health_test`'s second copy of the decode was corrected to match it (its x test
ran *before* the mask, so x = -1 came back -67108865), and six files' packers
were pointed at the shared one. The check now lives in the suite rather than in a
scratch probe: `block-interact` places a block at `(-1, 4, -1)` and asserts the
update names that cell *and* that its own decoder agrees with the shared one, and
`tier-a-gate`'s floor patch spans negative x and z on purpose — a reader that
loses the sign fails it with "still air" for cells the server had set.

**A rejoin's rows are more than one window.** The other failure was
`advancement-persistence-wire`, at its rejoin: one 1.5 s `drain` window was asked
to carry every row of a restored tree, and a loaded box hands the recipe rows and
the progress rows over in **more than one window**. It now waits for the *rows*
(`flushes_until`: a 30 s bound on a failure, exited as soon as they are there)
and keeps the two assertions that are about the first packet.

**The race the load was on the wrong side of.** The window was not the failure.
`advancement-persistence-wire` reddened again under a loaded `-j4`, at the same
assertion, with the same two rows visible — `recipes/decorations/crafting_table`
and `recipes/root` — and no patience could have fixed it, because that pair is
exactly the flush a *fresh* join gets: the rejoining client was being told its
tree was empty. Reproduced on demand (four copies of the test at once on a
four-core box): **6 of 8** runs red with that message. The server log of a red
run says where the rows went — boot two prints

```
[info ] login: AdvSaveA (offline)
[info ] advancements: loaded 2 player(s), 18 advancement row(s) from …/advancements.dat
```

with the client's login *before* the store load, and the join's adoption never
logs at all (`adopt_saved_advancements` logs `adopted N of M`, and only when the
store holds the name). So the file was fine, the parse was fine, and the **store
was still empty when the player joined**. The cause is the startup order in
`main.cpp`: `server.start()` ran *before* `load_mob_population` and
`load_advancement_state`, so any connection accepted in that window is served by
a process whose store has not landed yet. Both loaders document that they "must
run before the listener starts"; the code did the opposite. Whether a given join
loses the race is pure timing — the load is a gzip inflate plus an NBT parse
(the store under test is eighteen rows) and the client only has to reach its
first join packet first — which is why an idle box was green and a loaded one was
not, and why the failure looked like flakiness in the *flush* when it was never
the flush's fault. The same window was open for the mob population (same side of
the listener) and for `set_server_world`/`set_server_spawn`.

The listener now starts after all of them, which is the order those contracts
describe. Under the same four-way load that produced 6 reds in 8: **8 of 8
green**, and every boot-two log carries `AdvSaveA adopted 17 of 17 saved
advancement row(s)` instead of silence.

The contract has a test of its own as well, because the race is invisible on the
wire (the window is over before a client could connect):
`ctest -R startup-order` is the one test here with **no client at all**, and it
boots **twice**.

- *The loads that fail.* The first world's `mobs.dat` and `advancements.dat` are
gzip garbage, so both loads fail loudly, and the server's log **up to its port
line** has to carry all four lines: the two load results and the loader-level
reason naming each rejected file. A load that ran after the listener would print
them after that line. A missing file would not do (that is success with an empty
state and logs nothing), which is why the files are written. The boot then takes
a SIGTERM that has to exit 0, so "a save file that cannot be read is not fatal"
is pinned rather than assumed.
- *The loads that succeed.* The second world carries a real `advancements.dat`
(one player, one obtained criterion — `story/mine_stone`'s own `get_stone`, from
the schema documented above, written out as gzip NBT by the test) and a real
`mobs.dat` (one mob, the three fields a row cannot be reconstructed without). Its
prefix has to carry `advancements: loaded 1 player(s), 1 advancement row(s)`,
`mobs: loaded 1 from …`, and the world the boot prepared (`serving world …`,
`world spawn: …`) before the port. Without this half the test could pass while
real files were read at a moment that never works for one — and the count in the
first line is what holds the fixture honest: a reader that dropped the row would
say `0` and fail it. (The wire-level twin of this half is
`advancement-persistence-wire`'s `before_port`, which needs a player to have
earned something first.)

Both halves were checked from both sides: on the old order the first fails with
the reason named — `'mobs: could not read the mob population; starting empty' was
logged only after the port` — and with the store fixture replaced by garbage the
second fails naming `'advancements: loaded 1 player(s), 1 advancement row(s)' was
never logged`.

One second, independent hazard in the same flush was worth fixing while it was
in view. `PlayerAdvancements::flush` cleared `first_packet_` on *every* call, so
a flush that found nothing to say — which writes no packet at all, the caller's
rule — consumed the one `reset` a rejoining client needs, and the client would
keep its last session's stale tree forever (no later packet is a reset either).
Vanilla's `flushDirty` clears `isFirstPacket` only on the path that sends, so the
reset rides the first packet that *says* something; that is also what
`advancement-wire` asserts ("the first packet that says anything is a reset").
The flag is now cleared on that path and no other.

**Verified:** the suite is **97/97 in 494.57 s** under `ctest -j4` on the final
revision — the shared position codec, the startup-order fix, the reset rule, the
join's own flush, and `startup-order` itself — with `PRE` and `POST` the same
size and nothing under `src`/`CMakeLists.txt` newer than it when the run began.
(That run's binary was relinked *under* it near the start by another writer's
build, at an identical byte count; a second run on the then-frozen binary read
**96/97**, its one red being `container-gui` — whose failure is its own item-
component decoder giving up on a patch it cannot skip — and that test passes
**alone in 104.90 s** on the same binary, so it is that test's load flake (its
area, touched by that writer) rather than a regression from any of this. Every
other test, `startup-order` included, was green in both runs.) Both of those
runs predate the healthy half above; the run that first carried it read
**96/97**, with `startup-order` green in 0.76 s and the single red `mobs` — one
of a summoned zombie pair missing the second bar of a single hit's health, a
load-shape flake that passes **alone in 109.86 s** on the same frozen binary,
the same class as `container-gui` above and equally outside this area. The same
suite read 451.72 s before the startup-order fix, 495.68 s on that fix (before the ordering
guard below was added to the test), 471.85 s before the join's flush, and 480.35 s
with it and without `startup-order`.

(One earlier run was thrown out for the opposite reason: another writer rebuilt
`plusmc` *during* it — which is why the before/after check is now printed into
every run's log. Its `advancement-persistence-wire` red was re-examined rather
than written off, and turned out to be the load-ordering race above: that run's
own closing stat puts the relink 70 s from its end, while the test had already
gone red as the thirteenth of ninety-six completions, and its failure reproduces
on demand without any writer involved. Its `recipe-book-join` red — a recipe-book packet
decoded as garbage, in another writer's area — has no explanation on record.)
`join-online`, which read 63.2 s in the run that reddened it, is back to **0.81
s**. `tier-a-gate` alone is **8/8** at 45.1-45.4 s against the one-failure-
in-three baseline; `advancement-persistence-wire` alone is 3/3 at 16.7 s, no
slower than before; `breeding-wire` alone is 3/3 at 81.3-81.7 s; and
`block-interact` pins the negative-coordinate decode in 21.6 s. The
evidence for the changes above is a *deliberately* loaded run — four CPU
burners over the same four cores, load average ~7, so the box is worse than any
plain `-j4` gate — which failed only `breeding-wire`, at a `wait_for_candidate`
deadline at 40 s; rerunning it there found a second mode, the `KeyError` on a
parent with no sync yet. Both are the fixes above. Three further loaded
`breeding-wire` runs with those fixes read **pass, pass, fail**, the third at a
different assertion again — a kill-scene geometry check naming a parent *18.33
blocks away*. That is **not** the departure above (a parent that fell is a
hundred blocks out, not eighteen, so the wall does not answer it): that mode
stays open, on the record, as the one loaded `breeding-wire` assertion with no
reproduction since. The honest statement of what remains: `RUN_SERIAL` removes
ctest's own contention (the failures the docs recorded), and a box loaded
*independently* of the suite can still starve the world clock under the long mob
test.

**Update (17 Oct): the child-follow wedge has a cause and a fix; one more mode
is now on the record.** Agent_16 diagnosed the wire test's most common failure
(a child that never wanders into the summoned adult's scan) as the port's
missing `PathNavigation.doStuckDetection`: a baby whose stroll path wedged
against geometry held that target and pushed at the wall for the rest of its
life, because `RandomStrollGoal.canContinueToUse` is `!navigation.isDone()` and
nothing in this port ever stopped the navigation. The vanilla mechanism is now
ported into `world/mob.cpp`'s `follow_path` (the hundred-tick movement check
with `Mob.getSpeed()`'s square-under-one budget, and the per-node `timeoutPath`
at three times the walk), with `distanceToSqr`'s y term included. It is pinned by
`tests/mob_test.cpp`'s `test_stuck_detection` / `test_stuck_detection_timeout_path`
/ `test_stuck_detection_never_fires_on_a_walk`, and red-checked both ways: with
the movement arm disabled the first test fails exactly its five assertions
(`stuck_on == 101`, the cleared path, `is_stuck`, the dropped target, the Idle
goal); with the timeout arm disabled the second fails its one. One deliberate
deviation from vanilla is documented in the code: the port does not re-seed
`lastStuckCheck` on every re-plan the way `moveTo` does, because this engine's
single follower re-plans a stroll on a 4-10 tick cooldown (vanilla's stroll
calls `moveTo` only when its path is done), which would suppress the check
altogether.

Eight solo `breeding-wire` runs after the fix (17 Oct, loads 4.5-108) read four
passes, two `wait_for_candidate` failures, one setup drift and one ball drift — against the earlier record of four fails in five solo runs. The second timeout
was captured with a temporary unconditional dump: the child had wandered west
to the walled rim (`x = -7.13`), 9.6 blocks from its held parent and 17.0 from
the summoned adult, when the 90 s expired — and it had been stationary for only
the last ~0.75 s, with the stuck check (a hundred ticks) still ahead of it. So
no permanent freeze is established: the traced wedge is gone, and what remains
at this assertion is a probabilistic ninety-second wait that a rim-side random
walk can still lose.

The eighth run's "ball drift" reddens a **test** claim, not the goal. The window
used to compare its two halves (`tail <= first-half + 0.6`), reasoning that a
wander's mean grows while a follower's is flat — but a follower's mean is not
flat: `FollowParentGoal` only plans while the nearest adult is *outside*
`DONT_FOLLOW_IF_CLOSER_THAN` (3.0), so a child can spend a whole half parked at
two blocks and the two halves then differ by more than 0.6 with every sample
inside the band. A loaded guest run reddened exactly that way (first half 1.47,
tail 2.07, the window's maximum 2.97). The head/tail comparison is therefore
replaced by the bound the goal actually promises — the tail mean stays inside
the same three-block ball — while the ball's own `max(near) <= 4.2` and "ninety
per cent of samples within 3.5" clauses are untouched, so a child that walked
away is still caught: it would have to stay inside three blocks of an adult for
half a window to pass. Six solo runs on the Linux guest after the change read
six passes (159 samples each; tail means 1.26-2.03, window maxima 1.98-3.12,
6.9-16.5 blocks walked).

The interval the window's bound assumes is now pinned on the tick, not inferred
from a wire average: `tests/mob_test.cpp`'s `test_follow_parent_band` reads the
three facts the bound rests on — inside three blocks the goal never starts and
the child is not moved at all (a window there is a resting distance, and 2.1 is
legal), at exactly three it engages and the walk stops the moment the gap
crosses back under the same line, and a held parent is still held at exactly
sixteen blocks and dropped a thousandth past it. The near-edge probe was
red-checked the other way: moving it to 3.01 reddens four assertions in that
test.

A probe surfaced the related collision hazard this port had left open: a mob
whose box already overlaps a wall block could not move at all, because every
candidate position in `mob_box_free` still overlapped it — pinned, `is_stuck`
true, a live path rebuilt into the same wall each re-plan. It is closed: vanilla
resolves collisions per axis and `Entity.move` clips each axis only against the
shape slices *beyond* the moving box's leading face, so
`mob_box_free_escaping` ignores a solid cell the box at the axis's start already
overlaps and the mob walks (or falls) back out. `tests/mob_test.cpp`'s
`test_overlapping_box_walks_out` pins both halves — a cow embedded in the ridge
walks clear of it, a cow that merely touches it is still stopped — and it no
longer reds: `ctest -R mob` is green. The wire harness that had leaned on the
freeze (a stone inside a mob's own box held it still) moved to stone pens; the
18 Oct update below is that rework.

**Update (18 Oct): the ninety-second wait is gone, and the follow handoff is
pinned as vanilla.** Two claims here needed deciding rather than calibrating.

Section 7's candidate wait was a probabilistic ninety seconds: the summoned
adult went 7.5 blocks from the held parent on the child's side, and whether the
child was inside the goal's own inflated box (8, 4, 8) depended on where its
random stroll had carried it. A run could lose that wait with the child parked
on the wrong side of its parent. The scene now *pins* the subject instead of
racing it, and the pin is a stone pen rather than a stone burial: `hold_mob`
walls a mob into its own cell with a one-cell-thick ring (two body cells for an
adult, one for a baby). Not a burial — the collision rule above lets a buried
mob walk out — but a ring whose every neighbouring cell is unwalkable, so the
stroll has nowhere to path and the goal falls through to Idle while the mob's
own box overlaps no wall and `mob_place`'s unstuck loop is never in play. Two
hard lessons are in the code: `hold_mob` hands back *every* cell it placed, not
just the last ring (an earlier cut cleared only the latest and left the child
caged by the first for a whole 40 s window — 0.00 blocks walked), and the
stillness check re-walls a mob that was mid-stride when the ring went up.

The second adult's landing is a *cell centre*, and that is the y=66 case closed
at the root. The old ring point was fractional, so it could sit 0.446 from a
two-high rim on the z edge; the summon's own 0.9-wide box then reached into the
rim cell and `mob_place`'s unstuck loop lifted the cow two blocks to `y = 66`,
read by the drift assert as a 2.00-block miss. The old guard's `-3.5` bound was
the *centre of the rim cell* — half a cell too generous on the negative edge,
because a cell index is its floor. Cell centres remove the ambiguity (a 0.9-wide
box reaches 0.45 from a centre and every cell face is 0.5 away), the candidate
search checks the cell's own index (interior cells x = -11..11, z = -3..3), and
the summon now asserts `stranger["y"] == target[1]`, so a lift can never be read
as drift again. The adult's pen leaves its four corners open: the summon places
it on the exact centre, so the cardinals pin it by collision, and the child gets
a corner to stand on at 1.41 blocks instead of a closed ring's 2.0. That 2.0
floor put the child's own stroll band across the 3.5-block line (84% of samples
inside, where the goal's promise needs 90%), and the corner opening is what
moved the band back.

Two host runs of the whole test after the rework passed, and a third failed on
the stale-ring race the clear-all fixed. The passing numbers: 159 samples, gap
mean 2.13, tail 2.23, maximum 3.00, nearer-parent maximum 3.00, 10.87 blocks
walked; and 157 samples, mean 1.91, tail 1.80, maximum 3.74, 14.14 blocks
walked, farther-parent minimum 3.89.

Cell centres made *that* summon safe; the rim itself is now closed at the root.
A summon whose ring lands in the rim column was still lifted onto the rim's top
by `mob_place`'s unstuck loop, and `/summon` from a player standing one cell in
from the corridor's end does exactly that (the ring is two blocks out along x).
The unstuck search now prefers the nearest *supported* free cell on the summon's
own level — the interior side of the wall — and only lifts when that whole level
is solid, so the same hostile placement lands on the corridor floor. Three
checks say so: `test_place_nudges_a_mob_off_a_rim` in the mob unit test (feet
stay at the floor, the cow moves inward, and a sealed level still lifts),
`test_pen_rim_is_not_climbable` walking six cows against the same two-high rim
for forty-eight seconds of world clock, and the scene soak's own preamble, which
summons from x = 10.5 before any trial and reads both cows back at x = 11.5 and
8.5 with feet at 64.00 — the near one placed at 12.5, inside the wall, and
nudged out. Containment is now a property of the arena and the summon, not of
where the command happened to be typed.

`FollowParentGoal`'s stop is `this.parent = null` and nothing else in the
decompiled source, so the navigation is *not* cleared when the goal stops
mid-walk. Vanilla walks that path anyway — `PathNavigation.tick` is not gated by
a goal — and the stroll that takes the tick has `canContinueToUse ==
!navigation.isDone()` and a `start()` whose `moveTo` replaces the path. This
port has one fallback handler instead of goal objects, so its stroll continues
the live path: the same movement, labelled differently. The handoff is therefore
*correct*, not a bug, and `test_follow_parent_stop_leaves_the_path` pins it —
after the parent steps inside three blocks the goal drops it, the path still
aims at the parent's old cell, the stroll inherits it, and the walk it carries
the child on is what opens the gap past three and re-acquires the follow. No
code change was needed; what was missing was the pin.

The distance claims in the other goal tests were audited the same way and moved
from a calibrated single distance to the promise each goal actually makes: the
melee tests now assert `perceived_distance_sqr(mob, player) <=
attack_reach_sqr(mob, player)` at every swing and in the end state (the same two
helpers the tick uses, exported from `world/mob.h`); target acquisition is
pinned as a *range* from both ends (34.5 blocks acquired, exactly 35.0 —
`d2 >= follow * follow` — not); the stroll's target is read back as the band
`ranged(env, 1.0, 3.0)` on the tick it is picked; and the birth is checked
against `snapTo(this)` exactly — the initiator's own position at the start of
the breed tick — instead of a box around the pair's old midpoint. The two
`test_overlapping_box_walks_out` reds (`x + half_width < 2.0`, `x < 1.8`) are
gone: they were the collision hazard above, and the escape rule is the port
matching vanilla rather than a claim loosened. The two checks are the same two
lines, still exact.

## The phase gate — Tier B green, Tier C measured

`docs/PLAN.md` §11 gives Phase 4 its definition of done — *"Gate: Tier B green,
Tier C ≥ 90% measured"* — and neither half of that gate existed: the suite had a
`tier-a-gate` and no `tier-b-gate`, and there was no measurement of Tier-C
coverage anywhere. This section is the machinery for both. It was written as *gate*
work — it makes the number exist and makes the Tier-B list one named, runnable
gate — and the capability work that followed it (the generator's feature-stage
registries and the ore application, appended below) is what moved the number.

### `tier-b-gate` — the Tier-B list walked in one session

`tests/tier_b_gate_test.py` (`ctest -R tier-b-gate`, labelled `tier-b`) is the
`tier-a-gate` twin for §3.1's Tier B. One client, one world, one session, and the
list walked in order — join/spawn, combat/damage, armor, hunger, status effects,
enchantments, redstone, fluids, pistons, TNT, projectiles, mobs (hostile and
passive), breeding, villagers/trading, advancements, statistics, scoreboards —
with every step asserting the **wire** consequence of the feature rather than a
log line, because a regression that only appears when two mechanics meet passes
every per-feature test and fails only here. It is command-driven wherever a
command can drive the feature (`/effect`, `/enchant`, `/setblock`, `/summon`,
`/scoreboard`, `/give`, `/damage`, `/kill`, and a `REQUEST_STATS` client command
for the stats screen that `add` alone does not send), and uses a real
interaction packet only where the feature *is* the interaction (the sword swing,
the feed, the villager's right-click).

Two things it deliberately does not do. It does **not** walk the *raid* or
*dragon-fight* halves of *raid/boss basics*: those encounters have their own
wire tests (`ctest -R '^raid$'` and `ctest -R '^dragon-fight$'`), and the gate
asserts only the boss-bar HUD — a summoned wither adds its UUID-keyed
`boss_event` and `/mobs kill` removes it. Leaving the timing to those tests is
the same classification this file's gap lists use, not a claim that the
features are absent. Nor does it re-prove the depth each area's own test covers;
it proves the areas still compose. It runs in ~52–67 s and is `RUN_SERIAL`, exactly as `tier-a-gate`
is, so four cores is not asked to run it beside three other servers.

### `tier-coverage` — the Tier-C coverage ledger

`tools/tier_c_coverage.py` (`ctest -R tier-coverage`, run with `--check`)
measures how much of the pack's Tier-C surface this engine actually carries.
Tier C as §3.1 words it — *every mob behavior, structure, biome, worldgen
feature, enchant, advancement…* — is mostly not enumerable from data, so the
ledger measures the registries the sentence *does* name, each against two
numbers read from real artifacts: the **total** the 26.2 pack registers (its
`worldgen/**/*.json`, or the synchronized registry the server sends the client)
and the **carried** count, intersected with the generated table that would hold
them. A dimension with no artifact is measured as 0 and printed on its own row,
not folded away — which is what makes the whole missing feature/carver/structure
stage legible instead of hidden inside an average.

Measured on 26.2 (the run `ctest -R tier-coverage` prints):

| dimension | carried / total | |
| --- | --- | --- |
| biomes | 66 / 66 | `biome_table.h` carries the full biome registry (climate per biome) |
| configured features | 226 / 226 | registry carried; ore/scattered-ore/block-column/monster-room/freeze-top-layer/seagrass/fallen-tree/simple-block/block-pile/disk/spring/tree/selector kinds applied |
| placed features | 262 / 262 | registry carried; every placement modifier the applied kinds use runs |
| configured carvers | 4 / 4 | applied: the carve stage is pinned by `carved_seed42_*` (both fixture chunks state-identical after `applyCarvers`) and served through `fill_generated_carved_chunk` |
| structures | 34 / 34 | registry carried; pieces not built yet |
| structure sets | 20 / 20 | registry and placement config carried; candidate chunk pinned; pieces not built yet |
| enchantments | 43 / 43 | |
| advancements | 1688 / 1688 | |
| mob types | 93 / 93 | `living_entity_table.h`; `mob_table.h` simulates 90 |

There is no canonical way to fold named categories into one percentage, so the
ledger refuses to pretend there is and reports both that answer different
questions: **item-weighted** (every vanilla entry once) is 2436 / 2436 = **100.0%**
— "if a client walks the pack, what fraction works" — and **category-weighted**
(every named category once) is **100.0%** — "how much of the *kind* of thing Tier
C lists is here", where a whole missing stage is not diluted by the thousands of
advancements that do work. §3.1's 90% target is met on both measures.

**What "carried" means now, and what is still applied.** The five worldgen
rows are no longer zero: the pack's own JSON is compiled into generated registry
tables (`src/world/worldgen_feature_table.h`,
`worldgen_carver_table.h`, `worldgen_structure_table.h`) by
`tools/gen_worldgen_registry_table.py`, and the living-entity registry (all 93,
including the three non-mobs) by `tools/gen_living_entity_table.py`. The ledger
intersects each dimension's pack ids with the ids those tables hold, the same
method the enchantment and advancement rows already used. Of the carried
features, the **ore, scattered-ore, block-column, monster-room, freeze-top-layer, seagrass,
fallen-tree, simple-block, block-pile, disk, spring, tree and three selector** kinds are applied
for real by the feature stage
(`src/world/worldgen_feature.cpp`, `ctest -R worldgen-feature`): it walks the
eleven decoration steps, gathers each biome's placed features, runs every
placement modifier those kinds use, and ports `OreFeature.doPlace`,
`ScatteredOreFeature.place` (the same targets at `size + 1` bounded triangular
offsets), `BlockColumnFeature` (each layer's height provider, the column
predicate at the tip or the base, and the layers' state providers),
`SimpleBlockFeature`, `BlockPileFeature`, `DiskFeature`, `SpringFeature`,
`MonsterRoomFeature` (the sanity scan and the carve; its chest and spawner
block entities were added by the structure-loot follow-up), `SnowAndFreezeFeature` (a snow layer per column, the `snowy`
property, and ice in place of surface water), `SeagrassFeature` (one candidate
cell per application at the column's `OCEAN_FLOOR` height, a probability draw
picking the tall two-block plant over the one-block one), `FallenTreeFeature`
(the stump and its decorators, the horizontal fall with its `axis` retarget and
its ground scan, and the logs' `attached_to_logs` mushrooms) and `TreeFeature`
(all ten trunk/foliage placers) and the three selector features.
Every `WgFeatureKind` but `kOther` is now dispatched.
The feature kinds it does not model and the structure pieces beyond shipwrecks
and swamp huts are **named by the registry but not yet applied**; the carvers are applied, and
the served column
is the carved one (`WgOverworldGenerator::fill_carved_chunk` through
`fill_generated_carved_chunk`, judged by `carved_seed42_*` and by the wire
test) — the decoration stage itself still decorates the noise column, which is
what its golden pins. The ledger's per-row notes say exactly which, and `WgDecorationStats::skipped_kind` counts every skipped
application rather than dropping it — so the remaining capability gap is
*application*, and this section no longer hides it behind a zero.

The `--check` the test runs asserts the ledger is *well-formed* — every
dimension has a positive total, no dimension carries more than it has, and both
aggregates are in [0, 1] — so a broken measurement fails loudly. It does **not**
assert the 90% threshold: the phase's gate is the phase's business, and the
ledger's job is to say what is carried, not to re-assert its own number.

**Verified.** `tier-b-gate` passes across repeated runs (52.05 s, 52.93 s,
64.45 s, 67.31 s), `tier-coverage` passes (0.31 s alone, 0.96 s in the suite) and
prints the numbers above, and the suite is **100 tests** with the ledger, the gate
and the feature stage registered (the ledger carries no label, the gate is
labelled `tier-b`). The feature stage's own test is `ctest -R worldgen-feature`:
it fills chunk (0,0) at seed 42, decorates it, and checks that the registry is
complete (226 + 262 + 4 + 54 carried ids, every reference resolvable, the three
non-mob living types named) and that every changed cell's new state the ore
registry names, with `WgDecorationStats` counting the carried-but-unapplied
kinds (281 checks: 3,442 changed cells, 284 leaves and logs, two seed-42 monster
rooms built and footprint-checked, two cold chunks' snow and ice, the `snowy=true`
write pinned by a constructed column, two river chunks' seagrass, the
fallen-tree kind on a constructed `wooded_badlands` chunk, 589,824
decorated cells compared against the golden dump below, deterministic across
runs). The
final `ctest -j4` run on the frozen tree read **100/100 in 561.40 s**
(`tier-a-gate` 45.42 s, `tier-b-gate` 55.49 s, `worldgen-feature` 0.14 s,
`tier-coverage` 0.26 s).

**Earlier gate run.** The `ctest -j4` run that first carried the ledger and the
gate read **98/99 in 504.89 s**, its one red being `villager-wire` at 14.23 s —
`a trade must resync the slots it changed`, the load-sensitive flake this file
already records as harness debt — which passes alone in **33.19 s** on the same
binary and is not touched by either file. The ledger was checked from both sides
too: a hand-built malformed ledger is rejected (four problems named, exit 1)
while the real one is clean. Both are new files, so no existing test's meaning
changed.

**The breeding step's load flake, and its root cause (fixed).** The one red that
kept turning up in loaded full-suite runs was this gate's own breeding step ("two
fed cows must breed a baby cow"), and it was never the machine. The gate runs its
world clock twentyfold (`PLUSMC_TICK_SCALE=20` — 400 world ticks a second), so
`Animal.setInLove`'s 600-*world*-tick love lasts about **1.5 s of real time**,
and `BreedGoal` breeds only while *both* parents are in love at once. The step
clicked one cow, walked to the other and clicked it (~1 s when idle, more when a
sibling session shares the cores), and then waited thirty seconds for a birth
that could no longer happen — with nothing asserting that either feed had landed.
Two probes pinned it: two cows fed 0.6 s apart breed in 0.8 s, the same two fed
2.8 s apart never breed in 10 s, and re-clicking them breeds in 0.63 s. The step
now tracks each cow's own position syncs (a cow covers 3-5 blocks in the seconds
a drain takes on this clock, against `mob_within_player_reach`'s 3 + 3 blocks) and
**keeps the pair in love** by re-clicking on a 0.4 s cycle until the child
arrives — a click on a cow already in love is refused and spends nothing. It
asserts each cow's own heart burst (`entity_event` 18) *and* the child, which is
strictly stronger than the old "two clicks were sent", and prints the positions,
bursts and feedback when it fails.

## Armour durability — `LivingEntity.doHurtEquipment` (milestone G follow-up)

Milestone G left one hole it named itself: **nothing in the engine wore out**. A
worn chestplate never lost a point, which is why the Thorns `minecraft:post_attack`
entry's `change_item_damage` half was resolved and tested but never written back,
and why `world/survival.h`'s own scope note said "no armour damage model". This
section is that rule, and with it the second half of the Thorns entry.

### The rule

`LivingEntity.getDamageAfterArmorAbsorb` calls `hurtArmor(source, damage)` for
every type *not* tagged `minecraft:bypasses_armor`, and does it **before** the
armour absorbs anything; `Player.hurtArmor` hands that damage to
`doHurtEquipment(source, damage, FEET, LEGS, CHEST, HEAD)`. Each of those four
pieces wears only if three questions answer yes — `isDamageableItem()`, the
equippable component's `damageOnHurt()`, and `ItemStack.canBeHurtBy(source)` —
and the wear is `(int)Math.max(1.0f, damage / 4.0f)`.

Three consequences of that order, and each is pinned rather than assumed:

- **The wear is charged on the pre-absorb hit.** A chestplate that absorbed the
  whole blow still takes its point, which is what the wire test below shows with
  a Resistance IV player: the health barely moves and the plate does not care.
- **It is charged on the damage that *landed*.** Inside
  `LivingEntity.hurt`'s invulnerability window, `actuallyHurt` is handed the
  excess over the previous hit, and that excess is what `hurtArmor` sees — so the
  number the session uses is `DamageResult::landed` (new), not the argument it
  passed in. A windowed 20 after a 5 is 15/4 = 3 points, where the command's own
  20/4 = 5 is a fifth of nothing the health bar ever saw.
- **A fully blocked hit wears nothing.** A shield leaves the damage at zero, and
  `doHurtEquipment`'s own `damage <= 0` return is what says so — which is why
  `landed` is zero on the port's shield branch and no piece moves.

`armor_durability_damage` in `world/survival.{h,cpp}` is that arithmetic alone
(with Java's *saturating* float→int cast, since `/damage` can carry 3.4e38), and
the session owns the three data questions, because they are item data:
`wear_armor_on_hit` walks the four armour slots in `doHurtEquipment`'s own order,
and `hurt_armor_piece` is the `hurtAndBreak(amount, level, player, onBreak)`
behaviour both wear paths share — the damage, the slot resync, the broken-item
stat, and `processDurabilityChange`'s creative gate. Every caller of
`damage_player` gets it, which is every damage path there is: mob hits, queued
projectile hits, `/damage`, fall, drowning, starvation.

### The item data it needed, and how it got it

The three questions needed two facts the item table did not carry, and both come
from the pack's own components rather than from a hard-coded list:
`tools/gen_item_table.py` now emits `kItemDamageOnHurt` (bit 64,
`minecraft:equippable`'s `damage_on_hurt`, whose component default is true) and
`kItemFireResistant` (bit 128, `minecraft:damage_resistant` against
`#minecraft:is_fire`). The first is what keeps the **elytra** out: it is
damageable and sits in a player's chest slot, and the pack clears the flag on it
and on the eleven mount/nautilus armours — a "damaged armour wears" shortcut
would have quietly broken it. The second is `canBeHurtBy`'s fire half, i.e. why
standing in lava wears everything but netherite.

Regenerating the table moved exactly what the data says: 84 rows changed — 72
`damage_on_hurt` items plus 16 fire-resistant ones, less the four netherite
armour pieces that are both. `--reports` and `--tsv` still round-trip
byte-identically, the 1537-item count and every other attribute are untouched,
and `ctest -R item-table` counts both flags (72 and 16) so a regeneration that
grows or shrinks either set fails there. `minecraft:nether_star`'s
`#minecraft:is_explosion` resistance is the one `damage_resistant` tag the flags
byte does not carry, and the generator *fails loudly* if the pack ever names a
third tag; the nether star is equippable in the offhand and never reaches a
player armour slot, so the two readings agree on every item that can.

### The Thorns half, written back

The entry is an `minecraft:all_of` of `damage_entity` and `change_item_damage`
under one `random_chance` requirement (`0.15 x level`), so once the roll passes
both terms run and in that order. `apply_thorns_to_attacker` now applies the item
half to the stack the entry came from — `ThornsEffect::slot`, which is
`EnchantedItemInUse`'s slot — before it hurts the attacker, because the item half
does not depend on the attacker's own hurt landing. That also retires the
resolver comment that said the number was carried rather than applied.

### Verified

- **Unit** (`ctest -R 'survival|item-table|combat|enchant'`): the amount's whole
  curve (0 and negative to 0, 0.5..4 to 1, 5 to 1 by truncation, 8 to 2, 12 to 3,
  TNT's 20 to 5, 3.4e38 saturating at `INT_MAX`), `DamageResult::landed` across a
  whole hit, a windowed one and a fully shielded one, the two item flags and their
  counts, the resolver's arithmetic as before, and Unbreaking's two per-point
  chances at levels I-III with the level clamp and the break stop (`enchant`).
- **Wire** (`ctest -R mobs`, step 8h): a diamond chestplate with Thorns III is
  equipped through the *chest* slot with one creative-slot packet (the delimited
  component patch a real client sends), the echo proves the component arrived,
  `/damage 5 minecraft:player_attack` takes it to 1 and a windowed `/damage 20`
  to 4; then a zombie's own melee is fought with Resistance IV and every batch is
  checked against the ledger `wear == previous + landed hits + 2 x Thorns
  triggers`, with the trigger's `damage_event` asserted to name the *wearer* as
  the cause. That is the branch milestone G recorded as reachable by review only.

### The wear's other client

`LivingEntity.detectEquipmentUpdates` compares whole stacks, so a piece that was
merely *worn* is a change every tracking client must see — not only the empty
slot a break leaves. `diff_equipment`'s comparison used item identity and count,
which a wear moves neither of, so a viewer kept the durability bar it was last
sent. The comparison is now `same_item` and count (the engine's
`ItemStack.matches`: the components it models, damage included), and
`publish_equipment_change` runs after a wear as well as after a click. Its
attribute resend stays identity-only on purpose: `AttributeMap` marks itself
dirty when a modifier moves, and a wear moves none, so a per-hit attribute
packet would be traffic vanilla does not send. The same whole-stack diff covers
the hands, which is why the tool and flint-and-steel wear paths call the push
too. Those two call sites are exercised by `ctest -R 'mobs|fire-wire'`, but
neither test has a second client, so a hand's Set Equipment after a wear is not
separately asserted; the armour path above is the wire proof of the shared
publish.

The diff and the send are now one seam: `diff_equipment` returns the changed
entries and the identity answer, `publish_equipment` sends that one diff, and
`publish_equipment_change` is the ordinary diff-then-publish call (attributes
first when a slot identity moved). That removes the second, hand-written diff
that let the guard and the packet builder disagree. `wear_armor_on_hit`
publishes once after it walks the four slots, so a full set is one Set Equipment
rather than four, and the packet reaches each canonical recipient through their
outbound mailbox: the registry lock only copies mailboxes, like the chat queue,
so a canonical peer that stopped reading cannot hold up the session that is
mining. (The translated relay still writes its peers' sockets on its own path,
as it did before.)

`ctest -R health` pins the change-path half: after the armoured hit in step 3,
the second client's Set Equipment for the chest slot carries the chestplate's
new `minecraft:damage` value (the owner's own bar follows its slot update), and
the assertion bites: with the diff put back to item-and-count the viewer
receives no Set Equipment for the wear at all — its window holds only the
health word and the damage event — and the step fails there.

### Unbreaking

`ItemStack.hurtAndBreak` does not charge the raw amount: it runs
`EnchantmentHelper.processDurabilityChange` first, and every wear path here — the
four armour slots, a block-broken tool, flint and steel and Thorns'
`change_item_damage` — now does too. In 26.2 the rule is data:
`unbreaking.json`'s `minecraft:item_damage` is two `remove_binomial` entries, one
gated on `#minecraft:enchantable/armor`. Each is a per-point draw that removes
(saves) the point with a level-based chance — `level / (level + 1)` for
everything else (III saves 3 of 4), `2 * level / (5 * level + 5)` for armour (III
saves 3 of 10, the wiki's 70% wear) — so a multi-point wear draws once per point.
`world/enchantment.h`'s `process_durability_change` is that function. The caller
passes the data's own split (`armor` is the four armour slots, including the
Thorns item half; a hand is not armour), the stack's remaining durability, and
one uniform draw.

Two boundaries are this port's rather than vanilla's, and neither changes the
wear of a hit that lands in play. The draw comes from the session's thread-local
stream, not `ServerLevel.random`, so the sequence differs while the distribution
does not. And the walk stops once the unsaved points equal the remaining
durability: the stack is cleared there, so the later draws vanilla still makes
cannot change the result — without that stop, a saturating `/damage` of 3.4e38
(which `armor_durability_damage` turns into `INT_MAX` points) would walk two
billion times. A level above the registry's `max_level` is clamped for the same
reason: `/enchant` cannot produce one, but a client's component patch can.

**Verified.** `ctest -R enchant` pins the two fractions at levels I-III, the
unenchanted zero-draw case, the level clamp and the break stop.
`ctest -R mobs` step 8h equips a fresh Unbreaking III diamond chestplate through
the chest slot, then lands twenty `/damage 20` hits under Resistance V: 100 raw
points, five a hit, every hit's `damage_event` counted. The armour chance
predicts about 70 wear and the tool chance about 25, so the slot's final
`minecraft:damage` must sit between 46 and 99 — the lower bound is what fails if
the armour split is not the one charged. A false red needs a binomial 5.5
standard deviations below its mean (about 2e-8), and the Thorns III plate earlier
in the step is the control that 5 damage is one point.

**Both hand paths are on the wire now.** The same step writes a fresh
Unbreaking III diamond pickaxe into a creative hotbar slot and breaks twenty
stone blocks with `STOP_DESTROY_BLOCK`. Each break resyncs the held slot, so the
step requires twenty resyncs and then reads the final `minecraft:damage`: a
dropped `process_durability_change` call in `damage_main_hand_tool` — or a stack
without the enchantment — leaves exactly 20, while the tool chance saves three
of every four points. `ctest -R fire-wire` does the same for `damage_item_at`: a
fresh Unbreaking III flint and steel lights twenty fires on the stone beside the
player (the cell is cleared with `/setblock` between uses, because `useOn`
refuses a cell that already holds a block), every use resyncs the used slot, and
the final damage must again be below 20. The only false red is all twenty points
landing, `(1/4)^20`. In this pass's runs the pickaxe wore 7 of its 20 points and
the flint and steel 6. Both checks bite: dropping the helper call in
`damage_main_hand_tool` made the pickaxe read 20, and dropping it in
`damage_item_at` made the flint read 20; each run failed on that assertion, and
the calls were then restored.

### Honest limitations

- **`hurtHelmet`'s branch is not driven.** It runs for the three types in
  `#minecraft:damages_helmet` (`falling_anvil`, `falling_block`,
  `falling_stalactite`); this engine applies none of them, so nothing can reach
  it. When falling blocks arrive, the head-only wear and its `damage *= 0.75`
  belong with them.
- **A mob's own equipment does not wear.** `doHurtEquipment` is a LivingEntity
  method, but this engine's mobs carry no equipment, so every wear path here is
  the player's four armour slots (Thorns' item half included).
- **The wire step's Thorns trigger is a 45% roll.** The step attacks with up to
  four zombies and stops at the first trigger; the ledger is exact once a
  trigger has landed, and the test fails loudly if none does. It is a
  probabilistic feature being asserted, not a probabilistic assertion.
- **The two hand-path wire checks stop short of a break.** Both use a fresh
  item (the pickaxe is 1,561 points from its maximum, the flint and steel 64)
  and twenty points of wear, so the stack-clearing branch of `damage_by` —
  clear the slot and award the broken-item stat — is not what they exercise.
  The break itself is unchanged by this slice.

## Monster rooms — `MonsterRoomFeature` (milestone K follow-up)

Milestone K's ledger named the feature kinds the stage still only counted, and
`monster_room` was the heaviest of them by overworld weight: ten attempts per
chunk in almost every surface biome (`monster_room_deep` adds four more at
`above_bottom 6 .. absolute -1`). It is applied now, through the same generator ->
table -> runtime path as the eleven kinds before it, and it is the **first
applied kind with no config at all**: its configured feature carries `{}`
(`NoneFeatureConfiguration`), so `tools/gen_worldgen_registry_table.py` emits the
row as `kMonsterRoom` with `config = UINT32_MAX` and there is no per-kind config
table to fill. That forced one runtime distinction worth naming: `UINT32_MAX`
normally means "a config the generator could not flatten, so count the
application as skipped", and here it means "there is nothing to flatten".
`kind_has_config()` is the difference, and the test's dispatch counter
(`applied_by_kind[kMonsterRoom] >= 1`) is what fails if the two are ever
conflated again — red-checked by making the config-less kind look config-bearing,
which turns the test red.

### The rule

`MonsterRoomFeature.place` is two passes. The **sanity scan** walks a box `xr + 1`
wide on x and z (`xr` is `random.nextInt(2) + 2`, so 2 or 3) and `-1..4` on y, and
rejects the whole attempt unless the floor (`dy == -1`) and the ceiling
(`dy == 4`) are solid everywhere **and** one to five "holes" exist: cells on the
box's wall line at `dy == 0` that are empty with an empty cell above them. The
**carve** then walks the same box from `dy = 3` down to `-1`: the shell becomes
cobblestone — mossy cobblestone for three of every four floor cells, the
`random.nextInt(4) != 0` draw — except where nothing holds it up (that cell is
set back to cave air), the interior becomes cave air, up to two chests go against
a cell with exactly one solid side, and a spawner goes at the origin. Both passes
write through `safeSetBlock`'s guard,
`Feature.isReplaceable(#minecraft:features_cannot_replace)` — bedrock, spawners,
chests, end portal frames, reinforced deepslate, trial spawners and vaults are
never written over, taken from the pack's own tag file rather than from memory.

### What it actually builds, and why that is rare here

The hole requirement is the surprising half: a room is not carved out of solid
rock, it is carved **where a cave has already opened a cell or two in its wall**.
Vanilla can rely on that because the carver stage runs before decoration. This
test decorates the noise column (`fill_generated_chunk`), which has no cave pass
— the carvers run in the served bridge (`fill_generated_carved_chunk`), not in
the noise stage — so the underground here is solid stone outside the noise
stage's own aquifer pockets, and at seed 42 the feature finds somewhere to build
in **two chunks of the 961-chunk square around the origin** (and not in chunk
(0,0), the test's usual sample):

| chunk | spawner | cobblestone | mossy | cave air | chests |
| --- | --- | --- | --- | --- | --- |
| (8, 7) | 1 at y = -7 | 113 | 51 | 145 | 0 |
| (-13, -11) | 1 at y = -2 | 128 | 44 | 139 | 2 |

Both are pinned by coordinate in `ctest -R worldgen-feature`, with assertions
that make the check about the *rule* rather than about those counts: none of the
feature's blocks exists in the chunk before decoration (every one of the five
counts is zero in the noise/surface output), exactly one spawner appears, and
every shell block sits inside `|dx|, |dz| <= 4` and `dy in [-1, 4]` of it — the
footprint the algorithm allows, so a carve that leaked outside its box fails even
though the block counts would still look plausible. The two chunks are why this
kind's *effect* is testable at all; the dispatch counter alone is checked too.

**The reorient follow-up, and the offset it found.** The room's chests are the
one place this feature had left `StructurePiece.reorient` unmodelled. The chest
state now goes through `wg_reoriented_chest_facing` — the structure writers'
own `StructurePiece.reorient` port, exported so the two writers cannot drift —
so the chest turns away from the one cobblestone cell beside it. The feature
test requires at least one chest against a shell cell and every such chest to
face away from it. Forcing the default `facing=north` back fails that check on
the room whose wall is not south, while the six golden chunks stay green: the
golden chunk's chest cells were already facing the way the rule picks.
The same pass found the block entities' coordinates doubled the chunk origin
(`chunk.x * 16 + x` where `x` was already a world coordinate), so a generated
chest's `Items` were parked under a key `MemoryWorld::container_at` would never
ask for. `ctest -R worldgen-loot` now requires every chest and spawner block
entity to sit on a block of its own id; the old arithmetic fails five of those
position checks (three chests and two spawners) and the fixed writer passes
them all.

### Honest limits

- **A room is confined to the chunk it decorates.** A cell outside it reads as
  air, so a room whose floor or ceiling straddles a chunk boundary fails its own
  sanity scan. That is the approximation the header already names for the whole
  stage, and here it costs real rooms: the footprint is up to 9x9, so only
  origins at least four cells inside the chunk can ever succeed.
- **The chest carries its loot; the spawner carries a mob id.** The chest
  is a real `minecraft:chest` block entity with `minecraft:chests/simple_dungeon`
  resolved from the generated table (see the structure-loot section below),
  and the spawner's `SpawnData.entity.id` is one of `MonsterRoomFeature.MOBS`
  (skeleton, zombie, zombie, spider). The mob choice is position-seeded rather
  than the feature's last `Util.getRandom(MOBS)` draw, so adding it does not
  shift the shared feature stream or the decorated-cell golden.
- **Rooms stay rare on the column this test decorates.** It is the noise stage,
  which has no caves; the served column is carved, and the same code finds room
  for them at vanilla density there. The two pinned chunks would move if this
test's golden were re-cut against a carved column, and that is the change the
  golden is meant to flag rather than absorb.

## Freeze top layer — `SnowAndFreezeFeature` (milestone K follow-up)

The next kind by overworld weight after the monster room, and the second and last
config-less one: `configured_feature/freeze_top_layer.json` is `{}`
(`NoneFeatureConfiguration`), its single placement's only modifier is the bare
`biome` filter, and the feature consumes no random draws at all. So the whole
diff is a map entry, an enum member and the algorithm — and, unlike every kind
before it, adding it does **not** move a single cell of the four warm chunks'
golden dump: only the ledger columns move (`applied` +1 and `skipped_kind` -1 per
chunk). That is itself the evidence that a kind which draws no random numbers
cannot perturb another feature's stream, and it is why the four warm chunks stay
byte-identical while two cold ones are added beside them.

### The rule

`SnowAndFreezeFeature.place` ignores its origin's y and walks all 16x16 columns
of the chunk. For each it takes the column's first free cell
(`getHeight(MOTION_BLOCKING)` — note that vanilla's `MOTION_BLOCKING` predicate
counts fluids, so an ocean column's top is one above the water, not one above the
floor), fetches the biome **at that cell**, and asks that single biome about both
cells:

* `biome.shouldFreeze(level, belowPos, false)` — cold enough to snow, block
  light < 10, and the cell is a `LiquidBlock` water source — replaces the water
  with ice;
* `biome.shouldSnow(level, topPos)` — precipitation SNOW at the top, block light
  < 10, an air or snow cell, and `SnowLayerBlock.canSurvive` holds for the cell
  below — places `minecraft:snow[layers=1]` and turns on `SnowyBlock.SNOWY` on
  the block under it when that block carries the property (grass, podzol,
  mycelium).

The order matters and is kept: the ice is written first, so a frozen ocean's
columns get ice and then **no** snow layer, because ice is one of the three
blocks in `#minecraft:cannot_support_snow_layer`.

### What it does and does not model

* **The block-light gate is satisfied by construction, not skipped.**
  `shouldSnow`/`shouldFreeze` require `getBrightness(BLOCK, pos) < 10`. This
  engine has no server-side light engine, which is exactly why the Phase-3
  weather path omitted snow layers and ice (`src/world/weather.h` names it) —
  but the feature runs at **generation** time, when no block-light source exists
  yet, so the reading is 0 at every candidate. The runtime states that rather
  than hiding it, and it is the one place this kind is not a byte-for-byte port.
* **Temperature is the existing approximation.** `biome_precipitation_at` (the
  weather path's own function) compares the biome's base temperature, so
  vanilla's two omitted height/noise terms are inherited as an
  already-documented approximation, not a new one. `shouldFreeze` reuses the
  SNOW answer: vanilla tests temperature alone there, but for a biome that
  precipitates the two questions agree, and the no-precipitation biomes never
  carry surface water here.
* **`canSurvive`'s face-full term is approximated.** The pack's
  `#cannot_support_snow_layer` and `#support_override_snow_layer` tags are read
  exactly; the `isFaceFull` term is code, not data, so it is modelled by the
  same motion-blocking predicate the heightmap already uses — the surface a snow
  layer lands on is motion-blocking by construction.
* **The `snowy` property branch is unreachable from generated terrain, and is
  pinned by a constructed column instead.** `SnowAndFreezeFeature`'s last write
  sets `snowy=true` on the block a new snow layer lands on when that block is a
  `SnowyBlock` (grass block, podzol, mycelium). No chunk this port generates
  reaches that line: the surface stage is pinned byte-for-byte against the real
  server and gives a snowing biome's floor as snow block, stone, gravel or water.
  That is measured, not assumed — a `minecraft:snowy_taiga` sweep over twelve
  chunks (2,608 of 3,072 columns confirmed `snowy_taiga` by a per-column biome
  read) reported `grass_tops == 0`, the two pinned cold chunks' supports are
  exposed stone and ice, and an earlier `plusmc-biome-map --find` sweep over 500+
  snowy chunks found no snow layer sitting on grass. So a *fixture* cannot cover
  the line — and the golden dump does not: it passes all six chunks with the
  write deleted. `tests/worldgen_feature_test.cpp` pins it against one
  **constructed** column instead — the real `snowy_plains` chunk with only its
  support cell replaced by `minecraft:grass_block[snowy=false]` — and that check
  is the only thing in the suite that fails when the write is removed.

### What the test pins, and the red checks

The two cold chunks are in the golden dump, so their snow layers and ice are
compared cell for cell — canonical `minecraft:snow[layers=1]` and
`minecraft:ice` — against the checked-in fixture. The surrounding assertions
check the rule rather than the counts: neither chunk carries a snow layer or ice
in the surface stage's own output (so every cell counted is this kind's work),
every snow cell sits where air was and on a support that blocks motion, every ice
cell was water, the two branches are mutually exclusive, and the writes cover
exactly one cell per column. The `snowy=true` write is pinned beside them by a
single constructed column, for the reason the honest-limit note above gives:
three red checks were run and reverted — removing the `kFreezeTopLayer` dispatch
fails 6 checks including 256 cells in each cold chunk, emptying
`#minecraft:cannot_support_snow_layer` (which lets snow land on ice) fails the
frozen ocean chunk's 256 cells plus the exclusivity assertion, and deleting the
`snowy=true` write fails exactly one check, the constructed column's, while all
six golden-dump chunks stay green. Rooms
and snow part company at the carvers: this kind needs no cave and so lands at
vanilla density already, while the monster room's rarity is unchanged.

## Seagrass — `SeagrassFeature` (milestone K follow-up)

The next kind after freeze top layer, and the heaviest one the stage still did
not apply: **eight placed features over ten biomes** (the four oceans and their
deep forms, river, swamp, mangrove swamp), against `lake`'s two. That ranking is
measured on the pack itself (`configured_feature/*.json` joined to
`placed_feature/*.json`) rather than taken from the 12 Oct suggested order, which
is why this kind and not `lake` was the one taken — weight first.

### The rule

`SeagrassFeature.place` is one **cell**, not a shape. Per application it:

* draws `x = nextInt(8) - nextInt(8)` and the same for `z` from the origin, so
the cell can sit up to seven blocks away and outside the chunk (this stage drops
that, counted, as every kind here does, rather than placing into the neighbour);
* reads `getHeight(OCEAN_FLOOR, x, z)` — the first free cell above the bed — and
requires **that cell to be water**;
* draws one `nextDouble()` against the config's own probability
(`ProbabilityFeatureConfiguration`: the pack's four seagrass configs are 0.3,
0.4, 0.6 and 0.8) and picks `tall_seagrass` over `seagrass`;
* requires `canSurvive`: the support below has a sturdy top face and is not in
`#minecraft:cannot_support_seagrass` (whose only entry is magma block). The tall
form additionally needs the cell itself to be **full** water, and its upper half
is written only when the cell above is water too.

Vanilla's `place` returns `true` once `canSurvive` held, even if the upper half's
water check then refused; this stage's per-kind return is the number of cells it
wrote, so a refused upper half reports 0 blocks here. That is the only place the
two differ, and it is named rather than hidden.

### What it does and does not model

* **The `OCEAN_FLOOR` read is computed here, not read from a heightmap.** A
  generated chunk carries no `OCEAN_FLOOR` array — `chunk.cpp` leaves an absent
  map absent and `Chunk::height_at` answers the dimension floor for one — so the
  count came out as zero until the height was evaluated over the column with the
  same predicate the maps are built from (`MATERIAL_MOTION_BLOCKING`: the
  collision table's `blocksMotion()` alone, which is why water is not the floor
  and an ocean column answers one cell above its bed). Vanilla reads its
  generation-time `OCEAN_FLOOR_WG` map; the two differ only if an earlier feature
  raised the bed, which nothing in this stage does at seed 42.
* **The placement's `heightmap: OCEAN_FLOOR_WG` modifier is the stage's existing
  `MOTION_BLOCKING` approximation** (the generator records the ordinal, the
  runtime applies the one map that exists). It costs nothing for this kind: the
  y the modifier computes is only the origin's, and `SeagrassFeature` recomputes
  its own height. It would matter to a kind that reads its origin's y.
* **`isFaceSturdy(UP)` is approximated by the motion-blocking predicate**, as
  with the snow layer's support, and `#minecraft:cannot_support_seagrass` is
  read exactly.
* **`isFull` is the block state's own `level`.** A water source is stored as
  `minecraft:water[level=0]` and a flow carries a nonzero level, so the tall
  form's full-water requirement is a source check; the one-block form keeps
  vanilla's looser `is(Blocks.WATER)` (any water).

### What the test pins, and the red checks

Two pinned warm chunks carry the **effect**, because their surface river cells
hold water: `(8,7)` (21 cells — 13 one-block plants and 4 tall pairs) and
`(-13,-11)` (44 cells — 24 one-block plants and 10 tall pairs), both already
pinned for the monster room. The sample
`(0,0)` is **dispatched and writes nothing**: its river biome cells are
underground (its quart-column biomes are 825 `dark_forest`, 379 `river`, 332
`lush_caves`), so the biome filter drops the placement's candidates before the
feature runs; its ledger row moves (`applied` 46 -> 47, `skipped_kind` 12 -> 11)
with no cell change. That split is asserted as it is: the dispatch counter for
`(0,0)`, and the effect — plus the per-cell invariants — on `(8,7)`. The
invariants are the rule's own: every new plant cell held water before decoration,
every base cell's support blocks motion and is not magma block, and every tall
plant is both halves.

Four mutations were run and reverted:

* removing the `kSeagrass` dispatch case fails **29 checks** — the effect check,
  the `blocks_placed` ledger column, and 65 golden-dump cells over the two river
  chunks;
* removing the water gate fails **16 checks** (a stream shift: the run's stream
  moves the fixture's cells in both chunks);
* not writing the tall upper half fails **20 checks** — `tall_upper ==
  tall_lower` and the four lone lower halves, plus the cells;
* inverting the water gate fails **29 checks** — no plants at all, which is what
  says the gate (not a coincidence of the terrain) is what the plants come from.

The per-cell water invariant itself did not fire under any of the four: every
cell this rule reaches in these chunks holds water, so, as with the snow layer's
support, it is a guard against a future change and the golden dump is what
catches a stream shift.

### The fixture moved, deliberately

`--diff` first, then the rewrite. Three of the six chunks differ — `(0,0)`
ledger-only, `(8,7)` 21 cells and `(-13,-11)` 44 cells — and the other three
(including both cold chunks) are byte-identical, so the kind touches exactly the
biomes that list it. Per river chunk the ledger gains one `applied`, loses one
`skipped_kind`, and gains 48 `positions` (the placement's `count` row) plus its
`blocks_placed` (21 and 44). The rewritten fixture is deterministic: a second
`--diff` reports "in sync with this run's output (6 chunks, 589824 cells)".

## Applying the fallen-tree kind (seagrass's successor)

The next kind, and the heaviest one the stage still did not apply once the
nether and end kinds are set aside as unreachable (the engine generates the
overworld only): **five configured features and five placed ones**
(`fallen_oak_tree`, `fallen_birch_tree`, `fallen_spruce_tree`,
`fallen_jungle_tree`, `fallen_super_birch_tree`), against `vegetation_patch`'s
six configured but three placed. Measured on the pack, as seagrass was, and
chosen for one more reason: it is the first kind whose decorators are shared
ground with the tree kind rather than special to itself.

### The rule

`FallenTreeFeature.place` is two halves. `placeStump` writes the trunk
provider's state at the origin and runs the **stump decorators**; then the fall
draws a horizontal direction (`Direction.Plane.HORIZONTAL`'s own
north/east/south/west order), a log length (`log_length` sampled and reduced by
two) and a start two or three cells out; that start walks one cell up and then
up to five down for a cell that is a valid tree position (`isAir` or
`#minecraft:replaceable_by_trees`) over a sturdy one, and the fall is written
only when **every** cell of the log is such a cell with no run of three
unsupported ones. Each fallen log's state is the trunk provider's with
`RotatedPillarBlock.AXIS` retargeted to the fall's own axis (`x` or `z`).

Two decorators come with the kind, and they are the first tree decorators this
stage applies: **`TrunkVineDecorator`**, the stump decorator the pack puts on
oak and jungle (four draws per log, one per side in the source's own
west/east/north/south order, each writing a vine when that side is air), and
**`AttachedToLogsDecorator`**, the logs' decorator on all five
(`Util.shuffledCopy` of the decorated logs, then per log the single `up`
direction's draw and the config's own probability -- both consumed even when the
cell above is not air, because vanilla's `||` tests the draw first -- and then
the weighted mushroom provider's own draw).

### What it does not model, and the honest approximations

* **The decorated set's iteration order.** Vanilla iterates the log set in Java
  `HashSet` bucket order; this port iterates the fall's own order. Where two logs
  are decorated, *which* log a draw lands on can differ; the number of draws and
  the set of cells are the same.
* **`markAboveForPostProcessing`** has no counterpart here: this stage has no
  post-processing pass, and nothing in it reads that mark.
* **The rule is only reachable on constructed soil.** The kind is reached as a
  selector child, and its child placement is a single `would_survive` sapling
  predicate -- the block under the candidate has to be soil. The chunk this
  stage is fed carries the noise and biome stages but **not the surface one**
  (`fill_generated_chunk`; the surface stage is its own entry point), so
  generated terrain tops out on stone and the predicate cannot pass: no
  generated chunk in this world plants a fallen tree, and the six fixture chunks
  say so with unchanged cells. The test therefore pins the rule on a
  *constructed* chunk -- every column's top block replaced with
  `minecraft:sand` and the biomes forced to `minecraft:wooded_badlands`, whose
  own `trees_badlands` placement already guarantees a sapling spot and lists
  `minecraft:fallen_oak_tree` among its selector children -- and asserts that
  the same chunk *without* the construction carries none. Only the top layer and
  the biome answer are constructed; the terrain, the heightmaps, the placement
  draws and the decoration stream are the real chunk's.
* The stump and the logs go through this stage's replaceability rule rather than
  vanilla's block-update flags, as every kind here does.

### What the test pins, and the red checks

The structural half pins the kind's own carry: five rows, each pointing at a
real `kWgFallenTreeConfigs` entry whose trunk, mushroom and log-length providers
resolve, whose probability is a chance and whose `trunk_vine` slot is 0 or 1 --
**two** of the five are 1 (oak and jungle), which is the pack's own split and
not a default the generator invented -- plus the reachability: a selector names
each of the five placed rows with child kind 0, the code that makes the runtime
run that row's own `would_survive` placement before the configured feature.

The rule itself is pinned on the constructed chunk: a fallen log is a straight
contiguous run along one axis at one height, with a same-species `axis=y` stump
two or three cells off either end and no more than two unsupported cells under
it; every new mushroom sits directly above a fallen log; every new vine lies
beside a stump log. At seed 42 the constructed `(7,2)` plants two fallen oak
logs -- a two-long run with its stump, one mushroom and two vines -- and those
last two counts are asserted, not only their invariants, so a mutation that
drops a decorator has to fail rather than pass vacuously.

**The red checks.** Four mutations, each built and run, each reverted with the
source restored byte-identical (the `cmp` at the end of the run):

| mutation | result |
| --- | --- |
| the fall is never written (the log loop bounded at zero) | 3/281 fail: `falls.sideways >= 1`, `falls.runs >= 1`, `falls.mushrooms >= 1` |
| the log's `axis` is not retargeted | 3/281 fail: `falls.sideways >= 1`, `falls.runs >= 1` (no log carries a horizontal axis at all), and `falls.bad_mushroom == 1, want 0` (a mushroom is left over stone) |
| the log decorator never runs | 1/281 fails: `falls.mushrooms >= 1` |
| the stump decorator never runs | 2/281 fail: `falls.mushrooms >= 1`, `falls.vines >= 1` |

Each mutation also leaves the six golden chunks in sync, so these are the kind's
own assertions failing and not the fixture's.

The fixture is untouched by this kind: all six chunks come back state-identical,
which is itself the evidence for the soil gate above -- the kind is dispatched
nowhere the pack's own `would_survive` cannot be satisfied.

## The decoration stage's golden dump — `tools/gen_feature_dump.cpp`

Every other worldgen fixture in this repository is the *game's*: `noise_*.bin.gz`
and `surface_*.bin.gz` come from `tools/gen_worldgen_dump.py`, which boots the
26.2 jar and asks it for the chunks. The feature stage cannot have one of those.
Its random sequence is this port's own — the header says so — so there is no jar
output to compare against, and a decorated chunk here is not the chunk vanilla
would build. That left the stage pinned only by *properties* (counts, dispatch
counters, legal states, a second run matching the first), and those are exactly
the checks a silent drift satisfies: `changed > 0` and
`changed <= blocks_placed` do not notice *which* cells changed, and the two
pinned monster-room chunks only cover two chunks.

So the stage has a fixture of its own now, and the interesting part is that it is
a fixture of **this runtime**. `tools/gen_feature_dump.cpp` (built as
`plusmc-feature-dump`) fills and decorates a small, deliberate set of chunks at a
seed and writes `tests/fixtures/worldgen/feature_meta.tsv` plus one gzipped cell
file per chunk, in the surface fixture's own shape: a per-chunk code book
assigned in first-appearance order, cells packed little-endian in the order
`i = x * (height * 16) + z * height + y`, two bytes wide here rather than the
surface stage's one because a decorated chunk carries the whole block palette
(20 to 28 distinct states across the six chunks below, the two seagrass-carrying
river chunks among them). `ctest -R
worldgen-feature` re-decorates each chunk and compares it cell for cell, with the
recorded ledger (`considered`, `applied`, `skipped_kind`, `skipped_modifier`,
`positions`, `out_of_chunk`, `blocks_placed`) checked beside the cells — so a
change that moves an application between `applied` and `skipped_kind` without
moving a block fails too.

The set is six chunks. `(0,0)` and `(-1,-1)` are the test's usual sample and its
neighbour, neither of which builds a monster room; `(8,7)` and `(-13,-11)` both
do, and are the same chunks the monster-room section above pins by coordinate,
so the two halves of the test corroborate each other. The last two are cold,
because `freeze_top_layer` writes nothing in a warm chunk: `(199,432)` is
entirely `minecraft:snowy_plains` (a snow layer on all 256 columns) and
`(201,442)` is `minecraft:frozen_ocean` (surface water becomes ice instead).
That is 589,824 cells compared per run against about 30 KB of checked-in
fixture.

**Verified.** 281 checks pass. The tool is deterministic — regenerating
reproduces every file byte-identically, so a re-run is not churn. And the pin was
red-checked by shifting the decoration stream by one (`.at(chunk.x, step + 1,
chunk.z)` in `decorate_generated_chunk`): that moves 5,208 to 8,671 cells *per
chunk* and fails the comparison with exact coordinates and ledger columns, while
the file's other assertions (counts, dispatch counters, the room's shape) miss it
entirely. Which is the whole point: before this fixture, shifting the stream by
one passed the suite.

**Regenerate deliberately**, only when a decoration change is intended:

```sh
cmake --build build --target plusmc-feature-dump
./build/plusmc-feature-dump tests/fixtures/worldgen --diff   # read what would change
./build/plusmc-feature-dump tests/fixtures/worldgen         # writes feature_meta.tsv + feature_seed42_c*.bin.gz
ctest --test-dir build -R worldgen-feature
```

**`--diff` writes nothing and shows the patch instead** (`tools/fixture_diff.h`,
shared by both golden-dump generators). A failing `ctest` says only *that* the
fixture moved, which is the wrong half of the question when the fixture has to be
rewritten on purpose — so the generator can be asked what it would write. It
re-runs the decoration in memory, reads what is checked in, and prints, per
chunk, the ledger columns that moved, how many cells moved with the first twelve
of them by coordinate, and which files are missing or unreadable:

```
feature fixture: 4 chunks, 98304 cells each
chunk (0,0)
  @@ ledger @@
  - applied: 45
  + applied: 46
  ...
summary: the checked-in fixture is OUT OF SYNC: 4 of 4 chunks differ (0 cells moved, 0 missing or unreadable, 4 palette or ledger only)
re-run without --diff to rewrite it, then `ctest -R worldgen-feature`
```

It exits 1 while the fixture differs and 0 when the checked-in files are exactly
what this run would write, so it is usable as a check in its own right
(`--diff ; echo $?`) as well as for review. Every golden-dump generator now takes
it, each over its own shape: the random-tick generator
(`tools/gen_random_tick_dump.cpp`), where the patch is a row-level one over the
interaction trace (a shifted stream shows as moved rows, and the meta's own
`writes`/`rows` columns move with them); the natural-spawner one
(`tools/gen_mob_spawn_dump.cpp`), which prints the counters that moved
(`draws`, `units`, `spawns`, `rows`) and then the first rows that differ, tick
column included; the weather one (`tools/gen_weather_dump.cpp`), which also
reports its own invariants — `633 sampled gates but 30000 LCG steps` is how a
column draw moved above the gate reads in review, rather than only as a red
test; and the two scheduled-tick ones (`tools/gen_block_tick_dump.cpp`,
`tools/gen_fluid_tick_dump.cpp`), where the patch is a row-level one over the
loop's interaction trace *and* the drained-tick arithmetic is re-derived first,
so a run whose drains no longer land where its schedules said prints a patch and
an `invariant:` line rather than a fixture.

**Limits.** The fixture freezes the stream, so it cannot tell an *intended*
change from an unintended one — it says only "this changed". Four chunks is a
sample, not the world: a change that only affects a biome none of them contains
still lands silently, which is why the registry half of the test and the
carried-vs-applied ledger stay alongside it rather than being replaced by it. And
because the fixture is this runtime's own output, it must be regenerated whenever
the stream is deliberately changed for it to keep holding — that is the one way
it could rot into a rubber stamp, and the red check above is what it looks like
while it is still doing its job.

## Phase 4 follow-up — glow lichen, the multiface-growth kind (done)

### The defect

Every kind the decoration stage applied wrote *whole* block states — a tree's
log names its axis, a seagrass plant names its half — except two: `VinesFeature`
wrote `up=true` and the springs wrote `falling=true` on water and lava. The
chunk palette stores the exact property string, and the encoder resolves each
palette entry against the block-state table: an entry the table does not carry
returns nullopt from `blocks.lookup`, `encode_chunk_body` aborts, and
`chunk_body_for` sends the **void fallback** for the whole column
(`session.cpp`'s "states outside the block table" warning). A generated world
whose decoration happened to place a vine therefore had a chance of shipping a
void chunk. The fixture never caught it because the golden dump compares
`canonical_state_of` strings and the wire tests never decorated a chunk.

Two more gaps sat beside it: `multiface_growth` (glow lichen and sculk vein) was
carried but counted as `kOther`, and the `surface_relative_threshold_filter`
placement — the one that keeps glow lichen underground — was an unimplemented
modifier, so even a wired-up kind would have been skipped at its placement.

### The model

- `WgMultifaceGrowthConfig` (generated) carries the growth block's state, the
  five fields of `MultifaceGrowthConfiguration` and the resolved
  `can_be_placed_on` list.
- `place_multiface_growth` follows `MultifaceGrowthFeature.place` step for step:
  the origin attempt, then one cell out along each valid direction
  `search_range` times — vanilla's loop re-sets that same neighbouring cell on
  every iteration, which is reproduced because its draws are the stream — with
  the valid-direction list built in vanilla's order (UP for the ceiling, DOWN
  for the floor, then NORTH, EAST, SOUTH, WEST for walls) and shuffled by
  `Util.shuffle`'s own Fisher–Yates loop.
- `growth_state` is `MultifaceBlock.getStateForPlacement`: keep the old state
  when it is already the growth block, else the block's default state —
  waterlogged when the cell held source water — with the one face set. The
  `chance_of_spreading` roll then runs the default `MultifaceSpreader`:
  SAME_POSITION, SAME_PLANE, WRAP_AROUND, in that order.
- `canAttachTo` is the motion-blocking full-cube approximation `vines` and the
  snow support rule already use; the header names it.
- `surface_relative_threshold_filter` is now a placement kind: `y` must fall
  inside `[height + min_inclusive, height + max_inclusive]`, with each bound
  present only when the config carried it. The `_WG` heightmaps are answered by
  scanning the column (`world_surface_height`, the motion-blocking walk), because
  a generated column carries no stored `_WG` array and `Chunk::height_at` would
  answer the dimension floor for one — which is what made the filter reject every
  candidate before.
- Every state a feature writes is now canonicalised against the block's default
  state (`canonical_properties`), and a property the block does not carry is
  dropped: `falling` on water/lava is a pre-1.13 block property the fluid state
  holds now, so the pack's springs resolve to `water[level=0]` rather than an
  entry the table cannot find.

### How it is verified

- `tests/worldgen_feature_test.cpp` (`ctest -R worldgen-feature`) pins the two
  rows field by field (glow lichen: ceiling and wall, no floor, range 20, chance
  0.5, ten blocks; sculk vein: all three faces, chance 1.0, eight blocks), the
  filter's row in `minecraft:glow_lichen`'s placement (OCEAN_FLOOR_WG, max −13,
  no minimum), and `minecraft:plains` listing the placed feature at step 9.
- The effect is pinned two ways. Generated chunk (0,0) now places glow lichen in
  its aquifer water (waterlogged faces on stone), and the ledger shows the kind's
  own `applied_by_kind` counter moving. A **constructed** chunk (every second
  cell below the surface turned to air) then pins the rule itself: every lichen
  cell carries a complete state with at least one face, every face's neighbour
  blocks motion, no cell is above `ocean floor − 13`, one cell carries a second
  face from the spreader, and the decorated column still **encodes**
  (`encode_chunk_body` returns a body) — the check the canonical-property fix
  exists for.
- The golden decoration fixture was regenerated deliberately (a decoration
  change is intended here), and `plusmc-feature-dump --diff` was read first: the
  patch is glow lichen cells, the spring/water states moving from
  `falling=true` to `level=0`, and the ledger's `applied`/`skipped_kind` columns.

### Limits

The spreader's `canSpreadInto` uses the same full-cube approximation for
`canAttachTo` (no per-face shapes), and the spread is confined to the chunk like
every other kind. `sculk_vein` shares the kind and is wired; it places in deep
dark chunks, not in the pinned ones.

## Cross-session commands — the other player's own session applies it (done, 22 Oct)

Every command that names another player used to answer `"… is not yet supported"`:
`/gamemode <mode> <player>`, `/kill <player>`, `/damage <player> …`, and both
cross-player `/tp` forms. The reason was ownership, not parsing: a player's
survival state, open menu and chunk stream live in that player's `PlayState`, on
that player's session thread, while vanilla's `CommandSourceStack` runs against a
`ServerPlayer` the server thread can touch. This slice gives them a queue instead
of a pointer — and the later half of it carries `/give`, `/xp`, `/effect` and
`/enchant` over the same queue, plus the entity-to-entity `/tp`, which is why the
table below has ten forms.

### The mechanism

`PendingPlayerAction` (`src/server/session.cpp`, beside the other pending queues)
is one action addressed to a **target entity id** — a teleport, a kill, a damage
hit, a game-mode change, a give, an experience change, an effect or an
enchantment — with the sender's entity id for the reply. A command
handler resolves the name to an id and pushes the record; the *target's* own
player tick drains it in `drain_player_actions`, beside `drain_pearl_teleports`,
and applies it through the same function the self-targeting form uses
(`do_teleport`, `damage_player`, `apply_gamemode` — and for the four container
commands, `give_item_to_player`, the xp helpers, `add_player_effect` and the
enchantment slot write). The sender gets its line back
through `PendingCommandReply`, drained by `drain_command_replies` in its own
tick, so the reply goes to the client that typed the command and no session ever
touches another session's `PlayState`.

Two ordering choices are deliberate. The drains sit **before** the dead-player
early return in `step_survival`, so an action queued for a dead player is still
consumed on that player's next packet: `/kill` answers "already dead" instead of
leaving a record behind, and a queued teleport still lands (the player's own tick
is what moves them, alive or not). The action queue is a plain vector under its
own mutex, applied in queue order, and an action whose target left between
resolve and queue is dropped rather than re-aimed at a stranger who took the
name.

### The forms

| form | applied by |
| --- | --- |
| `/gamemode <mode> <player>` | the target's tick (`apply_gamemode` + reply) |
| `/kill <player>` | the target's tick (`generic_kill`, `Float.MAX_VALUE`) |
| `/damage <player> <amount> [type]` | the target's tick (the same sink as the self form) |
| `/tp <player> <x> <y> <z> [yaw pitch]` | the target's tick (`do_teleport`) |
| `/tp <player>` | the sender's own tick — a stance read from the registry is enough, so no queue is needed |
| `/tp <player> <player>` | the target's tick; the destination's stance is read from the registry (the reply names the destination, not the coordinates) |
| `/give <player> <item> [count]` | the target's tick (`give_item_to_player`: the inventory add, the container sync and the overflow drop) |
| `/xp <add\|set\|query> <player> …` | the target's tick (the same helpers, so `set points` is checked against *their* level) |
| `/effect give <player> …`, `/effect clear <player> [effect]` | the target's tick (`add_player_effect`, or the removal and both of its packets) |
| `/enchant <player> <enchantment> [level]` | the target's tick (their held stack, its slot resync) |

Relative coordinates in the target form resolve against the *sender's* position,
which is what brigadier's `EntityArgument` does. `/tp <player>` keeps the
target's yaw and pitch, like `/tp <x> <y> <z>` does.

### What is verified

`tests/commands_test.py` (ctest `commands`) already had two clients, so the
cross-session steps join the end of that session: bot A commands bot B, both
clients are driven with a `flying` per slice (a real client's one-packet-per-tick
clock is what applies a queued action), and every step asserts the **target's own
packet family** as well as the sender's feedback —

* `/gamemode creative CmdViewer`: GameEvent 3 with value 1 at bot B, and
  `"Set CmdViewer's game mode to Creative"` at bot A; back to Survival the same
  way (GameEvent 3 = 0).
* `/tp CmdViewer 40 70 40`: PlayerPosition (0x48) at bot B with those
  coordinates; `/tp CmdViewer`: PlayerPosition at bot A with bot B's position;
  `/tp CmdViewer CmdTester` (after the sender moves to 20 70 20): PlayerPosition
  at bot B with 20 70 20 — a spot only the sender has, so the step cannot pass on
  where the target already stood — and `"Teleported CmdViewer to CmdTester"`;
  `/tp CmdViewer Nobody`: `"Player 'Nobody' not found"` on the destination.
* `/damage CmdViewer 3`: set_health at bot B reads **17.0**.
* `/kill CmdViewer`: player_combat_kill (0x44) + health 0 at bot B.
* `/give CmdViewer minecraft:diamond_sword 1`: container_content (0x12) at bot B
  with slot 36 holding item 964 × 1, which is their inventory, not the sender's.
* `/xp add CmdViewer 5 levels` then `/xp query CmdViewer levels`: `"Gave 5
  experience levels to CmdViewer"`, then `"CmdViewer has 5 experience levels"` —
  the query answer can only come from the target's own bar.
* `/effect give CmdViewer speed 10 1`: update_mob_effect (0x84) at bot B;
  `/effect clear CmdViewer speed`: remove_mob_effect (0x4E) at bot B; and with two
  effects on them, `/effect clear CmdViewer` sends one 0x4E per effect
  (`onEffectsRemoved`), which is the clear-all branch's own shape.
* `/xp set CmdViewer 100000 points`: `"Cannot set experience points above the
  limit of …"` — the ceiling is computed from the *target's* current level, so
  the answer can only come from their tick.
* `/enchant CmdViewer sharpness 2`: the enchanted slot re-sent (0x14) at bot B —
  evaluated against *their* held stack, which is the sword from the `/give` step.
* `/tp Nobody`: `"Player 'Nobody' not found"`, which is the resolve path.

`tests/effects_test.py` (ctest `effects`) covers the same queue from the other
side: one client `/damage`s and `/effect give`s another, and the assertions read
the *target's* health and effect packet after a barrier on its own socket, so a
reply landing at the sender cannot pass for the change landing at the target.

Red checks: with the `drain_player_actions` call removed the test fails at the
first step (`sender feedback missing: []`); with only `kGive` skipped in the
drain (`continue` for that kind) the test passes the self `/give` step and fails
at the cross-session one, also with `sender feedback missing: []`; with the
entity-to-entity branch disabled the `/tp CmdViewer CmdTester` step gets the
usage line back and fails. All were restored byte-identically (`grep -rn 'RED
CHECK' src/` empty) and `commands` (41.0 s) and `effects` (40.5 s) pass.

One real defect surfaced on the way: `a95a792` had committed a leftover
`if (action.kind == PlayerActionKind::kXp) continue; // RED CHECK ONLY` at the top
of the drain, so a `/xp` queued for another player was consumed and silently
dropped — no level change, no reply. With that line present the test fails at the
`/xp add CmdViewer 5 levels` step (`sender feedback missing: []`); the line is
gone and the step is green.

### What is left

Every form of every command in this family now names another player, and the
table above is the complete list. What is still outside it: **selectors other
than `@s`/`@p`** (there is no `/tp @a …` or `[limit=…]` — a selector engine is
its own slice, and the reply text assumes one target), and the `at <location>` /
`by <entity>` clauses of `/damage`.

The interesting part of this half was that none of the four commands is "apply a
value" — each also owns a *packet obligation*
(`/give` the container sync, `/effect` its own add/remove packets and the
attribute resync, `/enchant` the held slot, `/xp` the level bar) — so the action
carries the input, not the result, and the target's tick computes and sends it.
The refusals therefore happen on the target's side too: `/xp set points` above
their current level's bar, `/enchant` on an item that cannot take it, `/effect
clear` of an effect they do not have, all answer the sender through the same
reply queue.

## Milestone K follow-up — the last two algorithmic feature kinds (ice spike, geode)

The generator's kind table had two entries left as `kOther`, and the tool already
carried half-written config extractors for both (the spike's read fields that do
not exist on `SpikeConfiguration`, and the geode's layers read from the wrong
objects). Both kinds are now applied; the only configured features left
unapplied at that point were the **two fossils**, whose placement is a structure
template and which therefore belong with the structure engine — they landed in
the section at the end of this file.

### Ice spike (`SpikeFeature`)

`minecraft:ice_spike` is a config with three fields rather than the `{}` the
generator comment had assumed: the spike state (`packed_ice`), the block it may
stand on (`matching_blocks: snow_block`) and the blocks it may replace (the
`ice_spike_replaceable` tag). The runtime walks down to the first non-air cell,
requires `can_place_on` there, adds `nextInt(4)` to the origin, builds the
7–10-cell spike out of shrinking ellipses (border cells thinned by the 0.75
roll) with vanilla's downward mirror, then carries the trunk down through air or
the tag until it meets stone or the world's y=50 floor. The config row uses the
flat table's `a`/`ref`/`ref2` slots and no ints/floats.

### Geode (`GeodeFeature`)

The config is the expensive one: five layer providers (filling air, amethyst,
budding amethyst, calcite, smooth basalt), the `features_cannot_replace` and
`geode_invalid_blocks` lists, the four inner placements, and the codec defaults
for every number the pack omits (`distribution_points` 3–4, `point_offset` 1–2,
gen offsets ±16, layer thicknesses 1.7/2.2/3.2/4.2, crack 0.95/2.0/2). The flat
row grew from three state slots to five to hold the layer stack, and the inner
placements travel in `child2` as `name;props` entries.

The runtime is `GeodeFeature.place`: the 3–4 distribution points and their
invalid-block scan, the optional crack, the noise-displaced shell sum over the
whole `[-16, 16]` box, the five layers, then the crystal pass over each potential
cell against `BuddingAmethystBlock.canClusterGrowAtState` in
`Direction.values()` order. `BlockPos.betweenClosed`'s x-then-y-then-z order is
kept because two random draws happen inside the loop. The test found and fixed
one interaction with this stage's declared **chunk confinement**: the validity
scan used to read a point outside the column as air (the synthetic
out-of-chunk state) and abort a geode that merely sat near the border; an
out-of-column point is now not counted either way, and its writes are dropped by
the same confinement rule as everything else.

Two honest limits, both inherited from the stage's contract: the geode's normal
noise is a `WgNormalNoise` seeded from the world seed through this port's
Xoroshiro stack where vanilla builds a legacy-`RandomSource` one, and a fluid
cell the hollow exposes is not scheduled for a tick (the stage writes blocks, it
does not run the fluid loop).

### Verification

`ctest -R worldgen-feature` is **366 checks** (from 281), all green in 2.54 s:
the ice spike is pinned on a constructed `ice_spikes` chunk (every biome cell
rewritten and every column capped with `snow_block`), where the kind's own
dispatch counter moves, more than 20 `packed_ice` cells appear, every one of
them replaced air or a tag member, and the deepest is above the trunk's y=50
floor; the geode is pinned on a generated chunk copied to successive chunk
coordinates until its 1-in-24 rarity draw passes, then checked for all four
materials, the air core, the amethyst-bounded-by-calcite and
calcite-bounded-by-basalt majority (a geode is wider than a column, so the
confined stage always clips part of its rim), and a cell-for-cell deterministic
replay. A red check is the pre-slice build: the spike's counter reads zero and
no `packed_ice` exists, and the geode kind is counted as skipped.

The golden decoration fixture was regenerated deliberately with
`plusmc-feature-dump --diff` first: the diff was **twelve ledger lines (two per chunk), 0 cells** —
in these six chunks the geode application writes nothing — its own invalid-block
scan rejects the site, or the confined stage clips the whole write — so the cells
are unchanged and only `applied`/`skipped_kind` move. The fixture now
records the new ledger, and no other chunk's cells moved. `ctest -R worldgen`
(14.4 s) and `ctest -R tier-coverage` stay green; the full tree builds.

## Milestone K follow-up — the fossils, and the template half of the structure engine

The last two configured feature kinds, `minecraft:fossil_coal` and
`minecraft:fossil_diamonds`, are now applied. They are different in kind from
every other feature: their placement is a **structure template**, not a block
pattern the runtime can draw directly. The slice therefore adds the
fossil-shaped half of the template engine the 34 carried structures still need,
and names the boundary: the jigsaw pieces and the general processor set remain
the structure slice, not this one.

### The templates are read by the generator, not the server

`tools/gen_worldgen_registry_table.py` gained a minimal NBT reader (gzip +
big-endian, the tags a template uses) and emits a fourth header,
`src/world/worldgen_fossil_table.h`, from the pack's own
`data/minecraft/structure/fossil/*.nbt`:

* the **16 templates** (eight skeletons, eight ore overlays), resolved to
  1,141 block cells in the template's own block order — the order the rot
  processor's per-block random draws follow — over four distinct states
  (`bone_block` x/y/z and `coal_ore`);
* the **two configured features'** template-ref lists, the
  `max_empty_corners_allowed` gate, and the processor integrities read from the
  pack's own `processor_list/fossil_rot.json` (0.9) and
  `fossil_coal.json`/`fossil_diamonds.json` (0.1);
* the diamonds overlay's one `rule` processor, which the generator validates is
  exactly the shape the runtime models (`block_match` on the template block's
  own state, an always-true location predicate, no position predicate or block
  entity modifier) before emitting its output;
* the protected-block list resolved from
  `#minecraft:features_cannot_replace`.

Anything else in a fossil processor list fails the generator rather than being
silently ignored. The feature table's rows for the two features now read
`WgFeatureKind::kFossil` with the fossil config index; `kOther` stays last in
the enum as the sentinel, but no configured feature can carry it: an unknown
feature type now fails the generator instead of falling through to a row the
decoration stage counts and never dispatches.

### The runtime (`world/worldgen_fossil.{h,cpp}`)

`place_fossil` ports `FossilFeature.place` in vanilla's draw order and geometry:

1. `Rotation.getRandom` (`nextInt(4)`) and the template-pair index;
2. the **rotated size** (`StructureTemplate.getSize`) and the low corner
   (`origin - rotatedSize/2`), then the lowest `OCEAN_FLOOR_WG` column under the
   footprint;
3. `targetY = max(lowest - 15 - nextInt(10), minY + 10)` and the
   `getZeroPositionWithTransform` origin — the transform table was **read off
the 26.2 server's own `StructureTemplate`** (a small Java probe against the
   shipped jar) rather than inferred from the rotation names, and is pinned in
   the test: sizes (3,4,13) -> 13x4x3 for both quarter turns, zero positions
   (12,0), (2,12), (0,2) for 90/180/270;
4. `countEmptyCorners` over the template box's eight corners (air, water or
   lava), refused above `max_empty_corners_allowed` before any write;
5. the skeleton and the overlay, each with the `nextInt(1)` palette draw, one
   `nextFloat` integrity roll per block in template order, the config's rules,
   and the protected-block check; `bone_block`'s `axis` is rotated with the
   quarter turns (x <-> z) and the diamonds rule rewrites surviving `coal_ore`
   cells to `deepslate_diamond_ore`.

Two limits are named in the header rather than hidden, both inherited from the
stage's chunk confinement: a footprint column outside the chunk answers the
height scan with the nearest own column, and an out-of-column corner counts as
**not empty** (vanilla reads the neighbour); writes outside the column are
dropped like every other kind's. The templates carry no block entities, so the
missing block-entity path costs nothing here.

### Verification

`ctest -R worldgen-feature` now runs **1032 checks in ~2 s**; the fossil
block adds the transform pins, both configureds' kinds/configs/integrities and
the rule output; places the coal feature on a constructed stone column (58
writes, 51 bone, 4 coal, y 37..40 — exact values pinned), repeats it for
determinism (same counts and cell digest), places the diamonds feature (40
writes, 34 bone, 3 deepslate diamond ore, no coal), refuses a bedrock column
(protected blocks) and an all-air column (eight empty corners > 4), and finally
finds a chunk where `fossil_upper`'s rarity draw passes and **decorates** a
constructed desert column at that coordinate: the stage's own
`applied_by_kind[kFossil]` moves and 50 bone cells are read back. The golden
decoration dump is unchanged (none of its six chunks' biomes lists a fossil at
a passing draw), `ctest -R worldgen` is still **152,191 checks**,
`worldgen-wire` passes, and re-running the generator leaves every header
byte-identical.

### The structure placement half

The structure registry now carries each set's **placement config**, read from
the pack's own `structure_set/*.json`: the random-spread `spacing`,
`separation`, `salt`, `spread_type` (`linear` or `triangular`), the frequency
gate and its reduction method, an exclusion zone, and the concentric-ring
fields (`distance`, `spread`, `count`, `preferred_biomes`) for strongholds. A
pair the runtime could not use, an unknown placement type or an unknown spread
type fails the generator rather than becoming a default.

`world/worldgen_structure.{h,cpp}` ports
`RandomSpreadStructurePlacement.getPotentialStructureChunk`: floor-divide the
chunk into its spacing square, seed a `WorldgenRandom(LegacyRandomSource(0))`
with `regionX * 341873128712 + regionZ * 132897987541 + seed + salt`, draw one
`nextInt(spacing - separation)` per axis (two, averaged, when triangular), and
add the draws to the square's corner. **The pieces themselves are not built
yet** — the chunk-crossing template writer and the jigsaw start pools are the
next slice.

The **frequency gate** (`StructurePlacement.applyAdditionalChunkRestrictions`)
is applied on top of the candidate: a row with `frequency < 1` passes its
`frequency_reduction_method`, and the pack ships three such rows — buried
treasure (`legacy_type_2`, 0.01), pillager outposts (`legacy_type_1`, 0.2) and
mineshafts (`legacy_type_3`, 0.004). All four reducers are ported:
`default`/`legacy_type_2` mix the chunk into a `setLargeFeatureWithSalt` seed
and draw a float, `legacy_type_3` uses `setLargeFeatureSeed` and a double, and
`legacy_type_1` seeds one draw per 16 x 16-chunk region and takes
`nextInt((int)(1.0f / frequency))` — a draw whose answer is shared by all 256
chunks of its 16 x 16-chunk region, which is why the gate's test pins "the
outpost gate answers the same way 64 times" in a 16 x 16 chunk square. Two
details the Java bytecode settles and a from-the-name implementation would get
wrong: the outpost row's gate is a region-wide draw, not a per-chunk one (256
chunks in the square, four regions, so the pinned square has exactly 64 passes
or none); and `default`'s call site passes `(seed, salt, chunkX, chunkZ)` into a
helper that multiplies its first two ints by the two constants, so its mixed
seed is `salt * 341873128712 + chunkX * 132897987541 + seed + chunkZ` — the
opposite argument order from the candidate path, which the pinned digest caught
rather than the names. An unknown reduction method in the pack now fails
generation instead of falling back to a default draw.

The **exclusion zone** (`StructurePlacement.applyInteractionsWithOtherStructures`,
the last of `isStructureChunk`'s three gates) is applied too. The pack ships one:
pillager outposts carry `other_set` `minecraft:villages` with `chunk_count` 10,
so an outpost candidate is refused when any chunk of the inclusive
`(2 * 10 + 1)`-square around it — the 441 chunks vanilla's
`ChunkGeneratorStructureState.hasStructureChunkInRange` walks — is a village
start. `world/worldgen_structure.cpp` now ports `isStructureChunk` in vanilla's
order (the candidate names itself, the frequency gate passes, no start of the
other set lies within the zone) and `hasStructureChunkInRange` with both bounds
inclusive, which is the bound the 10/11-chunk pins turn on. The generator
refuses an `other_set` that is not a set in this table, a `chunk_count` outside
the codec's 1..16, and a chain of zones that loops back on itself (which would
make the scan recurse forever). A concentric-ring row answers `false` from the
seed-only `isStructureChunk`: its starts are the stronghold ring list, which
needs the biome source; `WgStructurePlacementState` carries that list and
answers the same question with it (below).

The **start-chunk biome test** is carried with the placement. Each structure's
`biomes` `HolderSet` is resolved transitively by the generator —
`#minecraft:has_structure/stronghold` is `#minecraft:is_overworld`, so the
stronghold row resolves to 55 concrete biomes — into 294 names across the 34
structures, and `wg_structure_biome_allowed` is
`Structure.biomes().contains(biome)`. `wg_structure_set_has_biomes` is
`ChunkGeneratorStructureState.hasBiomesForStructureSet`: 17 of the pack's 20
sets have a biome the overworld source can produce (the end and nether sets do
not, and vanilla drops them from the overworld's `possibleStructureSets`).
`wg_structure_start_biome_is_valid` ports `Structure.isValidBiome` — the noise
biome at the start's generation point, looked up at `QuartPos.fromBlock` on
each axis, must be one of the structure's own — and takes the generation point
as a block position. Which position that is belongs to each structure type's
`findGenerationPoint`, so it arrives with the pieces; the ring list below is the
one place this slice supplies it itself.

**The stronghold rings** are generated too. `wg_structure_ring_positions` ports
`ChunkGeneratorStructureState.generateRingPositions` against the pack's own
single `concentric_rings` row (`distance` 32, `spread` 3, `count` 128): the
`LegacyRandomSource` angle, the `4 * distance + distance * circle * 6` radius
plus its `±1.25 * distance` jitter, one `fork()` per ring point, and the
`findBiomeHorizontal(..., 112, preferred)` search over the branch's own column
of 38 `#minecraft:stronghold_biased_to` biomes. The search is vanilla's
`findClosest=false` overload: the full `(2 * 28 + 1)`-quart square at the outer
radius, `z`-then-`x`, reservoir-sampling each match with
`nextInt(found + 1)`, and falling back to the ring point when no preferred
biome is found. It is fed by `WgClimateSampler`, a `RandomState.sampler()` that
keeps one marker-free density graph for the whole search instead of rebuilding
a one-cell `NoiseChunk` for each of the 416k samples.
`WgStructurePlacementState` owns the per-placement lists (generated lazily once,
like vanilla's `ringPositions` futures) and answers `isStructureChunk` and
`hasStructureChunkInRange` over them, including a ring set named by an exclusion
zone.

One honest limit: vanilla's `Climate.RTree` has a thread-local `lastResult`
warm start, so its own ring list depends on the order the async ring tasks
happened to run. The port's `wg_select_biome` is the cold search the rest of the
worldgen stage uses, and the pinned ring digests are the server's **cold**
answer (a probe clears `lastResult` before every sample). The live server's
seed-42 list differs from that at six of its 128 positions, each by one chunk
in x; the cold list is the deterministic one this port can reproduce, and the
warm-start caveat is the same one `worldgen_biome.cpp` names.

**Verified.** `ctest -R worldgen-feature` was **1830 checks** after the placement
slice (about 35 s on this machine; the three 128-point ring searches, 1.25 M
climate samples, dominate the run); the piece slice below took it to 2118, and the later structure-table regeneration to 2261.
The row values are pinned against the pack for the default
and gated sets (desert pyramids, end cities, villages, mansions, buried
treasure, mineshafts, pillager outposts, strongholds), eleven candidate chunks
are pinned against the 26.2 server's own RNG for positive and negative regions
and both spread types, the negative floor-division is pinned by
`(-1, 32) -> -1`, `(-33, 32) -> -2`, and every random-spread row's candidate is
checked to sit inside its square with the separation margin left empty. The
gate is pinned by twelve digests — all four reducers over three seeds each, on
a 15 x 15 chunk grid — read off the server's
own private reducers through reflection, plus the three gated pack rows over
the 16 x 16 chunk square of one outpost region (the outpost gate answering the
same way 64 times, and mineshafts' first passing chunk at `(4, 0)`), and every
ungated row is checked to answer true without drawing even at seed
`INT64_MIN`. The exclusion zone is pinned two ways, both against the server's
own `isStructureChunk`: eleven `hasStructureChunkInRange` answers around the
seed-42 village start at `(262, 241)` — ten chunks away true on either axis and
on the corner, eleven false — and three 320 x 320-chunk grids over seeds 42, -1
and 1234567890123, pinning the candidate-plus-gate count (17 / 13 / 19), the
surviving count (8 / 10 / 12), the 9 / 3 / 7 chunks the zone removes, the digest
of the survivors and the first removed chunk each time; every survivor is also
checked to have no village start within ten chunks. The biome sets are pinned by
their 294 names and the probe's counts (stronghold 55, trial chambers 54,
pillager outpost 12, ancient city 1), the 17-of-20 set filter, and a digest of
`Structure.isValidBiome` over all 34 structures at eight positions (the probe's
answer bits). The ring list is pinned at seeds 42, -1 and 0 — 128 chunks each,
seed 42's first eight `(-25,-141) (107,48) (-121,96) (324,13) (170,312)
(-170,289) (-288,-5) (-142,-261)`, and digests `6426093696122114914`,
`7903115709579460572` and `1837920566000557008` — with the placement state
accepting every ring chunk, rejecting its neighbours, caching the same list, and
matching the free function on the random-spread sets.

### The first pieces: shipwrecks

Structure application now has a piece builder. `ShipwreckStructure` is the
first kind because it needs everything the others will — a real template, a
rotation pivot, multiple material palettes, a chunk-crossing footprint and the
vanilla ignore processor — without jigsaw assembly or hand-coded rooms.
`tools/gen_worldgen_registry_table.py` resolves the twenty
`structure/shipwreck/*.nbt` templates into
`src/world/worldgen_structure_piece_table.h`: one block list per template (the
NBT's `state` index is palette-local), the eight material palettes each
template carries (so the same hull can be spruce, oak, jungle or dark oak), and
`ShipwreckPieces`' two template arrays in their own order — the order is
load-bearing because `Util.getRandom` indexes them with `nextInt`.

`world/worldgen_structure_piece.cpp` ports the path end to end.
`wg_shipwreck_start` is `Structure.generate` for the shipwreck set: the
weighted member pick from a `WorldgenRandom.setLargeFeatureSeed` stream, the
per-attempt context random (`Rotation.getRandom` then `Util.getRandom`), the
chunk-centre column's `OCEAN_FLOOR_WG`/`WORLD_SURFACE_WG` height for
`Structure.isValidBiome`, and the template box through
`StructureTemplate.getBoundingBox(position, rotation, (4, 0, 15), NONE)`. The
piece position is vanilla's fixed `(chunkMinX, 90, chunkMinZ)`; the real height
is chosen at placement time. Eight starts over four seeds are pinned against
the 26.2 server's own `Structure.generate` (the seed-42 ship at `(12, 28)`,
six for seed -1 including all three rotations, the seed-0 beached ship), with
five candidate chunks that the server rejects — three not in the set's
candidate grid, two whose centre biome neither member allows — pinned to
produce no start.

Placement is the chunk-crossing writer. The palette is vanilla's
position-seeded draw (`RandomSource.create(Mth.getSeed(templatePosition))`),
the height is `ShipwreckPiece.postProcess`'s: the unrotated footprint's mean
`OCEAN_FLOOR_WG` height for an ocean ship, the lowest `WORLD_SURFACE_WG` height
minus half the template height and a 0..2 draw for a beached one. The draw is
derived from the start's own position rather than from the decorating chunk's
random, so a hull lands at the same height from every chunk that sees it — the
property the stitched output depends on. Blocks rotate through the decompiled
`StructureTemplate.transform` formulas; the states rotate only where vanilla's
block classes do (`facing`, `axis`, and a fence's four connections), and
`BlockIgnoreProcessor.STRUCTURE_AND_AIR` drops air and `structure_block`.
`APPLY_WATERLOGGING` is applied too: a cell that held source water fills the
placed state's `waterlogged` property. Writes are clipped to the target
column, and a start is found by scanning the shipwreck set's candidate chunks
within `kWgShipwreckChunkReach` (computed by the emitter from the templates'
pivoted boxes: one chunk) of the target.

Ordering is this port's own, like the feature stream: vanilla places pieces in
`applyBiomeDecoration` with the decoration random, this bridge places them
after the feature stage. The heights therefore come from the **surface**
stage's columns, not a partly decorated one — which is also what makes a
crossing piece's height independent of the target chunk. Block entities are not
modelled: the templates' `structure_block` data markers are ignored (the chest
blocks they mark are placed empty), and the templates carry no entity data.

**Verified.** `ctest -R worldgen-feature` was **2118 checks** at this slice (about 35 s on this machine, the 128-point ring searches still dominating; the structure-table regeneration later took it to 2261). The new pins are:
the twenty templates' sizes, palette counts and block counts; the 80 pivoted
boxes and the 160 palettes digested against the server's own
`StructureTemplate` (the palette digest feeds every block's state and position);
the rotation of `facing`, `axis` and fence connections; the eight starts and
five refusals above, each checked down to the box minima and the centre column's
heightmap value; and the applied output for seed 42's ship at `(12, 28)`, whose
pivoted box covers six chunks (11..13 x 28..29): all **638** non-ignored blocks
of its palette land exactly once across those six columns, with a pinned digest
over the changed cells, the bridge (`fill_generated_decorated_chunk`) matching a
direct carve+decorate+apply column, no `structure_block` or air write, the
waterlogged rule holding on every placed state that carries the property, and
the chest blocks present.

### The second pieces: swamp huts

The first **hand-coded** piece kind, and the complement of the shipwreck
slice. `SwampHutStructure` has no template: its 7 x 9 x 7 building is Java
geometry plus a direction, so it exercises exactly what a template hides — a
`ScatteredFeaturePiece`'s orientation transform and the `Mirror`/`Rotation` that
`StructurePiece.placeBlock` applies to block *states*. It is also the first
kind whose footprint sits entirely in its source chunk (the box starts at the
chunk's minimum corner and reaches 8 blocks on a 16-wide chunk), so the writer
has no cross-chunk stitching to get wrong; the shared entry point still clips
it to the target column.

`wg_swamp_hut_start` is `Structure.generate` for `minecraft:swamp_huts`: the
set's candidate gate, the context random's first `nextInt(4)` over
`Direction.Plane.HORIZONTAL` (`north`, `east`, `south`, `west`), the chunk
centre's `WORLD_SURFACE_WG` first *occupied* height (`getFirstOccupiedHeight`
is the heightmap's first-free answer minus one) for `Structure.isValidBiome`,
and the `ScatteredFeaturePiece` box at `(chunkMinX, 64, chunkMinZ)`. The
placement height is `updateAverageGroundHeight`: the mean of the 63 footprint
columns' `MOTION_BLOCKING_NO_LEAVES` first-free heights. That is the
complement of the probe's first pass, which used `getFirstOccupiedHeight` and
was one low; the correct average is the first-free height. The whole footprint
is in the source chunk, so vanilla's "first chunk to post-process" memo is the
source chunk here as well and there is no seam choice to invent.

`wg_place_swamp_hut` is `SwampHutPiece.postProcess`: all eight `generateBox`
calls, the oak-fence posts and the two eave fences, the three air cells, the
potted red mushroom, crafting table and cauldron, the four stair runs with
their four outer-corner `shape` overrides, and the four `fillColumnDown`
oak-log pillars. Coordinates go through `getWorldX`/`getWorldZ`
(north/south run the width along x, east/west along z; north and west reverse
the local z), while states go through `Mirror.LEFT_RIGHT` (south and west)
and then `Rotation.CLOCKWISE_90` (east and west) — the two transforms are
separate and are applied in vanilla's order. `fillColumnDown` stops at the
first non-replaceable cell (air, liquid, glow lichen or seagrass) or at
`minY + 1`. The witch and cat a real piece spawns are not modelled; there is
no structure-entity path in the bridge, and the block layout is complete.

`apply_generated_structures` now scans four sets: buried treasure on the target
chunk, igloos over the one-chunk reach, shipwrecks over the one-chunk reach,
then swamp huts on the target chunk itself. The set order follows the pack's
structure-set registry, and `WgStructureApplyStats` counts all four.

### Igloo and buried treasure

The next two kinds exercise the other halves of the template writer and the
first structure chest that is not template-placed.

**Igloo.** `IglooStructure` is `onTopOfChunkCenter(WORLD_SURFACE_WG)` and then
`IglooPieces.addPieces`: one context random, `Rotation.getRandom`, a 50%
`nextDouble` laboratory draw, `nextInt(8) + 4` ladder segments, and the top
template last. The three `structure/igloo/*.nbt` templates carry their own
pivots — top `(3,5,5)`, middle `(1,3,1)`, bottom `(3,6,7)` — so the generated
`WgPieceTemplate` now carries `pivot_x/y/z` rather than the shipwreck constant.
Each piece's `postProcess` first computes `height - 90 - 1` at its own entrance
column `(3 - offsetX, 0, -offsetZ)` (WORLD_SURFACE_WG, not OCEAN_FLOOR) and
moves that piece by the difference; the top then replaces its trapdoor cell
with a snow block when the cell below is neither air nor a ladder. The pieces
are applied in insertion order (bottom, ladders, top), because the later ones
overwrite the earlier where they overlap. Igloo settings use
`BlockIgnoreProcessor.STRUCTURE_BLOCK` — air is *placed*, unlike a shipwreck's
`STRUCTURE_AND_AIR` — and `LiquidSettings.IGNORE_WATERLOGGING`. Its `chest`
marker sits above a chest that is already in the bottom template; the marker
cell is explicitly set to air by `handleDataMarker`, and the chest one below
receives `minecraft:chests/igloo_chest`.

**Buried treasure.** `BuriedTreasureStructure` puts one piece at the chunk's
`(9, 9)` column and `postProcess` walks down from `OCEAN_FLOOR_WG` to the first
cell whose block below is sandstone, stone, andesite, granite or diorite. It
fills the eight surrounding cells that are air/liquid — from below when the
cell under the relative position is also air/liquid, otherwise with the
current cell's block or sand when the current cell was air/liquid — then
places `minecraft:chest` with `minecraft:chests/buried_treasure`. The chest
faces away from its only solid horizontal neighbour (`StructurePiece.reorient`),
reimplemented over the chunk's own states. The chest's loot seed is the same
position mix the shipwreck and igloo markers use.

**Verified.** `ctest -R worldgen-structure` is **183 checks in 0.8 s** — a
separate target, deliberately: the 128-point ring searches make
`worldgen-feature` a 35–80 s test, and a piece kind needs no ring list. The
writer is pinned against the 26.2 server's own `SwampHutPiece.postProcess`
run over a synthetic level (`build/probes/SwampHutPostProbe.java`): four
orientations, 136 writes each, 133 changed cells, and one FNV-1a digest per
direction over the sorted `name[props]@x,y,z` rows. One row is asserted
separately (`facing=south,half=bottom,shape=outer_left,waterlogged=false` at
world `(32, 69, 49)` for the south piece), so a digest mismatch points at the
mirror first. The start half pins two real candidate chunks of seed 42 —
`(-51, -23)` and `(-17, 22)`, both east, with their centre heights, average
ground heights and boxes from `build/probes/SwampHutProbe.java` — and checks a
non-candidate chunk produces no start. The apply half fills `(-51, -23)` at the
surface stage, asserts one candidate/start/piece, and compares every cell
(384 y × 256 x/z) with a direct start+write chunk. `worldgen-feature` still
passes (the swamp-hut scan adds no candidate near its pinned chunks), and
`ctest -R 'worldgen|worldgen-wire'` stays green.

The igloo and buried pins are the server's own too. `IglooBuriedStartProbe`
records six seed-42 igloo starts — the 50% laboratory draw, depth and every
piece's pivoted box, including the 1-piece top-only starts — and four buried
treasure positions. `IglooPostProbe` runs `IglooPiece.postProcess` over the
same synthetic terrain as `SwampHutPostProbe`; the test rebuilds chunks
`(208,-305)` and `(208,-306)` and matches **468 / 35 changed cells** and their
digests exactly. `BuriedPostProbe` does the same for the `(127,-197)` chest:
**5 changed cells**, the digest, and the chest block entity at `(2041, 67,
-3143)`. The apply-path check fills `(127,-197)` at the surface stage and sees
the buried start and its block entity through `apply_generated_structures`.

### Structure loot

The first chest contents the generated world can actually open. Vanilla's
structure chests are not a block-state property: a piece writes a block entity,
the block entity names a loot table (and a seed), and `LootTable` fills the
container on first access. This port now carries that path for the kinds it
builds, and the tables for every structure chest/dispenser, so the next piece
kind only has to name a table and a position.

**The generated data.** `tools/gen_worldgen_registry_table.py` now also emits
`src/world/worldgen_loot_table.h`: all 71 structure container tables — 56
`loot_table/chests/**`, three `loot_table/dispensers/**`, six
`loot_table/archaeology/**`, one `loot_table/pots/**` and five
`loot_table/spawners/**` — flattened into pools, weighted entries,
composite/nested-table entries, `random_chance` conditions and 639 function
rows. Item, empty and table entries, uniform/constant rolls and the functions
whose components the item model carries are interpreted; an entry or function
shape the generator does not model is refused at generation time rather than
silently dropped. The emitter also resolves the templates' `structure_block`
data markers (`supply_chest`, `map_chest`, `treasure_chest`, `chest`) and
carries them on `WgPieceBlock`, so the writer can map a marker to
`minecraft:chests/shipwreck_supply` / `_map` / `_treasure` or
`minecraft:chests/igloo_chest`.

**The resolver.** `src/world/worldgen_loot.cpp` is `LootTable.getRandomItems`
over that data: weighted selection (luck 0, as a generated chest has no luck),
repeatable pool rolls, nested tables, `random_chance`, `set_count`,
`set_damage` (through the item's generated max damage), `set_potion`,
`set_stew_effect`, `set_enchantments`, `enchant_randomly` against the resolved
`on_random_loot` tag, `enchant_with_levels`, and the exploration-map item swap.
`createStackSplitter` is honoured: a rolled count over the stack size becomes
several stacks, never one illegal stack. The same input seed always produces
the same table, and the chest's seed is
`wg_structure_loot_seed(world_seed, x, y, z, table)` — a stable mix of the world
seed, the chest position and the table name, so a chunk's contents do not depend
on which chunk generated the piece.

**What is wired.** A shipwreck's marker block is transformed like every other
template cell; the writer sees its marker, drops the `structure_block` through
the ignore processor, and (only in the chunk that owns the chest) appends a
`minecraft:chest` block entity with the table's rolled `Items`. The monster
room does the same for its up-to-two chests with `simple_dungeon`, and appends
the spawner's `SpawnData`. Both records use absolute `x/y/z`, which is the form
`Chunk::block_entities` and `MemoryWorld::container_at` read. The loot is rolled
when the generated column is built, not when the chest is opened, so it is
covered by the same determinism as the rest of the column and a save carries the
concrete `Items` list.

**Verified.** The new `ctest -R worldgen-loot` target is **6,160 checks in about
0.9 s**: every one of the 71 tables is rolled under three seeds and every
produced stack is checked against the item registry (name, stack size, damage,
potion, enchantment and effect ids); all 888 flattened entries are checked for a
valid item or table reference and all 639 functions for a valid potion,
enchantment or effect; the shipwreck treasure table's determinism and roll range
are pinned; seed 42's six-chunk ship is rebuilt and every chest block entity is
checked against a chest block and a non-empty `Items` list; and the two known
seed-42 monster rooms are checked for their two spawners (with a valid
`SpawnData.entity.id`) and two looted chests. `worldgen-structure`, `worldgen`
and `worldgen-feature` stay green; the feature golden is unchanged because block
entities are not part of its cell comparison.

**Honest limits.** `location_check` is treated as satisfied (the only one in the
tables is a sulfur-cave biome predicate) and `set_name` /
`set_ominous_bottle_amplifier` are applied as no-ops because `ItemStack` has no
custom-name/ominous component. `enchant_with_levels` chooses one eligible
`on_random_loot` enchantment and a cost-scaled level rather than reproducing
`EnchantmentHelper.selectEnchantment`'s weighted cost walk; `enchant_randomly`
does use vanilla's uniform compatible pick and level range. The chest's item
slots are filled in roll order rather than shuffled across the 27 slots, so the
contents are correct but their layout is not vanilla's. The spawner choice is
position-seeded, not the feature's own random draw, for the stream reason above.

### The jungle temple (landed): the first selector-driven hand-coded piece

`JungleTemplePiece` is a `SinglePieceStructure` piece: 12 wide, 10 high and 15
deep, built entirely from code (there is no `structure/jungle_temple`
template), with a 40/60 cobblestone/mossy-cobblestone selector over almost every
shell cell. That makes it the first applied piece whose **material** comes from
a random stream as well as whose geometry does, so it is the first one that can
pin draw order rather than only block placement.

**The start.** `wg_jungle_temple_start` is `SinglePieceStructure`'s
`getLowestY(context, 12, 15)` over the four corners one block past the box, the
sea-level refusal, `onTopOfChunkCenter(WORLD_SURFACE_WG)` for the biome probe,
and `StructurePiece.makeBoundingBox` with the width/depth swap for the east and
west orientations. `ScatteredFeaturePiece.updateAverageGroundHeight(level,
chunkBB, 0)` then averages the 180 footprint columns'
`MOTION_BLOCKING_NO_LEAVES` heights; the whole footprint fits in the source
chunk, so there is no seam-dependent answer. Seed 42's candidate at chunk
`(-105, -502)` is pinned from the 26.2 server: lowest corner **98**, centre
surface height **101**, average **103**, orientation north, box
`(-1680, 64, -8032) .. (-1669, 73, -8018)`.

**The writer.** `JungleTempleWriter` follows `postProcess`'s call order exactly:
the four `generateBox` rings, the air rooms, the stair runs, the two tripwire
loops and their dispensers, the redstone cellar with its sticky pistons and
repeater, the hidden chest, then the main chest. The selector consumes one
`nextFloat` per cell of every `generateBox` that uses it (including cells
clipped out of the target chunk), and each of the two dispensers and two chests
consumes one `nextLong` for its loot-table seed. The port seeds that stream
from `wg_mth_get_seed(anchor_x, 64, anchor_z)` — the same positional seed the
desert pyramid uses — so the output is deterministic and the test's Java probe
can feed `LegacyRandomSource` the same long.

**The bug this found.** `StructurePiece.createChest` writes its reoriented chest
with `level.setBlock`, not with `StructurePiece.placeBlock`; the facing is
already a world direction and must not be mirrored/rotated a second time. The
first writer version sent chests through the ordinary transforming `place`,
which is invisible for a north-facing piece and wrong for the other three
orientations. `ScatteredWriter::place_raw` is the non-transforming write, and
the four direction pins below are what caught it.

**Verified.** `build/probes/JungleTemplePostProbe.java` runs the vanilla
`JungleTemplePiece` against the same synthetic stone/air terrain as
`SwampHutPostProbe`, with a real `ChestBlockEntity`/`DispenserBlockEntity` so
the loot draws are part of the stream. The four orientations are pinned in
`tests/worldgen_structure_test.cpp`: **1,462 / 1,457 / 1,462 / 1,459 changed
cells** and their FNV-1a digests, plus the hidden chest's facing, the four
container block entities, the seed-42 start, the apply path, and a second
application's final-state identity. `ctest -R worldgen-structure` **was 241
checks** when the temple landed, green. A debug comparison of the writer's
per-cell trace against the Java probe's `setBlock` order is byte-identical for
all four directions; the only difference the first pass had was the
chest-facing bug.

**Honest limits.** The block selector's random is the port's positional stream,
not vanilla's decoration random, so the cobble/mossy pattern is a deterministic
rule-compatible pattern rather than a byte match of a live world's temple. The
chest contents use `wg_structure_loot_seed` (position-seeded) instead of the
piece random's `nextLong`, though the draw is still consumed so the selector's
cells do not move. Template block entities and entity data do not exist for this
hand-coded piece; there are no item frames, chest tile-entity names, or
structure spawn overrides to carry.

### The desert pyramid (landed): the 21 x 21 piece that crosses four chunks

`DesertPyramidPiece` is the other 26.2 `SinglePieceStructure`: 21 wide, 15 high
and 21 deep, built entirely from code. The footprint is larger than a chunk, so
this is the first applied hand-coded piece whose **writer is split across four
chunks** rather than clipped to its source.

**The start.** `wg_desert_pyramid_start` follows `getLowestY(context, 21, 21)`
over the four corners at `(minX, minZ)`, `(minX, minZ + 21)`, `(minX + 21,
minZ)` and `(minX + 21, minZ + 21)` in `WORLD_SURFACE_WG`, refuses the candidate
when the lowest first-occupied height is below sea level 63, and probes the
biome at the chunk centre through `onTopOfChunkCenter`. The constructor's
horizontal direction comes from the context random; the orientation does not
change a square box. `postProcess` then performs
`updateHeightPositionToLowestGroundHeight(level, -random.nextInt(3))`: the
minimum `MOTION_BLOCKING_NO_LEAVES` first-occupied height over all **441**
columns, minus one 0..2 draw. The start resolves that final base height once,
so every one of the four target chunks uses the same y. Seed 42's candidates at
chunks `(-86, -110)`, `(196, 148)`, `(-277, -320)` and `(-271, -362)` are
pinned in the test; the probe scanned 39 valid starts and these cover all four
orientations and a base below sea level (`60`).

**The writer.** `wg_place_desert_pyramid` follows `postProcess` in order: the
sandstone floor and the nine hollow rings, the `fillColumnDown` skirt, the two
entrance stair wells, the central chamber and its cut/chiselled columns, the
orange/blue terracotta glyphs, the 21-wide cornice and the front/back friezes,
the TNT cellar with its pressure plate and four corridors, the four
`chests/desert_pyramid` chests, then `addCellar`'s stair run, room shell,
pillar, collapsed sand roof and pottery. `DesertPyramidStructure.afterPlace`
adds one suspicious cell at the collapsed-roof pick and runs the global
afterPlace pass: all potential sand cells (the 75-cell room cube plus the eight
side cells, deduplicated across the whole piece), ordered by `Vec3i`'s
y-then-z-then-x comparator, shuffled by the positional factory's seed, and cut
at `nextInt(5, 8)`. Every target chunk applies that same global result and
writes only the cells its box owns.

**The bugs this found.** The existing skeleton had several:

* the bridge only applied the piece on its **source** chunk, so the other
  three chunks of every pyramid were silently absent; it now scans the same
  shared source window the other multi-chunk pieces use;
* all four chests went through the transforming `place`, so their world facing
  was mirrored/rotated again; they now use `ScatteredWriter::place_raw` (the
  same fix the jungle temple needed);
* the stream skipped `postProcess`'s initial `nextInt(3)` and the four chests'
  `nextLong` draws, so the cellar variant, collapsed roof and later draws were
  shifted;
* `RandomSource.createThreadLocalInstance(seed).forkPositional()` is not seeded
  with `seed`: it takes one `nextLong` from the single-threaded source first.
  Both the roof pick and the afterPlace shuffle now use that factory seed;
* the collapsed-roof seed used the untransformed local anchor instead of
  `getWorldPos`, and the afterPlace set was built from the current chunk only;
* `sandstoneStairs.rotate(COUNTERCLOCKWISE_90)` is north -> west, not east;
* suspicious sand is `suspicious_sand[dusted=0]`, not a property-less state.
  The ocean-ruin suspicious-sand/gravel writer had the same missing property
  and is fixed with it.

**Verified.** `build/probes/DesertPyramidPostProbe.java` runs the vanilla piece
and `afterPlace` over the same synthetic stone/air terrain, with a real
`ChestBlockEntity` and the level random aliased to the piece stream so every
draw is observed. All four orientations are pinned as per-chunk counts and
FNV-1a digests for the four chunks the piece touches (changed cells range from
151 to 2,460 per chunk; the whole piece changes 3,832/3,838/3,832/3,848 cells
for north/east/south/west). The test also pins four server-generated starts,
four chests plus six brushable block entities across the applied chunks, their
non-empty loot, the archaeology table and seed, a second application's
final-state identity, and a direct-writer/bridge equality check.
`ctest -R worldgen-structure` was **630 checks** at that point, green; `worldgen-feature` and
`worldgen-loot` pass unchanged.

**Honest limits.** The whole-piece random is the port's positional
`Mth.getSeed` stream, not the decoration chunk's random, so the roof pattern and
suspicious-cell shuffle are rule-compatible and deterministic rather than a
byte match of a live world. Chest contents use `wg_structure_loot_seed`
(position-seeded) while the four `nextLong` draws are still consumed; brushable
loot seeds use `BlockPos.asLong` like vanilla. The chests' `Items` layout is the
port's roll order, not vanilla's slot shuffle; no chest tile-entity names or
structure spawn overrides exist for this hand-coded piece.

### The mineshaft (landed): rooms, recursive corridors and the minecart proxy

`MineshaftStructure.findGenerationPoint` is the first applied piece whose start
builds a recursive assembly (176 pieces for seed 42's normal shaft) and whose
writer needs vanilla's identity/oriented split. Both halves are in
`world/worldgen_structure_piece.cpp`.

**The start.** The `mineshafts` set's weighted draw picks `minecraft:mineshaft`
or `minecraft:mineshaft_mesa`; when the stub fails `Structure.isValidBiome`, the
chosen member is removed from the running list and the *same* continuing
`WorldgenRandom` stream draws again, exactly as `ChunkGenerator.createStructures`
does. The room is `(chunkX * 16 + 2, 50, chunkZ * 16 + 2)` with the constructor's
three `nextInt(6)` width/height/depth draws. `addChildren` then follows
`MineShaftRoom`, `MineShaftCorridor`, `MineShaftCrossing` and
`MineShaftStairs` in insertion order: the `nextInt(100)` thresholds (20%
crossing, 10% stairs, 70% corridor), the corridor's shrinking `2..4` section
search, the stairs and crossing boxes, the
depth-8 and 80-block limits, the collision test against every earlier piece,
the corridor's rails/spider flags and section count, and the room's four
entrance-box loops. A normal shaft calls `moveBelowSeaLevel(63, -64, 10)`; a
mesa shaft samples `getBaseHeight(WORLD_SURFACE_WG)` at the assembly centre and
moves that centre to `63 + nextInt(surface - 63 + 1)` (or 63 itself on a column
at or below sea level). The stub is placed at the chunk centre x, the chunk's
minimum z and `50 + dy`, and is valid only when its biome set accepts it;
seed 42's normal start at `(-3, -17)` and mesa start at `(-228, -266)` pin all
176 / 123 piece boxes, depths, directions and the room's entrance boxes.

**The writer.** `MineShaftRoom` and `MineShaftCrossing` have no orientation, so
their local coordinates are world coordinates; `MineShaftCorridor` and
`MineShaftStairs` are oriented (`WEST` mirrors left/right and rotates
counter-clockwise 90, `SOUTH` rotates 180, `EAST` rotates clockwise 90) and
every `generateBox` cell gets the state transform after the coordinate one.
The room's two air boxes, entrance writes and upper half-sphere; the crossing's
one- and two-floor air boxes, four support pillars and plank floor; the stairs'
three runs; and the corridor's air shell, 0.8 ceiling wobble, spider-corridor
cobweb fill, per-section supports, fence posts, torches, plank floor, cobwebs,
rails and two chest draws are all in `MineShaftCorridor`/`MineShaftRoom` order.
Every piece reads its neighbours through the target chunk clip and tests
`isInInvalidLocation` (the `#minecraft:mineshaft_blocking` deep-dark biome or a
liquid on the six faces of the expanded box) before writing. Each piece's
stream is `LegacyRandomSource(Mth.getSeed(box.minX, box.minY, box.minZ))`, so a
chunk-border pass writes the same cells from every target chunk.

**The minecart.** `MineShaftCorridor.createChest` places a rail, then gives a
`chest_minecart` the `chests/abandoned_mineshaft` table and one `nextLong` seed.
The port has no entity to hand that to, so the rail stays readable through every
later piece and after the piece pass the surviving cart position becomes a
`minecraft:chest` whose `Items` are rolled from the cart's pinned seed. That
substitution happens in `wg_place_mineshaft`, not inside the corridor, so the
rail's neighbour reads and the piece stream are unchanged.

**Parity.** `build/probes/MineshaftProbe.java` has start, scan, bulk and post
modes. `post` runs every piece intersecting a target chunk against the same
synthetic cave terrain as the other hand-coded probes, emits the minecart rows,
and substitutes the chest proxy exactly as the writer does. The test pins
**121 target chunks / 20,877 changed rows** for the normal start and **90
chunks / 13,493 rows** for the mesa start, the five cave-spider spawners with
`SpawnData.entity.id`, and the four chests' exact block entities (the `Items`
list is serialized and compared against a fresh roll of the pinned minecart
seed, so a changed draw cannot slip through as "non-empty"). The 201 x 201-chunk
scan pins **187 gate-passing candidates, all 187 valid**, with the combined
FNV-1a digest of their type, piece count, box and piece digest.

**The heightmap bug this found.** `WgGeneratedHeights` used to materialise a
**surface** chunk and read its `WORLD_SURFACE` heightmap. `ChunkGenerator`
`getBaseHeight` does not: it walks `iterateNoiseColumn`, i.e. the noise column
*before* `buildSurface`. On eroded badlands the surface rules raise a pillar
above the noise surface, so two mesa starts sampled 3-4 blocks high (boxes
`-3712,61..-3573,89` where the server says `58..86`, and
`-2441,54..-2308,82` where it says `50..78`). The scan digest exposed it even
though both hand-picked starts matched. `WgGeneratedHeights` now fills the
noise stage (`fill_generated_chunk`) and all 187 scan rows match the server;
the expected combined digest and the three probe `HEIGHT` rows are pinned. This
is the same stage every
`getBaseHeight` caller needs, so the fix also makes shipwreck, pyramid, igloo
and village surface snaps use vanilla's column.

**Honest limits.** A chest block stands in for the minecart entity, so a
player finds a chest where vanilla would find a rideable cart; the rail cell and
the minecart's `nextLong` stream are preserved. Chest slots are filled in the
resolver's roll order rather than vanilla's shuffled slot order. Block-shape
queries use the port's `blocks_motion` predicate where vanilla asks
`isFaceSturdy`/`canSupportCenter`, and no structure spawn override or chest
tile-entity name is carried for this hand-coded piece.

### The stronghold (landed): the ring retry, thirteen room kinds and libraries

`StrongholdStructure` is the first applied family whose assembly is not a
bounded recursion: the game rebuilds the whole start until a `PortalRoom` was
placed, and the piece weights are consumed without replacement. Both halves are
in `world/worldgen_structure_piece.cpp`.

**The start.** `StrongholdStructure.generatePieces` clears the builder, calls
`setLargeFeatureSeed(seed + tries++, chunkX, chunkZ)`, resets the piece weights,
and constructs `StartPiece(random, chunkX * 16 + 2, chunkZ * 16 + 2)` (the
`getRandomHorizontalDirection` draw comes before the constructor body).
`StartPiece` is a `StairsDown` with `isSource`, so its `addChildren` imposes a
`FiveCrossing` on the first door and then adds forward. Every generated piece
is appended to `pendingChildren`; the loop removes one at a random index and
calls its `addChildren` until the list is empty. The walk stops adding when
`updatePieceWeight` finds no *bounded* row left below its `maxPlaceCount` — the
unbounded `Straight`/`LeftTurn`/`RightTurn` rows still contribute to the total
draw but cannot keep the start alive. The first port counted those rows as
`hasAny`, so after every bounded kind was exhausted it kept generating: 982
pieces where the server places 97. `moveBelowSeaLevel(63, minY, random, 10)`
then shifts the union, and the retry repeats when `portalRoomPiece` is null or
the builder is empty. The start's public box is
`StructureStart.getBoundingBox` — `adjustBoundingBox` of the pieces' union, and
the stronghold's terrain adaptation is not `none`, so it is inflated by 12 on
every side (seed 42's start is `-447,-67,-2327..-337,-3,-2207` around a piece
union of `-435,-55,-2315..-349,-15,-2219`).

**The rooms.** All thirteen piece kinds are built: the eleven weighted rows in
the game's order — `Straight`, `PrisonHall`, `LeftTurn`, `RightTurn`, `RoomCrossing`,
`StraightStairsDown`, `StairsDown`, `FiveCrossing`, `ChestCorridor`, `Library`,
`PortalRoom`, `StartPiece` and the `FillerCorridor` fallback. The door
geometry, the 5 x 5 corridor's forward/left/right children, the five-crossing's
four offsets (including the decompiled `zOffA`/`zOffB` variables passed as
*y* offsets), the library's tall-first collision test, the portal room's
11 x 8 x 16 box, the depth-50 / 112-block / 4096-piece guards and the
`isOkBox` (`minY > 10`) and collision gates all follow `StrongholdPieces`.
The writer walks the same boxes in the same order: `SmoothStoneSelector`'s
random edge states, the small doors' four types, the room crossing's water
basin, the prison hall's cells and torches, the stair runs, the five-crossing's
slabs and torch, the library's bookshelves, cobweb scatter, ladders,
fences and two `chests/stronghold_library` chests, and the portal room's lava
pools, iron bars, stair platform, twelve eye frames and silverfish spawner.
Chests are reoriented with `StructurePiece.reorient`'s full-cube neighbour
test, and the library's chests carry the generated `Items` block entities.

**Parity.** `build/probes/StrongholdProbe.java` has start, trace, rings, bulk
and post modes. The start pin is seed 42's first ring chunk `(-25, -141)`:
**97 pieces**, box `-447,-67,-2327..-337,-3,-2207`, portal room index 24, and
the FNV-1a digest `17733785529073386920` over every piece field the port
carries. The bulk probe walks all **63 chunks** the inflated box touches and
emits `x,z:changed:digest`; the test pins **31,595 changed rows** and their
combined digest, so a wrong cell in any room fails even outside the three
hand-picked chunks. Those three chunks are pinned separately: the portal room
chunk has 1,742 rows and the digest `13666362845128196747`, the room-crossing
chest chunk `12797717478984946500`, and the tall library chunk 2,028 rows and
`13124720004966124454`, with the library's two chest block entities compared
against a fresh roll of the pinned table seed. The portal room's spawner is
checked for `SpawnData.entity.id = minecraft:silverfish`, and the scan hook
compares the direct writer with `apply_generated_structures` cell for cell.
`ctest -R worldgen-structure` is **1320 checks**, green.

**State bugs this found.** Besides the `updatePieceWeight` early-stop above,
`water` and `lava` were written without their default `level=0` property, which
the bulk digest caught in the room crossing and portal room. The same run
caught `is_solid_render` using `blocksMotion` as a proxy for
`isShapeFullBlock(occlusionShape)`: both cells beside a chest-corridor chest are
slabs, so the port saw two solid neighbours and faced the chest west where the
game's fallback leaves it north. The predicate now classifies slab `type`,
stairs, fences, walls, panes, doors, trapdoors and the other non-cube shapes,
and uses the generated no-occlusion table for glass and ice.

**Honest limits.** Each piece's stream is `Mth.getSeed(box)` (the port's
positional convention), not the decoration chunk's random, so eye-frame
probabilities, selector states and library cobwebs are reproducible and
rule-identical to the probe but not a byte match of a live world. Chest
contents use `wg_structure_loot_seed` (position-seeded) while the piece's
`nextLong` draw is still consumed; slots follow the resolver's roll order, not
vanilla's shuffled fill. Block-shape queries use the name classifier above
rather than the game's baked block models, and the portal room's end portal is
written cell by cell (the `allEyes` block is a normal `end_portal` state, not a
live portal block entity).

### The ocean monument (landed): the room graph and the shared-stream writer

`OceanMonumentStructure` is the first applied start whose geometry is a graph
rather than a template or a recursive corridor: `findGenerationPoint` checks
`#minecraft:required_ocean_monument_surrounding` over the 59 x 59 x 59 cube
centred on the source chunk's (9, 9) column at sea level, takes
`onTopOfChunkCenter`'s `OCEAN_FLOOR_WG` height at the chunk's middle column,
re-runs `isValidBiome` there, and then `MonumentBuilding` expands one
58 x 23 x 58 box into 32 children.

**The start.** `MonumentBuilding` first consumes `nextInt(4)` for its
horizontal direction, then builds the room grid in vanilla's x, z, y order: 46
definitions across the 5 x 4 x 2 body and the 3 x 2 upper shelf, plus the roof
and two wing specials (indexes 1003, 1001, 1002). The source is (2, 0, 0); the
core is a random one of the four (x, 0, 2) slots, and its east/north/up
neighbours are claimed. Every room's openings then go through
`updateOpenings`, the list is shuffled with vanilla's descending Fisher-Yates,
and each room closes two doors where `findSource` proves both sides still reach
the source. The child list is entry, core, the room pieces in shuffled order,
both wings and the penthouse; the port carries every kind as
`WgOceanMonumentPieceKind`, with the room graph as `WgMonumentRoom` rows.

**The writer.** All children run from the building's positional stream
(`Mth.getSeed` of its box corner) in insertion order, and a child outside the
target chunk is skipped without consuming writes -- which matters because a
simple room's pillar draw, a top room's sponge cells and a wing's design are
drawn during `postProcess`, not construction. `MonumentWriter` adds vanilla's
three read-then-write helpers to the shared `ScatteredWriter`:
`generateWaterBox` preserves water and the three ice states while filling
everything else above/below sea level with air/water, `generateBoxOnFillOnly`
replaces only existing water, and `fillColumnDown` walks to the first
non-replaceable cell. The building writes its water shell, wings, entrance
arches and wall, roof and lower/middle/upper walls plus the 7 x 7 pillar grid;
the room writers cover the simple, simple-top, core and four double rooms, and
the wing/penthouse writers cover the gold, sponge and sea-lantern details.

**Parity.** `build/probes/OceanMonumentProbe.java` has find, start and bulk
modes and can dump one target chunk (`... start cx cz tx tz`). Seed 42's first
random-spread source is `(-202, -754)`: box `-3261,39,-12093..-3204,61,-12036`,
33 pieces (the building and 32 children), 49 room rows, and the FNV-1a start
digest `4033139150091024041`. The bulk probe walks all **16 chunks** the box
touches and emits `x,z:changed:digest`; the test pins **103,770 changed rows**
and the combined digest `13007413590596353550`, so a cell wrong in any chunk
fails. The other three orientations are pinned separately: seed 44
`(241, -338)` faces south (`10863205483714595010`, source chunk
`6656`/`14196309955695423550`), seed 45 `(9, -347)` faces west
(`996517210931880261`, `8800627468822043911`), and seed 57 `(-144, -179)`
faces east (`862171760881333074`, `16032392377937409442`). The scan hook
compares the direct writer with `apply_generated_structures` cell for cell on
the seed-42 source chunk, and `ctest -R worldgen-structure` is **1320 checks**,
green.

**Honest limits.** Every block is written, but the elder guardians are not
spawned (the bridge has no structure-entity path). Each child's stream is the
port's positional `Mth.getSeed(box)` convention, and the probe uses the same
seed when it replays `postProcess`, so the dump is rule-identical and
reproducible but not a byte match of a live world's decoration random (vanilla
passes the placement random from `StructureStart.placeInChunk`).

### The woodland mansion (landed): 73 templates and the 514-piece start

`WoodlandMansionStructure` is a single-template-per-piece structure whose
geometry is generated twice: the grid/placer chooses room templates and their
doors, then every piece is a `TemplateStructurePiece` transformed by its own
rotation and mirror. `wg_mansion_start` draws the start rotation from the
context's `setLargeFeatureSeed` stream, reads the four `WORLD_SURFACE_WG`
heights around the source chunk's (7, 7) column, applies the `y >= 60` gate and
the start-biome test, then runs `MansionGrid` and `MansionPiecePlacer` for all
73 `woodland_mansion/*.nbt` templates (entrance, walls, roofs, corridors and
the four room shapes, plus the two 2 x 2 and secret-room variants).

**The writer.** `wg_place_mansion` places every piece whose template box
intersects the target chunk, using the shared palette, pivot, mirror-then-
rotation and marker rules. The `structure_block` marker cell is cleared rather
than kept; `ChestWest`/`ChestEast`/`ChestNorth`/`ChestSouth` create the chest
at the marker cell with the rotated facing and the
`chests/woodland_mansion` table; `Mage`, `Warrior` and `Group of Allays` are
cleared without spawning a mob (the bridge has no structure-entity path).
`WoodlandMansionStructure.afterPlace` follows: a column whose cell at the
start's `minY` is occupied gets cobblestone down to the first non-air,
non-liquid cell, but only while the column is inside the union box and inside
a piece at that `y`.

**Parity.** `build/probes/WoodlandMansionProbe.java` has find, findall, start
and bulk modes. Seed 42's first source is `(-49, -1559)`: box
`-788,69,-24978..-710,99,-24918`, 514 pieces and the FNV-1a start digest
`12291287715087390869`. The bulk probe covers all **30 chunks** the box touches
and the test pins **47,955 changed rows** plus the combined digest
`11842314630865678230`. `findall 20` found starts for the other three
rotations; each pins its own full start digest and one representative chunk:
rotation 1 `(-1100, -1504)` (600 pieces, `15726188401772376339`, chunk
`2,454`/`9047187541241735622`), rotation 0 `(-1420, -537)` (559 pieces,
`2407726527686312004`, chunk `12,343`/`12097738783544816192`), and rotation 3
`(670, -387)` (606 pieces, `5549044616558309115`, chunk
`3,260`/`12092282046044333549`). The scan hook also applies the start through
`apply_generated_structures` on a real generated chunk and compares every
mansion-changed cell with the direct writer, foundation included.

**State bugs this found.** The first bulk dump was short exactly the
foundation rows: the port tested `isEmptyBlock` at the start's `minY` and
footed the empty columns, while vanilla foots only columns that already carry
the wall. The rotation-3 chunk then exposed a straight-rail phase error: both
`north_south` and `east_west` indexed the same four-entry table, so an odd turn
left an east/west track unchanged. Both are fixed and pinned. The same slice
found that an `AnvilBlock` has the identity mirror but a rotating `facing`; the
writer now skips the mirror for the three anvil states, which the rotation-2
dump's single damaged anvil had caught.

**Honest limits.** Templates are complete, but the mansion's named mobs are not
spawned. Chest contents follow the same resolver-order rule as the other
structure families, and each piece's decoration stream is the port's
positional convention rather than a live placement random.

### The pillager outpost (landed): the size-7 jigsaw and the inside tower

`minecraft:pillager_outpost` is a `JigsawStructure`: its JSON gives the
placer a size-7 graph, `start_height` absolute 0, `project_start_to_heightmap`
`WORLD_SURFACE_WG`, `use_expansion_hack` true, an 80-block centre box and
`terrain_adaptation` `beard_thin`. The outpost is the first applied family whose
pieces come from an **inside connector**: the watchtower's connector points
into the base plate, so `JigsawPlacement` contains the tower in the source
piece instead of subtracting it from the shared free shape.

**The start.** `wg_outpost_start` runs the same `build_jigsaw_start` as a
village: the set's candidate and frequency gate, the weighted member pick from
the `setLargeFeatureSeed` stream, `base_plates`' one rigid `base_plate`, a
rotation draw, then the projected centre piece. The four pools are
`base_plates` (one rigid 16 x 30 x 16 plate), `feature_plates` (one
terrain-matching 16 x 4 x 32 plate with 16 connectors), `features` (the seven
cage/logs/tent/target singles plus the weight-6 empty element) and `towers`
(one `list_pool_element` of `watchtower` and `watchtower_overgrown`; the
overgrown part carries `outpost_rot`, a 0.05 `block_rot`). The shared builder
handles the two properties those pools need: the expansion hack grows a target
box to the largest child pool's size (the watchtower has to fit inside its
plate), and an inside connector swaps the source box's containment shape for
the shared free shape. The watchtower's list part is written through its own
processor list, so the 5% integrity pass applies only to the overgrown half.

**The writer.** `wg_place_outpost` is `wg_place_jigsaw`: every intersecting
piece goes through the generated palette, the pivot and rotation transform, the
rule processors, the `block_rot` draw and the jigsaw-to-final-state
replacement. A `terrain_matching` piece snaps each block to
`WORLD_SURFACE_WG - 1 + block.y`; `structure_block` markers are dropped. The
outpost has no `afterPlace`, so the piece pass is the whole writer.

**Parity.** `build/probes/OutpostProbe.java` has find/findall, start, bulk and
single-target modes. Seed 42's first source is `(870, -2226)`: box
`13877,60,-35659..13948,113,-35588`, 11 pieces and the FNV-1a start digest
`10729771851272496705`. The bulk probe walks all **25 chunks** of the inflated
box and the test pins **1,329 changed rows** plus the combined digest
`8405266560838885098`. Three other sources pin the remaining start rotations:
rotation 0 `(-1747, -3198)` (11 pieces, `14022774170490161508`), rotation 1
`(-1204, -3185)` (13, `8228106130198342466`) and rotation 3 `(1283, -3118)`
(15, `13904892987267823231`). A wider `OutpostProbe 42 findall 10` sweep of
16 more starts matches every piece row and start digest; two of those
(`-632,-787` and the corrected `240,169`) also match all 25 bulk chunk lines
cell-for-cell. `ctest -R worldgen-structure` is **1320 checks**, green.

**State bugs this found.** The first gate sampled the source chunk's centre at
`height - 1`, but `Structure.isValidBiome` runs on the stub `JigsawPlacement`
returns: the centre piece box's centre, at `bottomY` (one above the piece's
own ground cell). Those block columns fall in different quart cells. Seed 42's
`(-110, -171)` is a start the old gate rejected and the server accepts (12
pieces, rotation 3, digest `4981215695792486528`); it is now the pin. The same
review moved the free shape's vertical centre from the piece's ground y to the
stub's `bottomY` (the 80-block box was one block low). Earlier in the slice,
the connector test used the connector cell instead of the cell in front of it,
which made every attachment "inside" and rejected the watchtower against the
base plate, and the assembly stopped after one child per piece instead of one
child per connector, so a base plate grew a single feature. The writer also had
to stop emitting the template's synthesised air rows: they replaced the terrain
under a plate (225 of one chunk's 240 differing rows were `minecraft:air`).

**Honest limits.** The outpost's cage chests carry their block state but not a
loot block entity yet; named mobs are not spawned. Each piece's decoration
stream is the port's positional `Mth.getSeed` convention, and the bulk probe's
terrain is synthetic (the apply-path check covers one real surface chunk).

**The last three families now build pieces too.** The hand-coded nether
fortress, the bastion's size-6 nether jigsaw and the recursive end-city graph
are ported and pinned against the server's own `StructurePiece` rows (three
sections below). They are not in `apply_generated_structures`: this engine
generates the overworld, and the three live in the Nether and the End, so a
served chunk still cannot contain them. **Still open in the phase:** Tier-C
depth only — the raid and both boss encounters have landed, with `raid`,
`dragon-fight` and `wither-fight` as their wire proofs (see *"Boss bars"* and
the encounter sections below). Every configured feature
kind is applied — the fossils closed the last two
(`world/worldgen_fossil.cpp`, above).

**Villages build their full start now.** Villages share `build_jigsaw_start`
with the outpost, and the two gaps that kept them out of the applied list are
closed. The builder performs `ChunkGenerator.createStructures`' weighted member
choice **and retry**: a member whose start fails the biome gate is removed and
the next draw is taken from the shrunken total, rather than the chunk giving up
on the other four members. And `FeaturePoolElement` is a real pool row (`kind
4`): a 1 x 1 x 1 piece whose synthesised `minecraft:bottom` connector targets
`minecraft:empty`, placing its named feature at the piece cell through
`wg_place_placed_feature_at` — the same placed-feature path the decoration
stage runs, seeded from the piece's positional stream. The generator emits the
feature rows instead of folding them into `EmptyPoolElement`, and interns the
three names that default connector uses.

Seed 42's villages now build in full: `(53, -55)` is a 148-piece taiga start
(digest `14780570220100668918`) and `(41, -19)` a 186-piece plains start
(digest `8760117829497996082`), both carrying feature pieces. `ctest -R
worldgen-structure` pins them row for row and asserts the retry directly — at
least one start is built from a member that is *not* the chunk's first weighted
pick, which can only happen after the first pick was rejected. The same run is
**1320 checks**.

**Parity.** `VillageProbe` runs against the 26.2 jar with the classpath built
from `build/_dl/boot/libraries` (the earlier `libraries/*` wildcard only
matched jars at the top level, which is why the probe appeared unrunnable).
Both starts match the server row for row, and `VillageProbe 42 bulk 53 -55`
matches all 99 chunks of the start's inflated box cell for cell: 3,634 changed
cells, combined digest `656728468050274566`. Pinning the bulk dump exposed two
pre-existing writer bugs: the expansion hack tested a target connector's own
y instead of the cell in front of it, which grew the village well's bottom piece
into the meeting point and dropped it, and a jigsaw `final_state` was written
without resolving omitted properties or applying the piece rotation. Without
those fixes the `(41, -19)` start had 175 pieces instead of 186, and the bulk
digests differed in every chunk that carried a feature or a jigsaw final state.
The regenerated piece table also exposed that the checked-in one had never
emitted the 59 `ancient_city/**` templates its pools reference (the table is 981
templates now, with the 59 ancient-city, 84 trail-ruins, 167 bastion and 20
end-city templates, and the chunk-reach bound grew from 2 to 3), so those pool
rows resolve to real pieces for the first time.

### Trail ruins (landed): the capped archaeology passes

`minecraft:trail_ruins` is the first applied family whose processor lists carry
`CappedProcessor` finalize passes. Seed 42's `(2, -34)` start is 17 pieces at
rotation 2 (digest `7106010961696734058`); its source chunk is **334 changed
cells**, digest `6755282691902986146`, matching `TrailRuinsProbe` against the
26.2 jar.

**The bug this found.** The generated table emitted each capped delegate's
rules into the processor list's *per-block* rule range as well as into the
capped pass. `place_part` applies that range to every cell, so all 119 gravel
cells in the chunk became `minecraft:suspicious_gravel[dusted=0]` before the
capped pass could limit itself to six common and three rare replacements. The
generator now closes the per-block range before emitting capped delegates
(`rule_split`), and the regenerated table writes the server's own answer. The
trail-ruins digest is the check that caught it; `worldgen-structure` is
**1320 checks**, green.

### The ancient city (landed): a 91-piece deep-dark graph anchored by `city_anchor`

`minecraft:ancient_city` is the largest jigsaw family this bridge builds: a
size-7 graph over the `city_center`, `city`, `walls` and `sculk` pools, started
at absolute y -27 (no heightmap projection), with `use_expansion_hack` false
and a 116-block centre bound. Its centre piece is not placed at the source
chunk's corner; `JigsawPlacement.getRandomNamedJigsaw` finds the
`minecraft:city_anchor` connector in the shuffled connector list and subtracts
its offset, so the city sits on the server's grid rather than at the template's
corner.

**The start.** `wg_ancient_city_start` shares `build_jigsaw_start` with the
villages and the outpost. The shared builder now honours three JSON fields the
other families did not exercise: a uniform `start_height` consumes one draw
before the rotation (an absolute one consumes none), `use_expansion_hack:
false` skips the expansion pass instead of growing every child, and the free
shape's horizontal bound is the structure's own `max_distance_from_center`
(116 here) rather than the outpost's fixed 80. The centre's biome gate runs on
the stub's `centerY` — `bottomY` plus the named anchor's local Y — which for an
absolute start height is the anchor cell the server tests.

**The writer.** The three degradation lists are applied in template order:
`block_rot` over `#ancient_city_replaceable` (0.9 / 0.7 / 0.5 by list), the
crack rules, and `#features_cannot_replace` as a `ProtectedBlockProcessor`
that keeps the terrain's bedrock. `rottable_blocks` restricts the rot draw to
the replaceable deepslate family, so a chest or a lantern is never dropped. A
missing template (the walls pool names
`intact_horizontal_wall_stairs_5`, which the 26.2 jar does not ship) keeps
vanilla's empty-template box — `position - 1 .. position` — instead of being
skipped, so the weighted pool draw still sees it.

**Parity.** `build/probes/AncientCityProbe.java` runs alongside
`VillageProbe`. Seed 42's `(51, -47)` start is box `710,-64,-870..940,-10,-632`,
rotation 1, **91 pieces** and start digest `17076434367480540452` (the `box`
the probe prints is the piece union inflated by 12 for `beard_box`; the port
stores the union, `722,-52,-858..928,-22,-644`). All 91 piece rows match the
server's own `StructureStart` row for row, and chunk `(51, -47)` matches its
`postProcess` exactly: **1,868 changed rows**, digest
`13296572573022898111`. The wider `AncientCityProbe 42 findall 400` sweep found
27 starts; the test pins one per rotation — `(148, -383)` rot 0 (88 pieces,
`7633151191828944074`), `(51, -47)` rot 1 (91, `17076434367480540452`),
`(361, -264)` rot 2 (94, `4521671917719848206`) and `(-165, 80)` rot 3 (82,
`8203093223928220651`) — and each start's chunk writer is compared against the
server's own `postProcess`: 1,846 / 1,868 / 2,567 / 2,543 changed rows and
digests `16072184790590772418` / `13296572573022898111` /
`4718214164733434316` / `8303484642719323454`. The apply-path check places the
same `(51, -47)` start through `apply_generated_structures` and compares every
cell. `ctest -R worldgen-structure` is **1320 checks**, green.

**State bugs this found.** The expansion hack was unconditional, so the
ancient city's `use_expansion_hack: false` was ignored and children were grown
where the server leaves them; the free shape also used the outpost's fixed
80-block bound instead of the JSON's 116. The centre now subtracts the
`city_anchor` connector's offset from the shuffled list, so the city is placed
from the source chunk rather than the template corner. The missing-template box
and the `protected_block`/`rottable_blocks` gates were the other three. The
12-block difference between the probe's `START box=` and the port's pieces is
`beard_box` padding, not a position error.

**Honest limits.** `terrain_adaptation: beard_box` is not modelled: the bridge
writes pieces into generated terrain and does not run a `Beardifier` during the
noise stage, so the city sits in a hole the size of its pieces rather than a
seamless carved cavity (the same limit applies to every applied structure,
`docs/WORLDGEN_PARITY.md`). Its chests carry their loot, but its named mobs are
not spawned.

### The nether fortress (landed): 90 hand-coded pieces

`minecraft:fortress` is not a jigsaw: `NetherFortressStructure.findGenerationPoint`
anchors the source chunk's `(2, 2)` cell and `NetherFortressPieces.StartPiece`
grows a bridge crossing through the weighted bridge and castle child lists until
depth 30 or the pending list drains, then `moveInsideHeights(random, 48, 70)`
slides the union into the nether sea's band. `wg_fortress_start` ports that
recursion over fourteen piece types (`BridgeStraight`, `BridgeCrossing`,
`RoomCrossing`, `StairsRoom`, `MonsterThrone`, `CastleEntrance`, the six castle
corridors/balconies/the stalk room, and `BridgeEndFiller`). Seed 42's `(0, 0)` is
a **90-piece** start: first piece `BridgeCrossing` facing south, union
`-48,48,-38..66,84,114`, digest `18013487240119309735`, matching
`StructurePiecesProbe 42 minecraft:fortress 0 0 anybiome` row for row.

The writer ports each piece's `postProcess` — the nether-brick boxes, the
stair/fence orientation transforms, the columns that fill downward through
replaceable cells, the bridge chests (`minecraft:chests/nether_bridge`), the
throne's blaze spawner and the wart/lava details. `ctest -R worldgen-structure`
writes every chunk the union touches and requires at least one chest with a
non-empty `Items` list and at least one spawner, so the block entities are
checked along with the cells.

**Honest limits.** The fortress is built and pinned but not applied: this engine
generates the overworld only, so a served chunk never contains one. The spawner
is a block entity, not a mob source; no wither skeleton or blaze is spawned.

### The bastion remnant (landed): the size-6 nether jigsaw

`minecraft:bastion_remnant` is a size-6 jigsaw over the `bastion/starts` pool,
started at absolute y 33 with no heightmap projection and an 80-block centre
bound. `wg_bastion_start` shares `build_jigsaw_start_for_structure` with the
overworld families. Seed 42's `(0, 0)` with the probe's opened gate
(`skip_biome`, the server's `anybiome` predicate) is **83 pieces**, rotation 2,
digest `504431930021510499`, union `-45,32,-49..21,87,0`; the first piece is
`bastion/units/air_base` at `0,32,0`, and every row matches
`StructurePiecesProbe 42 minecraft:bastion_remnant 0 0 anybiome`. The real gate
still rejects the start on the overworld sampler — there is no nether biome to
find — which is the dimension, not an assembly failure; the nether-complex
set's frequency gate runs before the build and is pinned separately.

The bastion's treasure, bridge, stable and other chests are template block
entities. The test writes all of the union's chunks and requires at least four
chests with non-empty `Items` lists, so the four bastion loot tables survive the
jigsaw writer.

**Honest limits.** As with the fortress, the pieces are built and pinned but not
applied, because the engine generates the overworld only. Named piglins and
brutes are not spawned.

### The end city (landed): the recursive tower/bridge graph

`minecraft:end_city` is not a jigsaw either. `EndCityPieces` grows a house
tower, then recursively appends towers, tower bridges and fat towers, with one
ship per start and collision rejection by generation depth: a child that
intersects a piece from a different generation is dropped with its whole batch.
`wg_end_city_start` ports the four section generators (`HOUSE_TOWER`, `TOWER`,
`TOWER_BRIDGE`, `FAT_TOWER`), the four bridge rotations and offsets, the
`shipCreated` latch, and the `genDepth` collision rule. The start is the source
chunk's `(7, 7)` column lowered over a 5 x 5 box, and it is rejected below
y 60. Seed 42's `(7, 3)` with the probe's opened gate is **120 pieces**,
rotation 3, digest `2410144656309969380`, union `30,73,6..175,173,94`; the first
piece is `end_city/base_floor` at `119,73,55` (box `119,73,46..128,76,55`), and
every row matches `StructurePiecesProbe 42 minecraft:end_city 7 3 anybiome`.

The writer is the same template path the other jigsaw pieces use. Every chunk
the start touches is written in the test, and the ship/tower chests carry
`minecraft:chests/end_city_treasure`.

**Honest limits.** Built and pinned, not applied: the engine generates the
overworld only. Shulkers and item frames are not spawned.

## Bugfix — the arm-swing relay's handler was unreachable

`handle_arm_animation` and its dispatch row were written against the generated
776 table's spelling of 0x3f (`swing`), but the play dispatcher resolves an id
through `protocol/packet_table.cpp`, whose minecraft-data crosswalk spells that
same packet `arm_animation`. The map therefore held a key no lookup could
produce: every swing was accepted, silently dropped, and a second player still
saw a statue. The row is now `{"arm_animation", handle_arm_animation}`, and the
crosswalk's spelling difference is documented where the row lives rather than
assumed away.

`tests/arm_swing_relay_test.py` already covered the behaviour but had never been
registered as a test — and carried the pre-1.21.9 clientbound id for `animate`
(0x03, now `award_stats`) instead of 0x02. Both are fixed, and ctest
`arm-swing-relay` now runs it: two clients two blocks apart, the main and off
hand arriving as animate 0 and 3, no echo to the swinger, a hand byte of 2
sending nothing, and an 80-block walk ending the audience so the next swing
reaches nobody. It passes in 12.3 s.

## Boss bars (landed): the wither and the ender dragon on the HUD

Tier B names *raid/boss basics*, and until this slice the engine had neither a
raid nor any boss HUD: `boss_event` was a name in the generated id table and
nothing emitted it. This is the HUD half, and the two entities vanilla gives a
`ServerBossEvent` to — `minecraft:wither` and `minecraft:ender_dragon` — now
carry one.

**The packet.** `server/entity_packets.h` builds the three operations the
lifecycle needs: ADD (`[uuid][varint 0][component title][f32 progress][varint
colour][varint overlay][u8 flags]`), REMOVE (`[uuid][varint 1]`) and
UPDATE_PROGRESS (`[uuid][varint 2][f32 progress]`). The UUID is the bar's key
and the client keys its own bar map by it; the title is a network-NBT component
(`FriendlyByteBuf.writeComponent`), not a JSON string. Colours are vanilla's:
the wither's bar is PURPLE (5) and the dragon's PINK (0), both with the
PROGRESS overlay. The flag byte is vanilla's too, and it is per-type because the
two encounters are: `WitherBoss` builds its event with `setDarkenScreen(true)`
and `EnderDragonFight` builds the dragon's with `setPlayBossMusic(true)
.setCreateWorldFog(true)`, so the wither's ADD carries **0x01** and the dragon's
**0x06** (`ClientboundBossEventPacket`'s `FLAG_DARKEN`/`FLAG_MUSIC`/`FLAG_FOG`).

**The lifecycle is a diff, not hooks.** `session.cpp` keeps the bars it has
told clients about (`g_boss_bars`) and runs `sync_boss_bars` once a tick after
the mob step. It reads the live population, builds an ADD for a boss no client
has been told about, an UPDATE_PROGRESS when health crossed by more than 1e-6,
and a REMOVE for a bar whose entity is no longer in the population. The one
consequence worth the shape: a boss damaged by *any* path — a sword, an arrow,
fire, a fall — moves its bar without that path knowing the bar exists, and a
death or a `/mobs kill` discard removes it without a death hook. A joining
client is replayed the live bars in its join burst (`send_live_boss_bars`,
beside `send_live_mobs`).

**What is proved.** `ctest -R boss-bar` (`tests/boss_bar_test.py`) runs against
a generated world: an empty join has no bar; `/summon minecraft:wither` adds one
with title `Wither`, progress near empty (its spawn shield starts it at 1/300;
the ADD may be a few shield ticks in), PURPLE and the DARKEN byte; a second
client that joins afterwards is sent the same UUID; `/summon
minecraft:ender_dragon` adds the PINK `Ender Dragon` bar with MUSIC|FOG and no
darkening; `/mobs kill` removes both; and a second dragon, hurt through
`/mobs hurt`, arrives at operation 2 with the reduced progress — the bar reads
the entity's health, not a hook on the hurt path. `tier-b-gate` walks the
add/remove pair in its own session.

**Honest limits.** The bar is a diff over the population, not a
`ServerBossEvent` object owned by a `WitherBoss`/`EnderDragon` class. The
wither, dragon and raid encounters have their own sections below and their own
wire tests; the HUD is only their health (or wave count).

### The wither's encounter (landed): shield, skulls and the armour phase

`WitherBoss` is the one mob whose spawn and health both have a second meaning,
and the whole encounter now exists. It is a branch in `tick_mobs`, not a
`WitherBoss` class with its own goal selector, and every part of it is
below.

**The spawn shield.** `spawn_mob` starts a wither at 1 health with
`wither_shield_ticks = 220`, which is `WitherBoss`'s own 11-second spawn
invulnerability. `tick_mobs` walks the counter down while the health rises from
1 to 300 along the boss bar; `hurt_mob` refuses every hit while the counter is
positive (vanilla's `isInvulnerableTo`); and the tick that reaches zero reports
a `MobExplosion` at the wither with power 7, which the session applies through
the same `explode_tnt` sink primed TNT uses. The wither is the blast's owner,
and the explosion's mob loop skips its owner, so the shield's own blast cannot
damage the boss that cast it. `tests/wither_fight_test.py` walks
it on the wire: a fresh bar near empty, sword swings during the shield that
produce no `damage_event` and move nothing, the shield's end as an `explode`
packet with the bar at 1.0.

**The skull volley.** Inside 40 blocks with sight the wither stands still, faces
the target and reports a `MobShot` of kind `kWitherSkull` every 40 ticks;
outside that range it closes in. The session's shot loop launches a `Projectile`
of kind `kWitherSkull` — a `WitherSkull` is an `AbstractHurtingProjectile`, so it
flies at 0.6 with no gravity, 0.95 inertia and the flat 8 damage of
`minecraft:wither_skull`, and its Add Entity carries entity type 151. It is not
an arrow and not a throwable: `tick_wither_skull` moves, resolves one hit and
spends itself, and the projectile sink sends the `wither_skull` damage event.
`wither-fight` asserts the Add Entity type and the player's damage event.

**The side heads.** `WitherBoss.mobTick`'s `else` half keeps two more heads, and
they are not decoration: each one owns its own target (`TRACKED_ENTITY_ID_2/3`)
and its own clocks. A head re-checks `10 + nextInt(10)` ticks after the last
check; on a check it finds its target alive, inside **thirty** blocks
(`squaredDistanceTo > 900.0` refuses) and in sight, it fires a black skull and
waits `40 + nextInt(20)` instead. An idle head climbs
`chargedSkullCooldowns[i]++`, and the check that passes 15 looses a **blue** skull
at a random point round the wither — `±10` on x and z, `±5` on y — which is the
"fires blue skulls after enough idle ticks" the wiki means and the only way a
side head ever sends one. Targets come from `getTargets(LivingEntity.class,
HEAD_TARGET_PREDICATE, this, box.expand(20, 8, 20))` and the pick is
`list.get(random.nextInt(list.size()))` — one of the candidates at random, not the
nearest. A side skull leaves from `getHeadY`/`getHeadX`: **2.2 above the feet,
1.3 blocks out**, where the main head's leaves from the eye this engine already
uses (0.85 of the type's 3.5 height, 2.975 up). The loop calls
`shootSkullAt(ix + 1, ...)` for `ix = 1..2`, so the two heads sit at
`bodyYaw + 180` and `bodyYaw + 360` degrees — the second on the main head's own
bearing. That is vanilla's index arithmetic, not a slip: a skull is a point, so
the heads never need to clear each other.

One limit is this engine's rather than vanilla's: `bodyYaw` is the wither's
facing, which its ranged branch turns to the target; vanilla's body yaw follows
its velocity, and a wither standing at range has none, so the two differ only in
the last few degrees. The heads take players and living mobs, the mob half
filtered by the session's `minecraft:wither_friends` row. The mob half is also
a read across a tick-region edge: the twenty-block seek box can reach into the
next region's slice, so `tick_mobs_regions` unions every wither with the living
mobs inside thirty-one blocks — the thirty-block retention reach plus a block
of slack for a mob that steps into it during the tick. Without that union a
head only ever sees its own region, and a sheep one block across the edge is
invisible.

**The hit is three things, not one.** `WitherSkull.onHitEntity` deals the
class's flat 8 through `minecraft:wither_skull` and then, on the branch the hurt
landed in, puts **Wither II for 200 ticks** on the living victim
(`addEffect(new MobEffectInstance(MobEffects.WITHER, 200, 1))`; vanilla takes
the duration from the difficulty — 200 on Normal, 800 on Hard, none on Easy —
and this server carries no difficulty, so the Normal row is the one it speaks).
`WitherSkull.onHit` then explodes **on any hit, block or entity**:
`Level.explode(this, x, y, z, 1.0F, false, MOB)`, power 1 and no fire, where the
skull stopped. The module owns no world, so `ProjectileImpact` states the blast
(`explosion_power`, `explosion_resistance_cap`) and the session runs it through
the same `explode_tnt` sink the shield's power-7 blast uses, with the wither
named as the blast's owner — vanilla's answer twice over, since
`WitherBoss.hurtServer` refuses a source whose entity is a wither anyway, so a
wither cannot be shot by its own skull.

**The blue skull.** `WitherBoss.performRangedAttack` rolls
`random.nextFloat() < 0.001` on the main head's shot and marks the skull
`setDangerous` when it comes up; the draw is the tick's own uniform stream, so a
test can pin it. The blue skull is the same launch and the same 8 damage, flown
with `AbstractHurtingProjectile`'s **0.73** inertia instead of 0.95, and its
explosion caps a cell's resistance at **0.8**
(`WitherSkull.getEffectiveExplosionResistance`), which is what lets it open
obsidian. That cap is one new field, `ExplosionLevel::resistance_cap`, threaded
from `explode_tnt`'s last argument. Vanilla gates the override on
`WitherBoss.canDestroy(state)` — `!state.isAir() && !state.is(BlockTags
.WITHER_IMMUNE)` — so the tag, not a resistance, is the rule, and this build now
generates it: `kBlockTagWitherImmune` in `world/block_tag_table.h`, fifteen
blocks, one new line in `tools/gen_block_tags.py`.

**Why the tag and not a resistance threshold.** The first cut of this used the
3,600,000 the genuinely unbreakable rows carry, on the claim that those rows
*are* `minecraft:wither_immune`. The generated table says otherwise: thirteen of
the tag's fifteen blocks carry 3,600,000 (bedrock, barrier at 3,600,000.8, the
end portals and gateway, the three command blocks, structure block, jigsaw,
light at 3,600,000.8, the two test blocks), but `reinforced_deepslate` carries
**1200** and `moving_piston` **-1**. A capped blast would have walked through
reinforced deepslate — which vanilla's blue skull explicitly cannot break — so
the threshold was an approximation of the tag and is gone. The distinction the
tag draws is the one the wiki draws: ancient debris and netherite blocks are
1200 and *not* immune, so a blue skull opens them; reinforced deepslate is 1200
and immune, so nothing opens it.

**The killing blow heals the wither.** `WitherSkullEntity.onEntityHit` has two
sides to the branch the 8 landed in: a victim still alive takes
`EnchantmentHelper.onTargetDamaged` (no enchantment hook here), and a victim
that died heals the skull's *living owner* `5.0`
(`livingEntity.heal(5.0F)`) — the wither's quarter heart back for a skull that
finishes something off, no matter what the target was. `mob_heal` is
`LivingEntity.heal` for a mob: gated on health above zero, clamped to the type's
maximum, and deliberately outside the hurt pipeline (vanilla's own heal callers
are). The "did it die" half lives where the answer is known: the mob sink, under
the mobs' lock, and the player's own tick in `drain_projectile_hits`, because a
player's survival state belongs to their session thread. The owner's health is
published by the same diff as every other mob's — the boss bar follows it, which
is what the wire test reads.

**The passive regeneration.** `WitherBoss.mobTick` is two halves, and the skull
paragraph above is only the second one's tail. After the AI that half ends with

```java
if (this.age % 20 == 0) {
    this.heal(1.0F);
}
```

— one health a second for a living wither, with no health gate on the call at
all: `LivingEntity.heal` clamps at the maximum, which is what `mob_heal` does,
so a full boss simply gains nothing. `age` is `Entity.tickCount`, the clock
`mob.age` runs on, so the twentieth tick of a wither's life is its first heal.
The charge's own half heals **10 every 10 ticks** instead — the straight ramp
the shield draws as one line — so the two never land on the same tick. It runs
with or without a target, which is the "passive" part: a wounded boss that
escapes a fight comes back up the bar, and the bar follows because
`sync_boss_bars` diffs the live health every tick rather than hooking the hurt
path. `mob_heal` is the same call the skull's kill branch uses.

**The order the queues are drained in had to change for it to be reachable.** A
skull's hit and its blast reach a player as two queues the same tick's impacts
loop filled, and the session drained the explosion's first. A power-1 blast at
the hit point deals 8.0, so the blast — never the 8 of the hit — was the blow
that killed a player, and the kill branch could not fire for one. The two drains
are now the other way round, which is the order `WitherSkull` itself has:
`onHitEntity` first, `onHit`'s explosion second. For a hit and a blast that are
not one entity's there is no vanilla order to keep — the tick thread resolves
both — so the queue's order is what it is.

**The armour phase.** At or below **half health** the wither enters its second
phase, gains four more armour points and stops accepting projectiles. The rules
are pure and live in `world/mob.{h,cpp}`, next to `hurt_mob`:

* **`mob_wither_powered`** is `WitherBoss.isPowered` — the type is
  `minecraft:wither` and `health <= max_health / 2` — derived from the live
  health on every question rather than stored, so a sword, an arrow, fire, a
  fall and `/damage` all cross the threshold on the same hit that does the
  damage.
* **`mob_armor_value`** is `LivingEntity.getArmorValue`: the generated ARMOR
  attribute (the wither's row carries 4) plus 4 while powered, so the armour
  step goes from 4 to 8. `hurt_mob` reads this instead of `type->armor`; ten
  damage is **9.68** at 4 points and **8.8** at 8, while a `bypasses_armor` type
  such as `minecraft:fall` still skips the step.
* **`mob_wither_arrow_immune`** feeds `ProjectileTarget::arrow_immune`, which
  `resolve_arrow_entity_hit` checks before it asks `hurt`: a powered wither
  spends the arrow with no damage. **`mob_deflects_projectiles`** is the
  `WitherBoss.hurtServer` refusal for everything else — `if (isPowered() &&
  source.is(DamageTypeTags.IS_PROJECTILE)) return false;` — and the session's
  projectile sink asks it before `hurt_mob`, so a refused hit does not land.

**What is proved.** `ctest -R '^mob$'` pins the encounter piece by piece:
`test_wither_encounter` pins the shield's refusal, its one-tick blast and the
half-health arrow line,
`test_wither_armour_phase` pins the inclusive 150-of-300 threshold, the 4-to-8
armour step (9.68 against 8.8 on the same 10-damage blow) and a pig as the
negative control, `test_wither_charged_skull` pins the one-in-a-thousand roll
from both sides of the draw, `test_wither_regeneration` pins the 20-tick clock
(nineteen ticks of a wounded wither move nothing, the twentieth adds exactly
one), the clamp at the type's maximum and a pig as the control that has no such
clock, and `test_wither_side_heads` pins the two heads: the main head's shot on
the first tick and nothing from a side head until its eleventh (the acquire
then the fire), both side shots at 2.2 above the feet and 1.3 out along
`bodyYaw + 180`/`+ 360` with the aim at the target's mid-eye, and a wither with
nothing to shoot firing two charged skulls on the 171st tick at the low corner
of each head's random box. A sheep as the only candidate in the box makes both
heads fire at its mid-eye with no player in the scan, and a zombie the test's
`wither_friend` lambda names is refused (the wire test below uses the session's
`minecraft:wither_friends` row). `plusmc-projectile-test` pins the skull
itself: the eye as its spawn point, the 0.6 launch, the two inertias (0.57
against 0.438 after one tick), the power-1 blast on a block hit with no cap for
the black skull and 0.8 for the blue one, and the 8 damage plus Wither II on an
entity hit. `plusmc-mob-test`'s `test_wither_skull_kill_heal` pins the heal the
kill branch applies (5.0 on a wounded owner, the clamp at the type's maximum,
none on a corpse). `plusmc-tnt-test`'s `test_blue_skull_resistance_cap` is the
block proof: a power-4 blast leaves an obsidian floor untouched and the same
blast with the 0.8 cap opens it; the same cap still stops dead in bedrock and in
reinforced deepslate (1200, and in the tag), while ancient debris (1200, and not
in it) opens — the tag, not the resistance, deciding. `ctest -R '^wither-fight$'`
proves the shield, the bar, the skull, its own `explode`, the side heads and both
sides of the killing blow's 5.0 on the wire: three heads fill one window, and one
of their skulls leaves from 2.2 above the feet and 1.3 blocks out while the main
head's leaves from the eye. It then puts the player 31 blocks out — past the
heads' 30-block re-check — with only a `WITHER_FRIENDS` zombie in the seek box;
the heads never hurt it and it stays, the deterministic tag check. The player
returns, a sheep is summoned at its ring, and the player leaves again: a side
head's skull launched at the sheep's mid-eye (its synced position), then its
`remove_entities` follows, and the zombie stays again. It takes the wither off
its full bar once, then requires the bar to climb back in single hearts — the
passive regeneration, one health a second, one op per heart — and then requires
exactly one 5-heart jump in each of two windows, every other step in them being
a single heart: first for a sheep summoned into the skull's path and left at
eight health (the mob sink's branch, where the hit is applied in the tick and
the 8 kills it outright), then for the player (the queued branch:
the player is left at five so the hit's 8 is the blow that kills).

`ctest -R '^wither-region$'` is the cross-region half on its own: one chunk per
tick region, a sheep two blocks inside the next region, and the same side
head's muzzle and mid-eye check. The sheep goes across an edge at least four
blocks from the wither — a wither on an edge uses another safe edge — so the
launch estimate cannot fall in the sheep's chunk. The wither's position at the
launch is the skull's own 1.3-block muzzle walked back along the synced body
yaw, not the last position sync, which can be three ticks stale; the sync is
checked separately and must also stay four blocks from that edge. That is the
union in `tick_mobs_regions` (the wither and every living mob its heads can
reach); without it the heads never see the sheep.

`ctest -R '^boss-bar$'` keeps
the HUD standalone.

### The ender dragon's encounter (landed): crystals, perch and phase AI

`EnderDragon`'s fight is a session-owned crystal set plus a four-state phase
machine in `tick_mobs`. The dragon is still the generated table's row, not a
class with its own goal selector.

**The crystals.** `/summon minecraft:end_crystal` adds a static tracked entity
(type 45) in a ring two blocks from the caster. Each crystal picks the first
live dragon as its beam target; every ten ticks it heals that dragon by one
health, up to the type's maximum. A player's attack within eight blocks
destroys the crystal, removes it from every viewer and runs vanilla's power-6
`explode_tnt` blast. The boss bar follows the healing because it is a diff over
health, so a damaged dragon's bar climbs while its crystals live.

**The phases.** The phase counter starts at 0 (circle) and runs 240 ticks
around the dragon's perch column at radius 12 and ten blocks above it; at the
end it dives at its target for 40 ticks, then returns to circling. At or below
half health — and after the 200-tick cooldown — it lands on the perch for 120
ticks and takes off over 60, then circles again. The perch is the summon
column: this engine has no End dimension or exit portal to anchor it to. The
flight uses a 4 x 4 x 3 steering box and an axis fallback; a dragon whose box
starts overlapping terrain can climb out rather than being pinned, which is
what lets a dragon summoned at ground level reach its circling altitude.

**What is proved.** `ctest -R '^dragon-fight$'` (`tests/dragon_fight_test.py`)
summons the dragon, reads its full PINK `Ender Dragon` bar, adds six crystals
and checks their Add Entity type, damages the dragon through `/mobs hurt` and
watches the bar climb as the crystals heal, destroys one crystal with a sword
swing and requires its removal plus an `explode`; it then clears the arena and
takes a fresh dragon below half, reading that one's descent to the perch and
takeoff from position syncs. The fresh dragon matters: the first one still has
five healing crystals, and those (or the blast) can lift it back over half
before the phase manager looks. The harness also clears a 5 x 5 shaft over the
perch column, because the generated canopy can block the descent and the
dragon does not break blocks.
`plusmc-mob-test`'s `test_dragon_flight` pins the ground-start climb, and its
`test_dragon_perch` pins the flat-world half-health descent.

**Honest limits.** There is no dragon melee or breath, no head/body/neck part
entities, no exit portal, egg or respawn, and no block-breaking flight. A
crystal does not respawn, and a beam whose dragon is gone heals nothing. The
phase thresholds and durations are the engine's reduced ones, not a full
`EnderDragon` goal selector.

### A raid (landed): omen, a villager trigger, three waves and hero

There is no village/POI model, so the raid is a per-player encounter anchored
to a villager. Every pillager is a captain: a pillager killed by a player
leaves `raid_omen` (effect 34) on its killer. Coming within 32 blocks of a live
villager consumes the omen, removes it from the player and opens a RED `Raid`
boss bar; that villager's position becomes the raid centre.

The raid is three waves, spawned in a 12-block ring around the centre: two
pillagers; then two pillagers and a vindicator; then a ravager and two
pillagers. The bar moves to 1/3 and 2/3 as each wave is cleared, and clearing
the last wave removes the bar and applies `hero_of_the_village` for 2,400
ticks. The raiders use the existing hostile-mob AI and the existing loot,
experience and death paths.

**What is proved.** `ctest -R '^raid$'` (`tests/raid_test.py`) summons a
pillager, kills it and reads the omen effect; summons a villager and reads the
bar ADD plus the first wave in the same session; `/mobs kill`s each wave and
reads the progress updates and the next wave's entity; then clears the last
wave and requires the REMOVE plus a new effect that is not the omen.

**Honest limits.** This is a raid's basics, not `Raid`: there is no village
POI, bed, bell or captain banner, no Bad Omen (the omen is named `raid_omen`),
no per-wave composition scaling by omen level, no raid loss condition, no
`raid_trigger`/`raid_win` stats, no shared multi-player raid and no raid
sounds. The hero effect is the engine's 2,400-tick duration, not vanilla's full
reward. Every villager within 32 blocks is a village; there is no village
boundary.

**Still open on the encounters:** a skull fired by an owner that is not a living
entity (`5.0` of `minecraft:magic` rather than the 8) has no path here, because
every skull the server fires has the wither as its owner. The
wither has no melee attack, and that is vanilla's shape rather than a gap:
`WitherBoss`'s goal list is `DescendAtHalfHealthGoal`, `ProjectileAttackGoal`,
`FlyGoal` and two look goals, with no `MeleeAttackGoal` — the dash that hits in
melee is the Bedrock edition's.
The dragon has no melee, breath, part entities or exit portal; the raid is a
per-player three-wave basic with a villager as its village, no loss condition
and no shared raid. Those are the remaining details, not missing tests: each
encounter has a wire test above.
