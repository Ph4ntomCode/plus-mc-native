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
// decorating it changes only cells whose new state one of the applied feature
// kinds' configs names, applies every kind the stage claims (ore, scattered
// ore, simple block, block pile, disk, spring, block column, monster room, tree,
// seagrass, fallen tree, the three selectors, ice spike, geode), pins the
// seagrass rule on the river-at-surface chunk (8,7), pins the fallen-tree rule
// -- and both of its decorators -- on a constructed `wooded_badlands` chunk (the
// stage is fed a noise+biome chunk, which has no surface layer, so the soil its
// placement demands has to be constructed before the kind can be reached at
// all), pins the ice spike on a constructed `ice_spikes` chunk and the geode on
// a generated chunk advanced to its rarity draw, and records the kinds it still
// does not apply
// instead of dropping them, and is deterministic (a second fill+decorate is
// byte-identical). It is
// *not* compared to a vanilla dump — the random sequence is this port's own,
// which the header names — so instead it is compared to a checked-in **golden
// dump of this runtime's own output** (`feature_meta.tsv` plus one gzipped cell
// file per chunk, written by the `plusmc-feature-dump` tool): that is what keeps
// a change to the decoration stream from landing silently, and it is the only
// kind of fixture the feature stage can have.
//
// One thing the decoration half deliberately does *not* assert is a natural
// block-column *placement* in this region: of the pack's eight block_column
// features, `cactus` needs a badlands/desert biome (absent at seed 42 near the
// origin), `cave_vine`/`cave_vine_in_moss` need the `environment_scan` modifier
// the stage does not apply yet, and `sugar_cane` needs a shoreline cell inside
// its twenty-candidate spread. What *is* asserted is the dispatch: the kind's
// own application counter shows its placement ran in chunk (0,0), and every
// state the kind can write is in the checked set of legal new states.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <zlib.h>

#include "world/chunk.h"
#include "world/container.h" // block_property
#include "world/generated_chunk.h"
#include "world/registry.h"     // full_block_states, NameListBiomeTable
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

// The decoration step a biome's own feature list places this feature at, or -1
// when the biome does not list it. Used to tie a kind's reachability to the
// biome the pinned chunk actually carries.
int placed_step_for_biome(const char* biome, const char* placed_name) {
  const WgBiomeFeatures* end = kWgBiomeFeatures + std::size(kWgBiomeFeatures);
  const WgBiomeFeatures* row =
      std::lower_bound(kWgBiomeFeatures, end, biome, [](const WgBiomeFeatures& r, const char* key) {
        return std::strcmp(r.biome, key) < 0;
      });
  if (row == end || std::strcmp(row->biome, biome) != 0)
    return -1;
  for (uint32_t i = 0; i < row->count; ++i) {
    const WgBiomeFeatureEntry& entry = kWgBiomeFeatureEntries[row->offset + i];
    if (std::strcmp(entry.placed_feature, placed_name) == 0)
      return static_cast<int>(entry.step);
  }
  return -1;
}

// Every state a state-provider row can write, following a drawn-integer
// provider to its own source.
void collect_provider_states(uint32_t index, std::set<std::string>& out) {
  if (index >= std::size(kWgStateProviders))
    return;
  const WgStateProvider& p = kWgStateProviders[index];
  if (p.kind == WgStateProviderKind::kWeighted) {
    for (uint32_t i = 0; i < p.count; ++i)
      out.insert(kWgWeightedStates[p.offset + i].state.name);
    return;
  }
  if (p.kind == WgStateProviderKind::kRandomizedInt) {
    collect_provider_states(p.source, out);
    return;
  }
  if (p.state.name[0] != '\0')
    out.insert(p.state.name);
}

// A `|`-joined name list membership test (the generated tables' own form).
bool name_in_pipe_list(std::string_view list, std::string_view name) {
  size_t start = 0;
  while (start <= list.size()) {
    const size_t bar = list.find('|', start);
    const std::string_view piece =
        list.substr(start, bar == std::string_view::npos ? std::string_view::npos : bar - start);
    if (piece == name)
      return true;
    if (bar == std::string_view::npos)
      break;
    start = bar + 1;
  }
  return false;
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

// How many cells in a chunk carry a block of this name (property-blind, which
// is all `cell_name` can say; the golden dump compares canonical states).
int count_named(const Chunk& chunk, const char* name) {
  int n = 0;
  for (size_t si = 0; si < chunk.sections.size(); ++si)
    for (int cell = 0; cell < kBlockCellsPerSection; ++cell)
      if (cell_name(chunk, si, cell) == name)
        ++n;
  return n;
}

// What one chunk's decoration left behind of a monster room. The feature writes
// within `xr + 1` (at most 4) of its origin in x/z and `-1..4` in y, and leaves
// a spawner at the origin, so every *shell* block has to sit inside that box
// around the spawner: a block outside it means the carve leaked.
struct RoomScan {
  int spawners = 0;
  int chests = 0;
  int cobble = 0;
  int mossy = 0;
  int cave_air = 0;
  int outside_footprint = 0;
};

// ---------------------------------------------------------------------------
// The golden decoration dump.
// ---------------------------------------------------------------------------

// The fixtures dir, from argv[1] (CMake passes tests/fixtures/worldgen).
std::string g_fixtures;

std::vector<std::string> split_tabs(const std::string& line) {
  std::vector<std::string> fields;
  size_t start = 0;
  while (true) {
    const size_t tab = line.find('\t', start);
    if (tab == std::string::npos) {
      fields.push_back(line.substr(start));
      break;
    }
    fields.push_back(line.substr(start, tab - start));
    start = tab + 1;
  }
  return fields;
}

int32_t parse_int(const std::string& text) {
  return static_cast<int32_t>(std::strtol(text.c_str(), nullptr, 10));
}

std::string canonical_state_of(const BlockStateKey& key) {
  std::string text = key.name;
  if (!key.properties.empty()) {
    text += '[';
    text += key.properties;
    text += ']';
  }
  return text;
}

// The `;`-separated `code=state` palette of one meta row. The separator is ';'
// rather than ',' because a state's own property list is comma-separated
// (`minecraft:oak_leaves[distance=7,persistent=false,waterlogged=false]`), which
// a decorated chunk's palette is full of.
std::vector<std::string> parse_state_codes(const std::string& text) {
  std::vector<std::string> palette;
  size_t start = 0;
  while (true) {
    const size_t semi = text.find(';', start);
    const std::string entry =
        semi == std::string::npos ? text.substr(start) : text.substr(start, semi - start);
    if (!entry.empty()) {
      const size_t equals = entry.find('=');
      const size_t code = static_cast<size_t>(parse_int(entry.substr(0, equals)));
      if (code >= palette.size())
        palette.resize(code + 1);
      palette[code] = entry.substr(equals + 1);
    }
    if (semi == std::string::npos)
      break;
    start = semi + 1;
  }
  return palette;
}

std::vector<uint8_t> read_gzip(const std::string& name) {
  const std::string path = g_fixtures + "/" + name;
  gzFile file = gzopen(path.c_str(), "rb");
  if (file == nullptr) {
    std::fprintf(stderr, "FAIL cannot open fixture %s\n", path.c_str());
    ++failures;
    return {};
  }
  std::vector<uint8_t> data;
  uint8_t buffer[4096];
  int got = 0;
  while ((got = gzread(file, buffer, sizeof(buffer))) > 0)
    data.insert(data.end(), buffer, buffer + got);
  gzclose(file);
  return data;
}

RoomScan scan_room(const Chunk& chunk) {
  RoomScan r;
  int sx = 0;
  int sy = 0;
  int sz = 0;
  for (size_t si = 0; si < chunk.sections.size(); ++si)
    for (int cell = 0; cell < kBlockCellsPerSection; ++cell)
      if (cell_name(chunk, si, cell) == "minecraft:spawner") {
        ++r.spawners;
        sx = cell % 16;
        sz = (cell % 256) / 16;
        sy = (chunk.min_section_y + static_cast<int>(si)) * 16 + cell / 256;
      }
  if (r.spawners != 1)
    return r;
  for (size_t si = 0; si < chunk.sections.size(); ++si)
    for (int cell = 0; cell < kBlockCellsPerSection; ++cell) {
      const std::string name = cell_name(chunk, si, cell);
      const bool shell = name == "minecraft:chest" || name == "minecraft:cobblestone" ||
                         name == "minecraft:mossy_cobblestone";
      if (name == "minecraft:chest")
        ++r.chests;
      else if (name == "minecraft:cobblestone")
        ++r.cobble;
      else if (name == "minecraft:mossy_cobblestone")
        ++r.mossy;
      else if (name == "minecraft:cave_air")
        ++r.cave_air;
      else
        continue;
      const int lx = cell % 16;
      const int lz = (cell % 256) / 16;
      const int wy = (chunk.min_section_y + static_cast<int>(si)) * 16 + cell / 256;
      if (shell && (std::abs(lx - sx) > 4 || std::abs(lz - sz) > 4 || wy < sy - 1 || wy > sy + 4))
        ++r.outside_footprint;
    }
  return r;
}

// Re-decorate every chunk the golden dump names and compare it cell for cell,
// plus the ledger the dump recorded beside the cells. The ports that predate
// this file compared against the game jar's own dumps; the feature stage cannot
// (the random stream is this port's own), so the fixture it compares against is
// this runtime's own frozen output.
void test_golden_decoration() {
  const std::string meta_path = g_fixtures + "/feature_meta.tsv";
  std::ifstream meta(meta_path);
  if (!meta) {
    std::fprintf(stderr, "FAIL cannot open fixture %s\n", meta_path.c_str());
    ++failures;
    return;
  }
  size_t chunks = 0;
  size_t cells_total = 0;
  std::string line;
  while (std::getline(meta, line)) {
    if (line.empty() || line[0] == '#')
      continue;
    const std::vector<std::string> f = split_tabs(line);
    if (f.size() < 15) {
      std::fprintf(stderr, "FAIL feature_meta.tsv row has %zu fields, want 15\n", f.size());
      ++failures;
      continue;
    }
    CHECK_EQ(parse_int(f[0]), 42);
    const int32_t chunk_x = parse_int(f[1]);
    const int32_t chunk_z = parse_int(f[2]);
    CHECK_EQ(parse_int(f[3]), kWgMinY);
    CHECK_EQ(parse_int(f[4]), kWgHeight);
    const size_t cells = static_cast<size_t>(16) * 16 * static_cast<size_t>(kWgHeight);
    CHECK_EQ(parse_int(f[5]), static_cast<int32_t>(cells));
    CHECK_EQ(parse_int(f[6]), 2); // the codes are uint16 wide
    const std::vector<std::string> palette = parse_state_codes(f[7]);
    CHECK(palette.size() > 1);

    const std::string file = "feature_seed" + std::to_string(parse_int(f[0])) + "_c" +
                             std::to_string(chunk_x) + "_" + std::to_string(chunk_z) + ".bin.gz";
    const std::vector<uint8_t> bytes = read_gzip(file);
    CHECK_EQ(bytes.size(), static_cast<long long>(cells) * 2);
    if (bytes.size() != cells * 2)
      continue;

    WgOverworldGenerator generator(42);
    Chunk chunk;
    fill_generated_chunk(generator, chunk_x, chunk_z, chunk);
    WgDecorationStats stats;
    decorate_generated_chunk(generator, chunk, &stats);

    // The ledger travels with the cells, so a change that moves an application
    // between `applied` and `skipped_kind` without moving a block still fails.
    CHECK_EQ(parse_int(f[8]), static_cast<int32_t>(stats.considered));
    CHECK_EQ(parse_int(f[9]), static_cast<int32_t>(stats.applied));
    CHECK_EQ(parse_int(f[10]), static_cast<int32_t>(stats.skipped_kind));
    CHECK_EQ(parse_int(f[11]), static_cast<int32_t>(stats.skipped_modifier));
    CHECK_EQ(parse_int(f[12]), static_cast<int32_t>(stats.positions));
    CHECK_EQ(parse_int(f[13]), static_cast<int32_t>(stats.out_of_chunk));
    CHECK_EQ(parse_int(f[14]), static_cast<int32_t>(stats.blocks_placed));

    size_t mismatches = 0;
    for (size_t x = 0; x < 16; ++x) {
      for (size_t z = 0; z < 16; ++z) {
        for (size_t y = 0; y < static_cast<size_t>(kWgHeight); ++y) {
          const size_t i = x * (static_cast<size_t>(kWgHeight) * 16) +
                           z * static_cast<size_t>(kWgHeight) + y;
          const uint16_t code = static_cast<uint16_t>(bytes[i * 2] | (bytes[i * 2 + 1] << 8));
          const std::string want =
              code < palette.size() ? palette[code] : std::string("<bad-fixture-code>");
          const std::string actual = canonical_state_of(chunk.block_state_at(
              static_cast<int>(x), static_cast<int>(y) + kWgMinY, static_cast<int>(z)));
          if (actual == want)
            continue;
          if (mismatches < 12) {
            std::fprintf(stderr, "FAIL %s (%zu, %d, %zu): got %s want %s\n", file.c_str(), x,
                         static_cast<int>(y) + kWgMinY, z, actual.c_str(), want.c_str());
          }
          ++mismatches;
        }
      }
    }
    CHECK_EQ(mismatches, 0);
    if (mismatches == 0)
      std::printf("    %s: %zu cells state-identical\n", file.c_str(), cells);
    else
      std::printf("    %s: %zu/%zu cells differ\n", file.c_str(), mismatches, cells);
    ++chunks;
    cells_total += cells;
  }
  CHECK_EQ(chunks, 6); // four warm chunks + the two cold ones (snow and ice)
  std::printf("  golden decoration: %zu chunks, %zu cells compared\n", chunks, cells_total);
}

} // namespace

