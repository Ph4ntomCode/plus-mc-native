# Vanilla parity: the measured scorecard

This report is the answer to "how close is the served world to the vanilla
game right now?" It is generated from the tests in this tree on 3 November
2026, not from a claim. The reference is always the game's own output: the
committed dumps `tools/gen_worldgen_dump.py` wrote by booting the 26.2 server
jar's registries at seed 42, plus the real overworld chunk in
`tests/fixtures/ow3region`.

The short version: **the overworld's terrain pipeline is exact; the decorated
world a player actually joins is 95.86% of the game's post-carver cells; the
Nether and the End are not generated at all (so end pillars are 0 of 10).**

## Scorecard

| # | What is compared | Reference | Units compared | Result |
|---|---|---|---|---|
| 1 | Random, noise, positional and density primitives | `primitives.tsv`, `router.tsv`, `named.tsv`, `interpolated_*.tsv` | 178,618 checks across the seed stack, router, every named density function and two chunks' interpolation grid | **exact** |
| 2 | Density / noise stage | `noise_seed42_*.bin.gz` | 4 chunks x 98,304 = 393,216 cells, byte for byte | **exact** |
| 3 | Biome stage | `biomes_seed42_*.tsv`, `biome_parameters.tsv` | 12 chunks x 1,536 = 18,432 cells, plus the 7,594-point parameter search | **exact** |
| 4 | Surface rules | `surface_seed42_*.bin.gz` | 12 chunks x 98,304 = 1,179,648 cells, every state by name and properties | **exact** |
| 5 | Carvers | `carved_seed42_*.bin.gz` | 2 chunks x 98,304 = 196,608 cells after `applyCarvers`; 3,060 and 962 cells rewritten | **exact** |
| 6 | The wire (carved arm) | same carved dumps + biome dumps | 2 chunks: 196,608 blocks, 3,072 biome cells, 1,536 heightmap entries, sky light | **exact** |
| 7 | Light | `ow3region` (a real chunk with the light its own server stored) | 16,384 sky + 98,304 block cells | **vanilla clear of the 15-cell edge** (1,024/1,024 sky, 6,144/6,144 block); 15,852/16,384 (96.8%) sky and 98,208/98,304 (99.9%) block overall |
| 8 | The served decorated world | `carved_seed42_*.bin.gz` | 2 chunks x 98,304 = 196,608 cells | **95.86% identical** (the 95% floor is asserted); 1,178 added, 155 removed, 6,806 changed |
| 9 | Decoration stream (golden) | `feature_seed42_*.bin.gz` | 6 chunks x 98,304 = 589,824 cells | **regression-pinned, not vanilla** (the stream is this port's own) |
| 10 | Structures (villages, outposts, cities, monuments, mansions, ruins, portals, mineshafts, strongholds, shipwrecks, huts, igloos, pyramids, temples, trail ruins, ancient cities) | probes against the 26.2 jar | piece-by-piece starts, rotations and changed cells per family | **rule-parity at probe level; no full-chunk vanilla dump yet** |
| 11 | Nether generation | none | bastion / fortress piece builders only, not in the applied path | **not implemented in the served path** |
| 12 | End generation, end pillars | none | no End dimension generator; `/summon end_crystal` and the dragon fight exist, the podium does not | **not implemented: 0 of 10 pillars** |
| 13 | Tier-C registries | the 26.2 data pack | 1,688 advancements, 43 enchantments, 93 mob types, 20 structure sets, ... | **100.0% item-weighted / 100.0% category-weighted carried** (coverage of the registry, not of runtime behavior) |

Rows 1-7 are asserted by `ctest -R '^(worldgen|worldgen-wire|light)$'`. Row 8
is the new `ctest -R '^vanilla-parity$'` (`tests/vanilla_parity_test.py`).

**The 95% floor is a test, not a caption.** `vanilla-parity` asserts the
pooled two-chunk figure is at least 95% and that neither column falls below
90% (the dark-oak column is 94.4% on its own because its canopy is ~860 added
cells). A decoration change that drops the served world under either floor
fails the test with the percentage, before the exact per-chunk pins are even
consulted.
Rows 9-10 are `worldgen-feature` and `worldgen-structure` /
`worldgen-loot`. Row 13 is `tier-coverage`.

## The served world, cell by cell

A player joins the **decorated** arm, not the carved one the exact rows use.
`vanilla-parity` streams that arm to a real client and compares the two
checked-in fixture chunks with the game's post-carver dump:

| chunk | identical | added | removed | changed | identical |
|---|---:|---:|---:|---:|---:|
| `(0,0)` | 95,656 | 317 | 155 | 2,176 | 97.306% |
| `(-1,-1)` | 92,813 | 861 | 0 | 4,630 | 94.414% |
| **both** | **188,469** | **1,178** | **155** | **6,806** | **95.864%** |

- **Biomes stay exact.** Both chunks' 1,536 biome cells still equal the
  `biomes_seed42_*` dumps after decoration; the test asserts it.
- **What the added cells are:** oak and dark-oak logs and leaves (`(0,0)`:
  122 + 78 + 73 leaves and 33 logs at the top of the list), i.e. the trees
  this port's own decoration stream places. `(-1,-1)` is the dark-oak column;
  its 861 added cells are its canopy and trunk.
- **What the changed cells are:** almost entirely the ore-vein palette —
  `deepslate -> tuff`, `deepslate -> clay`, `stone -> andesite`,
  `stone -> granite`, `deepslate -> gravel`. Vanilla writes those blobs in its
  noise stage; this port's decoration stage writes its own draw, so against a
  post-carver reference they read as differences. No carved ore body is lost:
  the test asserts that the `removed` category contains no `*_ore` or `raw_*`
  cell in either chunk.
- **155 removed cells** in `(0,0)` are non-air cells the decorated column
  leaves as air (feature and structure writes that clear space); `(-1,-1)`
  removes none. The test pins both counts.

This is the honest number to quote for "the world a player joins": the
terrain, biomes, surface and caves under the decoration are the game's; the
decoration and structure passes are this port's own, and they touch about
4.1% of the cells in these two columns.

## What is not vanilla, and why

- **The decoration random stream.** Every configured feature kind is
  implemented and the golden dumps pin it, but the stream is not the game's
  (the game derives it per-chunk from its own feature sorter). This is the
  main reason row 8 is not 100%.
- **Structures are rule-parity, not cell-parity.** The piece builders and the
  seed-42 starts are pinned against the server jar's probes, but the engine
  has no full decoration dump to compare a whole chunk against, and three
  families (bastion, nether fortress, end city) have builders that the
  overworld path never applies.
- **Chest contents, structure mobs and a few block entities** are deliberately
  simplified: slot order is the resolver's roll order, a swamp hut places its
  blocks but no witch/cat, a monument spawns no elder guardians, a mansion's
  named mobs are absent, and a mineshaft's minecart is a chest block.
- **The Nether and the End are not generated.** This is the end-pillar
  answer: the server advertises the dimension registry a client expects, and
  `/summon minecraft:end_crystal` plus the dragon fight work in the test
  world, but `--worldgen` builds the overworld only. There is no End island,
  no obsidian podium and **0 of the 10 vanilla pillars**, so there is nothing
  to compare against a vanilla End dump yet. The same is true of the Nether's
  bastions and fortresses.
- **Light is exact only away from the chunk boundary.** The engine recomputes a
  chunk from its 3x3 neighbourhood; the fixture's own light was computed with
  the game's full engine, so 628 of 114,688 cells differ (532 sky, 96 block),
  and every difference is within five cells of the chunk edge. Clear of that
  boundary band it is cell-for-cell vanilla.

## The End, specifically

The End's pillar layout is part of `EndDragonFight`/`EndSpikeFeature`: ten
obsidian towers at fixed angles, seed-derived heights and radii, an end
crystal on each, plus the central podium. None of that exists here as world
generation. The dragon encounter this tree tests is a session-level fight
(the phase machine, crystals summoned by command, the bar, the perch), not a
generated End. A parity test for pillars therefore has no port-side output to
compare; the row is recorded as **not implemented** rather than as a pass.

## Reproduce

```bash
# rows 1-7: exact stage, bridge and wire parity (fixtures are checked in)
ctest --test-dir build -R '^(worldgen|worldgen-wire|light)$' --output-on-failure

# row 8: the decorated world, measured and pinned
ctest --test-dir build -R '^vanilla-parity$' --output-on-failure

# rows 9-10 and 13
ctest --test-dir build -R '^(worldgen-feature|worldgen-structure|worldgen-loot|tier-coverage)$'
```

No Java or server jar is needed for any of the above; the reference data is
committed under `tests/fixtures/worldgen`. To add a new reference column,
regenerate with `tools/gen_worldgen_dump.py` (needs the 26.2 jar and a JDK) and
extend the fixture lists in `tests/worldgen_test.cpp` / the stage argument in
`tests/vanilla_parity_test.py`.

## What would move these numbers

1. **A vanilla decorated-chunk dump.** The probe already boots the game's
   registries; extending it to apply features and write a full decorated chunk
   would replace row 8's post-carver reference with the game's final column
   and turn "95.86% of post-carver" into "N% of vanilla's decorated chunk".
2. **An End generator and its dump.** Implementing the island, podium and
   spikes, then dumping `EndSpikeFeature` for a seed, gives the 0-of-10 row a
   real denominator.
3. **Full-chunk structure dumps.** The probe-level structure checks are
   strong, but a per-chunk cell comparison would catch placement interactions
   the piece tests cannot.
