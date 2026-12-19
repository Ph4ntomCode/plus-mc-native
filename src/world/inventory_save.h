// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "world/item.h"
#include "world/nbt.h"
#include <filesystem>
#include <string>
#include <vector>
namespace mc::world {
inline constexpr const char* kInventoryStateFileName = "inventory.dat";
// UUID-keyed inventories. Revisions are session tokens and never persisted.
struct PlayerInventoryState {
  std::string uuid;
  std::vector<ItemStack> slots;
};
struct InventoryState {
  std::vector<PlayerInventoryState> players;
};
nbt::Value inventory_state_to_nbt(const InventoryState& state);
bool inventory_state_from_nbt(const nbt::Value& root, InventoryState* out);
bool write_inventory_state(const std::filesystem::path& world_dir, const InventoryState& state);
bool read_inventory_state(const std::filesystem::path& world_dir, InventoryState* out);
} // namespace mc::world
