// SPDX-License-Identifier: GPL-3.0-or-later
//
// The noise stage of the overworld: `NoiseChunk` plus the two `BlockStateFiller`
// rules behind it (`Aquifer` and `OreVeinifier`), and the fill loop
// `NoiseBasedChunkGenerator.doFill` drives them with.
//
// This is the point where "as vanilla as possible" becomes checkable. The
// reference dump contains, for seed 42, the full 16 x 16 x 384 cell grid of two
// chunks as one byte per cell plus a state-code map — and the bytes are the
// whole noise stage: the default block, the default fluid, the lava floor, the
// aquifer's own fluid picks and the two ore-vein states. Nothing in this file
// makes a terrain decision of its own; it only reproduces the ones above it.
//
// The one deliberate simplification is the aquifer's `preliminarySurfaceLevel`
// memo (a `Long2IntOpenHashMap` in vanilla). Every input to it is pure, so the
// memo is a performance detail and not a semantic one, and the port computes
// the value straight through.
#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "world/worldgen_biome.h"
#include "world/worldgen_density.h"
#include "world/worldgen_random.h"
#include "world/worldgen_state.h"
#include "world/worldgen_table.h"

namespace mc::world {

// The block states the overworld noise stage can produce, in the order the
// reference dump codes them (`noise_meta.tsv`).
enum class WgNoiseBlock : uint8_t {
  kAir = 0,
  kStone = 1,
  kWater = 2,
  kLava = 3,
  kGranite = 4,
  kCopperOre = 5,
  kRawCopperBlock = 6,
  kTuff = 7,
  kDeepslateIronOre = 8,
  kRawIronBlock = 9,
};

// `Aquifer.FluidStatus`: a fluid level and the fluid above it.
struct WgFluidStatus {
  int32_t fluid_level = 0;
  WgNoiseBlock fluid_type = WgNoiseBlock::kAir;

  // `FluidStatus.at(blockY)`.
  WgNoiseBlock at(int32_t block_y) const {
    return block_y < fluid_level ? fluid_type : WgNoiseBlock::kAir;
  }
  bool operator==(const WgFluidStatus& other) const {
    return fluid_level == other.fluid_level && fluid_type == other.fluid_type;
  }
  bool operator!=(const WgFluidStatus& other) const {
    return !(*this == other);
  }
};

// `Aquifer.NoiseBasedAquifer`: the per-chunk fluid picker. It samples a lattice
// of aquifer centers (one random block inside each 16 x 12 x 16 cell), keeps
// the four nearest, and uses their pressure difference against the local
// density to decide whether the point is fluid, rock, or solid.
class WgAquifer {
public:
  WgAquifer(const WgRandomState& state, WgDensityGraph& graph, int32_t chunk_min_block_x,
            int32_t chunk_min_block_z, int32_t min_block_y, int32_t y_block_size,
            int32_t barrier_node, int32_t fluid_level_floodedness_node,
            int32_t fluid_level_spread_node, int32_t lava_node, int32_t erosion_node,
            int32_t depth_node, int32_t preliminary_surface_node);

  // `computeSubstance(context, density)`: the rule applies (an air/water/lava
  // cell) or it does not; see `worldgen_density.h` for what the caller does
  // with each answer.
  std::optional<WgNoiseBlock> compute_substance(int32_t x, int32_t y, int32_t z, double density);
  bool should_schedule_fluid_update() const {
    return should_schedule_fluid_update_;
  }

  // `NoiseChunk.preliminarySurfaceLevel`, the quantized read the aquifer does
  // its own surface sampling with.
  int32_t preliminary_surface_level(int32_t sample_x, int32_t sample_z);
  int32_t max_preliminary_surface_level(int32_t min_block_x, int32_t min_block_z,
                                        int32_t max_block_x, int32_t max_block_z);

private:
  int32_t index_of(int32_t grid_x, int32_t grid_y, int32_t grid_z) const;
  WgFluidStatus get_aquifer_status(int32_t index);
  WgFluidStatus compute_fluid(int32_t x, int32_t y, int32_t z);
  WgFluidStatus global_fluid(int32_t x, int32_t y, int32_t z) const;
  int32_t adjust_surface_level(int32_t preliminary_surface_level) const {
    return preliminary_surface_level + 8;
  }
  int32_t compute_surface_level(int32_t x, int32_t y, int32_t z, const WgFluidStatus& global,
                                int32_t lowest_preliminary_surface,
                                bool surface_at_center_under_global_fluid_level);
  int32_t compute_randomized_fluid_surface_level(int32_t x, int32_t y, int32_t z,
                                                 int32_t lowest_preliminary_surface);
  WgNoiseBlock compute_fluid_type(int32_t x, int32_t y, int32_t z, const WgFluidStatus& global,
                                  int32_t fluid_surface_level);
  double calculate_pressure(int32_t x, int32_t y, int32_t z, double& barrier_noise_value,
                            const WgFluidStatus& first, const WgFluidStatus& second);

  const WgPositionalFactory& random_;
  WgDensityGraph& graph_;
  int32_t barrier_node_ = 0;
  int32_t floodedness_node_ = 0;
  int32_t spread_node_ = 0;
  int32_t lava_node_ = 0;
  int32_t erosion_node_ = 0;
  int32_t depth_node_ = 0;
  int32_t preliminary_surface_node_ = 0;

