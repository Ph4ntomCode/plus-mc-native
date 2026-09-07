// SPDX-License-Identifier: GPL-3.0-or-later
#include "world/registry.h"

#include <algorithm>

namespace mc::world {

std::optional<int32_t> StaticBlockStateTable::lookup(const BlockStateKey& key) const {
  for (const auto& [state, id] : states_)
    if (state == key)
      return id;
  return std::nullopt;
}

const BlockStateTable& milestone_a_block_states() {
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

std::optional<int32_t> NameListBiomeTable::lookup(const std::string& name) const {
  for (size_t i = 0; i < names_.size(); ++i)
    if (names_[i] == name)
      return static_cast<int32_t>(i);
  return std::nullopt;
}

} // namespace mc::world
