# +MC (PlusMC)

A Minecraft **Java Edition** server written from scratch in **C++** — engineered for speed,
scale, vanilla fidelity, and plugin compatibility, the way PumpkinMC is in Rust but native.

- **Fast:** multi-threaded, data-oriented C++ core with a data-driven content pipeline.
- **Vanilla-first:** loads Mojang's own data (registries, recipes, loot tables, tags, …) so
  content parity is *measured by construction* against a Parity Suite, not claimed.
- **Versions:** canonical simulation of the **latest release** (currently 26.3, protocol 777)
  with in-engine translation so older clients (down to **1.8**) can join.
- **Plugins (roadmap order):** own **native C++ plugin API** → **+MC Converter** (analyze /
  score / port Paper-Bukkit plugins, update an existing port and index them; the analyzer,
  mapper, porter and catalog are in the tree as `plusmc-convert analyze` / `map` / `port` /
  `catalog` / `verify-site`, with `--from-port` updates that insert new handlers at a
  generated marker, a `--fail-under` coverage gate, and `--publish` + `--sign-key` for a
  signed, history-tracked Verified site) →
  **embedded-JVM bridge** to run unmodified
  Paper/Spigot/Bukkit `.jar` plugins (PatchBukkit-style) → **Pumpkin WASM plugin**
  compatibility (`plusmc-wasm inspect` validates a module and refuses any import outside
  the pinned host surface, `plusmc-wasm-adapt` reads a Pumpkin v0.2 component's interfaces
  and reports, member by signature, what the host can back, and `plusmc-wasm run`
  executes a hostable core module's lifecycle, and for components links the 120 backed
  Pumpkin members and the v0.2 async lifecycle through `canon lower`/`canon lift`; a
  compiler-produced full-surface component loads with deterministic stubs for the
  unimplemented interfaces, in the engine's own interpreter under
  instruction, memory, call-depth, wall-clock and host-byte budgets, and `plusmc
  --wasm-plugins <dir>` loads core-module and component packages into a live server).
- **Companion launcher & client (future — not implemented):** a server can advertise a
  signed mod pack; the launcher checks the server's OS/architecture, prompts, caches and
  activates it only for that server. Client packs are sandboxed WASM — native server code
  is never downloaded to clients — and single-player/other servers stay vanilla. Design:
  [`docs/MOD_DISTRIBUTION.md`](docs/MOD_DISTRIBUTION.md).

