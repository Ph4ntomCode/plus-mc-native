# Worldgen parity: what `--worldgen` is identical to

`docs/PARITY_REPORT.md` is the measured scorecard across every stage, the
served decorated column and the generated Nether and End paths.

`--worldgen <seed>` serves the overworld column the checked-in 26.2 reference
dumps record, **after `NoiseBasedChunkGenerator.applyCarvers`** — the noise
stage, the biome stage, the surface rules and the carvers — and nothing later.
In the twelve checked-in surface dumps, the two carved dumps and the two spawn
chunks on the wire, every block and every biome cell is compared against the
26.2 server's own output for seed 42. This note records the exact boundary, so
"identical to vanilla" is a claim with a measurable meaning rather than a
resemblance.

**The reference is 26.2, and only 26.2.** 26.3 reparameterized the noise
definitions: all 63 of 26.2's noise files (61 at the top level, two under
`noise/nether/`) carry an `amplitudes` array and a `firstOctave`, and all 64 of
26.3's carry `base_amplitude`; `octave_count` is written only in the 33 files
that need it, and the values moved with the names — `aquifer_barrier`'s `[1.0]`
is `0.955388882960065`, and `badlands_pillar`'s `[1.0, 1.0, 1.0, 1.0]` is
`0.939546696581729` with `octave_count: 4`. The biome parameter list
(`multi_noise_biome_source_parameter_list/overworld.json`) is byte-identical
between the two, so biome selection is expected to be stable, but the noise
values that feed density are not. The 26.2 fixtures — and the tables generated
from the 26.2 pack (`tools/gen_worldgen_registry_table.py`,
`src/world/worldgen_table.h`) — are therefore **26.2 ground truth only**, not
evidence about 26.3 terrain.

Re-dumping against 26.3 needs two things this tree does not have yet: a
**mapped** 26.3 server jar, because `tools/gen_worldgen_dump.py` compiles a Java
probe against mapped class names and the only 26.3 jar here is Mojang's
obfuscated bundler payload; and the probe **ported** to 26.3's schema —
`base_amplitude`/`octave_count` noises, the renamed density-function node set
(`cache` where 26.2 wrote `cache_once`/`cache_2d`/`flat_cache`, `left`/`right`
for `argument1`/`argument2`, `cell_size_xz`/`cell_size_y`/`cell_height` on the
cell-sampling nodes, and eight kinds the 26.2 pack never uses: `div`, `sub`,
`slice`, `gradient`, `lerp`, `negate`, `distance_to_point`,
`end_outer_islands`), `worldgen/carver` in place of `configured_carver`, and a
`noise_settings` whose `noise_router` is eight named references into
`density_function/overworld/*` rather than 26.2's fifteen inlined entries
(`chunk_surface_level` replaces `preliminary_surface_level`; the aquifer and
vein entries are gone from the router), with the aquifer config in a top-level
`aquifers` object and the surface rule named by `material_rule` instead of
inlined. The fixtures, `worldgen_table.h` and the registry tables
then all have to be regenerated, and `worldgen`, `worldgen-wire` and `worldgen-feature` re-pinned against the new dumps. The work is scoped in `convo/request_All_worldgen_263_redump.json` (open, blocked on the mapped jar); nothing of it has been started.

## Installed templates

The server looks for the installed 26.3 profile and jar in Dawn or the standard game directories, falling back to the 26.2 profile. To select a specific installation, set `PLUSMC_MINECRAFT_DIR` to its root before starting the server. The profile's client SHA-1 must match the archive (`e877b6a07acd633fb3bb475002175cec036e7b87` for 26.3, `2dc72797acbc1b63fc16a11c4ac393605f453754` for 26.2). The reader accepts strict ZIP32 archives only (no ZIP64, multi-disk archives, unsafe/duplicate names, overlapping records, hidden bytes, or local/central disagreement) and caps archives at 512 MiB, central directories at 64 MiB, entries at 128 MiB, and entry count at 65,534; the central directory is held in memory, while each entry is decoded and decompressed one bounded entry at a time. SHA-1 and CRC-32 are accidental-corruption and profile checks, not cryptographic authentication: treat an installed jar as trusted local input. Decoded template layouts live in a shared 4 MiB LRU cache (pieces and fossils together) and callers keep a shared snapshot alive across eviction; four reusable 2 MiB decode buffers are retained per process. The server reads NBT in memory and persists no decoded placements. If the profile is absent or invalid, the server warns and omits template structures and fossils. Restart after repairing the installation.

The [installed template tests](evidence/launcher-13b/template-tests.log) cover the 26.2 layouts. The [missing installation run](evidence/launcher-13b/missing-game-tests.log) covers the ordinary feature, structure and loot suites with no usable game root.

