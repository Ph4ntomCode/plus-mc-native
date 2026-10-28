// SPDX-License-Identifier: GPL-3.0-or-later
//
// Phase 4's structure application: the first **piece** kinds —
// `ShipwreckStructure` and its single `TemplateStructurePiece`, the hand-coded
// `SwampHutStructure`, the three-template `IglooStructure`, and the single
// buried chest `BuriedTreasureStructure`. The placement half
// (`worldgen_structure.h`) already answers which chunk is a start and which
// biome it must stand in; this is what turns a start into blocks: the
// template's palettes and rotation pivot, the height adjustments vanilla makes
// at placement time, and the writer that clips a chunk-crossing template into
// one column.
//
// Why shipwrecks first: they are the simplest piece kind in the pack that is a
// real template (no jigsaw assembly, no hand-coded pieces, no terrain
// adaptation), and their templates exercise everything the remaining kinds
// need — multiple material palettes, a rotation pivot, a start whose piece
// crosses a chunk border, and `BlockIgnoreProcessor.STRUCTURE_AND_AIR`.
//
// The second kind is the **swamp hut** (`SwampHutStructure`): the first
// hand-coded piece, with no template at all. It is the smallest structure in
// the pack whose geometry is code rather than NBT, so it pins the other half
// of the writer — a piece's own orientation (which rotates *coordinates*) and
// the `Mirror`/`Rotation` a `ScatteredFeaturePiece` applies to *states* —
// before the template-with-processors and jigsaw types need them. Its 7 x 9
// footprint starts at the source chunk's minimum corner, so unlike a shipwreck
// it never crosses a chunk boundary; the writer is still clipped to the target
// column for the shared entry point.
//
// The third is the **igloo** (`IglooStructure`): a stack of up to twelve
// template pieces (bottom laboratory, ladders, top) whose `postProcess` snaps
// each piece to the surface at its own entrance column. It also pins the
// `BlockIgnoreProcessor.STRUCTURE_BLOCK` (air is *placed*, unlike a shipwreck)
// and `LiquidSettings.IGNORE_WATERLOGGING` variants. The fourth is **buried
// treasure**, the single chest the ocean-floor scan finds under sand.
//
// The boundary is deliberate, and `docs/PHASE4.md` names it:
//
//   * Only `minecraft:shipwrecks`, `minecraft:swamp_hut`, `minecraft:igloo`
//     and `minecraft:buried_treasure` are built. Villages, ruins, pyramids,
//     mineshafts, strongholds and the jigsaw types still carry registries and
//     starts but no piece.
//   * A `structure_block` marker is *not* a block write: its metadata names
//     the chest's loot table (`supply_chest`, `map_chest`, `treasure_chest`,
//     `chest`) and the writer appends the resolved `Items` block entity to the
//     chunk that owns the chest (`worldgen_loot.h`). The igloo's own
//     `handleDataMarker` additionally clears the marker cell to air, which the
//     writer does too. The swamp hut has no
//     block entity, but its witch and cat spawns are not modelled either
//     (there is no structure-entity path in the bridge; the block layout is
//     complete). Template block entities and entity data (the igloo's
//     villager, zombie villager, furnace, sign and brewing stand) are not
//     carried; the chests and their loot are.
//   * The swamp hut's **height** is vanilla's `updateAverageGroundHeight` over
//     the source chunk, computed once from the surface stage. Vanilla computes
//     it on the first chunk to post-process the piece; since the whole 7 x 9
//     footprint sits in the source chunk, that first chunk is the source chunk
//     in the served world too, so no seam choice is being invented here.
//
// Ordering: vanilla places structures inside `applyBiomeDecoration`, at the
// structure's own `GenerationStep`, with the chunk's decoration random. This
// bridge applies them after the feature stage, with a stream of its own — the
// same rule the feature stage already follows (`worldgen_feature.h`). The
// heights the placement reads are therefore the **surface** stage's heightmaps,
// not a partly decorated column's; that keeps a chunk-crossing piece's height
// identical from every target chunk, which is the property the stitched output
// depends on.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "world/chunk.h"
#include "world/worldgen_structure_piece_table.h"
#include "world/worldgen_structure_table.h"

