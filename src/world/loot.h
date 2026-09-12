// SPDX-License-Identifier: GPL-3.0-or-later
//
// Block drops (Phase 2 milestone F). Resolves what a block break yields from
// the generated table in world/block_drops.h, which
// tools/gen_block_drops.py flattens out of the vanilla 26.2 loot tables under
// a documented model (bare hands, no enchantments, no shears).
//
// Two decisions happen here:
//   1. Tool gate — the vanilla needs_{stone,iron,diamond}_tool block tags say
//      which blocks only drop to the correct pickaxe. Bare hands (or a
//      pickaxe of too low a tier, or a non-pickaxe) yield nothing.
//   2. Loot rules — each rule belongs to a loot pool; the first rule in a
//      pool whose property requirements match the broken block's actual state
//      wins, and chance-based rules are only honoured for the block's first
//      pool (so leaves drop a sapling, not a sapling *and* a stick *and* an
//      apple).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "world/chunk.h"

namespace mc::world {

struct BlockDrop {
  std::string item;  // "minecraft:cobblestone"
  int32_t count = 1;
};

// Items a break of `state` with `held_item` yields, in loot-pool order.
// `held_item` is a namespaced item name ("" = bare hands). Empty when the
// break yields nothing (no loot table, tool gate, or no matching rule).
std::vector<BlockDrop> resolve_block_drops(const BlockStateKey& state,
                                          const std::string& held_item);

// Pickaxe tier an item provides: 0 = not a pickaxe, 1 = wooden/golden,
// 2 = stone, 3 = iron, 4 = diamond, 5 = netherite. Mirrors the vanilla tool
// tiers; only the mining tier matters here (there is no durability model yet).
int held_pickaxe_tier(const std::string& held_item);

// Minimum pickaxe tier a block needs to drop at all. 0 = drops bare-handed;
// 1..5 = needs a pickaxe of that tier or better; 6 = the block requires a tool
// this model does not provide (shovel/shears/sword, e.g. snow, cobweb), so
// nothing ever satisfies it. Derived from vanilla's code-side
// requiresCorrectToolForDrops flag plus the needs_*_tool tier tags
// (tools/gen_block_drops.py); see world/block_drops.h.
int block_min_pickaxe_tier(const std::string& block_name);

} // namespace mc::world