> **Status:** Phase 0 ✅ (data tool + CI) · **Phase 1 done** — `plusmc` builds and
> serves **server list ping** and a full **join → play** flow for the current version
> (26.3 / protocol 777): login (**premium by default — `--offline-mode` for local/LAN;
> online verifies via RSA encryption + Yggdrasil auth**), known-packs negotiation, registry data, a void world with spawn
> chunk batch, keep-alives, two-player chat relay, **player presence** (tab list +
> in-world spawn/despawn, byte-validated against live two-player vanilla 26.2
> captures), **live movement relay** (rel moves / look / teleport), online-mode
> **skins** (hasJoined `textures` property replayed in the tab list), and **login
> plugin request/response** — with the online flow tested against a stubbed session
> server. A **bugfix + hardening pass** closed a broadcast use-after-free race,
> hardened framing against hostile length claims, and added a join/leave churn
> stress test, all clean under ASan/UBSan (~270k fuzz inputs).
>
> **Phase 2 (world & blocks) done — milestones A–F:** Anvil
> read/write round-trips (byte-verified against vanilla 26.2), chunk streaming
> from a real world (and on demand when a player moves), block place/break with
> full block-state ids, `/gamemode` `/tp` `/give` `/time`, world persistence
> with autosave + shutdown flush, hosting-panel compatibility
> (`server.properties` / `eula.txt` / `whitelist.json` / `ops.json`), a
> day/night clock, and vanilla-faithful block drops (tool gate from the
> code-side `requiresCorrectToolForDrops` flag). **16/16 ctest green** in
> Release and ASan. Premium/online mode is the default (`--offline-mode` for
> local/LAN).
>
> **Phase 3 (content depth) done — milestones A–J, gate green:** item registry +
> inventories, the full window protocol, block containers and block entities,
> the recipe engine + recipe book, furnaces + XP (as real orbs), the survival
> loop (health, hunger, armour, damage, death/respawn), status effects,
> enchantments, consumables/potions/brewing, fire (spreading and ageing on a
> scheduled block-tick queue — the loop that drains it, and the fire and leaf
> ticks that sit in it, pinned row for row by a checked-in golden trace of this
> port's own stream (`tests/fixtures/block_tick`) — weather, whose precipitation
> pass, its 1-in-48 gate and its sampled column, is pinned the same way
> (`tests/fixtures/weather`), mobs (pathing, melee, loot), crops and leaves on a
> per-chunk random-tick pass — whose sampled positions and every rule's own reads
> are pinned the same way (`tests/fixtures/random_tick`) — and TNT (fuse, blast,
> chain reaction).
> Every rule is taken from the decompiled 26.2 source and pinned by a test: the
> exit criterion — **Tier A green** (`docs/PLAN.md` §3.1) — is a single
> end-to-end scenario (`ctest -L tier-a`) walking the whole Tier-A list in one
> session, and the full suite is **59/59** in Release and under ASan/UBSan.
> Progress trackers: `docs/PHASE1.md`, `docs/PHASE2.md`, `docs/PHASE3.md`,
> `docs/PHASE4.md`, `docs/PHASE5.md`.
> Manual-acceptance runbook: `docs/MANUAL_ACCEPTANCE.md`. Roadmap: `docs/PLAN.md`.
>
> **Phase 4 (mechanics depth) in progress:** the light engine and its in-world
> wiring, natural mob spawning — its draw chain through the pick/walk/pack/cost
> path pinned row for row by a checked-in golden trace over the level's own
> stream (`tests/fixtures/mob_spawn`) — fluids, whose own scheduled-tick ladder
> (falling, lateral, retraction and the fluid queue's per-cell-and-kind entries)
> is pinned the same way (`tests/fixtures/fluid_tick`), its read budget included:
> one world read per cell per tick — redstone and piston
> cores, combat
> depth, projectiles, mob breeding, the mob roster and the world generator are
> done. The
> roster now covers **all 90 living entity types** with the game's own
> dimensions, attributes, category, XP, baby boxes, fire immunity, food tags and
> loot tables — generated by probing the 26.2 server jar and the vanilla data,
> not hand-written — and each one is summoned over the real wire protocol by
> `ctest -R mob-roster`. The **world generator** compiles the pack's own
> `noise_settings/overworld.json` into a generated table (`src/world/
> worldgen_table.h`) and reproduces the 26.2 server's own noise-stage chunks
> **byte-for-byte**: `ctest -R worldgen` passes **152,191** fixture checks and
> both reference chunks' 98,304 cells match cell-for-cell. The **biome stage**
> followed: the overworld multi-noise preset's 7,594 parameter points are dumped
> from the game's own registry, searched with a port of the game's RTree, and
> generated chunks carry real per-cell biomes. It is wired into chunk
> streaming: `--worldgen <seed>` serves the generator's decorated overworld
> (noise, biomes, the surface rules, the cave/canyon carvers and the feature
> stage), and `ctest -R worldgen-wire` joins a client and checks the *streamed*
> chunks against the game's own post-carver dumps block for block (state names
> and properties), with heightmaps, per-cell biomes and light included — the
> test asks the same binary for that carved arm (`PLUSMC_WORLDGEN_STAGE=carved`)
> because this port's decoration stream is its own. The shipwreck, swamp-hut,
> igloo, buried-treasure, desert-pyramid, jungle-temple, ocean-ruin,
> ruined-portal, village, ancient-city, mineshaft, stronghold, ocean-monument
> and woodland-mansion pieces are applied; the bastion, end-city and
> nether-fortress pieces are built and pinned too, but not applied, because
> this engine generates the overworld only — `docs/WORLDGEN_PARITY.md`.
> **Villagers and trading** (the merchant screen end to end), **statistics and
> scoreboards**, and **advancements** followed — every one of the pack's 1,688
> advancement files as generated data, with the progress model, the tree
> visibility walk, both packets and the trigger events wired to the gameplay
> that raises them — including the `location` trigger's biome predicate, which
> makes `adventuring_time`'s 55 biome criteria and `explore_nether`'s five
> earnable in play, and the `enter_block` and `effects_changed` triggers, which
> make the ten boat recipe advancements and `nether/all_potions` earnable
> (`ctest -R advancement-wire`). A player's tree now outlives
> the process the way the mob population does: `<world>/advancements.dat`
> carries every player's progress and known recipes, adopted at a join and
> written by the autosave, the shutdown and a disconnect
> (`ctest -R advancement-persistence-wire`). The store — and the mob
> population beside it — is now read **before the listener starts**: a
> connection accepted in that window was served by a join whose state had not
> landed yet, which is how a rejoining player's restored tree went missing
> under load (`ctest -R startup-order` pins that order from the server's own
> log, against an unreadable pair of save files and against a real store with a
> row and a mob). The tree goes out with the **join burst** rather than on the
> player's first packet, so a rejoining client is told its progress came back
> however little it says afterwards. Dropped items are now
> **real entities** — gravity, merge, lifetime and pickup, with the pickup
> packet and menu resync on collection (`ctest -R item-entity` /
> `-R item-pickup-wire`). The full suite is **181 tests** under `ctest -j4`
> (the tests are green; the long ones are serialised against the load flake
> recorded below), once the wire tests stop borrowing the box's clock: their servers start
> **mob-free by default** (only the test whose *subject* is natural spawning opts
> back in), a wait for a world-clock event is a named and generous bound rather
> than a tight window. Eight tests are `RUN_SERIAL` now — `perf-gate`,
> `perf-gate-loaded`, `join-online`, `tier-a-gate`, `tier-b-gate`,
> `breeding-wire`, `projectile-wire` and `breeding-scene-soak` — so the other
> rest still run four at a time. `breeding-scene-soak` is the short soak behind
> `breeding-wire`'s birth scene: it reports how often a freshly summoned pair
> strolls outside the eight-block partner range (one trial in ten, at the
> strolling window the test's gate steps take) and fails only when a pair that
> stayed inside it did not breed, or when any mob's feet are off the corridor's
> floor. That second check is the scene's containment, and it is structural: a
> two-block rim is not climbable (a jump peaks under one block), and the one way
> onto it — a summon whose two-block ring lands in the rim column and whose
> unstuck pass used to stand the cow on the rim's top — is closed at the root:
> `mob_place` now nudges a blocked summon to the nearest supported free cell on
> its own level, so the same summon lands on the corridor floor. The soak proves
> it on the wire before its trials (a summon from x = 10.5 puts one cow at
> x = 12.5 inside the wall and reads both back at 11.5 and 8.5, feet 64.00),
> `test_place_nudges_a_mob_off_a_rim` pins the unit case, and
> `test_pen_rim_is_not_climbable` walks six cows against the rim for 2400 ticks.
> `tier-a-gate`'s drop step also had to stop assuming the served world has a
> floor: an item entity let go over nothing falls out of the pickup area for
> good, so the gate now lays the ground its drop lands on.
> Loaded `-j4` runs have reddened one test at a time, never the same one twice:
> `container-gui` (its own item-component decoder) passes by itself in 104.9 s
> on the same binary, `mobs` (one of a zombie pair missing the second bar of a
> single hit's health) in 109.9 s, `villager-wire` (a trade's slot resync)
> in 33.2 s, and `breeding-wire` (its child-follows-parent gap statistic: a
> first-half mean of 1.38 against a tail of 2.13; that head-to-tail comparison
> has since been dropped for the goal's own three-block ball, which both halves
> were well inside — that interval is now pinned on the tick, `ctest -R mob`'s
> `test_follow_parent_band` — Phase 4's second "Update (17 Oct)") in 73.3 s — load
> flakes, not the gate's, and each test's own area.
> `breeding-wire`'s child-follow wedge has a cause and a fix now: the port had
> no `PathNavigation.doStuckDetection`, so a baby whose path wedged kept the
> target and pushed at the wall for life. It is ported and unit-pinned
> (`ctest -R mob`, `test_stuck_detection*`, red-checked). Eight solo runs after
> it read four passes, one setup drift, one ball drift and two candidate-wait
> failures at loads 4.5-108 — the captured timeout had the child at the walled
> rim, 9.6 blocks out, when the 90 s expired; no permanent freeze is established
> any more (Phase 4's "Update (17 Oct)" has the trajectory and the ball-drift
> re-classification). The wedge is fixed;
> the wire flake is reduced and attributed, and that wait has since been
> removed altogether: section 7 now pins the child for the summon and aims the
> second adult's landing through it, so the candidate is inside the goal's scan
> by arithmetic instead of by a random stroll (Phase 4's "Update (18 Oct)"),
> and a whole `breeding-wire` run at load 109 passed with 159 samples.
> Phase 4's own gate now exists: `ctest -R tier-b-gate` walks the whole Tier-B
> list in one session (labelled `tier-b`; it walks the boss-bar HUD and leaves
> the wither, dragon and raid encounters to their own wire tests — the wither's
> shield/skull/armour, the dragon's crystals/perch/phase AI and a three-wave
> raid are modelled), and
> `ctest -R tier-coverage` measures Tier C against the pack's own registries:
> **100.0% item-weighted, 100.0% category-weighted** on 26.2, meeting the
> phase's ≥90% target. The generator's feature/carver/structure registries are
> now carried (226 configured features plus 16 inline selector definitions, 262
> placed features, 4 carvers, 54 structures/sets) and **every configured feature
> kind** is applied
> (`ctest -R worldgen-feature`, 2261 checks — the monster room is pinned by the two
> seed-42 chunks it actually builds in and is one of the two applied kinds whose
> config is empty, the freeze-top-layer kind is pinned by a snowy-plains and a
> frozen-ocean chunk plus a constructed column for the `snowy=true` write that no
> generated chunk reaches, the seagrass kind is pinned on the two surface-river
> chunks (its plants come in whole lower/upper pairs, and the sample chunk is
> dispatched but plants nothing because its river is underground), the
> fallen-tree kind is pinned on a constructed `wooded_badlands` chunk because the
> chunk the stage is fed has no surface layer and its `would_survive` placement
> needs soil (the kind also brings the first two tree decorators, the stump's
> `trunk_vine` and the logs' `attached_to_logs`), the ice spike on a constructed
> `ice_spikes` chunk, the geode on a generated chunk advanced to its 1-in-24
> rarity draw and checked for its four materials, its air core and its layer
> adjacency, and the fossil kind on a constructed desert column against the
> 26.2 server's own template-transform table (both processor passes, the
> protected-block gate and the empty-corner rejection included); the stage's
> decoration output for six chunks is compared
> cell for cell against a checked-in golden dump of this port's own stream, since
> that stream is not vanilla's); the remaining capability gap is the
> *application* of the other structure kinds: every set's placement config,
> candidate-chunk math, frequency gate, exclusion zone, resolved biome sets, the
> start-chunk biome test (`Structure.isValidBiome`) and the stronghold ring list
> are carried and pinned (`world/worldgen_structure.cpp`) — the gate's four
> reducers against the server's own over three seeds, the zone against the
> server's own `isStructureChunk` over three 320 x 320-chunk grids, the 294
> resolved biome names against the pack's `HolderSet`s, and 128 stronghold starts
> per seed against the server's cold `RTree` — and the **shipwreck pieces are
> built and applied** (`world/worldgen_structure_piece.cpp`): the twenty
> `structure/shipwreck/*.nbt` templates and their eight material palettes, the
> weighted member pick, rotation pivot and both placement-height rules, and the
> chunk-crossing writer, pinned against the server's own starts and by a golden
> digest of seed 42's six-chunk hull. The hand-coded **swamp hut** followed
> (`ctest -R worldgen-structure`, now 1320 checks): its start, its
> `updateAverageGroundHeight` average, the `getWorldX`/`getWorldZ` orientation
> transform, and the `Mirror.LEFT_RIGHT` then `Rotation.CLOCKWISE_90` state
> transform, with the four orientations' 133 changed cells pinned by a digest
> from the server's own `SwampHutPiece.postProcess`. Then came the **igloo** —
> its three templates, 50% laboratory stack, per-piece surface snap and
> `structure_block` marker air write, pinned by per-chunk digests from the
> server's own `IglooPiece.postProcess` — and **buried treasure**, the
> ocean-floor scan, the eight surrounding sand/stone writes and the chest
> (5- and 468/35-cell digests). Structure **loot** follows those pieces: all 71
> vanilla structure container tables (56 chests, 3 dispensers, 6 archaeology,
> 1 pot, 5 spawners) are generated into `world/worldgen_loot_table.h`,
> `world/worldgen_loot.cpp` resolves pools, nested tables, counts, damage,
> potions, stew effects and enchantments deterministically, and shipwreck,
> igloo, buried-treasure and monster-room chests carry their concrete `Items`
> plus the monster room's spawner `SpawnData` (6,160 checks in 0.9 s under
> `ctest -R worldgen-loot`). The desert pyramid and jungle temple are both
> applied: the pyramid's 21 x 21 box crosses four chunks and pins its four
> orientations' per-chunk counts and digests from the server's own
> `DesertPyramidPiece.postProcess` and `afterPlace`, while the temple pins its
> selector stream and chest facings. Ocean ruins, ruined portals and jigsaw
> villages build pieces too; villages now assemble their full five-member start,
> including the weighted-member retry and `FeaturePoolElement` pieces (seed 42's
> `(53, -55)` taiga start is 148 pieces and `(41, -19)` plains is 186, both
> matching `VillageProbe` against the 26.2 jar, and its 99-chunk bulk dump of
> `(53, -55)` matches cell for cell under `ctest -R worldgen-structure`). **Mineshafts** are the newest piece: the set's
> weighted normal/mesa pick with its retry, the room and its recursive
> corridors/crossings/stairs (176 and 123 pieces on two seed-42 starts), the
> identity/oriented writers with supports, cobwebs, rails and cave-spider
> spawners, and a chest block standing in for each `chest_minecart` with the
> cart's own `chests/abandoned_mineshaft` draw. The parity probe pins 121 normal
> and 90 mesa target chunks, five spawners, four chests and all 187 gate-passing
> starts; the scan caught `WgGeneratedHeights` reading the surface stage where
> `getBaseHeight` reads the noise column, now fixed. **Strongholds** followed:
> the concentric-ring start's retry loop and weighted room assembly (97 pieces
> for seed 42's first ring chunk), the portal room with its silverfish spawner
> and eye frames, the library's two loot chests, and the shape-aware chest
> reorientation; `StrongholdProbe.java` pins all 63 chunks the inflated start
> box touches (31,595 changed rows), and the bulk comparison caught two state
> bugs (water/lava missing `level=0`, slabs counted as solid). **Ocean
> monuments** followed: the 59-cube surrounding-biome check and ocean-floor
> stub, the 49-room graph's source/core claims, shuffle and door-closing pass,
> and all twelve piece kinds — the building's water shell, wings, arches,
> walls, roof and pillar grid, the room and wing writers, and the penthouse's
> sponge cells — from one shared positional stream in vanilla's child order.
> `OceanMonumentProbe.java` pins a 32-child, 49-room start and all 16 chunks
> the 58 x 58 building touches (103,770 changed rows); seeds 44, 45 and 57 pin
> the south, west and east orientations. **Woodland mansions** followed: the
> 73 `woodland_mansion/*.nbt` templates through the generated room grid and
> placer, all four start rotations, the chest-marker and structure-block
> rules, and `afterPlace`'s cobblestone foundation. Seed 42's first start
> `(-49, -1559)` has 514 pieces and start digest `12291287715087390869`;
> `WoodlandMansionProbe.java` pins all 30 chunks the box touches (47,955
> changed rows, combined digest `11842314630865678230`), and three more starts
> pin rotations 0, 1 and 3 with a representative chunk each. **Pillager
> outposts** followed: the size-7 jigsaw graph over the four outpost pools,
> the watchtower's inside connector and list-pool/5% `block_rot` part, and the
> expansion hack that fits the tower inside its plate. Seed 42's first source
> `(870, -2226)` has 11 pieces and start digest `10729771851272496705`;
> `OutpostProbe.java` pins all 25 chunks of the inflated box (1,329 changed
> rows, combined digest `8405266560838885098`) and three more start rotations,
> plus the biome-gate source `(-110, -171)` the old chunk-centre probe wrongly
> rejected. **Ancient cities** followed: the size-7 deep-dark graph anchored by
> its `minecraft:city_anchor` connector at y -27, the `use_expansion_hack:
> false` and 116-block bound, the three degradation processor lists and their
> `rottable_blocks`/`protected_block` gates, and the missing wall template's
> empty box. Seed 42's four city starts (one per rotation) pin 82-94 pieces
> each; `(51, -47)` is 91 pieces and digest `17076434367480540452`, and every
> piece row matches `AncientCityProbe`. The four chunk pins total 8,824 changed
> rows, `(51, -47)`'s being 1,868 with digest `13296572573022898111`, also the
> server's. **The bastion remnant, nether fortress and end city** followed: the
> size-6 nether jigsaw (83 pieces, digest `504431930021510499`), the hand-coded
> fortress recursion (90 pieces, `18013487240119309735`) and the recursive
> `EndCityPieces` graph (120 pieces, `2410144656309969380`), each pinned row for
> row against `StructurePiecesProbe` and its chests/spawner through the writers.
> They are the last piece builders; none is in the applied path, because this
> engine generates the overworld only.
> A player's **armour wears out**: `Player.hurtArmor` ->
> `LivingEntity.doHurtEquipment` is applied on the damage that landed (the
> pre-armour step, the invulnerability window included), and the item table now
> carries the two components that rule reads — `equippable`'s `damage_on_hurt`
> (what keeps an elytra out) and netherite's `damage_resistant` against
> `#minecraft:is_fire`. With an armour model in the engine, the Thorns
> `post_attack` entry's `change_item_damage` half is applied too, and
> `ctest -R mobs` wears a Thorns III chestplate into a zombie's melee and
> checks both off the wire.
> Tracker: `docs/PHASE4.md`.
> Phase 5 (scale & ops) is code-complete apart from measurement: the server
> reports its own
> ticks/s, work per tick, busy fraction and RSS (`--metrics-interval <s>`), its
> 20 TPS clock no longer drifts, and `bench/soak.py` (with the cheap
> `bench/botnet.py` driver — one process, or `--bot-processes K` workers sharing
> one population and one wall-clock window when a 200+ mover run would otherwise
> be capped by the driver's own Python read) measures idle, stationary and moving
> populations separately. Baseline on a 4-core box: startup 0.02–0.25 s, 20.0 TPS held
> throughout, 100 connected players costing 1.7 ms per tick standing still
> against 13.4 ms while all of them move — i.e. the tick is dominated by
> movement relay, not entity simulation — and RSS flat over a 45 s soak, with
> the per-view half measured off the wire rather than assumed: ~460 KB per
> *resident* chunk the store is holding, so its budget — 4096 columns by default,
> or a byte ceiling (`PLUSMC_CHUNK_BUDGET_MB`) — is what caps a population at
> ~1.9 GB no matter how many chunks it is handed (a 40-bot spread-256 run peaked
> at 2.04 GB on 10,449 delivered chunks), ~1 MB per connected player, and a view
> the store gives back when its players leave — the idle release drops its
> rebuildable columns to a small floor (`PLUSMC_CHUNK_FLOOR_COLUMNS`, 64 by
> default) with `world_chunks`/`world_bytes` (and the cumulative
> `world_chunks_stored`) on the metrics line, and the page
> accounting is measured on both counters: on the 40-bot cell the store went
> 4096 columns / 1.85 GB → 64 / 29 MB and the process's footprint 1.93 GB →
> 60 MB, while RSS moved 24 MB at the gesture and 288 MB over the 45 s window,
> because macOS keeps the relieved pages mapped and reusable (the tracker says so
> out loud). A column's cell buffers are their own mappings
> (`core/page_alloc.h`), so a release returns those frames too: on the
> flat-cell build the same 40-bot cell ended at 333 MB 45 s after the last bot,
> against 1.94 GB before the change and 1.82 GB with `PLUSMC_PAGE_ALLOC_MIN_KB=17`
> on the same binary. The packed cell container that followed cut a generated
> column's cells from 384 KiB to ~10 KiB and put the common width below that
> cutoff, so what a packed store still holds resident is the heap's share (light
> arrays, palettes, biome cells) and a generated 40-bot cell peaks at ~139 MB.
> The light arrays are that share, and they now come from a 2 KiB slot pool
> (`core/slab_pool.h`): two arrays per 4 KiB page, unmapped when both slots are
> free, so a release gives the frames back without ever spending a page on half
> a page. Same binary, same 960 columns released: the leave window ends 14.9 MB
> lower than the `PLUSMC_LIGHT_ALLOC=0` arm (57.5 against 72.4 MB) and the pool's
> own line says what stayed (1 MB in 287 pages, the kept columns' arrays) — on the
> build that predates the send-time relight. Re-measured on the 18 Oct tree, whose
> relight fills the store with unlit ring columns, that same 960-column release is
> a wash: 70.8 against 71.2 MB (`docs/PHASE5.md` §4).
> A live borrow is pinned
> (`world/world_interface.h`'s `ChunkLease`), so the eviction — or the smaller
> and byte-sized ceilings — can never free a column a caller is holding.
> The tick simulates in **tick regions** (`src/sim/region_scheduler.{h,cpp}`): a
> region is a square of chunks (`PLUSMC_TICK_REGIONS`, 8 = 128x128 blocks by
> default) and each region's scheduled block ticks, fluid ticks, random-tick and
> precipitation samples, light relights, mob slice and entity slices (orbs,
> dropped stacks, potions and clouds, arrows, primed TNT) run on one of
> `PLUSMC_TICK_THREADS` lanes, with the region-to-lane split static (region `i`
> runs on lane `i % lanes`) and every region's RNG seeded from `(region, tick)` —
> so the lane count changes what runs at once and nothing else. What crosses a
> region is deferred and applied in order: scheduled ticks go to the next tick's
> queue, births/deaths/despawns/impacts through a serial merge in region order.
> `PLUSMC_TICK_REGIONS=0` is the pre-slice serial tick arm, and
> `ctest -R 'region-scheduler|region-entities'` pins the contract and the slicer.
> `ctest -R region_tick` pins the drain that contract governs — which entries a
> tick drains, the canonical `(region, position)` order they are sorted into and
> the range each region is handed, row for row — and measures the lane count's
> invisibility on the loop itself (every lane-stable run's trace is the parallel
> arm's, and its own replay is the check).
> Ops (item 8) has started with the backup half: the world is snapshotted on a
> schedule (`--backup-interval`), rotated to the newest `--backup-keep`, and the
> restore is a real startup drill (`--restore-backup <name>`) that
> `ctest -R backup` runs, comparing the region file's bytes across it. Its other
> half is `--validate-config` (a read-only dry run of the startup checks, exit 0
> valid / 1 refused) and `--metrics-file` (each metrics window appended as JSON
> lines for a host to tail), `ctest -R 'config-validate|metrics-file'`. Item 8 is
> now closed: the drill is also a command a host can run with no server up —
> `plusmc-restore --world <dir>` lists the snapshots and `--restore <name>
> [--dry-run]` copies one back (exit 0/1/2, `ctest -R restore-cli`); a restore
> refuses while a server holds the level's `session.lock` (vanilla's
> `DirectoryLock`, `--force` overrides) — and the
> exported lines are pinned to a published schema, `docs/metrics.schema.json`.
> Item 2 has its first 200-player point: 200 clients standing still cost **4.4 ms
> of a 50 ms tick** (8.7% of a core, 20.0 TPS held, 0 resyncs), and a paired
> 200-mover run reads ~119 ms clustered against ~35 ms spread, so the relay
> fan-out is where one sim thread saturates. That soak also found a real crash —
> with players still connected the server aborted at shutdown, because its
> detached session threads outlived `main()` — now fixed by draining them in
> `TcpServer::shutdown()` and pinned by `ctest -R join-churn`.
> Item 5 closed the loop on the numbers: `ctest -R perf-gate` starts one idle
> server and holds its startup, work per tick, TPS floor and boot memory against
> thresholds read from a checked-in baseline record
> (`bench/baseline/2026-10-15-i5-4570-perf-gate-idle.json`), so a sustained
> regression fails a build instead of living in a paragraph — `ctest -LE bench`
> skips it on a box that cannot hold even generous floors.
> Tracker: `docs/PHASE5.md`.
> **Phase 6 (native plugin API) has started:** the first working slice is the ABI
> and the loader — `src/pluginapi/plugin.h` (a versioned C ABI with a
> `struct_size` rule for additive growth, so a plugin binary compiles once), a
> `+mc-plugin.toml` manifest, `--plugins <dir>`, a cancelable chat event, player
> join/leave events (join carries a reply handle for the joining player; neither
> is cancelable), cancelable block place/break events (the cell, the state being
> placed or broken and the state it replaces; a veto restores the client's
> predicted block and slot), a cancelable item-use event (a bucket or flint and
> steel, including TNT priming, with the item, clicked cell and face; a veto
> restores the predicted cells and the used slot), a command registry that never
> shadows a built-in, a
> tick scheduler, read-only
> player/world accessors (a player snapshot and the canonical block/biome at a
> position, each a copy rather than a live handle), an authoritative block
> writer (`world_set_block` runs the engine's own `/setblock` path, so clients,
> neighbours and redstone all see it), an entity listing (`entities` visits
> players, mobs, drops, orbs and projectiles) with a by-id lookup
> (`entity_get` copies one entity's snapshot, position, velocity and facing
> included, without walking the listing), player-inventory accessors
> (`inventory_get` reads a published slot snapshot; `inventory_set` queues the
> write for the owning session, which moves the menu revision and sends the
> client's slot), and entity writes (`entity_despawn` discards a non-player
> entity and sends its viewers Remove Entities; `entity_damage` runs the mob
> hurt path and queues a player's hit; `entity_teleport` moves an entity and
> sends the authoritative position sync), manifest `depends` ordering (a
> dependency is enabled first and disabled last), a host-created private data
> directory per plugin, typed reads and writes of that directory's
> `config.toml`, a single-worker async scheduler whose queued work is drained
> before unload, operator-level checks on plugin commands, runtime unload and
> hot reload (`/plugins`, `/plugins reload <name>`, `/plugins unload <name>`;
> the module is closed only after the callbacks already running return) and a
> frozen, machine-checked ABI 1 baseline — with the checked-in example plugin
> (`examples/greeter`) driven end to end over the wire by
> `ctest -R plugin-load`, including readback of a real `--worldgen` column, the
> two `block_update` packets a plugin write produces, a listed mob, the
> `container_set_slot` an inventory write reaches the client with, one entity's
> by-id snapshot with its velocity and facing, the damage/hurt/health,
> position-sync and Remove Entities packets an entity write produces, the death
> event, loot and experience a lethal hit leaves to the world tick, a real
> placement and dig with one allowed and one denied of each through
> `/blockguard`, a real bucket pickup and filled-bucket placement and a denied
> and allowed TNT priming through `/itemguard`, the join welcome and leave log,
> a reload while the player stays connected that proves an out-of-band config
> edit only takes effect through it, and the ABI fixtures for the pre-velocity
> snapshots and the original host table.
> Tracker: `docs/PLUGIN_API.md`.
> **The write path was the crowded-mover bottleneck, and it is now per
> connection.** The 118.9 ms at 200 clustered movers had four causes: one global
> write mutex, a chunk body compressed once per recipient, the compressed frame
> discarded after each write, and a spawn packet rebuilt inside the recipient
> loop. Ordering is now a per-connection property (plus the cipher's keystream
> lock), `encode_frame`/`write_encoded_frame` let one compression serve many
> connections (bytes pinned equal by `ctest -R framing`), the chunk cache keeps
> the frame and its default cap is one view — frame reuse **45.3 % → 60.6 %** on
> 24 clustered movers for 7.6 MB of RSS — and shutdown drains session threads.
> The tick-time A/B is **inconclusive on this box** (ambient load 10–79); the
> lock is gone on structure, and proving the win needs a quiet box first. What
> is now a build failure rather than a paragraph: `ctest -R perf-gate-loaded`
> drives sixteen clustered movers and holds the sharing ratios (a frame cache
> turned off fails it) plus PLAN §8's sustained-mspt ceiling.
> Tracker: `docs/WRITE_PATH.md`.
> **The entity relay now has the gate the player relay got — every entity.**
> A mob's position, hurt, flags, death, growth and villager packets, an item's
> spawn, position and stack updates, an experience orb's flight and pickup, a
> primed block's syncs and fuse, an arrow's flight and in-ground datum, and a
> thrown bottle (with its lingering cloud) go to the clients tracking them (48
> blocks, with the same 8-block drop margin the player gate uses; static and
> short-lived kinds are re-swept every five ticks), a viewer entering the range
> is sent the pairing burst and a viewer leaving is told to remove the entity,
> and the tick builds each payload once instead of once per (player, entity). On
> four spread-out bots the same scene went from 3.6 client writes per payload and
> 28–41 KiB/s/bot of clientbound traffic to 0.16–0.22 and 1.3–1.5; a dropped
> stack measures about 1.2 against 1.9 at two players, and the four later kinds
> 0.46–1.19 against 2.0. Ratios the box's load cannot move, which is why they are
> what the shutdown lines report. No tick-time win is claimed at that size (see
> `docs/PHASE5.md` §4, "The entity half of the same gate"). Trackers:
> `docs/MOB_VISIBILITY.md`, `docs/PHASE5.md`.

## Layout

```
docs/PLAN.md              # the master plan (read this first)
docs/PHASE1.md            # Phase-1 task list / progress
docs/PHASE2.md             # Phase-2 (world & blocks) task list / progress
docs/PHASE3.md             # Phase-3 (content depth) task list / progress
docs/PHASE4.md             # Phase-4 (mechanics depth) task list / progress
docs/PHASE5.md             # Phase-5 (scale & ops) task list / progress
docs/PLUGIN_API.md        # Phase-6 plugin ABI, manifest, lifecycle and limits
docs/PLUGIN_ABI_POLICY.md # frozen ABI 1 layout, enforcement and update rules
docs/MOD_DISTRIBUTION.md  # .pmcmod format, server --mods, future launcher/client
docs/media/               # generated biome-map images and their legend
docs/WRITE_PATH.md        # the per-connection write path, frame sharing, limits
docs/MOB_VISIBILITY.md    # mob & item tracking: viewer sets, pairing, ranges, limits
src/                      # the engine (net/ protocol/ server/ world/)
src/pluginapi/            # the native plugin ABI + loader (Phase 6)
src/modapi/               # signed .pmcmod packer, verifier and extractor (13A)
examples/greeter/         # the example plugin and its manifest
launcher/  client/        # future companion products (not implemented; docs/MOD_DISTRIBUTION.md)
tools/vanilla-data/       # Phase 0 data tool (C++)
tests/                    # ctest integration tests
```

## Build & test

Requires CMake ≥ 3.24, a C++20 compiler, zlib, OpenSSL (premium/online-mode encryption /
Yggdrasil auth), and libcurl or the `curl` CLI (for downloads).

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build       # builds plusmc, plusmc-vanilla-data and the tools
                          # (plusmc-biome-map, plusmc-feature-dump,
                          #  plusmc-random-tick-dump, plusmc-weather-dump,
                          #  plusmc-mob-spawn-dump, plusmc-block-tick-dump,
                          #  plusmc-fluid-tick-dump, plusmc-region-tick-dump,
                          #  plusmc-restore, plusmc-mod)
ctest --test-dir build --output-on-failure   # the suite: unit binaries plus the
                                              # real-wire integration suite (join,
                                              # world, combat, mobs, redstone,
                                              # fluids, potions, persistence, …;
                                              # `ctest -N` lists the current set)
```

On Windows 10/11, use an MSYS2 `UCRT64` shell and the `windows-mingw` preset
(`cmake --preset windows-mingw`, then `cmake --build --preset windows-mingw` and
`ctest --preset windows-mingw -LE soak`); see
[docs/WINDOWS_PORT.md](docs/WINDOWS_PORT.md) for the toolchain packages and the
platform notes.

## Run the Phase-1 server

```bash
# Premium (default): only authenticated accounts can join (needs network reachability to Mojang)
./build/src/plusmc --host 0.0.0.0 --port 25565 --motd "A +MC server"
# Offline/LAN (no auth, cracked clients):
./build/src/plusmc --host 0.0.0.0 --port 25565 --offline-mode --motd "A +MC server (offline)"
```

The advertised version comes from the newest extract under `data/vanilla/` (run the
vanilla-data tool first) or `--protocol`/`--version-name` overrides. Point any Minecraft
client's server list at it, or drive a full offline join with `tests/join_test.py --offline-mode` (it
implements a raw-socket 26.3 client: login → configuration → play, two players, tab
presence, chat relay, movement, leave handling, graceful shutdown).

Minecraft **1.21.11 (protocol 774)** is the first T1 legacy client with a real
login/configuration and translated play entry: it receives 1.21.11's own packet ids,
Login Success shape and captured registry/tags payload, then the 774 Join Game, a
view-distance void-chunk batch, movement, chat, and the `/time` and `/weather`
commands. Inventory, entity tracking, the remaining commands and the other 774 play
layouts are still to come; the other T1 protocols still fail closed. See [`docs/PHASE9.md`](docs/PHASE9.md).

Fuzz the protocol parsing layer (frame parsing + codec) with `fuzz/frame_reader_fuzz.cpp`
— a libFuzzer target where the toolchain supports it, plus a standalone driver that runs
under ASan/UBSan anywhere. Build with `-DPLUSMC_BUILD_FUZZERS=ON`; see `fuzz/CMakeLists.txt`.

## Mod packages (13A)

`.pmcmod` is the signed native-for-server package format. `plusmc-mod pack` writes a
deterministic archive, fills every declared module/asset SHA-256 and size, and signs the
canonical `mod.json` when given an Ed25519 key. The verifier reads the archive with
bounds, checks the signature and hashes, the ABI/engine ranges, the exact host target and
the native ELF/Mach-O/PE header without executing it. `extract` verifies first and only
renames a complete directory into place.

```bash
./build/plusmc-mod host
./build/plusmc-mod keygen --private author.pem --public author.pub.pem
./build/plusmc-mod pack --dir staging --out addon.pmcmod --key author.pem
./build/plusmc-mod verify addon.pmcmod --key author.pub.pem
./build/plusmc-mod extract addon.pmcmod --out /tmp/addon --key author.pub.pem
ctest --test-dir build -R '^mod-package$'
```

The server's `--mods <dir>` verifies each package, extracts it to a content-addressed
cache (`--mods-cache`), and loads it through the native plugin host; packages that fail
the gate are logged and skipped. A package is still a native extension of the server,
not a client download. Design and threat model: [`docs/MOD_DISTRIBUTION.md`](docs/MOD_DISTRIBUTION.md).


## Usage: vanilla-data

```bash
# latest release (26.3)
./build/plusmc-vanilla-data --version latest --out data/vanilla

# a specific version, from an already-downloaded jar
./build/plusmc-vanilla-data --version 1.21.11 --jar ~/Downloads/server.jar --out data/vanilla

# list what's available
./build/plusmc-vanilla-data --list-versions
```

Extracts `version.json` and the full `data/minecraft/**` datapack tree into
`data/vanilla/<version>/`, plus an `index.json` summary. The Phase-1 server reads
`version.json` from the newest extract to advertise its version/protocol.


## Prepare client assets (optional)

The server sends block states, not textures. For the debug preview and the
future companion client, `tools/vanilla_assets.py` prepares the client asset
tree from the player's own Java Edition copy, the way Horizon builds its
resources from the user's game: no Mojang files are downloaded, bundled, or
committed.

```bash
python3 tools/vanilla_assets.py \
  --minecraft-dir "$HOME/Library/Application Support/minecraft"
```

It combines `assets/**` from the matching client jar with the game's
`assets/indexes/<id>.json` and `assets/objects` store (where sounds live), and
writes `data/vanilla/<version>/assets/` (gitignored). On Dawn Launcher the
shared game store is `~/.dawn/cache/minecraft` (the adjacent `~/.dawn/assets`
folder is launcher cosmetics, not the Minecraft asset store), so pass that
cache path as `--minecraft-dir`. If index 34 is absent, launch the 26.3 client
once; without it the extractor writes every jar asset and reports the
store-only assets as missing. Use `--client-jar`, `--assets-dir`, `--index` and
`--strict` to point at a specific copy or require a complete one. The debug
preview reads this tree directly (`PLUSMC_ASSETS` overrides it); if no tree is
present it falls back to a cached client jar. When the 26.2 tree is also
prepared, `block-texture-parity-26.2` and `item-texture-parity-26.2` score it
alongside the default 26.3 checks.

## License

- **Core** (engine + tools): GNU GPL v3 — see [`LICENSE`](LICENSE).
- **Native plugin API** (planned, `src/pluginapi/`): dual **MIT OR Apache-2.0** so plugin
  authors can ship closed-source plugins — see [`LICENSE.PLUGIN-API`](LICENSE.PLUGIN-API).
- **Mojang data** is not covered by these licenses and is never committed to this repo —
  see [`NOTICE.md`](NOTICE.md) and `docs/PLAN.md` §2.3.
