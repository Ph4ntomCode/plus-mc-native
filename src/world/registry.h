// SPDX-License-Identifier: GPL-3.0-or-later
//
// Concrete registry lookups for the chunk encoder (world/chunk.h interfaces).
//
// Milestone A ships a minimal block-state table covering exactly the states
// the committed flat-world fixture needs. Its ids are the *network* state ids
// (the palette values a vanilla 26.2 client expects) and were byte-verified
// two independent ways:
//   - the committed clientbound capture tests/fixtures/chunk_capture_26_flat.json
//     (taken from a live vanilla 26.2 server) carries palette [85,10,9,0]
//     for bedrock/dirt/grass_block/air, and
//   - minecraft-data 26.1 (protocol 775, same block registry) lists the same
//     ids: air 0, dirt 10, bedrock 85, grass_block default state 9
//     (snowy=false); grass_block's snowy=true state is 8.
// Milestone B replaces this hand list with the full generated registry (all
// ~10k states across every block, same BlockStateTable interface).
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "world/chunk.h"

namespace mc::world {

// Block-state table backed by a fixed list of (state, id) pairs. Linear scan
// lookup is fine for the handful of milestone-A states; the milestone-B full
// registry switches to a generated hash map behind the same interface.
class StaticBlockStateTable final : public BlockStateTable {
public:
  StaticBlockStateTable(std::vector<std::pair<BlockStateKey, int32_t>> states)
      : states_(std::move(states)) {}
  std::optional<int32_t> lookup(const BlockStateKey& key) const override;
  // The underlying (state, id) pairs, in table order (for table merging).
  const std::vector<std::pair<BlockStateKey, int32_t>>& entries() const {
    return states_;
  }

private:
  std::vector<std::pair<BlockStateKey, int32_t>> states_;
};

// The milestone-A block table (states present in the flat-world fixture).
// Returns a reference to a process-lifetime singleton.
const BlockStateTable& milestone_a_block_states();

// The full observed block table (src/world/observed_block_states.h, generated
// by tools/map_states.py from a live vanilla 26.2 overworld capture): 123
// (state, id) pairs whose ids are clientbound ground truth. Milestone-B
// stepping stone on the way to the complete generated registry.
const BlockStateTable& observed_block_states();

// Biome table resolving registry entry names to the wire ids the client was
// given during configuration. `names` must be the advertised worldgen/biome
// registry order (clientconfig/registries/worldgen_biome.txt); the lookup is
// the entry's index, exactly how the client interprets palette values.
class NameListBiomeTable final : public BiomeNameTable {
public:
  explicit NameListBiomeTable(std::vector<std::string> names)
      : names_(std::move(names)) {}
  std::optional<int32_t> lookup(const std::string& name) const override;

private:
  std::vector<std::string> names_;
};

} // namespace mc::world
