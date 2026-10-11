// SPDX-License-Identifier: GPL-3.0-or-later
//
// Phase 4 milestone K's feature stage: the registries the generator now carries
// (configured/placed features, carvers, structures, structure sets) and the
// decoration pass that applies the ore kind.
//
// The registry checks pin the *carry*: every pack id is in the generated table,
// every placed feature names a configured one, every biome decoration entry
// names a placed feature, and the counts cannot silently shrink.
//
// The decoration checks pin the *stage*: filling chunk (0,0) at seed 42 and
// decorating it changes only cells whose new state the ore registry names,
// records the carried-but-unapplied kinds instead of dropping them, and is
// deterministic (a second fill+decorate is byte-identical). It is *not*
// compared to a vanilla dump — the random sequence is this port's own, which
// the header names.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "world/chunk.h"
#include "world/generated_chunk.h"
#include "world/living_entity_table.h"
#include "world/worldgen_carver_table.h"
#include "world/worldgen_chunk.h"
#include "world/worldgen_feature.h"
#include "world/worldgen_feature_table.h"
#include "world/worldgen_structure_table.h"

using namespace mc::world;

static int failures = 0;
static int checks = 0;

#define CHECK(cond)                                                                                \
  do {                                                                                             \
    ++checks;                                                                                      \
    if (!(cond)) {                                                                                 \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                         \
      ++failures;                                                                                  \
    }                                                                                              \
  } while (0)