  int32_t min_grid_x_ = 0;
  int32_t min_grid_y_ = 0;
  int32_t min_grid_z_ = 0;
  int32_t grid_size_x_ = 0;
  int32_t grid_size_z_ = 0;
  int32_t skip_sampling_above_y_ = 0;
  bool should_schedule_fluid_update_ = false;
  std::vector<WgFluidStatus> aquifer_cache_;
  std::vector<uint8_t> aquifer_cache_present_;
  std::vector<int64_t> aquifer_location_cache_;
};

// `OreVeinifier`: copper veins above y 0 and iron veins below y -8, each a
// `vein_toggle` sign test, an edge roundoff, a ridged-noise check and three
// draws from the ore positional random.
class WgOreVeinifier {
public:
  WgOreVeinifier(WgDensityGraph& graph, int32_t vein_toggle_node, int32_t vein_ridged_node,
                 int32_t vein_gap_node, WgPositionalFactory ore_random);

  std::optional<WgNoiseBlock> compute(int32_t x, int32_t y, int32_t z);

private:
  WgDensityGraph& graph_;
  int32_t vein_toggle_node_ = 0;
  int32_t vein_ridged_node_ = 0;
  int32_t vein_gap_node_ = 0;
  WgPositionalFactory ore_random_;
};

// One `NoiseChunk`. `cell_count_xz` is 16 / cellWidth for a whole chunk, or 1
// for the single-cell shape `getInterpolatedNoiseValue` uses.
class WgNoiseChunk {
public:
  WgNoiseChunk(const WgRandomState& state, int32_t cell_count_xz, int32_t chunk_min_block_x,
               int32_t chunk_min_block_z);

  // `NoiseBasedChunkGenerator.doFill`'s block loop, writing `WgNoiseBlock` codes
  // into the fixture's layout: `blocks[(x*16 + z) * kWgHeight + (y - kWgMinY)]`.
  void fill_chunk(uint8_t* blocks);

  // The density the cursor sits on (`getInterpolatedDensity`).
  double interpolated_density() {
    return graph_.interpolated_density();
  }

  // `NoiseChunk.preliminarySurfaceLevel` — the surface stage's read of the
  // same aquifer memo the noise fill samples.
  int32_t preliminary_surface_level(int32_t sample_x, int32_t sample_z) {
    return aquifer_.preliminary_surface_level(sample_x, sample_z);
  }

  WgDensityGraph& graph() {
    return graph_;
  }
  const WgChunkCursor& cursor() const {
    return cursor_;
  }

private:
  WgChunkCursor cursor_;
  WgDensityGraph graph_;
  WgAquifer aquifer_;
  WgOreVeinifier ore_veins_;
};

// The overworld generator, as far as the noise stage goes: a seed, and then
// either a filled chunk or a single density read.
class WgOverworldGenerator {
public:
  explicit WgOverworldGenerator(int64_t seed) : seed_(seed), state_(seed) {}

  const WgRandomState& state() const {
    return state_;
  }
  int64_t seed() const {
    return seed_;
  }

  void fill_noise_chunk(int32_t chunk_x, int32_t chunk_z, uint8_t* blocks) const {
    WgNoiseChunk chunk(state_, 16 / kWgCellWidth, chunk_x * 16, chunk_z * 16);
    chunk.fill_chunk(blocks);
  }

  // `NoiseBasedChunkGenerator.getInterpolatedNoiseValue` — the value the chunk
  // fill would use at this block, NaN outside the dimension's height.
  double interpolated_density(int32_t block_x, int32_t block_y, int32_t block_z) const;

  // One router entry at one point, evaluated the way `RandomState.router()`
  // hands it out: no chunk, no interpolation wrappers, just the algebra.
  double router_value(WgRouterField field, int32_t x, int32_t y, int32_t z) const;

  // The same read for any table node, which is how the named density functions
  // (`kWgNamed`) are pinned one subtree at a time.
  double node_value(uint32_t table_node, int32_t x, int32_t y, int32_t z) const;

  // `Climate.Sampler.sample(quartX, quartY, quartZ)`: the six climate router
  // entries at the cell's block origin (`QuartPos.toBlock`), each narrowed to
  // float and quantized, read through the chunk-local caches
  // `NoiseChunk.cachedClimateSampler` wraps them with.
  WgClimateTarget climate_target_at_quart(int32_t quart_x, int32_t quart_y, int32_t quart_z) const;

  // `MultiNoiseBiomeSource.getNoiseBiome` at one quart cell.
  const char* biome_at_quart(int32_t quart_x, int32_t quart_y, int32_t quart_z) const;

  // `ChunkAccess.fillBiomesFromNoise` for one chunk: `kWgHeight / 16` sections
  // x 4 x 4 x 4 biome cells, in vanilla's own query order (sections bottom-up;
  // within a section x, then y, then z), written in the chunk model's cell
  // order (`(y * 4 + z) * 4 + x` per section — world/chunk.h's
  // `kBiomeCellsPerSection`) so the bridge can copy each section wholesale.
  // `out` holds `(kWgHeight / 16) * 64` names; one bare graph serves them all.
  void fill_biome_chunk(int32_t chunk_x, int32_t chunk_z, const char** out) const;

  // `NoiseBasedChunkGenerator.buildSurface` for one chunk: the noise stage is
  // filled into `out` first, then the surface stage rewrites it in place. The
  // codes are `world/worldgen_surface.h`'s `WgSurfaceBlock` (the first ten are
  // the noise stage's own). Deterministic, and slow enough to be worth a
  // single pass per chunk rather than per column.
  void fill_surface_chunk(int32_t chunk_x, int32_t chunk_z, uint8_t* out) const;

private:
  int64_t seed_ = 0;
  WgRandomState state_;
};

} // namespace mc::world
