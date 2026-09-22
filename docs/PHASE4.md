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
| D | **Fluids** | Water and lava spread with vanilla's flow distances and `FluidState` shapes, `level` on the wire, waterlogging, source blocks and the fluid-tick queue | **done** |
| E | **Redstone** | The signal graph: power sources, `getSignal`/`getDirectSignal` propagation with vanilla's update order, the 0-tick rule, repeaters/comparators, and the `block_event` packet | **started** |
| F | **Pistons** | Push/pull with the shape and block-entity rules, `block_update`/`block_destruction` for the client's animation, slime/honey chains | planned |
| G | **Combat depth** | Criticals, shields and blocking, the attack cooldown's damage curve, sweeping, knockback resistance, and the enchantment hooks the Phase-3 enchantment table left open | planned |
| H | **Projectiles** | Arrows (bow charge, velocity, drag, piercing), snowballs, eggs, ender pearls, TNT-adjacent throwables — all on the trajectory model the thrown potions already use | planned |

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
- **Full suite: 64/64** (`ctest -j4`), with the pass running by default in every
  one of the pre-existing wire tests.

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
- **Only the six mobs in `world/mob_table.h` can spawn.** 207 of the data pack's
  795 spawner entries name a type this engine has; the rest are dropped and the
  weights renormalized over what can. The `EntityType` flags with no column are
  fixed at vanilla's values for these six (`canSummon` true,
  `canSpawnFarFromPlayer` false, `fireImmune` false, `isAllowedInPeaceful`
  true), which is also why a magma block refuses every mob here: fire-immune is
  the rule that block's row carries.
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
- **Nothing burns in daylight yet.** `isDarkEnoughToSpawn` gates *spawning*; the
  undead's sunlight damage is a separate piece of the damage pipeline and is not
  here, so a zombie the night spawned lives through the morning.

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

### Honest limitations

- Collision and occlusion are still represented by the engine's generated
  full-block predicate; vanilla's shape-aware diagonal slope search is therefore
  reduced to the equally open horizontal neighbours. This is deterministic and
  avoids a recursive scan on every source, but slabs and stairs are not yet
  exact fluid occlusion shapes.
- Container-specific `LiquidBlockContainer` behaviours (cauldrons, bubble
  columns and fluid pickup buckets) remain in the next block-interaction work;
  ordinary waterlogging and water/lava block states are live now.
- Lava uses the overworld delays and source rules represented by this server;
  dimension-specific lava speed and Nether source conversion belong with the
  dimension settings milestone.

Next in the phase's own order: **E, redstone**. The first deterministic signal core is now in `world/redstone.{h,cpp}`: 0..15 clamping, one-edge wire attenuation, direct/side signal separation, and a bounded connected-component recompute. The block-state wiring, repeater/comparator timing and `block_event` fan-out remain to be completed before E can be marked done.