#define CHECK_EQ(a, b)                                                                             \
  do {                                                                                             \
    ++checks;                                                                                      \
    const long long va = static_cast<long long>(a), vb = static_cast<long long>(b);                \
    if (va != vb) {                                                                                \
      std::fprintf(stderr, "FAIL %s:%d: %s == %lld, want %lld\n", __FILE__, __LINE__, #a, va, vb); \
      ++failures;                                                                                  \
    }                                                                                              \
  } while (0)

namespace {

template <typename Row> bool sorted_by_name(const Row* rows, size_t count) {
  for (size_t i = 1; i < count; ++i)
    if (std::strcmp(rows[i - 1].name, rows[i].name) >= 0)
      return false;
  return true;
}

template <typename Row> const Row* find_by_name(const Row* rows, size_t count, const char* name) {
  const Row* end = rows + count;
  const Row* it = std::lower_bound(rows, end, name, [](const Row& row, const char* key) {
    return std::strcmp(row.name, key) < 0;
  });
  if (it == end || std::strcmp(it->name, name) != 0)
    return nullptr;
  return it;
}

std::string cell_name(const Chunk& chunk, size_t section, int cell) {
  if (section >= chunk.sections.size())
    return "minecraft:air";
  const Section& s = chunk.sections[section];
  if (!s.has_blocks || s.block_cells.size() != static_cast<size_t>(kBlockCellsPerSection))
    return "minecraft:air";
  const int32_t p = s.block_cells[static_cast<size_t>(cell)];
  if (p < 0 || static_cast<size_t>(p) >= s.block_palette.size())
    return "minecraft:air";
  return s.block_palette[static_cast<size_t>(p)].name;
}

} // namespace

int main() {
  // ---- the carried registries -------------------------------------------
  CHECK_EQ(std::size(kWgConfiguredFeatures), 226);
  CHECK_EQ(std::size(kWgPlacedFeatures), 262);
  CHECK_EQ(std::size(kWgCarvers), 4);
  CHECK_EQ(std::size(kWgStructures), 34);
  CHECK_EQ(std::size(kWgStructureSets), 20);
  CHECK_EQ(std::size(kLivingEntityTypes), 93);
  CHECK(sorted_by_name(kWgConfiguredFeatures, std::size(kWgConfiguredFeatures)));
  CHECK(sorted_by_name(kWgPlacedFeatures, std::size(kWgPlacedFeatures)));
  CHECK(sorted_by_name(kWgStructures, std::size(kWgStructures)));

  // Every placed feature names a configured one.
  size_t bad_placed = 0;
  for (const WgPlacedFeature& placed : kWgPlacedFeatures)
    if (find_by_name(kWgConfiguredFeatures, std::size(kWgConfiguredFeatures), placed.feature) ==
        nullptr)
      ++bad_placed;
  CHECK_EQ(bad_placed, 0);

  // Every biome decoration entry names a placed feature.
  size_t bad_entry = 0;
  for (const WgBiomeFeatureEntry& entry : kWgBiomeFeatureEntries)
    if (find_by_name(kWgPlacedFeatures, std::size(kWgPlacedFeatures), entry.placed_feature) ==
        nullptr)
      ++bad_entry;
  CHECK_EQ(bad_entry, 0);

  // Every structure set entry names a structure.
  size_t bad_set = 0;
  for (const WgStructureSetEntry& entry : kWgStructureSetEntries)
    if (find_by_name(kWgStructures, std::size(kWgStructures), entry.structure) == nullptr)
      ++bad_set;
  CHECK_EQ(bad_set, 0);

  // The three non-mob living types the AI roster excludes are still named.
  bool has_player = false, has_armor_stand = false, has_mannequin = false;
  for (const LivingEntityType& type : kLivingEntityTypes) {
    has_player |= std::strcmp(type.name, "minecraft:player") == 0;
    has_armor_stand |= std::strcmp(type.name, "minecraft:armor_stand") == 0;
    has_mannequin |= std::strcmp(type.name, "minecraft:mannequin") == 0;
  }
  CHECK(has_player && has_armor_stand && has_mannequin);

  // ---- the decoration stage ---------------------------------------------
  WgOverworldGenerator generator(42);
  Chunk before;
  fill_generated_chunk(generator, 0, 0, before);
  Chunk after = before;
  WgDecorationStats stats;
  decorate_generated_chunk(generator, after, &stats);

  CHECK_EQ(stats.steps, 11);
  CHECK(stats.considered > 0);
  CHECK(stats.applied > 0);
  CHECK(stats.blocks_placed > 0);
  // The carried-but-unapplied kinds (trees, vegetation, ...) are counted, not
  // silently dropped.
  CHECK(stats.skipped_kind > 0);

  // Every changed cell's new state is one the ore registry names.
  std::set<std::string> ore_states;
  for (const WgOreTarget& target : kWgOreTargets)
    ore_states.insert(target.state.name);

  size_t changed = 0;
  size_t unexpected = 0;
  for (size_t si = 0; si < after.sections.size(); ++si) {
    for (int cell = 0; cell < kBlockCellsPerSection; ++cell) {
      const std::string a = cell_name(before, si, cell);
      const std::string b = cell_name(after, si, cell);
      if (a == b)
        continue;
      ++changed;
      if (ore_states.find(b) == ore_states.end())
        ++unexpected;
    }
  }
  CHECK(changed > 0);
  CHECK_EQ(unexpected, 0);
  // Every write succeeded, but a write over an equal state (an ore target of
  // granite over noise-stage granite) shows no name change, so the visible
  // diff is at most the write count.
  CHECK(changed <= stats.blocks_placed);

  // Determinism: a fresh fill and decorate of the same chunk is identical.
  Chunk again;
  fill_generated_chunk(generator, 0, 0, again);
  decorate_generated_chunk(generator, again, nullptr);
  size_t differences = 0;
  for (size_t si = 0; si < after.sections.size(); ++si)
    for (int cell = 0; cell < kBlockCellsPerSection; ++cell)
      if (cell_name(after, si, cell) != cell_name(again, si, cell))
        ++differences;
  CHECK_EQ(differences, 0);

  if (failures != 0) {
    std::fprintf(stderr, "%d/%d checks failed\n", failures, checks);
    return 1;
  }
  std::printf("worldgen-feature: %d checks passed (%zu ore blocks placed)\n", checks, changed);
  return 0;
}
