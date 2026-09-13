// SPDX-License-Identifier: GPL-3.0-or-later
//
// Block-backed containers (Phase 3, milestone C): the container a block hosts,
// its size, and the menu the client must be told to draw for it.
//
// The menu id is the wire id of the `minecraft:menu` registry entry. Unlike the
// item/block/entity-type registries that registry is **not** synchronised with
// the client (it is absent from the configuration registry payload we send), so
// its ids are the static registration order in `MenuType` — the same rule that
// reproduces the two entity-type ids already verified byte-for-byte on the wire
// (`minecraft:player` = 156, `minecraft:item` = 71).
//
// Persistence rides on the chunk's verbatim `block_entities` list (see
// world/chunk.h). The only fields the server reads or writes are the item list
// ("Items"), which vanilla stores as `ContainerHelper.saveAllItems` ->
// `ItemStackWithSlot.CODEC`: `[{Slot: byte, id: string, count: int,
// components: {"minecraft:damage": int}}]`. Everything else in the compound is
// passed through untouched.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "world/inventory.h"
#include "world/nbt.h"

namespace mc::world {

// How a container block presents itself to a viewer.
struct ContainerSpec {
  int slots = 0;     // container slots (not counting the player inventory)
  int menu_id = 0;   // wire id of the MENU registry entry for open_screen
  const char* title; // default window title
};

// The spec for a block id, or nullopt when the block does not host a
// container. Covers the containers whose whole behaviour is "N slots in a
// grid" today; the furnace family is listed so it opens rather than places,
// even though its smelting tick arrives with milestone E.
std::optional<ContainerSpec> container_spec_for_block(std::string_view block);

// A block position in absolute world coordinates, ordered for std::map.
struct BlockPosKey {
  int x = 0;
  int y = 0;
  int z = 0;

  bool operator<(const BlockPosKey& o) const {
    if (x != o.x)
      return x < o.x;
    if (y != o.y)
      return y < o.y;
    return z < o.z;
  }
  bool operator==(const BlockPosKey&) const = default;
};

// The live contents of a block-backed container. Shared by every viewer of the
// position, which is what makes two players watching the same chest see the
// same screen.
struct BlockContainer {
  std::string block; // "minecraft:chest"
  ContainerSpec spec;
  Inventory inventory;
  BlockPosKey pos;

  BlockContainer(std::string block_id, ContainerSpec s, BlockPosKey p)
      : block(std::move(block_id)), spec(s), inventory(s.slots), pos(p) {}
};

// --- block-entity NBT (ContainerHelper / ItemStackWithSlot, 26.2) -----------

// True when the compound's x/y/z fields (all optional, defaulting to 0, like
// vanilla's `getIntOr`) name this position.
bool block_entity_at_pos(const nbt::Value& be, int x, int y, int z);

// Reads the "Items" list of a block-entity compound into a `size`-slot vector.
// Entries that are malformed, out of range, or name an item the registry does
// not know are skipped (the stack stays empty) rather than failing the load.
std::vector<ItemStack> read_block_entity_items(const nbt::Value& be, int size);

// Replaces (or adds) the "Items" list of `be`, writing one entry per non-empty
// slot in the layout above.
void write_block_entity_items(nbt::Value* be, const std::vector<ItemStack>& items);

// The compound vanilla writes for a container block entity: id, x, y, z and
// the Items list.
nbt::Value make_container_block_entity(std::string_view id, const BlockPosKey& pos,
                                       const std::vector<ItemStack>& items);

} // namespace mc::world