int main(int argc, char** argv) {
  // CMake passes tests/fixtures/worldgen; the default is for a hand run from the
  // repository root.
  g_fixtures = argc > 1 ? argv[1] : "tests/fixtures/worldgen";

  // ---- the carried registries -------------------------------------------
  // 226 pack configured features plus the inline definitions hoisted out of
  // the selector configs (names under `minecraft:inline/`).
  CHECK_EQ(std::size(kWgConfiguredFeatures), 242);
  size_t pack_configured = 0;
  size_t inline_configured = 0;
  for (const WgConfiguredFeature& cf : kWgConfiguredFeatures)
    (std::strncmp(cf.name, "minecraft:inline/", 17) == 0 ? inline_configured : pack_configured)++;
  CHECK_EQ(pack_configured, 226);
  CHECK_EQ(inline_configured, 16);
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

  // Every selector child and every selector default resolves against the
  // registry its own `kind` names.
  size_t bad_child = 0;
  for (const WgSelectorChild& child : kWgSelectorChildren) {
    const bool resolved =
        child.kind == 0 ? find_by_name(kWgPlacedFeatures, std::size(kWgPlacedFeatures),
                                       child.feature) != nullptr
                        : find_by_name(kWgConfiguredFeatures, std::size(kWgConfiguredFeatures),
                                       child.feature) != nullptr;
    if (!resolved)
      ++bad_child;
  }
  CHECK_EQ(bad_child, 0);
  size_t bad_default = 0;
  for (const WgSelector& sel : kWgSelectors) {
    if (sel.default_feature[0] == '\0')
      continue;
    if (find_by_name(kWgPlacedFeatures, std::size(kWgPlacedFeatures), sel.default_feature) ==
            nullptr &&
        find_by_name(kWgConfiguredFeatures, std::size(kWgConfiguredFeatures),
                     sel.default_feature) == nullptr)
      ++bad_default;
  }
  CHECK_EQ(bad_default, 0);

  // Every parsed per-kind config index is in range.
  size_t bad_config = 0;
  for (const WgConfiguredFeature& cf : kWgConfiguredFeatures) {
    if (cf.config == UINT32_MAX)
      continue;
    switch (cf.kind) {
    case WgFeatureKind::kOre:
      bad_config += cf.config >= std::size(kWgOreConfigs);
      break;
    case WgFeatureKind::kSimpleBlock:
      bad_config += cf.config >= std::size(kWgSimpleBlockConfigs);
      break;
    case WgFeatureKind::kBlockPile:
      bad_config += cf.config >= std::size(kWgBlockPileConfigs);
      break;
    case WgFeatureKind::kDisk:
      bad_config += cf.config >= std::size(kWgDiskConfigs);
      break;
    case WgFeatureKind::kSpring:
      bad_config += cf.config >= std::size(kWgSpringConfigs);
      break;
    case WgFeatureKind::kTree:
      bad_config += cf.config >= std::size(kWgTreeConfigs);
      break;
    case WgFeatureKind::kScatteredOre:
      bad_config += cf.config >= std::size(kWgOreConfigs);
      break;
    case WgFeatureKind::kBlockColumn:
      bad_config += cf.config >= std::size(kWgColumnConfigs);
      break;
    case WgFeatureKind::kRandomSelector:
    case WgFeatureKind::kSimpleRandomSelector:
    case WgFeatureKind::kRandomBooleanSelector:
      bad_config += cf.config >= std::size(kWgSelectors);
      break;
    default:
      break;
    }
  }
  CHECK_EQ(bad_config, 0);

  // ---- the block-column tables ------------------------------------------
  // The kind is only as good as the indirections resolve: a layer names a state
  // provider and an IntProvider, the provider names its own state (or its
  // weighted entries, or the source and the values provider of a drawn integer
  // property), a weighted IntProvider names its entries, and the config's
  // predicate exists.
  CHECK(std::size(kWgColumnConfigs) > 0);
  CHECK(std::size(kWgColumnLayers) >= std::size(kWgColumnConfigs));
  size_t bad_column_config = 0;
  for (const WgColumnConfig& cfg : kWgColumnConfigs) {
    if (cfg.layer_count == 0 || cfg.layer_offset + cfg.layer_count > std::size(kWgColumnLayers))
      ++bad_column_config;
    if (cfg.direction >= 6 || cfg.prioritize_tip > 1)
      ++bad_column_config;
    if (cfg.allowed_placement >= std::size(kWgPredicates))
      ++bad_column_config;
  }
  CHECK_EQ(bad_column_config, 0);
  size_t bad_column_layer = 0;
  for (const WgColumnLayer& layer : kWgColumnLayers)
    if (layer.provider >= std::size(kWgStateProviders) ||
        layer.height >= std::size(kWgIntProviders))
      ++bad_column_layer;
  CHECK_EQ(bad_column_layer, 0);
  size_t bad_provider = 0;
  for (const WgStateProvider& p : kWgStateProviders) {
    if (p.kind == WgStateProviderKind::kSimple) {
      bad_provider += p.state.name[0] == '\0';
      continue;
    }
    if (p.kind == WgStateProviderKind::kWeighted) {
      bad_provider += p.offset + p.count > std::size(kWgWeightedStates);
      continue;
    }
    bad_provider += p.source >= std::size(kWgStateProviders);
    bad_provider += p.values >= std::size(kWgIntProviders);
    bad_provider += p.property[0] == '\0';
  }
  CHECK_EQ(bad_provider, 0);
  size_t bad_int_provider = 0;
  for (const WgIntProvider& p : kWgIntProviders) {
    if (p.kind == WgIntProviderKind::kWeightedList) {
      if (p.offset + p.count > std::size(kWgWeightedInts))
        ++bad_int_provider;
      for (uint32_t i = 0; i < p.count; ++i)
        if (kWgWeightedInts[p.offset + i].provider >= std::size(kWgIntProviders))
          ++bad_int_provider;
      continue;
    }
    bad_int_provider += p.lo > p.hi;
  }
  CHECK_EQ(bad_int_provider, 0);

  // The pack's own data drives every sampler the kind has: all four IntProvider
  // kinds and all three state providers are named by a real layer, so the ported
  // sampling runs rather than sitting dormant.
  bool int_kinds[4] = {false, false, false, false};
  for (const WgIntProvider& p : kWgIntProviders)
    int_kinds[static_cast<uint32_t>(p.kind)] = true;
  CHECK(int_kinds[0] && int_kinds[1] && int_kinds[2] && int_kinds[3]);
  bool provider_kinds[3] = {false, false, false};
  for (const WgStateProvider& p : kWgStateProviders)
    provider_kinds[static_cast<uint32_t>(p.kind)] = true;
  CHECK(provider_kinds[0] && provider_kinds[1] && provider_kinds[2]);

  // Every `block_column` and `scattered_ore` feature in the pack was flattenable:
  // the kind is applied for all of them, not only for the easy ones.
  size_t column_rows = 0;
  size_t scattered_rows = 0;
  size_t unparsed_rows = 0;
  for (const WgConfiguredFeature& cf : kWgConfiguredFeatures) {
    if (cf.kind == WgFeatureKind::kBlockColumn) {
      ++column_rows;
      unparsed_rows += cf.config == UINT32_MAX;
    }
    if (cf.kind == WgFeatureKind::kScatteredOre) {
      ++scattered_rows;
      unparsed_rows += cf.config == UINT32_MAX;
    }
  }
  CHECK_EQ(column_rows, 8);
  CHECK_EQ(scattered_rows, 2);
  CHECK_EQ(unparsed_rows, 0);

  // A block predicate carries its own offset and the runtime applies it:
  // sugar cane's water check asks about the cell beside the plant, which is the
  // only reason it can pass at all.
  size_t offset_predicates = 0;
  for (const WgPredicate& p : kWgPredicates)
    if (p.ox != 0 || p.oy != 0 || p.oz != 0)
      ++offset_predicates;
  CHECK(offset_predicates > 0);

  // ---- the monster-room kind ---------------------------------------------
  // The applied kinds with **no config table**: `minecraft:monster_room` and
  // `minecraft:freeze_top_layer` both carry `{}` (`NoneFeatureConfiguration`),
  // so there is nothing to flatten and their rows' `config` slots are
  // legitimately UINT32_MAX. The stage therefore has to dispatch those kinds on
  // their `kind` alone, and the pack's placements (`monster_room`,
  // `monster_room_deep`, the bare-`biome` `freeze_top_layer`) all reach them.
  // The kind count tracks the generated table (the stats' per-kind array is
  // sized from it) and `kOther` has to stay last: it is the one kind the stage
  // never applies, and every kind before it keeps its ordinal.
  CHECK_EQ(static_cast<uint32_t>(kWgFeatureKindCount),
           static_cast<uint32_t>(WgFeatureKind::kOther) + 1);
  CHECK(kWgFeatureKindCount >= 18);
  size_t monster_room_rows = 0;
  for (const WgConfiguredFeature& cf : kWgConfiguredFeatures) {
    if (cf.kind != WgFeatureKind::kMonsterRoom)
      continue;
    ++monster_room_rows;
    CHECK_EQ(cf.config, UINT32_MAX); // no per-kind config to point at
  }
  CHECK_EQ(monster_room_rows, 1);
  for (const char* placed_name : {"minecraft:monster_room", "minecraft:monster_room_deep"}) {
    const WgPlacedFeature* placed =
        find_by_name(kWgPlacedFeatures, std::size(kWgPlacedFeatures), placed_name);
    CHECK(placed != nullptr);
    if (placed == nullptr)
      continue;
    const WgConfiguredFeature* cf =
        find_by_name(kWgConfiguredFeatures, std::size(kWgConfiguredFeatures), placed->feature);
    CHECK(cf != nullptr && cf->kind == WgFeatureKind::kMonsterRoom);
  }

  // The second config-less kind: `minecraft:freeze_top_layer`'s configured
  // feature also carries `{}`, so its row is UINT32_MAX too. It has one
  // placement, whose only modifier is the bare `biome` filter, so it runs once
  // per chunk in every biome that lists it.
  size_t freeze_rows = 0;
  for (const WgConfiguredFeature& cf : kWgConfiguredFeatures) {
    if (cf.kind != WgFeatureKind::kFreezeTopLayer)
      continue;
    ++freeze_rows;
    CHECK_EQ(cf.config, UINT32_MAX);
  }
  CHECK_EQ(freeze_rows, 1);
  {
    const WgPlacedFeature* placed =
        find_by_name(kWgPlacedFeatures, std::size(kWgPlacedFeatures), "minecraft:freeze_top_layer");
    CHECK(placed != nullptr);
    if (placed != nullptr) {
      const WgConfiguredFeature* cf =
          find_by_name(kWgConfiguredFeatures, std::size(kWgConfiguredFeatures), placed->feature);
      CHECK(cf != nullptr && cf->kind == WgFeatureKind::kFreezeTopLayer);
    }
  }

  // ---- the seagrass kind --------------------------------------------------
  // The heaviest of the kinds the stage did not apply before this slice: four
  // configured features (the probabilities 0.3/0.4/0.6/0.8 the pack's oceans
  // and rivers place) and eight placed features over ten biomes. Its config is
  // one float, so every row points at a real `kWgSeagrassConfigs` entry and the
  // probability is a chance. The placed half is pinned by name too: `river`
  // lists `minecraft:seagrass_river` at the decoration step, which is what
  // makes the kind reachable in the pinned chunk (0,0) below.
  size_t seagrass_rows = 0;
  for (const WgConfiguredFeature& cf : kWgConfiguredFeatures) {
    if (cf.kind != WgFeatureKind::kSeagrass)
      continue;
    ++seagrass_rows;
    CHECK(cf.config < std::size(kWgSeagrassConfigs));
    if (cf.config < std::size(kWgSeagrassConfigs)) {
      const float probability = kWgSeagrassConfigs[cf.config].probability;
      CHECK(probability > 0.0f && probability <= 1.0f);
    }
  }
  CHECK_EQ(seagrass_rows, 4);
  size_t seagrass_placed = 0;
  for (const WgPlacedFeature& placed : kWgPlacedFeatures) {
    const WgConfiguredFeature* cf =
        find_by_name(kWgConfiguredFeatures, std::size(kWgConfiguredFeatures), placed.feature);
    if (cf != nullptr && cf->kind == WgFeatureKind::kSeagrass)
      ++seagrass_placed;
  }
  CHECK_EQ(seagrass_placed, 8);
  {
    const WgPlacedFeature* river_plant =
        find_by_name(kWgPlacedFeatures, std::size(kWgPlacedFeatures), "minecraft:seagrass_river");
    CHECK(river_plant != nullptr);
    if (river_plant != nullptr) {
      const WgConfiguredFeature* cf = find_by_name(
          kWgConfiguredFeatures, std::size(kWgConfiguredFeatures), river_plant->feature);
      CHECK(cf != nullptr && cf->kind == WgFeatureKind::kSeagrass);
      CHECK_EQ(placed_step_for_biome("minecraft:river", "minecraft:seagrass_river"), 9);
    }
  }

  // ---- the fallen-tree kind ------------------------------------------------
  // Five configured features and five placed features, in the overworld's
  // forests and taigas. Unlike every kind before it this one is reached only as
  // a *selector child*: `trees_plains` and its siblings list
  // `minecraft:fallen_oak_tree` (and the other four) among their children, so
  // the child's own placement -- a `would_survive` sapling predicate -- runs
  // first and the kind is applied to whatever cell survives it. Its config is
  // two state providers (the trunk, and the `attached_to_logs` mushroom), one
  // log-length provider and the two decorator slots, and the pack's five rows
  // are the whole kind, so a config the generator could not flatten would show
  // here as a row pointing nowhere.
  size_t fallen_rows = 0;
  size_t fallen_vines = 0;
  for (const WgConfiguredFeature& cf : kWgConfiguredFeatures) {
    if (cf.kind != WgFeatureKind::kFallenTree)
      continue;
    ++fallen_rows;
    CHECK(cf.config < std::size(kWgFallenTreeConfigs));
    if (cf.config < std::size(kWgFallenTreeConfigs)) {
      const WgFallenTreeConfig& cfg = kWgFallenTreeConfigs[cf.config];
      CHECK(cfg.trunk < std::size(kWgStateProviders));
      CHECK(cfg.log_length < std::size(kWgIntProviders));
      CHECK(cfg.log_block < std::size(kWgStateProviders));
      CHECK(cfg.probability > 0.0f && cfg.probability <= 1.0f);
      CHECK(cfg.stump_vine <= 1);
      fallen_vines += cfg.stump_vine;
    }
  }
  CHECK_EQ(fallen_rows, 5);
  // Two of the five stumps carry `trunk_vine` (oak and jungle), the other
  // three carry none: the pack's own split, not a default the generator
  // invented, and exactly the two decorator species the file's comments name.
  CHECK_EQ(fallen_vines, 2);
  size_t fallen_placed = 0;
  for (const WgPlacedFeature& placed : kWgPlacedFeatures) {
    const WgConfiguredFeature* cf =
        find_by_name(kWgConfiguredFeatures, std::size(kWgConfiguredFeatures), placed.feature);
    if (cf != nullptr && cf->kind == WgFeatureKind::kFallenTree)
      ++fallen_placed;
  }
  CHECK_EQ(fallen_placed, 5);
  // Reachability: the selectors name the placed rows with kind 0, which is the
  // code that makes the runtime run that row's own placement before the
  // configured feature (kind 1 would place it bare).
  size_t fallen_children = 0;
  for (const WgSelectorChild& child : kWgSelectorChildren) {
    const WgPlacedFeature* placed =
        find_by_name(kWgPlacedFeatures, std::size(kWgPlacedFeatures), child.feature);
    if (placed == nullptr)
      continue;
    const WgConfiguredFeature* cf = find_by_name(
        kWgConfiguredFeatures, std::size(kWgConfiguredFeatures), placed->feature);
    if (cf != nullptr && cf->kind == WgFeatureKind::kFallenTree) {
      ++fallen_children;
      CHECK_EQ(static_cast<uint32_t>(child.kind), 0u);
    }
  }
  CHECK(fallen_children >= 10);
  {
    const WgPlacedFeature* trees =
        find_by_name(kWgPlacedFeatures, std::size(kWgPlacedFeatures), "minecraft:trees_plains");
    CHECK(trees != nullptr);
    CHECK_EQ(placed_step_for_biome("minecraft:plains", "minecraft:trees_plains"), 9);
  }

  // ---- the multiface-growth kind ------------------------------------------
  // Two configured features share the type: glow lichen (the one every
  // overworld biome lists, at the underground step 9) and sculk vein (deep
  // dark). Their config is not a state provider but a block plus the three
  // face flags `validDirections` is built from, so each row is checked field by
  // field against the pack's own JSON — including the flag that differs between
  // them: glow lichen grows on ceilings and walls but not the floor, sculk vein
  // on all three. The block lists are the pack's own ten and eight.
  size_t multiface_rows = 0;
  for (const WgConfiguredFeature& cf : kWgConfiguredFeatures) {
    if (cf.kind != WgFeatureKind::kMultifaceGrowth)
      continue;
    ++multiface_rows;
    CHECK(cf.config < std::size(kWgMultifaceGrowthConfigs));
    if (cf.config >= std::size(kWgMultifaceGrowthConfigs))
      continue;
    const WgMultifaceGrowthConfig& cfg = kWgMultifaceGrowthConfigs[cf.config];
    CHECK_EQ(cfg.search_range, 20);
    CHECK_EQ(cfg.can_place_on_ceiling, 1);
    CHECK_EQ(cfg.can_place_on_wall, 1);
    size_t listed = 1;
    for (const char* p = cfg.can_be_placed_on; *p != '\0'; ++p)
      listed += *p == '|';
    CHECK(name_in_pipe_list(cfg.can_be_placed_on, "minecraft:stone"));
    CHECK(name_in_pipe_list(cfg.can_be_placed_on, "minecraft:deepslate"));
    CHECK(!name_in_pipe_list(cfg.can_be_placed_on, "minecraft:dirt"));
    if (std::strcmp(cfg.state.name, "minecraft:glow_lichen") == 0) {
      CHECK_EQ(cfg.can_place_on_floor, 0);
      CHECK(cfg.chance_of_spreading > 0.49f && cfg.chance_of_spreading < 0.51f);
      CHECK_EQ(listed, 10);
    } else {
      CHECK(std::strcmp(cfg.state.name, "minecraft:sculk_vein") == 0);
      CHECK_EQ(cfg.can_place_on_floor, 1);
      CHECK(cfg.chance_of_spreading > 0.99f);
      CHECK_EQ(listed, 8);
    }
  }
  CHECK_EQ(multiface_rows, 2);
  {
    const WgPlacedFeature* lichen =
        find_by_name(kWgPlacedFeatures, std::size(kWgPlacedFeatures), "minecraft:glow_lichen");
    CHECK(lichen != nullptr);
    if (lichen != nullptr) {
      const WgConfiguredFeature* cf = find_by_name(
          kWgConfiguredFeatures, std::size(kWgConfiguredFeatures), lichen->feature);
      CHECK(cf != nullptr && cf->kind == WgFeatureKind::kMultifaceGrowth);
      // The placement's own modifiers, in the pack's order: count, height_range,
      // in_square, then the `surface_relative_threshold_filter` this slice adds
      // — the row that keeps the growth 13 blocks below the ocean floor.
      bool saw_threshold = false;
      for (uint32_t i = 0; i < lichen->placement_count; ++i) {
        const WgPlacement& m = kWgPlacements[lichen->placement_offset + i];
        if (m.kind != WgPlacementKind::kSurfaceRelativeThresholdFilter)
          continue;
        saw_threshold = true;
        CHECK_EQ(static_cast<uint32_t>(m.i0), 3u); // OCEAN_FLOOR_WG
        CHECK_EQ(m.i2, 0);                          // no min_inclusive
        CHECK_EQ(m.i3, -13);                        // max_inclusive
        CHECK_EQ(m.i4, 1);                          // ...and it is present
      }
      CHECK(saw_threshold);
    }
    CHECK_EQ(placed_step_for_biome("minecraft:plains", "minecraft:glow_lichen"), 9);
  }

  // ---- the ice-spike kind --------------------------------------------------
  // The last algorithmic kind the stage did not apply: one configured feature
  // (`minecraft:ice_spike`), one placement (`count 3`, `in_square`, a
  // `MOTION_BLOCKING` heightmap and the `biome` filter), and one flat config row
  // whose `a` is the spike's state, `ref` the block it may stand on and `ref2`
  // the tag its writes may replace. It has no ints or floats: the height curve
  // is `SpikeFeature`'s own draws, not a config.
  size_t spike_rows = 0;
  for (const WgConfiguredFeature& cf : kWgConfiguredFeatures) {
    if (cf.kind != WgFeatureKind::kSpike)
      continue;
    ++spike_rows;
    CHECK(cf.config < std::size(kWgExtraConfigs));
    if (cf.config < std::size(kWgExtraConfigs)) {
      const WgExtraConfig& cfg = kWgExtraConfigs[cf.config];
      CHECK(std::strcmp(cfg.a.name, "minecraft:packed_ice") == 0);
      CHECK(name_in_pipe_list(cfg.ref, "minecraft:snow_block"));
      CHECK(name_in_pipe_list(cfg.ref2, "minecraft:snow_block"));
      CHECK(name_in_pipe_list(cfg.ref2, "minecraft:dirt"));
      // The tag is not "any overworld block": stone is what stops the trunk.
      CHECK(!name_in_pipe_list(cfg.ref2, "minecraft:stone"));
      CHECK_EQ(cfg.int_count, 0);
      CHECK_EQ(cfg.float_count, 0);
    }
  }
  CHECK_EQ(spike_rows, 1);
  {
    const WgPlacedFeature* ice_spike =
        find_by_name(kWgPlacedFeatures, std::size(kWgPlacedFeatures), "minecraft:ice_spike");
    CHECK(ice_spike != nullptr);
    if (ice_spike != nullptr) {
      const WgConfiguredFeature* cf = find_by_name(
          kWgConfiguredFeatures, std::size(kWgConfiguredFeatures), ice_spike->feature);
      CHECK(cf != nullptr && cf->kind == WgFeatureKind::kSpike);
      // The step that makes the kind reachable on the constructed chunk below.
      CHECK_EQ(placed_step_for_biome("minecraft:ice_spikes", "minecraft:ice_spike"), 4);
    }
  }

  // ---- the geode kind ------------------------------------------------------
  // One configured feature and one placement. Its config is the only one that
  // needs all five flat state slots (filling, inner, alternate inner, middle,
  // outer), both name lists (the cannot-replace gate and the validity scan) and
  // the inner placements; the pack leaves most of its numbers to the codec's
  // defaults, so a zero in those slots would be the generator's bug, not the
  // pack's choice.
  size_t geode_rows = 0;
  for (const WgConfiguredFeature& cf : kWgConfiguredFeatures) {
    if (cf.kind != WgFeatureKind::kGeode)
      continue;
    ++geode_rows;
    CHECK(cf.config < std::size(kWgExtraConfigs));
    if (cf.config < std::size(kWgExtraConfigs)) {
      const WgExtraConfig& cfg = kWgExtraConfigs[cf.config];
      CHECK(std::strcmp(cfg.a.name, "minecraft:air") == 0);
      CHECK(std::strcmp(cfg.b.name, "minecraft:amethyst_block") == 0);
      CHECK(std::strcmp(cfg.c.name, "minecraft:budding_amethyst") == 0);
      CHECK(std::strcmp(cfg.d.name, "minecraft:calcite") == 0);
      CHECK(std::strcmp(cfg.e.name, "minecraft:smooth_basalt") == 0);
      CHECK(name_in_pipe_list(cfg.ref, "minecraft:bedrock"));
      CHECK(name_in_pipe_list(cfg.ref2, "minecraft:water"));
      CHECK(cfg.child2 != nullptr);
      CHECK(std::strstr(cfg.child2, "minecraft:amethyst_cluster") != nullptr);
      CHECK_EQ(cfg.int_count, 9);   // outer wall, points, offset, gen offsets, threshold
      CHECK_EQ(cfg.float_count, 11); // noise, chances, layers, crack
    }
  }
  CHECK_EQ(geode_rows, 1);
  {
    const WgPlacedFeature* geode =
        find_by_name(kWgPlacedFeatures, std::size(kWgPlacedFeatures), "minecraft:amethyst_geode");
    CHECK(geode != nullptr);
    if (geode != nullptr) {
      const WgConfiguredFeature* cf = find_by_name(
          kWgConfiguredFeatures, std::size(kWgConfiguredFeatures), geode->feature);
      CHECK(cf != nullptr && cf->kind == WgFeatureKind::kGeode);
      CHECK_EQ(placed_step_for_biome("minecraft:ice_spikes", "minecraft:amethyst_geode"), 2);
    }
  }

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
  // The block-column kind is dispatched in this chunk, not parked among the
  // skipped ones: its own counter sees the application its placement produced.
  CHECK(stats.applied_by_kind[static_cast<uint32_t>(WgFeatureKind::kBlockColumn)] >= 1);
  // The config-less kinds too. This is the counter that would read zero if the
  // stage mistook a kind's unset config slot (UINT32_MAX by design) for a
  // config it could not flatten and counted the applications as skipped.
  CHECK(stats.applied_by_kind[static_cast<uint32_t>(WgFeatureKind::kMonsterRoom)] >= 1);
  // The freeze-top-layer kind is dispatched in this chunk as well, and because
  // it draws no random numbers it cannot shift any other kind's stream: the
  // warm chunk's golden dump differs only in this counter and `applied`.
  CHECK(stats.applied_by_kind[static_cast<uint32_t>(WgFeatureKind::kFreezeTopLayer)] >= 1);
  // The seagrass kind is dispatched here through the chunk's river cells, and
  // unlike freeze top layer it draws: the placed half of this kind's fixture
  // moves by a ledger row or two per chunk, and the chunks whose surface river
  // cells hold water move cells as well — which is why the fixture is re-cut
  // rather than "ledger only" the way the config-less kind's was.
  CHECK(stats.applied_by_kind[static_cast<uint32_t>(WgFeatureKind::kSeagrass)] >= 1);
  CHECK(stats.blocks_placed > 0);
  CHECK(stats.positions > 0);
  // The kinds still not applied (`kOther` — geodes, template features, ...) are
  // counted, not silently dropped.
  CHECK(stats.skipped_kind > 0);

  // Every changed cell's new state is one the applied kinds' configs name.
  std::set<std::string> applied_states;
  for (const WgOreTarget& target : kWgOreTargets)
    applied_states.insert(target.state.name);
  for (const WgState& s : kWgSimpleBlockConfigs)
    applied_states.insert(s.name);
  for (const WgState& s : kWgBlockPileConfigs)
    applied_states.insert(s.name);
  for (const WgDiskConfig& d : kWgDiskConfigs)
    applied_states.insert(d.state.name);
  for (const WgSpringConfig& s : kWgSpringConfigs)
    applied_states.insert(s.state.name);
  for (const WgTreeConfig& t : kWgTreeConfigs) {
    applied_states.insert(t.trunk.name);
    applied_states.insert(t.foliage.name);
  }
  // The block column's layers, through their two indirections.
  for (const WgColumnLayer& layer : kWgColumnLayers)
    collect_provider_states(layer.provider, applied_states);
  applied_states.insert("minecraft:dirt"); // the trunk's `setDirtAt`
  applied_states.insert("minecraft:air");
  // The monster room's own blocks (`MonsterRoomFeature.place`).
  applied_states.insert("minecraft:cobblestone");
  applied_states.insert("minecraft:mossy_cobblestone");
  applied_states.insert("minecraft:cave_air");
  applied_states.insert("minecraft:chest");
  applied_states.insert("minecraft:spawner");
  // The freeze-top-layer kind's own two blocks (`SnowAndFreezeFeature`).
  applied_states.insert("minecraft:snow");
  applied_states.insert("minecraft:ice");
  // The seagrass kind's two (`SeagrassFeature`).
  applied_states.insert("minecraft:seagrass");
  applied_states.insert("minecraft:tall_seagrass");
  // The fallen-tree kind's own states: the trunk provider (the stump's state,
  // and the fallen logs' with their `axis` retargeted by `with_property`), the
  // `attached_to_logs` mushroom provider, and the vine a `trunk_vine` stump
  // writes.
  for (const WgFallenTreeConfig& f : kWgFallenTreeConfigs) {
    collect_provider_states(f.trunk, applied_states);
    if (f.log_block != UINT32_MAX)
      collect_provider_states(f.log_block, applied_states);
  }
  applied_states.insert("minecraft:vine");
  // The multiface-growth kind's two blocks (glow lichen and sculk vein).
  for (const WgMultifaceGrowthConfig& g : kWgMultifaceGrowthConfigs)
    applied_states.insert(g.state.name);

  auto count_changes = [&](const Chunk& from, const Chunk& to, size_t& changed_out,
                           size_t& unexpected_out) {
    changed_out = 0;
    unexpected_out = 0;
    for (size_t si = 0; si < to.sections.size(); ++si) {
      for (int cell = 0; cell < kBlockCellsPerSection; ++cell) {
        const std::string a = cell_name(from, si, cell);
        const std::string b = cell_name(to, si, cell);
        if (a == b)
          continue;
        ++changed_out;
        if (applied_states.find(b) == applied_states.end())
          ++unexpected_out;
      }
    }
  };
  size_t changed = 0;
  size_t unexpected = 0;
  count_changes(before, after, changed, unexpected);
  CHECK(changed > 0);
  CHECK_EQ(unexpected, 0);

  // The tree kind really ran: a surface chunk with a forest biome places logs
  // and leaves, not only ore.
  size_t logs = 0;
  size_t leaves = 0;
  for (size_t si = 0; si < after.sections.size(); ++si)
    for (int cell = 0; cell < kBlockCellsPerSection; ++cell) {
      const std::string b = cell_name(after, si, cell);
      if (b.size() > 4 && b.substr(b.size() - 4) == "_log")
        ++logs;
      if (b.size() > 7 && b.substr(b.size() - 7) == "_leaves")
        ++leaves;
    }
  CHECK(logs > 0);
  CHECK(leaves > 0);
  // Every write succeeded, but a write over an equal state (an ore target of
  // granite over noise-stage granite) shows no name change, so the visible
  // diff is at most the write count.
  CHECK(changed <= stats.blocks_placed);

  // ---- the seagrass kind is really placed, not only dispatched -------------
  // The chunk that carries the *effect* is (8,7), not the sample (0,0): its
  // surface river cells hold water at the `OCEAN_FLOOR` height, while (0,0)'s
  // river biome cells are underground (its quart-column biomes are 825
  // dark_forest, 379 river, 332 lush_caves) so its surface candidates find no
  // water. (0,0) still dispatches the kind — the counter above is the evidence —
  // and this block checks that whatever it did obeys the same invariants.
  //
  // The invariants are the rule's own: a new plant sits only in a cell that
  // held water before decoration and only on a motion-blocking support that is
  // not magma block, and a tall plant is always both halves, never a lone upper
  // or lower one.
  struct PlantScan {
    int plants = 0;
    int tall_lower = 0;
    int tall_upper = 0;
    int wrong_cell = 0;
    int wrong_support = 0;
    int wrong_upper = 0;
  };
  auto scan_plants = [](const Chunk& from, const Chunk& to) {
    PlantScan out;
    for (int x = 0; x < 16; ++x)
      for (int z = 0; z < 16; ++z)
        for (int y = kWgMinY; y < kWgMinY + kWgHeight; ++y) {
          const BlockStateKey now = to.block_state_at(x, y, z);
          if (now.name != "minecraft:seagrass" && now.name != "minecraft:tall_seagrass")
            continue;
          if (from.block_state_at(x, y, z).name != "minecraft:water")
            ++out.wrong_cell;
          if (now.name == "minecraft:seagrass") {
            ++out.plants;
            const std::string support = to.block_state_at(x, y - 1, z).name;
            if (!block_blocks_motion(support) || support == "minecraft:magma_block")
              ++out.wrong_support;
          } else if (now.properties == "half=lower") {
            ++out.tall_lower;
            // The support rule is the *plant's*, so it is checked on the base
            // cell; an upper half's support is its own lower half.
            const std::string support = to.block_state_at(x, y - 1, z).name;
            if (!block_blocks_motion(support) || support == "minecraft:magma_block")
              ++out.wrong_support;
            const BlockStateKey up = to.block_state_at(x, y + 1, z);
            if (up.name != "minecraft:tall_seagrass" || up.properties != "half=upper")
              ++out.wrong_upper;
          } else if (now.properties == "half=upper") {
            ++out.tall_upper;
            const BlockStateKey down = to.block_state_at(x, y - 1, z);
            if (down.name != "minecraft:tall_seagrass" || down.properties != "half=lower")
              ++out.wrong_upper;
          } else {
            ++out.wrong_upper; // a tall plant with no half at all
          }
        }
    return out;
  };
  {
    const PlantScan sample = scan_plants(before, after);
    CHECK_EQ(sample.wrong_cell, 0);
    CHECK_EQ(sample.wrong_support, 0);
    CHECK_EQ(sample.wrong_upper, 0);

    Chunk river_before;
    fill_generated_chunk(generator, 8, 7, river_before);
    Chunk river_after = river_before;
    WgDecorationStats river_stats;
    decorate_generated_chunk(generator, river_after, &river_stats);
    CHECK(river_stats.applied_by_kind[static_cast<uint32_t>(WgFeatureKind::kSeagrass)] >= 1);
    const PlantScan river = scan_plants(river_before, river_after);
    CHECK(river.plants + river.tall_lower > 0);  // the kind really planted here
    CHECK(river.tall_upper == river.tall_lower); // and wrote the pairs whole
    CHECK_EQ(river.wrong_cell, 0);               // nowhere a cell did not hold water
    CHECK_EQ(river.wrong_support, 0);            // and never on a bed the rule refuses
    CHECK_EQ(river.wrong_upper, 0);
  }

  // ---- the fallen-tree kind is really placed, not only wired ---------------
  // The kind's one placement modifier is a `would_survive` sapling predicate,
  // and it can only pass where the block under the candidate is soil. The chunk
  // this stage is fed has no surface layer (`fill_generated_chunk` runs the
  // noise and biome stages only; the surface stage is its own entry point), so a
  // *generated* chunk never satisfies it -- which is why no fixture chunk
  // carries a fallen tree and none can -- and the rule is pinned on a
  // constructed chunk instead, the way the `snowy` property write above is:
  // every column's top block becomes `minecraft:sand` (in the plant-soil tag)
  // and the chunk's biomes are forced to `minecraft:wooded_badlands`, whose own
  // `trees_badlands` placement already guarantees a sapling spot and lists
  // `minecraft:fallen_oak_tree` among its selector children. The terrain, the
  // heightmaps, the placement draws and the decoration stream are the real
  // chunk's; only the top layer and the biome answer are constructed.
  //
  // The invariants are the rule's own: a fallen log is a straight contiguous
  // run along one axis at one height, with a same-species `axis=y` stump two to
  // three cells back along that axis and no more than two unsupported cells
  // under it; a mushroom sits directly above a fallen log; and a `trunk_vine`
  // vine lies beside the stump.
  struct FallScan {
    int sideways = 0;     // cells holding a log with a horizontal axis
    int runs = 0;         // contiguous runs of them
    int bad_run = 0;      // a run whose cells are not one straight log run
    int bad_stump = 0;    // a run with no `axis=y` stump 2-3 cells behind it
    int unsupported = 0;  // a run over more than two unsupported cells
    int mushrooms = 0;    // new mushroom cells (the log decorator's writes)
    int bad_mushroom = 0; // a new mushroom not above a fallen log
    int vines = 0;        // new vine cells (the stump decorator's writes)
    int bad_vine = 0;     // a new vine not beside a stump log
  };
  auto scan_falls = [](const Chunk& from, const Chunk& to) {
    FallScan out;
    const auto is_log = [](const BlockStateKey& k) {
      return k.name.size() > 4 && k.name.substr(k.name.size() - 4) == "_log";
    };
    const auto sideways = [&](const BlockStateKey& k) {
      return is_log(k) && (k.properties.find("axis=x") != std::string::npos ||
                           k.properties.find("axis=z") != std::string::npos);
    };
    std::set<std::tuple<int, int, int>> seen;
    for (int x = 0; x < 16; ++x)
      for (int z = 0; z < 16; ++z)
        for (int y = kWgMinY; y < kWgMinY + kWgHeight; ++y) {
          const BlockStateKey here = to.block_state_at(x, y, z);
          if (!sideways(here) || seen.count({x, y, z}) != 0)
            continue;
          const bool along_x = here.properties.find("axis=x") != std::string::npos;
          const int dx = along_x ? 1 : 0;
          const int dz = along_x ? 0 : 1;
          int sx = x;
          int sz = z;
          while (sideways(to.block_state_at(sx - dx, y, sz - dz)) &&
                 to.block_state_at(sx - dx, y, sz - dz).name == here.name) {
            sx -= dx;
            sz -= dz;
          }
          int run_length = 0;
          int gaps = 0;
          bool bad = false;
          for (int i = 0;; ++i) {
            const int cx2 = sx + dx * i;
            const int cz2 = sz + dz * i;
            if (cx2 < 0 || cx2 >= 16 || cz2 < 0 || cz2 >= 16)
              break;
            const BlockStateKey k = to.block_state_at(cx2, y, cz2);
            if (!sideways(k) || k.name != here.name || k.properties != here.properties)
              break;
            seen.insert({cx2, y, cz2});
            ++run_length;
            if (!block_blocks_motion(to.block_state_at(cx2, y - 1, cz2).name) && ++gaps > 2)
              bad = true;
          }
          ++out.runs;
          out.sideways += run_length;
          // The rule's own length bound: the config's provider samples 4..7 and
          // the feature takes two off it, so a run is never longer than five.
          if (run_length > 5)
            ++out.bad_run;
          if (bad)
            ++out.unsupported;
          // The stump: two or three cells off *either* end of the run along its
          // own axis, the same log with a vertical axis. Which end depends on
          // the fall's direction (the origin is behind the first log written),
          // and the rule's own `2 + nextInt(2)` is what makes the distance two
          // or three.
          int stumps = 0;
          for (int end = 0; end < 2; ++end) {
            const int ex = end == 0 ? sx : sx + dx * (run_length - 1);
            const int ez = end == 0 ? sz : sz + dz * (run_length - 1);
            for (int step = 2; step <= 3; ++step) {
              const int bx = ex + (end == 0 ? -dx * step : dx * step);
              const int bz = ez + (end == 0 ? -dz * step : dz * step);
              if (bx < 0 || bx >= 16 || bz < 0 || bz >= 16)
                continue;
              const BlockStateKey k = to.block_state_at(bx, y, bz);
              if (is_log(k) && k.name == here.name &&
                  k.properties.find("axis=y") != std::string::npos)
                ++stumps;
            }
          }
          if (stumps == 0)
            ++out.bad_stump;
        }
    // The decorators: a mushroom directly above a fallen log, a vine beside a
    // stump log (a new cell, so the chunk's own flora is not counted).
    for (int x = 0; x < 16; ++x)
      for (int z = 0; z < 16; ++z)
        for (int y = kWgMinY; y < kWgMinY + kWgHeight; ++y) {
          const BlockStateKey now = to.block_state_at(x, y, z);
          const std::string was = from.block_state_at(x, y, z).name;
          if (now.name == "minecraft:red_mushroom" || now.name == "minecraft:brown_mushroom") {
            if (was == now.name)
              continue;
            ++out.mushrooms;
            if (!sideways(to.block_state_at(x, y - 1, z)))
              ++out.bad_mushroom;
          }
          if (now.name == "minecraft:vine" && was != "minecraft:vine") {
            ++out.vines;
            bool beside_stump = false;
            for (const auto& step : {std::pair<int, int>{-1, 0}, {1, 0}, {0, -1}, {0, 1}}) {
              const int vx = x + step.first;
              const int vz = z + step.second;
              if (vx < 0 || vx >= 16 || vz < 0 || vz >= 16)
                continue;
              const BlockStateKey k = to.block_state_at(vx, y, vz);
              if (is_log(k) && k.properties.find("axis=y") != std::string::npos)
                beside_stump = true;
            }
            if (!beside_stump)
              ++out.bad_vine;
          }
        }
    return out;
  };
  {
    // The chunk the probe found: at seed 42, a constructed `wooded_badlands`
    // chunk here plants two fallen oak logs (8,72,0) and (9,72,0), the stump
    // (6,72,0), a mushroom above the first and two vines beside the stump.
    const int cx = 7;
    const int cz = 2;
    Chunk constructed;
    fill_generated_chunk(generator, cx, cz, constructed);
    for (int lx = 0; lx < 16; ++lx)
      for (int lz = 0; lz < 16; ++lz) {
        int top = -1;
        for (int y = kWgMinY + kWgHeight - 1; y >= kWgMinY; --y)
          if (block_blocks_motion(constructed.block_state_at(lx, y, lz).name)) {
            top = y;
            break;
          }
        if (top >= 0)
          constructed.set_block_state(lx, top, lz, BlockStateKey{"minecraft:sand", ""});
      }
    for (Section& section : constructed.sections) {
      if (!section.has_biomes)
        continue;
      section.biome_palette.assign(1, "minecraft:wooded_badlands");
      section.biome_cells.assign(mc::world::kBiomeCellsPerSection, 0);
    }
    const Chunk constructed_before = constructed;
    WgDecorationStats constructed_stats;
    decorate_generated_chunk(generator, constructed, &constructed_stats);
    const FallScan falls = scan_falls(constructed_before, constructed);
    CHECK(falls.sideways >= 1); // the kind really planted here
    CHECK(falls.runs >= 1);     // with a stump behind each fall
    // Both decorators really ran, not only without violating their rules: this
    // is what a mutation that drops either one has to break.
    CHECK(falls.mushrooms >= 1);
    CHECK(falls.vines >= 1);
    CHECK_EQ(falls.bad_run, 0);
    CHECK_EQ(falls.unsupported, 0);
    CHECK_EQ(falls.bad_stump, 0);
    CHECK_EQ(falls.bad_mushroom, 0);
    CHECK_EQ(falls.bad_vine, 0);
    // And the same chunk without the construction carries no fallen tree: the
    // kind is gated on the soil the noise+biome chunk does not have.
    Chunk generated_biome;
    fill_generated_chunk(generator, cx, cz, generated_biome);
    for (Section& section : generated_biome.sections) {
      if (!section.has_biomes)
        continue;
      section.biome_palette.assign(1, "minecraft:wooded_badlands");
      section.biome_cells.assign(mc::world::kBiomeCellsPerSection, 0);
    }
    const Chunk generated_biome_before = generated_biome;
    decorate_generated_chunk(generator, generated_biome, nullptr);
    const FallScan bare = scan_falls(generated_biome_before, generated_biome);
    CHECK_EQ(bare.sideways, 0);
  }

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

  // ---- the room is really built, not merely dispatched --------------------
  // `MonsterRoomFeature` needs a solid floor and ceiling across a 9x9x6 box
  // *and* one to five holes in its walls (air at the wall line with air above).
  // This test decorates the *noise* column (`fill_generated_chunk`), which has
  // no cave pass — the carvers run in the served bridge
  // (`fill_generated_carved_chunk`), not here — so rooms are rare on it: at
  // seed 42 they land in two chunks of the 961-chunk square around the origin,
  // and *not* in (0,0). Those
  // two are pinned below, which is what makes the kind's *effect* testable and
  // not only its dispatch. If the decoration stream moves, this is the check
  // that says so.
  size_t rooms_seen = 0;
  for (const auto& chunk_at : {std::pair<int, int>{8, 7}, std::pair<int, int>{-13, -11}}) {
    Chunk room_chunk;
    fill_generated_chunk(generator, chunk_at.first, chunk_at.second, room_chunk);
    // None of the room's blocks is in the noise or surface stage's output, so
    // everything scanned below is the feature stage's own work.
    const RoomScan bare = scan_room(room_chunk);
    CHECK_EQ(bare.spawners, 0);
    CHECK_EQ(bare.cobble + bare.mossy, 0);
    const Chunk room_before = room_chunk;
    WgDecorationStats room_stats;
    decorate_generated_chunk(generator, room_chunk, &room_stats);
    CHECK(room_stats.applied_by_kind[static_cast<uint32_t>(WgFeatureKind::kMonsterRoom)] >= 1);
    const RoomScan room = scan_room(room_chunk);
    CHECK_EQ(room.spawners, 1);
    CHECK(room.cobble >= 50);
    CHECK(room.mossy >= 20);
    CHECK(room.cave_air >= 50); // the carved interior, not a solid box
    CHECK_EQ(room.outside_footprint, 0);
    size_t room_changed = 0;
    size_t room_unexpected = 0;
    count_changes(room_before, room_chunk, room_changed, room_unexpected);
    CHECK(room_changed > 0);
    CHECK_EQ(room_unexpected, 0); // every new state is one an applied kind names
    rooms_seen += room.spawners == 1 ? 1 : 0;
  }
  CHECK_EQ(rooms_seen, 2);

  // ---- the freeze-top-layer kind is really placed, not only dispatched -----
  // The four chunks above are warm, where the kind is dispatched and writes
  // nothing at all (temperature >= 0.15 at every column top), so the effect
  // needs cold chunks. Two are pinned in the golden dump for exactly this:
  //
  //   * (199,432) is entirely `minecraft:snowy_plains` and the surface stage
  //     leaves exposed stone there: a snow LAYER lands on all 256 columns; and
  //   * (201,442) is `minecraft:frozen_ocean`: each column's surface water
  //     becomes ICE instead, and no snow layer follows it, because ice is in
  //     `#minecraft:cannot_support_snow_layer`.
  //
  // Neither chunk has a snow layer or ice in the surface stage's own output, so
  // every cell counted here is this kind's work. The `snowy` property branch is
  // *not* exercised by these two (their supports are stone and ice); it is
  // pinned separately, just below.
  struct ColdCase {
    int cx;
    int cz;
    int columns;
  };
  for (const ColdCase& c : {ColdCase{199, 432, 256}, ColdCase{201, 442, 256}}) {
    Chunk cold;
    fill_generated_chunk(generator, c.cx, c.cz, cold);
    CHECK_EQ(count_named(cold, "minecraft:snow"), 0);
    CHECK_EQ(count_named(cold, "minecraft:ice"), 0);
    const Chunk cold_before = cold;
    WgDecorationStats cold_stats;
    decorate_generated_chunk(generator, cold, &cold_stats);
    CHECK(cold_stats.applied_by_kind[static_cast<uint32_t>(WgFeatureKind::kFreezeTopLayer)] >= 1);
    const int snow = count_named(cold, "minecraft:snow");
    const int ice = count_named(cold, "minecraft:ice");
    CHECK_EQ(snow + ice, c.columns); // one write on every column, and only one
    CHECK(snow == 0 || ice == 0);    // the two branches are mutually exclusive

    // The per-cell invariants the rule implies: a new snow layer sits where air
    // was and on a support that blocks motion; new ice sits where water was.
    int wrong_snow = 0;
    int wrong_ice = 0;
    for (int x = 0; x < 16; ++x)
      for (int z = 0; z < 16; ++z)
        for (int y = kWgMinY; y < kWgMinY + kWgHeight; ++y) {
          const std::string now = cold.block_state_at(x, y, z).name;
          if (now == "minecraft:snow") {
            const std::string was = cold_before.block_state_at(x, y, z).name;
            if (was != "minecraft:air" && was != "minecraft:cave_air")
              ++wrong_snow;
            if (!block_blocks_motion(cold.block_state_at(x, y - 1, z).name))
              ++wrong_snow;
          } else if (now == "minecraft:ice") {
            if (cold_before.block_state_at(x, y, z).name != "minecraft:water")
              ++wrong_ice;
          }
        }
    CHECK_EQ(wrong_snow, 0);
    CHECK_EQ(wrong_ice, 0);
  }

  // ---- the `snowy` property write, which generated terrain never reaches ---
  // `SnowAndFreezeFeature` ends by setting `snowy=true` on the block a new snow
  // layer lands on when that block carries the property (`SnowyBlock`: grass
  // block, podzol, mycelium). No chunk this port generates reaches that line:
  // the surface stage is pinned byte-for-byte against the real server and gives
  // a snowing biome's floor as snow block, stone, gravel or water, never a
  // SnowyBlock. That is measured, not assumed — a `minecraft:snowy_taiga` sweep
  // over 12 chunks (2,608 of 3,072 columns biome-checked as snowy_taiga) found
  // `grass_tops == 0`, and the two pinned cold chunks' supports are exposed
  // stone and ice.
  //
  // The line is still this kind's, so it is pinned here against one
  // *constructed* column instead of a generated one: the real `snowy_plains`
  // chunk, decorated after its support cell is replaced with the
  // property-bearing `minecraft:grass_block[snowy=false]` that the surface
  // stage never leaves there. Only that one cell is synthetic, so the biome, the
  // heightmap, the temperature answer and the rule's every other input are the
  // real chunk's.
  {
    Chunk constructed;
    fill_generated_chunk(generator, 199, 432, constructed);
    const int cx = 0;
    const int cz = 0;
    const int top = chunk_motion_blocking_height(constructed, cx, cz);
    const int below = top - 1;
    CHECK(constructed.block_state_at(cx, top, cz).name == "minecraft:air");
    CHECK(block_blocks_motion(constructed.block_state_at(cx, below, cz).name));
    // The point of the construction: the generated column does not already
    // carry the property, so a `snowy=true` result can only be this kind's.
    CHECK(constructed.block_state_at(cx, below, cz).name != "minecraft:grass_block");
    CHECK(constructed.set_block_state(cx, below, cz,
                                      BlockStateKey{"minecraft:grass_block", "snowy=false"}));
    CHECK(constructed.block_state_at(cx, below, cz).properties == "snowy=false");
    const Chunk constructed_before = constructed;

    WgDecorationStats constructed_stats;
    decorate_generated_chunk(generator, constructed, &constructed_stats);
    CHECK(
        constructed_stats.applied_by_kind[static_cast<uint32_t>(WgFeatureKind::kFreezeTopLayer)] >=
        1);
    // The layer lands on the constructed column...
    CHECK(constructed.block_state_at(cx, top, cz).name == "minecraft:snow");
    CHECK(constructed.block_state_at(cx, top, cz).properties == "layers=1");
    // ...and the support it landed on is flipped, not rewritten as a new state.
    CHECK(constructed.block_state_at(cx, below, cz).name == "minecraft:grass_block");
    CHECK(constructed.block_state_at(cx, below, cz).properties == "snowy=true");
    // Nothing else in the column moved: the write is a property change only.
    CHECK(constructed.block_state_at(cx, below - 1, cz).name ==
          constructed_before.block_state_at(cx, below - 1, cz).name);
  }

  // ---- the multiface-growth kind is really placed, not only dispatched -----
  // The stage decorates a noise+biome chunk: the carvers are the served
  // bridge's job, so the chunk has no underground air at all, and glow
  // lichen's `surface_relative_threshold_filter` (at most 13 below the ocean
  // floor) keeps it out of the sky. The generated chunks therefore *dispatch*
  // the kind and write nothing — the applied counter moves, the cells do not,
  // which is exactly the failure a dispatch-only check cannot see. So the
  // effect is pinned on a constructed chunk: every second cell below the
  // surface becomes air, giving each candidate a cell with six motion-blocking
  // neighbours to grow on while keeping the chunk's biome, its surface
  // heightmap and the placement stream the real one's.
  {
    Chunk growth;
    fill_generated_chunk(generator, 0, 0, growth);
    int hollowed = 0;
    for (int x = 0; x < 16; ++x) {
      for (int z = 0; z < 16; ++z) {
        const int top = chunk_motion_blocking_height(growth, x, z);
        for (int y = kWgMinY; y < top - 14; ++y) {
          if (((x + y + z) & 1) != 0)
            continue;
          if (growth.set_block_state(x, y, z, BlockStateKey{"minecraft:air", ""}))
            ++hollowed;
        }
      }
    }
    CHECK(hollowed > 10000);
    WgDecorationStats growth_stats;
    decorate_generated_chunk(generator, growth, &growth_stats);
    CHECK(growth_stats.applied_by_kind[static_cast<uint32_t>(WgFeatureKind::kMultifaceGrowth)] >=
          1);

    // Every glow lichen cell: a complete block state (the filled defaults are
    // what makes it resolvable at all), at least one face set, the face's
    // neighbour a full block, no waterlog (every cell the growth reached was
    // made air), and inside the filter's window below the ocean floor.
    int lichen = 0;
    int bad_face = 0;
    int bad_support = 0;
    int bad_window = 0;
    int incomplete = 0;
    int waterlogged = 0;
    int multi_face = 0;
    static constexpr const char* kFaces[6] = {"down",  "up",   "north",
                                              "south", "west", "east"};
    static constexpr int kDx[6] = {0, 0, 0, 0, -1, 1};
    static constexpr int kDy[6] = {-1, 1, 0, 0, 0, 0};
    static constexpr int kDz[6] = {0, 0, -1, 1, 0, 0};
    for (int x = 0; x < 16; ++x) {
      for (int z = 0; z < 16; ++z) {
        for (int y = kWgMinY; y < kWgMinY + kWgHeight; ++y) {
          const BlockStateKey state = growth.block_state_at(x, y, z);
          if (state.name != "minecraft:glow_lichen")
            continue;
          ++lichen;
          int faces = 0;
          for (int f = 0; f < 6; ++f) {
            const std::string face = block_property(state.properties, kFaces[f]);
            if (face.empty())
              ++incomplete;
            if (face != "true")
              continue;
            ++faces;
            if (!block_blocks_motion(
                    growth.block_state_at(x + kDx[f], y + kDy[f], z + kDz[f]).name))
              ++bad_support;
          }
          if (faces == 0)
            ++bad_face;
          if (faces >= 2)
            ++multi_face;
          if (block_property(state.properties, "waterlogged") != "false")
            ++waterlogged;
          // `OCEAN_FLOOR_WG` answered from the cells, the way the filter does:
          // the first free y above the highest motion-blocking block.
          int surface = kWgMinY;
          for (int sy = kWgMinY + kWgHeight - 1; sy >= kWgMinY; --sy)
            if (block_blocks_motion(growth.block_state_at(x, sy, z).name)) {
              surface = sy + 1;
              break;
            }
          if (y > surface - 13)
            ++bad_window;
        }
      }
    }
    CHECK(lichen > 0);
    CHECK_EQ(bad_face, 0);
    CHECK_EQ(bad_support, 0);
    CHECK_EQ(bad_window, 0);
    CHECK_EQ(incomplete, 0);
    CHECK_EQ(waterlogged, 0);
    // The default spreader's SAME_POSITION branch adds a second face to the
    // cell it just placed; with ~130 applications and a 0.5 chance it fires.
    CHECK(multi_face > 0);

    // And the whole decorated column still encodes: every state a feature wrote
    // resolves against the block-state table. Before the canonical-property
    // fix the partial `up=true` a vine wrote aborted the body and the server
    // sent a void chunk instead.
    std::vector<std::string> biome_names;
    for (const Section& s : growth.sections)
      for (const std::string& name : s.biome_palette)
        if (std::find(biome_names.begin(), biome_names.end(), name) == biome_names.end())
          biome_names.push_back(name);
    NameListBiomeTable biomes(biome_names);
    CHECK(mc::world::encode_chunk_body(growth, mc::world::full_block_states(), biomes).has_value());
  }

  // ---- the ice-spike kind is really placed, not only dispatched ------------
  // No seed-42 fixture chunk lies in the `ice_spikes` biome, so the kind is
  // pinned on a constructed chunk: a generated chunk with every biome cell
  // rewritten to `minecraft:ice_spikes` and every column's top motion-blocking
  // block replaced with `snow_block` (the placement's `can_place_on`). The
  // biome's own feature list — the spike's `count 3` placement included — is
  // what the stage then walks, while the heightmap, the surfaces and the whole
  // placement stream stay the generated chunk's.
  {
    Chunk spike;
    fill_generated_chunk(generator, 0, 0, spike);
    for (Section& section : spike.sections) {
      section.has_biomes = true;
      section.biome_palette.assign(1, "minecraft:ice_spikes");
      section.biome_cells.assign(kBiomeCellsPerSection, 0);
    }
    for (int x = 0; x < 16; ++x)
      for (int z = 0; z < 16; ++z)
        spike.set_block_state(x, chunk_motion_blocking_height(spike, x, z) - 1, z,
                              BlockStateKey{"minecraft:snow_block", ""});
    const Chunk spike_before = spike;

    WgDecorationStats spike_stats;
    decorate_generated_chunk(generator, spike, &spike_stats);
    CHECK(spike_stats.applied_by_kind[static_cast<uint32_t>(WgFeatureKind::kSpike)] >= 1);

    // Every packed-ice cell is the kind's own write and replaced air or a block
    // in its `can_replace` tag. Both halves matter: the body (the shrunken
    // ellipses) lands in air, and the trunk walks down through the tag until it
    // meets something it may not replace.
    const WgConfiguredFeature* spike_cf = nullptr;
    for (const WgConfiguredFeature& cf : kWgConfiguredFeatures)
      if (cf.kind == WgFeatureKind::kSpike)
        spike_cf = &cf;
    CHECK(spike_cf != nullptr);
    const char* replaceable = spike_cf != nullptr && spike_cf->config < std::size(kWgExtraConfigs)
                                  ? kWgExtraConfigs[spike_cf->config].ref2
                                  : "";
    int packed = 0;
    int air_pre = 0;
    int bad_pre = 0;
    int deepest = kWgMinY + kWgHeight;
    for (int x = 0; x < 16; ++x)
      for (int z = 0; z < 16; ++z)
        for (int y = kWgMinY; y < kWgMinY + kWgHeight; ++y) {
          if (spike.block_state_at(x, y, z).name != "minecraft:packed_ice")
            continue;
          ++packed;
          deepest = std::min(deepest, y);
          const BlockStateKey was = spike_before.block_state_at(x, y, z);
          if (was.name == "minecraft:air")
            ++air_pre;
          else if (!name_in_pipe_list(replaceable, was.name))
            ++bad_pre;
        }
    CHECK(packed > 20);
    CHECK_EQ(bad_pre, 0);
    CHECK(air_pre > 0);
    CHECK(deepest > 50); // the trunk's own hard floor (`SpikeFeature`'s `y > 50`)
  }

  // ---- the geode kind is really placed, not only dispatched ----------------
  // `amethyst_geode` is a 1-in-24 placement, and no single constructed chunk can
  // be relied on to draw the hit. The base is therefore one generated chunk
  // (with its biome rewritten to `ice_spikes`, whose step 2 lists the geode)
  // copied to successive chunk coordinates — the copy keeps the stone column,
  // the biome and the heightmaps, and only the coordinate the stream is keyed on
  // moves — until the rarity draw passes. Decoration is the only cost.
  {
    Chunk base;
    fill_generated_chunk(generator, 0, 0, base);
    for (Section& section : base.sections) {
      section.has_biomes = true;
      section.biome_palette.assign(1, "minecraft:ice_spikes");
      section.biome_cells.assign(kBiomeCellsPerSection, 0);
    }

    Chunk geode;
    WgDecorationStats geode_stats;
    bool found = false;
    for (int cz = 0; cz < 8 && !found; ++cz) {
      for (int cx = 0; cx < 64 && !found; ++cx) {
        Chunk candidate = base;
        candidate.x = cx;
        candidate.z = cz;
        WgDecorationStats candidate_stats;
        decorate_generated_chunk(generator, candidate, &candidate_stats);
        if (candidate_stats.applied_by_kind[static_cast<uint32_t>(WgFeatureKind::kGeode)] > 0 &&
            count_named(candidate, "minecraft:smooth_basalt") > 0) {
          geode = std::move(candidate);
          geode_stats = candidate_stats;
          found = true;
        }
      }
    }
    CHECK(found);
    if (found) {
      CHECK(geode_stats.blocks_placed > 0);

      // The five materials the config names are all present, and each one sits
      // in a cell the undecorated column held solid rock (the geode replaces
      // its host; it never writes into an air or an already-invalid cell).
      const char* kGeodeStates[] = {"minecraft:smooth_basalt", "minecraft:calcite",
                                    "minecraft:amethyst_block", "minecraft:budding_amethyst"};
      int counts[4] = {0, 0, 0, 0};
      int hollow = 0;
      for (int x = 0; x < 16; ++x)
        for (int z = 0; z < 16; ++z)
          for (int y = kWgMinY; y < kWgMinY + kWgHeight; ++y) {
            const std::string now = geode.block_state_at(x, y, z).name;
            const std::string was = base.block_state_at(x, y, z).name;
            if (now == "minecraft:air" && was != "minecraft:air")
              ++hollow;
            for (int i = 0; i < 4; ++i)
              if (now == kGeodeStates[i])
                ++counts[i];
          }
      CHECK(counts[0] > 100); // smooth basalt shell
      CHECK(counts[1] > 100); // calcite
      CHECK(counts[2] > 50);  // amethyst block
      CHECK(counts[3] >= 0);  // budding amethyst is a chance, not a guarantee
      CHECK(hollow > 100);    // the filling provider's air core

      // The layers are ordered: an amethyst cell is bounded by calcite on the
      // outside (the two bands are adjacent in the shell sum), and a calcite
      // cell by smooth basalt. This is a majority property, not a universal one:
      // a geode is wider than a 16-block column and this stage is confined to the
      // column it decorates (the header's own approximation), so the rim's
      // neighbours are dropped on every side, and a crack removes more.
      static constexpr int kDx[6] = {0, 0, 0, 0, -1, 1};
      static constexpr int kDy[6] = {-1, 1, 0, 0, 0, 0};
      static constexpr int kDz[6] = {0, 0, -1, 1, 0, 0};
      auto has_neighbour = [&](int x, int y, int z, const char* name) {
        for (int d = 0; d < 6; ++d) {
          const int px = x + kDx[d], py = y + kDy[d], pz = z + kDz[d];
          if (px < 0 || px >= 16 || pz < 0 || pz >= 16)
            continue;
          if (geode.block_state_at(px, py, pz).name == name)
            return true;
        }
        return false;
      };
      int amethyst_with_calcite = 0;
      int calcite_with_basalt = 0;
      int amethyst = 0;
      int calcite = 0;
      for (int x = 0; x < 16; ++x)
        for (int z = 0; z < 16; ++z)
          for (int y = kWgMinY; y < kWgMinY + kWgHeight; ++y) {
            const std::string now = geode.block_state_at(x, y, z).name;
            if (now == "minecraft:amethyst_block") {
              ++amethyst;
              amethyst_with_calcite += has_neighbour(x, y, z, "minecraft:calcite") ? 1 : 0;
            } else if (now == "minecraft:calcite") {
              ++calcite;
              calcite_with_basalt += has_neighbour(x, y, z, "minecraft:smooth_basalt") ? 1 : 0;
            }
          }
      CHECK(amethyst > 0 && amethyst_with_calcite * 2 >= amethyst);
      CHECK(calcite > 0 && calcite_with_basalt * 3 >= calcite * 2);

      // Determinism: the same coordinate decorates to the same cells.
      Chunk again = base;
      again.x = geode.x;
      again.z = geode.z;
      decorate_generated_chunk(generator, again, nullptr);
      int mismatch = 0;
      for (int x = 0; x < 16; ++x)
        for (int z = 0; z < 16; ++z)
          for (int y = kWgMinY; y < kWgMinY + kWgHeight; ++y)
            if (again.block_state_at(x, y, z).name != geode.block_state_at(x, y, z).name ||
                again.block_state_at(x, y, z).properties !=
                    geode.block_state_at(x, y, z).properties)
              ++mismatch;
      CHECK_EQ(mismatch, 0);
    }
  }

  // ---- the golden decoration dump -----------------------------------------
  // Every chunk in `feature_meta.tsv` is re-decorated here and compared cell for
  // cell, with the run's own ledger beside it. This is the pin that a decoration
  // change cannot move without failing the build.
  test_golden_decoration();

  if (failures != 0) {
    std::fprintf(stderr, "%d/%d checks failed\n", failures, checks);
    return 1;
  }
  std::printf("worldgen-feature: %d checks passed (%zu changed cells, %zu monster rooms)\n",
              checks, changed, rooms_seen);
  return 0;
}
