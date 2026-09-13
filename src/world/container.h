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
  int slots = 0;          // container slots of *one* block (not the player inventory)
  int menu_id = 0;        // wire id of the MENU registry entry for open_screen
  int double_menu_id = 0; // menu id when two of these join (0 = never joins)
  const char* title;      // default window title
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

// True for the blocks that join into a double block (vanilla only has the
// chest family today): same name, same facing, both single -> one 9x6 menu.
bool is_double_block(std::string_view block);

// The position of the other half of a chest whose *state properties* say
// `type=left|right`, or nullopt for `type=single`/an unknown property set.
// Vanilla's ChestBlock.getConnectedDirection: LEFT -> facing clockwise,
// RIGHT -> facing counter-clockwise.
std::optional<BlockPosKey> chest_partner_pos(const BlockPosKey& pos, std::string_view props);

// True when `props` report the given chest type ("single", "left", "right").
bool chest_type_is(std::string_view props, std::string_view type);

// The `facing=` value of a chest state's properties ("" when absent).
std::string chest_facing(std::string_view props);

// The `waterlogged=` value of a state's properties (false when absent).
bool chest_waterlogged(std::string_view props);

// The state properties of a chest with the given canonical facing and type,
// e.g. chest_props("north", "left", false) -> "facing=north,type=left,waterlogged=false".
std::string chest_props(std::string_view facing, std::string_view type, bool waterlogged);

// --- placement geometry (vanilla's Direction helpers) -----------------------

// The horizontal direction a yaw points at (Direction.fromYRot): "south" at 0,
// "west" at 90, "north" at 180, "east" at 270.
std::string horizontal_direction(float yaw);

// The facing a horizontal block gets when placed by a player looking along
// `yaw` (BlockPlaceContext.getHorizontalDirection().getOpposite(): a block
// faces the player who placed it).
std::string placement_facing(float yaw);

// Direction.getClockWise / getCounterClockWise for the four horizontals
// (NORTH -> EAST -> SOUTH -> WEST).
std::string clockwise_direction(std::string_view facing);
std::string counter_clockwise_direction(std::string_view facing);

// The (dx, dz) step of a horizontal direction name (0, 0 for anything else).
void horizontal_step(std::string_view facing, int* dx, int* dz);

// The live contents of a block-backed container. Shared by every viewer of the
// position, which is what makes two players watching the same chest see the
// same screen.
//
// A double chest is *one* container spanning two blocks (`parts`), exactly like
// vanilla's CompoundContainer over the two block entities: slots
// [0, spec.slots) live in parts[0] and the next spec.slots in parts[1]. Both
// positions share this object, so either half opens the same screen, and
// breaking one half keeps the other half's items.
struct BlockContainer {
  std::string block; // "minecraft:chest"
  ContainerSpec spec;
  Inventory inventory;
  std::vector<BlockPosKey> parts; // 1, or 2 for a double chest (menu order)

  BlockContainer(std::string block_id, ContainerSpec s, std::vector<BlockPosKey> p)
      : block(std::move(block_id)), spec(s), inventory(s.slots * static_cast<int>(p.size())),
        parts(std::move(p)) {}

  int total_slots() const {
    return spec.slots * static_cast<int>(parts.size());
  }
  int menu_id() const {
    return parts.size() > 1 ? spec.double_menu_id : spec.menu_id;
  }
  bool is_double() const {
    return parts.size() > 1;
  }
  // Index of `pos` in parts, or -1 when this position is not part of it.
  int part_index(const BlockPosKey& pos) const {
    for (size_t i = 0; i < parts.size(); ++i)
      if (parts[i] == pos)
        return static_cast<int>(i);
    return -1;
  }
  // The stacks of one part, in its own slot numbering (0..spec.slots-1).
  std::vector<ItemStack> part_items(int index) const;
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
