// SPDX-License-Identifier: GPL-3.0-or-later
//
// The feature stage behind `world/worldgen_feature.h`. The placement pipeline
// follows `PlacementModifier.getPositions`, the ore application follows
// `OreFeature.doPlace`, and everything the registry carries but this file does
// not apply is counted in `WgDecorationStats`.
#include "world/worldgen_feature.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include "world/worldgen_chunk.h"
#include "world/worldgen_feature_table.h"
#include "world/worldgen_random.h"
#include "world/worldgen_state.h"
#include "world/worldgen_table.h"

namespace mc::world {

namespace {

constexpr int kMinY = kWgMinY;
constexpr int kHeight = kWgHeight;
constexpr int kSteps = 11; // GenerationStep.Decoration values 0..10
constexpr size_t kMaxPositions = 4096;
constexpr double kPi = 3.14159265358979323846;

struct Pos {
  int x = 0;
  int y = 0;
  int z = 0;
};

bool str_less(const char* a, const char* b) {
  return std::strcmp(a, b) < 0;
}

template <typename Row> const Row* find_row(const Row* rows, size_t count, const char* name) {
  const Row* end = rows + count;
  const Row* it = std::lower_bound(
      rows, end, name, [](const Row& row, const char* key) { return str_less(row.name, key); });
  if (it == end || std::strcmp(it->name, name) != 0)
    return nullptr;
  return it;
}

const WgBiomeFeatures* find_biome(const char* name) {
  const WgBiomeFeatures* end = kWgBiomeFeatures + std::size(kWgBiomeFeatures);
  const WgBiomeFeatures* it = std::lower_bound(
      kWgBiomeFeatures, end, name,
      [](const WgBiomeFeatures& row, const char* key) { return str_less(row.biome, key); });
  if (it == end || std::strcmp(it->biome, name) != 0)
    return nullptr;
  return it;
}

// `Mth.randomBetweenInclusive(random, min, max)`.
int random_between_inclusive(WgRandom& rng, int min, int max) {
  if (min >= max)
    return min;
  return min + rng.next_int(max - min + 1);
}

// `VerticalAnchor.resolveY` for the overworld's -64 / 384 generation context.
int resolve_anchor(int kind, int value) {
  switch (kind) {
  case 1:
    return kMinY + value; // above_bottom
  case 2:
    return kMinY + kHeight - 1 - value; // below_top
  default:
    return value; // absolute
  }
}

int sample_height(WgRandom& rng, const WgPlacement& m) {
  const int code = m.i0;
  if (code == 0) // constant
    return resolve_anchor(m.i1, m.i2);
  const int min = resolve_anchor(m.i1, m.i2);
  const int max = resolve_anchor(m.i3, m.i4);
  if (code == 2) { // trapezoid
    if (min > max)
      return min;
    const int range = max - min;
    const int plateau = m.i5;
    if (plateau >= range)
      return random_between_inclusive(rng, min, max);
    const int plateau_start = (range - plateau) / 2;
    const int plateau_end = range - plateau_start;
    return min + random_between_inclusive(rng, 0, plateau_end) +
           random_between_inclusive(rng, 0, plateau_start);
  }
  return random_between_inclusive(rng, min, max); // uniform
}

bool is_air_name(std::string_view name) {
  return name == "minecraft:air" || name == "minecraft:cave_air" || name == "minecraft:void_air";
}

bool in_chunk(const Chunk& chunk, int wx, int wz) {
  const int lx = wx - chunk.x * 16;
  const int lz = wz - chunk.z * 16;
  return lx >= 0 && lx < 16 && lz >= 0 && lz < 16;
}

// The state at a world position; synthetic air outside the column.
BlockStateKey block_at(const Chunk& chunk, int wx, int wy, int wz) {
  const int lx = wx - chunk.x * 16;
  const int lz = wz - chunk.z * 16;
  if (lx < 0 || lx >= 16 || lz < 0 || lz >= 16 || wy < kMinY || wy >= kMinY + kHeight)
    return BlockStateKey{"minecraft:air", ""};
  return chunk.block_state_at(lx, wy, lz);
}

// The biome name at a world position, from the chunk's own 4x4x4 containers.
const char* biome_at(const Chunk& chunk, int wx, int wy, int wz) {
  const int lx = wx - chunk.x * 16;
  const int lz = wz - chunk.z * 16;
  if (lx < 0 || lx >= 16 || lz < 0 || lz >= 16 || wy < kMinY || wy >= kMinY + kHeight)
    return nullptr;
  const int sec = (wy - kMinY) / 16;
  if (sec < 0 || sec >= static_cast<int>(chunk.sections.size()))
    return nullptr;
  const Section& s = chunk.sections[static_cast<size_t>(sec)];
  const int ly = (wy - (chunk.min_section_y + sec) * 16) / 4;
  const int cell = ((ly * 4 + (lz / 4)) * 4) + (lx / 4);
  if (!s.has_biomes || cell < 0 || cell >= kBiomeCellsPerSection ||
      s.biome_cells.size() != static_cast<size_t>(kBiomeCellsPerSection))
    return nullptr;
  const int32_t pal = s.biome_cells[static_cast<size_t>(cell)];
  if (pal < 0 || static_cast<size_t>(pal) >= s.biome_palette.size())
    return nullptr;
  return s.biome_palette[static_cast<size_t>(pal)].c_str();
}

// `BiomeFilter`'s question: does the biome at this position list `placed`?
bool biome_lists(const Chunk& chunk, int wx, int wy, int wz, const char* placed) {
  const char* biome = biome_at(chunk, wx, wy, wz);
  if (biome == nullptr)
    return false;
  const WgBiomeFeatures* row = find_biome(biome);
  if (row == nullptr)
    return false;
  for (uint32_t i = 0; i < row->count; ++i) {
    const WgBiomeFeatureEntry& entry = kWgBiomeFeatureEntries[row->offset + i];
    if (std::strcmp(entry.placed_feature, placed) == 0)
      return true;
  }
  return false;
}

bool predicate_matches(const WgOreTarget& target, std::string_view block_name) {
  if (target.predicate == WgPredicateKind::kAlways)
    return true;
  // `kBlocks` carries a `|`-joined name list (the generator resolves tags, so
  // this is a name membership test).
  const std::string_view ref(target.ref);
  size_t start = 0;
  while (start <= ref.size()) {
    const size_t bar = ref.find('|', start);
    const std::string_view piece =
        ref.substr(start, bar == std::string_view::npos ? std::string_view::npos : bar - start);
    if (piece == block_name)
      return true;
    if (bar == std::string_view::npos)
      break;
    start = bar + 1;
  }
  return false;
}

bool is_adjacent_to_air(const Chunk& chunk, int wx, int wy, int wz) {
  const int dx[6] = {1, -1, 0, 0, 0, 0};
  const int dy[6] = {0, 0, 1, -1, 0, 0};
  const int dz[6] = {0, 0, 0, 0, 1, -1};
  for (int i = 0; i < 6; ++i) {
    const int nx = wx + dx[i];
    const int ny = wy + dy[i];
    const int nz = wz + dz[i];
    // A neighbour outside the chunk is unknown; treat it as not-air so a
    // discard chance never fires on an unreadable cell.
    if (!in_chunk(chunk, nx, nz))
      continue;
    if (is_air_name(block_at(chunk, nx, ny, nz).name))
      return true;
  }
  return false;
}

bool should_skip_air_check(WgRandom& rng, float discard) {
  if (discard <= 0.0f)
    return true;
  if (discard >= 1.0f)
    return false;
  return rng.next_float() >= discard;
}

// `OreFeature.canPlaceOre` + the target pick, in vanilla's order.
const WgOreTarget* choose_ore_target(const Chunk& chunk, const WgOreConfig& cfg,
                                     const WgOreTarget* targets, WgRandom& rng, int x, int y,
                                     int z) {
  const BlockStateKey here = block_at(chunk, x, y, z);
  for (uint32_t i = 0; i < cfg.target_count; ++i) {
    const WgOreTarget& target = targets[cfg.target_offset + i];
    if (!predicate_matches(target, here.name))
      continue;
    if (!should_skip_air_check(rng, cfg.discard_on_air) && is_adjacent_to_air(chunk, x, y, z))
      continue;
    return &target;
  }
  return nullptr;
}

// `OreFeature.doPlace`, with the level replaced by the chunk and the worldgen
// context by the overworld's -64/384 bounds. Returns the number of blocks set.
uint32_t place_ore(Chunk& chunk, const WgOreConfig& cfg, const WgOreTarget* targets, WgRandom& rng,
                   int ox, int oy, int oz) {
  const int size = static_cast<int>(cfg.size);
  if (size <= 0)
    return 0;
  const float dir = rng.next_float() * static_cast<float>(kPi);
  const float spread = static_cast<float>(size) / 8.0f;
  const int max_radius =
      static_cast<int>(std::ceil((static_cast<float>(size) / 16.0f * 2.0f + 1.0f) / 2.0f));
  const double x0 = ox + std::sin(dir) * static_cast<double>(spread);
  const double x1 = ox - std::sin(dir) * static_cast<double>(spread);
  const double z0 = oz + std::cos(dir) * static_cast<double>(spread);
  const double z1 = oz - std::cos(dir) * static_cast<double>(spread);
  const double y0 = oy + rng.next_int(3) - 2;
  const double y1 = oy + rng.next_int(3) - 2;
  const int x_start = ox - static_cast<int>(std::ceil(spread)) - max_radius;
  const int y_start = oy - 2 - max_radius;
  const int z_start = oz - static_cast<int>(std::ceil(spread)) - max_radius;
  const int size_xz = 2 * (static_cast<int>(std::ceil(spread)) + max_radius);
  const int size_y = 2 * (2 + max_radius);
  if (size_xz <= 0 || size_y <= 0)
    return 0;

  std::vector<double> data(static_cast<size_t>(size) * 4);
  for (int i = 0; i < size; ++i) {
    const double step = static_cast<double>(i) / static_cast<double>(size);
    const double xx = x0 + step * (x1 - x0);
    const double yy = y0 + step * (y1 - y0);
    const double zz = z0 + step * (z1 - z0);
    const double ss = rng.next_double() * static_cast<double>(size) / 16.0;
    const double r = ((std::sin(kPi * step) + 1.0) * ss + 1.0) / 2.0;
    data[static_cast<size_t>(i) * 4 + 0] = xx;
    data[static_cast<size_t>(i) * 4 + 1] = yy;
    data[static_cast<size_t>(i) * 4 + 2] = zz;
    data[static_cast<size_t>(i) * 4 + 3] = r;
  }
  for (int i1 = 0; i1 < size - 1; ++i1) {
    if (data[static_cast<size_t>(i1) * 4 + 3] <= 0.0)
      continue;
    for (int i2 = i1 + 1; i2 < size; ++i2) {
      const double dr =
          data[static_cast<size_t>(i1) * 4 + 3] - data[static_cast<size_t>(i2) * 4 + 3];
      const double dx =
          data[static_cast<size_t>(i1) * 4 + 0] - data[static_cast<size_t>(i2) * 4 + 0];
      const double dy =
          data[static_cast<size_t>(i1) * 4 + 1] - data[static_cast<size_t>(i2) * 4 + 1];
      const double dz =
          data[static_cast<size_t>(i1) * 4 + 2] - data[static_cast<size_t>(i2) * 4 + 2];
      if (data[static_cast<size_t>(i2) * 4 + 3] <= 0.0 || !(dr * dr > dx * dx + dy * dy + dz * dz))
        continue;
      if (dr > 0.0) {
        data[static_cast<size_t>(i2) * 4 + 3] = -1.0;
      } else {
        data[static_cast<size_t>(i1) * 4 + 3] = -1.0;
      }
    }
  }

  const size_t tested_size =
      static_cast<size_t>(size_xz) * static_cast<size_t>(size_y) * static_cast<size_t>(size_xz);
  std::vector<uint8_t> tested(tested_size, 0);
  uint32_t placed = 0;
  for (int i = 0; i < size; ++i) {
    const double r = data[static_cast<size_t>(i) * 4 + 3];
    if (r < 0.0)
      continue;
    const double xx = data[static_cast<size_t>(i) * 4 + 0];
    const double yy = data[static_cast<size_t>(i) * 4 + 1];
    const double zz = data[static_cast<size_t>(i) * 4 + 2];
    const int x_min = std::max(static_cast<int>(std::floor(xx - r)), x_start);
    const int y_min = std::max(static_cast<int>(std::floor(yy - r)), y_start);
    const int z_min = std::max(static_cast<int>(std::floor(zz - r)), z_start);
    const int x_max = std::max(static_cast<int>(std::floor(xx + r)), x_min);
    const int y_max = std::max(static_cast<int>(std::floor(yy + r)), y_min);
    const int z_max = std::max(static_cast<int>(std::floor(zz + r)), z_min);
    for (int x = x_min; x <= x_max; ++x) {
      const double xd = (static_cast<double>(x) + 0.5 - xx) / r;
      if (!(xd * xd < 1.0))
        continue;
      for (int y = y_min; y <= y_max; ++y) {
        const double yd = (static_cast<double>(y) + 0.5 - yy) / r;
        if (!(xd * xd + yd * yd < 1.0))
          continue;
        for (int z = z_min; z <= z_max; ++z) {
          const double zd = (static_cast<double>(z) + 0.5 - zz) / r;
          if (!(xd * xd + yd * yd + zd * zd < 1.0))
            continue;
          if (y < kMinY || y >= kMinY + kHeight)
            continue;
          const int idx =
              (x - x_start) + (y - y_start) * size_xz + (z - z_start) * size_xz * size_y;
          if (idx < 0 || static_cast<size_t>(idx) >= tested_size ||
              tested[static_cast<size_t>(idx)])
            continue;
          tested[static_cast<size_t>(idx)] = 1;
          if (!in_chunk(chunk, x, z))
            continue;
          const WgOreTarget* chosen = choose_ore_target(chunk, cfg, targets, rng, x, y, z);
          if (chosen == nullptr)
            continue;
          const int lx = x - chunk.x * 16;
          const int lz = z - chunk.z * 16;
          if (chunk.set_block_state(lx, y, lz,
                                    BlockStateKey{std::string(chosen->state.name),
                                                  std::string(chosen->state.properties)}))
            ++placed;
          break; // vanilla's `continue block11`: next z
        }
      }
    }
  }
  return placed;
}

// Runs the placement modifiers over the chunk corner. Returns false when a
// modifier is not one this stage applies.
bool run_placement(Chunk& chunk, const WgPlacedFeature& placed, WgRandom& rng,
                   std::vector<Pos>& out) {
  std::vector<Pos> positions;
  positions.push_back(Pos{chunk.x * 16, 0, chunk.z * 16});
  for (uint32_t i = 0; i < placed.placement_count; ++i) {
    const WgPlacement& m = kWgPlacements[placed.placement_offset + i];
    std::vector<Pos> next;
    switch (m.kind) {
    case WgPlacementKind::kCount: {
      for (const Pos& p : positions) {
        const int n = random_between_inclusive(rng, m.i0, m.i1);
        for (int k = 0; k < n && next.size() < kMaxPositions; ++k)
          next.push_back(p);
      }
      break;
    }
    case WgPlacementKind::kRarityFilter: {
      const float chance = m.i0 > 0 ? 1.0f / static_cast<float>(m.i0) : 0.0f;
      for (const Pos& p : positions)
        if (rng.next_float() < chance)
          next.push_back(p);
      break;
    }
    case WgPlacementKind::kInSquare: {
      for (const Pos& p : positions)
        next.push_back(Pos{p.x + rng.next_int(16), p.y, p.z + rng.next_int(16)});
      break;
    }
    case WgPlacementKind::kHeightRange: {
      for (const Pos& p : positions) {
        Pos q = p;
        q.y = sample_height(rng, m);
        next.push_back(q);
      }
      break;
    }
    case WgPlacementKind::kHeightmap: {
      for (const Pos& p : positions) {
        Pos q = p;
        if (in_chunk(chunk, p.x, p.z))
          q.y = chunk.height_at(HeightmapType::MotionBlocking, p.x - chunk.x * 16,
                                p.z - chunk.z * 16);
        next.push_back(q);
      }
      break;
    }
    case WgPlacementKind::kRandomOffset: {
      const int xo = m.i0;
      const int yo = m.i1;
      for (const Pos& p : positions) {
        Pos q = p;
        if (xo > 0)
          q.x += rng.next_int(2 * xo + 1) - xo;
        if (yo > 0)
          q.y += rng.next_int(2 * yo + 1) - yo;
        next.push_back(q);
      }
      break;
    }
    case WgPlacementKind::kBiome: {
      for (const Pos& p : positions)
        if (biome_lists(chunk, p.x, p.y, p.z, placed.name))
          next.push_back(p);
      break;
    }
    default:
      return false; // a modifier this stage does not apply
    }
    positions.swap(next);
    if (positions.empty())
      break;
  }
  out = std::move(positions);
  return true;
}

} // namespace

void decorate_generated_chunk(const WgOverworldGenerator& generator, Chunk& chunk,
                              WgDecorationStats* stats) {
  // The placed features the chunk's biomes list, per decoration step, in step
  // order with duplicates removed (vanilla's `featuresPerStep`).
  std::vector<const char*> per_step[kSteps];
  auto add_to_step = [&](uint32_t step, const char* name) {
    if (step >= kSteps)
      return;
    std::vector<const char*>& list = per_step[step];
    for (const char* existing : list)
      if (std::strcmp(existing, name) == 0)
        return;
    list.push_back(name);
  };
  for (const Section& s : chunk.sections) {
    if (!s.has_biomes)
      continue;
    for (const std::string& biome : s.biome_palette) {
      const WgBiomeFeatures* row = find_biome(biome.c_str());
      if (row == nullptr)
        continue;
      for (uint32_t i = 0; i < row->count; ++i) {
        const WgBiomeFeatureEntry& entry = kWgBiomeFeatureEntries[row->offset + i];
        add_to_step(entry.step, entry.placed_feature);
      }
    }
  }

  for (uint32_t step = 0; step < kSteps; ++step) {
    if (stats != nullptr)
      stats->steps = step + 1;
    for (const char* placed_name : per_step[step]) {
      const WgPlacedFeature* placed =
          find_row(kWgPlacedFeatures, std::size(kWgPlacedFeatures), placed_name);
      if (placed == nullptr)
        continue;
      const WgConfiguredFeature* configured =
          find_row(kWgConfiguredFeatures, std::size(kWgConfiguredFeatures), placed->feature);
      if (configured == nullptr)
        continue;
      if (stats != nullptr)
        ++stats->considered;
      if (configured->kind != WgFeatureKind::kOre) {
        if (stats != nullptr)
          ++stats->skipped_kind;
        continue;
      }
      if (configured->config == UINT32_MAX) {
        if (stats != nullptr)
          ++stats->skipped_kind;
        continue;
      }
      // A per-feature, per-step, per-chunk stream. Not vanilla's sequence (the
      // header names that), but deterministic and independent per feature.
      WgRandom rng = generator.state()
                         .named_random(placed->name)
                         .at(chunk.x, static_cast<int32_t>(step), chunk.z);
      std::vector<Pos> positions;
      if (!run_placement(chunk, *placed, rng, positions)) {
        if (stats != nullptr)
          ++stats->skipped_modifier;
        continue;
      }
      if (stats != nullptr)
        stats->applied += 1;
      const WgOreConfig& ore = kWgOreConfigs[configured->config];
      for (const Pos& p : positions) {
        if (!in_chunk(chunk, p.x, p.z)) {
          if (stats != nullptr)
            ++stats->out_of_chunk;
          continue;
        }
        if (stats != nullptr)
          ++stats->positions;
        const uint32_t placed_blocks = place_ore(chunk, ore, kWgOreTargets, rng, p.x, p.y, p.z);
        if (stats != nullptr)
          stats->blocks_placed += placed_blocks;
      }
    }
  }
}

} // namespace mc::world
