// SPDX-License-Identifier: GPL-3.0-or-later
#include "world/registry.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <unordered_map>

#include "world/block_states.h"
#include "world/observed_block_states.h"

namespace mc::world {

std::optional<int32_t> StaticBlockStateTable::lookup(const BlockStateKey& key) const {
  for (const auto& [state, id] : states_)
    if (state == key)
      return id;
  return std::nullopt;
}

namespace {
// Hash table over the complete generated registry. Key = name + '\0' + props
// (neither field can contain NUL); 32366 entries built once at first use.
class HashBlockStateTable final : public BlockStateTable {
public:
  HashBlockStateTable() {
    map_.reserve(kBlockStateCount * 2);
    for (const GeneratedBlockState& e : kBlockStates) {
      std::string key(e.name);
      key.push_back('\0');
      key += e.props;
      map_.emplace(std::move(key), e.id);
    }
  }
  std::optional<int32_t> lookup(const BlockStateKey& key) const override {
    std::string k(key.name);
    k.push_back('\0');
    k += key.properties;
    const auto it = map_.find(k);
    if (it == map_.end()) return std::nullopt;
    return it->second;
  }

private:
  std::unordered_map<std::string, int32_t> map_;
};
}  // namespace

namespace {
// Concrete singleton the two public accessors share (so observed_block_states
// can merge its entries without losing the concrete type).
const StaticBlockStateTable& milestone_a_entries() {
  // Network block-state ids for protocol 776 / 26.2, byte-verified against
  // the committed fixture capture and minecraft-data 26.1 (see registry.h).
  static const StaticBlockStateTable table({
      {{"minecraft:air", ""}, 0},
      {{"minecraft:bedrock", ""}, 85},
      {{"minecraft:dirt", ""}, 10},
      {{"minecraft:grass_block", "snowy=false"}, 9},
  });
  return table;
}
}  // namespace

const BlockStateTable& milestone_a_block_states() {
  return milestone_a_entries();
}

const BlockStateTable& full_block_states() {
  static const HashBlockStateTable table;
  return table;
}

const BlockStateTable& observed_block_states() {
  // kObservedBlockStates and kObservedBlockStateIds are emitted in the same
  // (id, name, props) sort order, so index i of one corresponds to index i of
  // the other (see tools/map_states.py). The live-overworld capture never
  // cell-aligned on a bedrock cell (the spawn column's Y=-4 section drifted),
  // so fold the milestone-A hand table in too — it is byte-verified bedrock
  // ground truth from the flat fixture.
  static const StaticBlockStateTable table = [] {
    std::vector<std::pair<BlockStateKey, int32_t>> states;
    states.reserve(kObservedBlockStateCount + 4);
    const auto& extra = milestone_a_entries();
    // Observed ids win (same values for overlapping states anyway); the
    // milestone-A entries add byte-verified states the live capture never
    // cell-aligned on (bedrock), as long as they are not duplicates.
    for (int i = 0; i < kObservedBlockStateCount; ++i) {
      BlockStateKey key;
      key.name = kObservedBlockStates[i].first;
      key.properties = kObservedBlockStates[i].second;
      states.emplace_back(std::move(key), kObservedBlockStateIds[i]);
    }
    for (const auto& e : extra.entries()) {
      bool dup = false;
      for (const auto& [k, v] : states)
        if (k == e.first) {
          dup = true;
          break;
        }
      if (!dup) states.emplace_back(e);
    }
    return StaticBlockStateTable(std::move(states));
  }();
  return table;
}

std::optional<int32_t> NameListBiomeTable::lookup(const std::string& name) const {
  for (size_t i = 0; i < names_.size(); ++i)
    if (names_[i] == name)
      return static_cast<int32_t>(i);
  return std::nullopt;
}

} // namespace mc::world