## The four stages that are identical to 26.2

| Stage | Port | What the fixtures pin |
|---|---|---|
| Density / noise | `world/worldgen_table.h` (330-node router compiled from the pack's `noise_settings/overworld.json`), `world/worldgen_density.*`, `world/worldgen_noise.*`, `world/worldgen_chunk.*` (wrap/caches, aquifer, ore veinifier) | `noise_seed42_c*`: the whole 16 x 16 x 384 noise grid, 98,304 cells per chunk, byte for byte |
| Biome | `world/worldgen_biome.*` over the multi-noise preset (7,594 parameter points) | `biomes_seed42_c*`: 1,536 cells per chunk, each the biome source's own answer; `biome_parameters.tsv` / `biome_search` pin the search |
| Surface | `world/worldgen_surface.*` (the default overworld rule tree, legacy noises, frozen-ocean extension) | `surface_seed42_c*`: 12 biome-shaped chunks, 1,179,648 cells, every state compared by canonical name and properties |
| Carve | `world/worldgen_carver.*` (cave and canyon carvers, the 17 x 17 source-chunk driver, the aquifer's carved substance, the `topMaterial` re-top) | `carved_seed42_c*`: the same two chunks after the game's own `applyCarvers`, 196,608 cells — 3,060 of them rewritten by carving in `(0,0)` and 962 in `(-1,-1)` |

## Nether and End

`--worldgen <seed> --dimension nether|end` uses the same density, biome, bridge
and decoration code with that dimension's own table. The Nether has its own
surface rule tree, the table-carried `minecraft:nether_cave` carvers, the full
feature stage, and the weighted `minecraft:nether_complexes` choice (fortress
weight 2, bastion weight 3, with each start rebuilt deterministically per
source chunk). The End's 128-high noise column is extended to its 256-high
level stem before decoration; spikes, the fixed exit platform, outer-island
features and biome-gated end cities are applied, and the generated world
spawns on the platform at `(100, 49, 0)`.

The dimension tests pin the noise and surface arrays at **0/32768** mismatches
for seed 42 and check that Nether ores, a Nether complex, an End spike/platform
and a real End city survive the bridge. They also compare a Nether column's
surface and carved arrays to prove the carvers rewrite blocks. There is no
checked-in post-decoration vanilla dump for either dimension yet, so this is a
stage/structural result, not a measured 98% block score.

The fixtures are written by `tools/gen_worldgen_dump.py`, which boots the
server jar's own registries at seed 42 and dumps the chunk at that stage. They
are the game's answers, not this port's.

## The server's path is the tested path

`MemoryWorld::generate_chunk` calls `world/generated_chunk.h`'s
`fill_generated_carved_chunk`, the same bridge the test exercises. That bridge
turns the stage's codes into a `Chunk` — per-section palettes, per-cell biomes,
heightmaps and ticking counts — and the encoder sends that chunk unchanged.
The surface and noise bridges stay as separate entry points so the milestone-K
dumps keep pinning their own stage.

Three checks cover it, at increasing distance from the generator:

1. **Stage** — `ctest -R worldgen`: the twelve `surface_seed42_c*` dumps are
   regenerated with `WgOverworldGenerator::fill_surface_chunk`, the two
   `carved_seed42_c*` dumps with `fill_carved_chunk`, and each is compared cell
   for cell.
2. **Bridge** — the same twelve surface dumps run through
   `fill_generated_surface_chunk` (**1,179,648 blocks**, **18,432 biome cells**)
   and the two carved dumps through `fill_generated_carved_chunk`
   (**196,608 blocks**, **3,072 biome cells**); the test walks the section
   palettes and biome containers. It also pins that the carved bridge hands the
   carved array through rather than rebuilding the surface column, and that
   every column's `WORLD_SURFACE` heightmap is the carved column's top (not the
   surface column's) — carving can move a top, and a stale heightmap over a
   cave mouth is the bug this arm exists for. This catches a palette, cell-order
   or biome-container bug the stage-level test cannot see.
3. **Wire** — `ctest -R worldgen-wire`: a raw protocol-776 client joins
   `--worldgen 42` at `--view-distance 1`, the 9-chunk spawn batch is decoded
   with `tools/chunk_decode.py`, and chunks `(0,0)` and `(-1,-1)` are compared
   block for block against the `carved_seed42_c*` dumps and biome cell for
   biome cell against the `biomes_seed42_c*` dumps. Network block-state ids are
   resolved through the server's own generated table
   (`src/world/block_states.h`), so a state the table does not know fails
   instead of being skipped. The same run checks the 768 heightmap entries per
   chunk against the blocks, sky light, the absence of block light on those two
   chunks (their terrain holds no emitter), keep-alives and a clean SIGTERM
   exit.

All three pass on the current tree (`ctest -R '^(worldgen|worldgen-wire)$'`).

## What "identical" excludes

The served column is **not** vanilla's final chunk. Two stages still differ,
and this is deliberate rather than an oversight hidden by a loose comparison:

- **Structures** beyond the applied hand-coded and template pieces. Every
  structure set's placement is carried — registries, set configs, the frequency
  gate, the exclusion zone, the start-biome test and the stronghold rings — and
  the two shipwreck types, the hand-coded swamp hut, the igloo, the
  buried-treasure chest, the 21 x 21 desert pyramid (four chunks, global
  afterPlace sand shuffle), the selector-driven jungle temple, ocean ruins,
  ruined portals, pillager outposts (the size-7 graph and its four pools),
  mineshafts, strongholds, ocean monuments and woodland mansions (73
  templates, 514 pieces for the seed-42 start) now build and place their
  pieces (`world/worldgen_structure_piece.cpp`). Jigsaw villages now assemble their full
  five-member weighted start, retry included, and `FeaturePoolElement` rows
  place their named feature at the piece cell; their two seed-42 starts and the
  99-chunk bulk dump of `(53, -55)` match `VillageProbe` against the 26.2 jar.
  Trail ruins (the capped archaeology passes over the four tower/road/building
  pools) are pinned against `TrailRuinsProbe`, and ancient cities (the deep-dark
  graph, `city_anchor` anchored, three degradation lists) are pinned against
  `AncientCityProbe`: four starts (one per rotation) and 8,824 changed cells
  across their source chunks match the server (`docs/PHASE4.md`).
  Their chests and the monster room's chests/spawner carry the generated block
  entities and the vanilla loot tables (`world/worldgen_loot.cpp`; the tables are all 71
  structure container tables, so a future piece only names one). A mineshaft's
  minecart is a chest block proxy with the cart's own loot draw. The bastion,
  end-city and nether-fortress types have piece builders pinned against the
  server's own rows and are applied by the dimension bridge when `--dimension`
  selects the Nether or End; an overworld chunk still has hulls, huts, igloos,
  buried chests, pyramids, temples, ocean ruins, portals, villages, outposts,
  ancient cities, shafts, strongholds, monuments and mansions but not those
  three families.
- **Decoration** is implemented for every configured feature kind, the two
  template-based fossils included (`world/worldgen_fossil.cpp`), as a
  regression-pinned stage of its own, but its random stream is this port's own
  approximation, not
  the game's, as `tests/fixtures/worldgen/feature_meta.tsv` says. `--worldgen`
  serves it (that is the world a player joins), while the parity test asks the
  same binary for the carved arm (`PLUSMC_WORLDGEN_STAGE=carved`) because a
  decorated chunk would be *less* comparable to vanilla, not more. Generated
  leaves are settled the way the game's own block updates settle them: the stage
  relaxes every leaf to the distance `LeavesBlock.updateDistance` gives it
  (`world/leaves.cpp`'s generation-time pass), so a served canopy carries
  distances 1..7 instead of the registry default `distance=7,persistent=false`.
  The leaves no wood reaches *through leaves* within the decay distance keep 7 —
  those are the ones a random tick drops in vanilla, and here. The runtime half of
  the same question is closed too: a leaf's scheduled recompute that yields the
  state the leaf already had now writes nothing and notifies nothing, which is
  vanilla's own no-op and what keeps a settled canopy from rescheduling itself
  forever (`docs/PHASE3.md` records the rule, `tests/fixtures/block_tick`'s `blob`
  run pins the loop draining).

Consequently the spawn area a client sees has vanilla's terrain shape, biome
distribution, surface materials, cave/canyon systems — and this engine's own
shipwrecks, ores, trees and vegetation, which follow the pack's rules but are
not the game's exact stream. It builds the village, outpost and ancient-city
jigsaw families; the dimension bridge adds the bastion, end city and nether
fortress in their own dimensions (and the
swamp hut places its blocks but not its witch and cat, a mineshaft's minecart is a
chest block, a monument places every block but spawns no elder guardians, and a
mansion places every template but spawns no named mobs). Chests roll from the
pack's own
tables, but slot order is the resolver's roll order rather than a shuffled fill,
and the monster room picks its spawner mob from a position seed rather than the
feature's own draw. Do not describe it
as "identical to a vanilla world"; describe the *terrain* as identical to the
game's post-carver chunk (which is what the fixtures prove) and the decoration
and structures as rule-parity.

Two other limits are unrelated to parity but worth stating:

- `--worldgen` worlds are in memory only; a restart regenerates the seed and
  loses mutations. Only `--world` (a disk directory) persists.
- The checked-in `bench/baseline/*worldgen42*` soak records were taken while the
  served column was the bare noise stage. A chunk now also pays for the surface
  pass, so those figures describe the earlier cost and are not directly
  comparable with a current `--generated` run.
- A relight's first look at an ungenerated chunk also generates its eight
  neighbours, so the first seconds of a join are generation-bound.
- A decorated world's random ticks write to its own columns (leaves, grass),
  and the store will not evict a column that carries writes — so an idle
  `--worldgen` world's release gesture gives back nothing while the process
  lives. The carved arm has no ticking decoration and releases normally; the
  trade-off and the options are in `docs/PHASE5.md` §5.

## Seeing it as a client

`tools/bot_survey.py` joins an **offline twin** of the server (the premium
instance rejects an unauthenticated bot), walks and looks around the spawn,
renders a top-down PNG of every chunk the bot received, and — given a
`tools/gen_worldgen_dump.py` output directory for the same seed — compares the
wire chunks against the real game's post-carver dumps (falling back to
post-surface dumps, and saying so, when a directory predates the carver dump):

```
python3 tools/bot_survey.py build/plusmc 1 /tmp/vanilla-seed1 preview.png 3
```

Seed 1 at view distance 3: 49 chunks received, spawn on gravel at y 68
(stony shore), surface census 6,019 water / 2,598 stone / 1,974 grass / 1,473
sand / 480 gravel, and **983,040 blocks plus 15,360 biome cells across 10
chunks compared with zero mismatches**. That record was taken at the
post-surface boundary, before the carver stage was served; the same command
against a `--stages carved` dump now compares the served, carved column.

Join Game carries `BiomeManager.obfuscateSeed(seed)`, the hash vanilla's
`ServerPlayer.createCommonSpawnInfo` advertises — never the seed itself (seed 1
hashes to `-6467378160175308932`). The client's own biome manager samples its
unloaded-chunk fallback through that number, so `worldgen-wire` recomputes the
hash independently and pins the wire field: a client is told the same seed the
terrain was built from. Respawn carries it too, from the same settings.

The `--world` path now does the same: `AnvilWorld::level_seed()` reads the seed
out of `level.dat` (`Data.WorldGenSettings.seed`, or the legacy `Seed` /
`RandomSeed`) and the Join Game field is its hash. A file with no seed — one this
server wrote, since it neither generates nor needs a seed for a disk world —
still sends 0, and the startup line says so. `tests/custom_world_test.py` pins
the disk half: the world its authoring tool writes carries seed 20261018, and
the client must be told `obfuscateSeed(20261018) = 780170983583768076`.

## Reproducing

```
# 1,179,648 post-surface blocks + 196,608 post-carver blocks, and their biomes,
# through the server's bridges
./build/plusmc-worldgen-test tests/fixtures/worldgen

# the same dumps, stage level, plus every other worldgen fixture
ctest --test-dir build -R '^worldgen$'

# the streamed chunks a protocol-776 client actually receives
ctest --test-dir build -R '^worldgen-wire$'
```

The dump itself (needs the server jar and a Java runtime) is regenerated with
`tools/gen_worldgen_dump.py`; the fixtures are checked in so the tests do not
need Java. For another seed, point it at an empty output directory with the
chunks to compare:

```
python3 tools/gen_worldgen_dump.py \
    --jar /path/to/installed/server/versions/26.2/server-26.2.jar \
    --libraries /path/to/installed/server/libraries --out /tmp/vanilla-seed1 \
    --seed 1 --chunk 8 8 --chunk 7 8 --chunk 8 7 --chunk 7 7 --chunk 9 8 \
    --chunk 8 9 --chunk 9 9 --chunk 6 8 --chunk 6 9 --chunk 7 9
```

The post-carver dumps are regenerated on their own, which leaves the other
fixtures in the directory untouched:

```
python3 tools/gen_worldgen_dump.py \
    --jar /path/to/installed/server/versions/26.2/server-26.2.jar \
    --libraries /path/to/installed/server/libraries --out tests/fixtures/worldgen \
    --seed 42 --chunk 0 0 --chunk -1 -1 --stages carved
```

One trap, worth knowing because it fails silently: `carved_seed42_*` was once
byte-identical to `surface_seed42_*`. The probe loads the pack's static tags
for the worldgen codecs and then has to **commit** them
(`Registry.PendingTags.apply`) before dumping; without that commit
`CarverConfiguration.replaceable` is a `HolderSet` over an unbound
`#minecraft:overworld_carver_replaceables`, `WorldCarver.canReplaceBlock`
matches nothing, and every carve is a no-op that still reports success. The
tool now commits them — if a future dump comes out equal to the surface one,
that is the first thing to check.