namespace mc::world {

class WgClimateSampler;
class WgOverworldGenerator;

// The three `Heightmap.Types` the structure pieces read.
enum class WgStructureHeightmap : uint8_t {
  kWorldSurface,          // WORLD_SURFACE_WG: NOT_AIR
  kOceanFloor,            // OCEAN_FLOOR_WG: MATERIAL_MOTION_BLOCKING
  kMotionBlockingNoLeaves // MOTION_BLOCKING_NO_LEAVES
};

// `ChunkGenerator.getBaseHeight(x, z, type)`: the heightmap answer, i.e. one
// past the highest cell the type's predicate accepts. The runtime implements
// this over generated **surface** columns (see the ordering note above); a
// test may supply a fixed one.
class WgStructureHeights {
public:
  virtual ~WgStructureHeights() = default;
  virtual int32_t height(int32_t block_x, int32_t block_z, WgStructureHeightmap type) = 0;
};

// The surface-stage implementation of `WgStructureHeights`: a lazily filled
// 16 x 16 surface column per chunk, cached for the lifetime of the object. A
// piece's height is therefore a function of its source terrain alone, not of
// the chunk currently being decorated.
class WgGeneratedHeights final : public WgStructureHeights {
public:
  explicit WgGeneratedHeights(const WgOverworldGenerator& generator);
  ~WgGeneratedHeights() override;

  WgGeneratedHeights(const WgGeneratedHeights&) = delete;
  WgGeneratedHeights& operator=(const WgGeneratedHeights&) = delete;

