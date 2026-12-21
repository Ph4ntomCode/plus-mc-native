// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "world/worldgen_fossil_table.h"
#include "world/worldgen_structure_piece_table.h"

namespace mc::world {

// Immutable after decode. Never serialize these resources to a PlusMC cache.
struct PieceLayout {
  std::vector<WgPieceBlock> blocks;
  std::vector<WgPieceJigsaw> connectors;
  std::vector<std::vector<uint16_t>> palettes;
};

// Decoded templates are shared-ownership snapshots: the bounded cache may evict
// a template at any time, while a caller holding the returned pointer keeps its
// data alive. The returned pointer is never null; an unavailable or failed
// template is a shared empty object.
using PieceLayoutPtr = std::shared_ptr<const PieceLayout>;
using FossilLayoutPtr = std::shared_ptr<const std::vector<WgFossilBlock>>;

// Cache accounting (all bytes are the cached entries' vector capacities, not
// allocator overhead). `budget`/`used` mirror `budget_bytes`/`used_bytes` for
// callers that used the short names.
struct InstalledTemplateCacheStats {
  std::size_t budget_bytes = 0;
  std::size_t used_bytes = 0;
  std::size_t entries = 0;
  std::uint64_t hits = 0;
  std::uint64_t misses = 0;
  std::uint64_t evictions = 0;
  std::size_t budget = 0;
  std::size_t used = 0;
};

bool installed_templates_available();
PieceLayoutPtr installed_piece(const WgPieceTemplate& t);
FossilLayoutPtr installed_fossil(const WgFossilTemplate& t);

// Test hooks: read accounting, drop every cached entry and reset the counters,
// or change the LRU budget (evicting down to it immediately).
InstalledTemplateCacheStats installed_template_cache_stats();
void installed_template_cache_clear_for_test();
void installed_template_cache_set_budget_for_test(std::size_t bytes);

} // namespace mc::world