  int32_t height(int32_t block_x, int32_t block_z, WgStructureHeightmap type) override;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// The start `ShipwreckStructure.findGenerationPoint` produces for one source
// chunk, after `Structure.isValidBiome`. The piece position's y is vanilla's
// fixed 90 at this stage (the real y is chosen at placement); `x` and `z` are
// the source chunk's minimum block corner, as `ShipwreckPieces.addRandomPiece`
// is given. `box` is the template box for `rotation` and the (4, 0, 15) pivot,
// at that position.
struct WgShipwreckStart {
  bool valid = false;
  const WgStructure* structure = nullptr; // `minecraft:shipwreck` or `_beached`
  const WgPieceTemplate* templ = nullptr;
  uint32_t rotation = 0; // 0 none, 1 clockwise 90, 2 180, 3 counterclockwise 90
  // The world seed the piece belongs to. The writer derives each chest's
  // loot-table seed from this and the chest position (worldgen_loot.h).
  int64_t world_seed = 0;
  int32_t chunk_x = 0;
  int32_t chunk_z = 0;
  int32_t x = 0;
  int32_t y = 0;
  int32_t z = 0;
  int32_t min_x = 0;
  int32_t min_y = 0;
  int32_t min_z = 0;
  int32_t max_x = 0;
  int32_t max_y = 0;
  int32_t max_z = 0;
};

// `StructureTemplate.getBoundingBox(position, rotation, pivot, NONE)` for a
// shipwreck template, with the shipwreck pivot (4, 0, 15).
struct WgPieceBox {
  int32_t min_x = 0;
  int32_t min_y = 0;
  int32_t min_z = 0;
  int32_t max_x = 0;
  int32_t max_y = 0;
  int32_t max_z = 0;
};
WgPieceBox wg_piece_box(const WgPieceTemplate& templ, uint32_t rotation, int32_t x, int32_t y,
                        int32_t z);

// `BlockState.rotate(Rotation)` for the properties the shipwreck palettes use:
// `facing`, `axis`, and the four fence connection booleans. Every other
// property (`half`, `shape`, `open`, `hinge`, `type`, `mode`, `waterlogged`,
// `powered`) is rotation-invariant in vanilla's own block classes. The input
// and output are the canonical sorted `k=v,k=v` form.
std::string wg_piece_rotate_properties(std::string_view properties, uint32_t rotation);

// The generated template whose `name` matches, or nullptr.
const WgPieceTemplate* wg_piece_template_by_name(const char* name);

// `ShipwreckStructure.findGenerationPoint` + `isValidBiome` for one source
// chunk: the set's weighted member pick, `Rotation.getRandom` and
// `Util.getRandom` from a `WorldgenRandom.setLargeFeatureSeed(seed, x, z)`, the
// center column's height for the biome test, and the template box. `heights`
// answers the source chunk's surface heightmap. Returns an invalid start when
// the chunk is not this set's candidate, when the candidate fails its
// frequency/exclusion checks, or when neither member's biome set accepts the
// center's biome.
WgShipwreckStart wg_shipwreck_start(int64_t seed, int32_t chunk_x, int32_t chunk_z,
                                    WgClimateSampler& sampler, WgStructureHeights& heights);

// `SwampHutStructure.findGenerationPoint` + `isValidBiome` for one source
// chunk: the set's candidate gate, the piece direction from the context
// random's first `nextInt(4)` (HORIZONTAL = north, east, south, west), the
// chunk-centre column's `WORLD_SURFACE_WG` height for the biome test, the
// `ScatteredFeaturePiece` box at (chunkMinX, 64, chunkMinZ), and the
// `updateAverageGroundHeight` answer over the box's footprint in the source
// chunk (`MOTION_BLOCKING_NO_LEAVES`). `ground_y` is the y the writer uses; the
// box fields stay at the initial y=64, as the server's piece does before its
// first post-process.
struct WgSwampHutStart {
  bool valid = false;
  const WgStructure* structure = nullptr; // `minecraft:swamp_hut`
  uint8_t direction = 0;                  // 0 north, 1 east, 2 south, 3 west
  int32_t chunk_x = 0;
  int32_t chunk_z = 0;
  int32_t x = 0;
  int32_t y = 64;
  int32_t z = 0;
  int32_t min_x = 0;
  int32_t min_y = 0;
  int32_t min_z = 0;
  int32_t max_x = 0;
  int32_t max_y = 0;
  int32_t max_z = 0;
  int32_t ground_y = 0;
};

WgSwampHutStart wg_swamp_hut_start(int64_t seed, int32_t chunk_x, int32_t chunk_z,
                                   WgClimateSampler& sampler, WgStructureHeights& heights);

// `SwampHutPiece.postProcess`'s block half, clipped to `chunk`: the eight
// `generateBox` calls, the fences/air/pot/flower/crafting-table/cauldron
// placements, the four stair runs with their outer-corner shapes, and the four
// `fillColumnDown` oak-log columns. `start.ground_y` is the height
// `updateAverageGroundHeight` chose. The witch and cat spawns are not applied.
// Returns the number of cells whose state changed.
uint32_t wg_place_swamp_hut(Chunk& chunk, const WgSwampHutStart& start);

// `IglooPieces.addPieces`: one template piece per ladder segment, plus the
// laboratory bottom (only when the 50% draw succeeds) and the top. The writer
// applies them in vanilla's insertion order — bottom, ladders, top — because a
// later piece overwrites an earlier one where they overlap.
struct WgIglooPiece {
  const WgPieceTemplate* templ = nullptr;
  uint32_t rotation = 0;
  int32_t x = 0;
  int32_t y = 0;
  int32_t z = 0;
};

struct WgIglooStart {
  static constexpr uint32_t kMaxPieces = 12;
  bool valid = false;
  const WgStructure* structure = nullptr; // `minecraft:igloo`
  int64_t world_seed = 0;
  uint32_t rotation = 0;
  int32_t chunk_x = 0;
  int32_t chunk_z = 0;
  int32_t x = 0;
  int32_t y = 90; // `IglooPieces.GENERATION_HEIGHT`
  int32_t z = 0;
  uint32_t piece_count = 0;
  WgIglooPiece pieces[kMaxPieces];
};

WgIglooStart wg_igloo_start(int64_t seed, int32_t chunk_x, int32_t chunk_z,
                            WgClimateSampler& sampler, WgStructureHeights& heights);

// `IglooPieces.IglooPiece.postProcess` for every piece, clipped to `chunk`.
// Each piece's template position is moved by `entrance height - 90 - 1` from
// the WORLD_SURFACE_WG column at its own entrance, and the top piece puts a
// snow block over its trapdoor when the cell below is neither air nor a
// ladder. Returns the number of cells whose state changed.
uint32_t wg_place_igloo(Chunk& chunk, const WgIglooStart& start, WgStructureHeights& heights);

// `BuriedTreasureStructure`: one chest at the chunk's (9, 9) column, found by
// walking down from `OCEAN_FLOOR_WG` to the first column whose block below is
// sandstone, stone, andesite, granite or diorite.
struct WgBuriedTreasureStart {
  bool valid = false;
  const WgStructure* structure = nullptr; // `minecraft:buried_treasure`
  int64_t world_seed = 0;
  int32_t chunk_x = 0;
  int32_t chunk_z = 0;
  int32_t x = 0;
  int32_t z = 0;
};

WgBuriedTreasureStart wg_buried_treasure_start(int64_t seed, int32_t chunk_x, int32_t chunk_z,
                                               WgClimateSampler& sampler,
                                               WgStructureHeights& heights);

// `BuriedTreasurePieces.BuriedTreasurePiece.postProcess`: the downward scan,
// the eight surrounding cells' sand/stone fill, and the `chests/buried_treasure`
// chest at the found position. Returns the number of cells whose state changed
// (the chest block included).
uint32_t wg_place_buried_treasure(Chunk& chunk, const WgBuriedTreasureStart& start,
                                  WgStructureHeights& heights);

// What one applied chunk saw. `candidates` counts the source chunks of the
// four sets found in the scan window, `starts` the valid starts whose boxes
// intersect this chunk, `pieces` the starts that wrote at least one cell, and
// `blocks` the cells whose state changed. A box can intersect a chunk and still
// write nothing: the ship hull tapers, so a corner of the 28 x 9 box can be all
// margin.
struct WgStructureApplyStats {
  uint32_t candidates = 0;
  uint32_t starts = 0;
  uint32_t pieces = 0;
  uint32_t blocks = 0;
};

// `SinglePieceStructure`'s desert pyramid: a 21 x 21 hand-coded piece whose
// `updateHeightPositionToLowestGroundHeight` chooses the y. The four chests,
// the TNT cellar and the collapsed-roof sand are part of the piece writer.
struct WgDesertPyramidStart {
  bool valid = false;
  const WgStructure* structure = nullptr; // `minecraft:desert_pyramid`
  int64_t world_seed = 0;
  int32_t chunk_x = 0;
  int32_t chunk_z = 0;
  uint8_t direction = 0; // 0 north, 1 east, 2 south, 3 west
  int32_t x = 0;
  int32_t y = 64;
  int32_t z = 0;
  int32_t ground_y = 0;
  int32_t min_x = 0;
  int32_t min_y = 0;
  int32_t min_z = 0;
  int32_t max_x = 0;
  int32_t max_y = 0;
  int32_t max_z = 0;
};

WgDesertPyramidStart wg_desert_pyramid_start(int64_t seed, int32_t chunk_x, int32_t chunk_z,
                                               WgClimateSampler& sampler,
                                               WgStructureHeights& heights);

// `DesertPyramidPiece.postProcess` plus `DesertPyramidStructure.afterPlace`:
// the pyramid body, the TNT cellar, the four `chests/desert_pyramid` chests, and
// the suspicious-sand placement (with its archaeology loot).
uint32_t wg_place_desert_pyramid(Chunk& chunk, const WgDesertPyramidStart& start,
                                  WgStructureHeights& heights);

// `OceanRuinPieces.addPieces`: one warm/cold ruin, plus the cold biome's
// cracked/mossy layers and (large only) the cluster. Each piece carries its own
// integrity and the suspicious-block processor.
struct WgOceanRuinPiece {
  const WgPieceTemplate* templ = nullptr;
  uint32_t rotation = 0;
  int32_t x = 0;
  int32_t y = 90;
  int32_t z = 0;
  float integrity = 0.8f;
  uint8_t cold = 0;
  uint8_t large = 0;
};

struct WgOceanRuinStart {
  static constexpr uint32_t kMaxPieces = 12;
  bool valid = false;
  const WgStructure* structure = nullptr; // `minecraft:ocean_ruin_cold` / `_warm`
  int64_t world_seed = 0;
  int32_t chunk_x = 0;
  int32_t chunk_z = 0;
  uint8_t cold = 0;
  uint8_t large = 0;
  uint32_t piece_count = 0;
  WgOceanRuinPiece pieces[kMaxPieces];
};

WgOceanRuinStart wg_ocean_ruin_start(int64_t seed, int32_t chunk_x, int32_t chunk_z,
                                     WgClimateSampler& sampler, WgStructureHeights& heights);

// `OceanRuinPiece.postProcess`: snaps each piece to the ocean floor, applies the
// integrity rot and the capped suspicious-sand/gravel processor, and handles
// the `chest` and `drowned` data markers.
uint32_t wg_place_ocean_ruin(Chunk& chunk, const WgOceanRuinStart& start,
                              WgStructureHeights& heights);

// `RuinedPortalStructure.findGenerationPoint` + `RuinedPortalPiece`: the
// weighted setup, giant-portal draw, rotation/mirror, the suitable-y scan for
// the placement, and the netherrack/vines/leaves pass.
struct WgRuinedPortalStart {
  bool valid = false;
  const WgStructure* structure = nullptr; // one of `minecraft:ruined_portal*`
  int64_t world_seed = 0;
  int32_t chunk_x = 0;
  int32_t chunk_z = 0;
  const WgPieceTemplate* templ = nullptr;
  uint32_t rotation = 0;
  uint8_t mirror = 0; // 0 none, 1 front/back
  uint8_t placement = 0;
  uint8_t cold = 0;
  uint8_t air_pocket = 0;
  uint8_t overgrown = 0;
  uint8_t vines = 0;
  uint8_t blackstone = 0;
  float mossiness = 0.2f;
  int32_t x = 0;
  int32_t y = 0;
  int32_t z = 0;
  int32_t pivot_x = 0;
  int32_t pivot_z = 0;
  int32_t min_x = 0;
  int32_t min_y = 0;
  int32_t min_z = 0;
  int32_t max_x = 0;
  int32_t max_y = 0;
  int32_t max_z = 0;
};

WgRuinedPortalStart wg_ruined_portal_start(int64_t seed, int32_t chunk_x, int32_t chunk_z,
                                           WgClimateSampler& sampler,
                                           WgStructureHeights& heights);

uint32_t wg_place_ruined_portal(Chunk& chunk, const WgRuinedPortalStart& start,
                                 WgStructureHeights& heights);

// One piece of a jigsaw structure: the template, its placement, the pool
// element's processor list and whether the element is terrain-matching.
struct WgJigsawPiece {
  const WgPieceTemplate* templ = nullptr;
  uint32_t rotation = 0;
  int32_t x = 0;
  int32_t y = 0;
  int32_t z = 0;
  uint16_t processor_list = 0xFFFF;
  uint8_t terrain_matching = 0;
};

struct WgVillageStart {
  static constexpr uint32_t kMaxPieces = 768;
  bool valid = false;
  const WgStructure* structure = nullptr; // one of the five `minecraft:village_*`
  int64_t world_seed = 0;
  int32_t chunk_x = 0;
  int32_t chunk_z = 0;
  uint32_t rotation = 0;
  uint32_t piece_count = 0;
  WgJigsawPiece pieces[kMaxPieces];
};

// `JigsawStructure.findGenerationPoint` for a village: starts at the chunk
// corner with `start_height` 0, projects the centre piece to
// `WORLD_SURFACE_WG`, then runs `JigsawPlacement` with `size` 6 and
// `use_expansion_hack`.
WgVillageStart wg_village_start(int64_t seed, int32_t chunk_x, int32_t chunk_z,
                                WgClimateSampler& sampler, WgStructureHeights& heights);

// `PoolElementStructurePiece.postProcess` for every assembled village piece,
// clipped to `chunk`: the final jigsaw replacement, the rule processors, the
// terrain-matching gravity processor and the structure block ignore.
uint32_t wg_place_village(Chunk& chunk, const WgVillageStart& start,
                           WgStructureHeights& heights);

// Applies every structure start whose box intersects `chunk` (x, z), using the
// generator's surface heights. Reads and writes only `chunk`'s own cells;
// deterministic for a given generator seed and chunk. Called by
// `fill_generated_decorated_chunk` after the feature stage.
WgStructureApplyStats apply_generated_structures(const WgOverworldGenerator& generator,
                                                 Chunk& chunk);

} // namespace mc::world
