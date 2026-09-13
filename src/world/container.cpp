// SPDX-License-Identifier: GPL-3.0-or-later
#include "world/container.h"

#include <array>
#include <cmath>
#include <utility>

#include "world/item.h"

namespace mc::world {
namespace {

// Menu ids from the static `MenuType` registration order (see the header for
// why these are static ids).
constexpr int kMenuGeneric9x3 = 2;
constexpr int kMenuGeneric9x6 = 5;
constexpr int kMenuGeneric3x3 = 6;
constexpr int kMenuBlastFurnace = 10;
constexpr int kMenuBrewingStand = 11;
constexpr int kMenuFurnace = 14;
constexpr int kMenuHopper = 16;
constexpr int kMenuShulkerBox = 20;
constexpr int kMenuSmoker = 22;

struct Entry {
  std::string_view block;
  ContainerSpec spec;
};

constexpr Entry kContainers[] = {
    // Chests: one 9x3 menu, or a 9x6 one when two of them join
    // (ChestMenu.threeRows / ChestMenu.sixRows). Barrels do not join.
    {"minecraft:chest", {27, kMenuGeneric9x3, kMenuGeneric9x6, "Chest"}},
    {"minecraft:trapped_chest", {27, kMenuGeneric9x3, kMenuGeneric9x6, "Trapped Chest"}},
    {"minecraft:barrel", {27, kMenuGeneric9x3, 0, "Barrel"}},
    // Shulker boxes (all 17 colours share the menu and size).
    {"minecraft:shulker_box", {27, kMenuShulkerBox, 0, "Shulker Box"}},
    {"minecraft:white_shulker_box", {27, kMenuShulkerBox, 0, "Shulker Box"}},
    {"minecraft:orange_shulker_box", {27, kMenuShulkerBox, 0, "Shulker Box"}},
    {"minecraft:magenta_shulker_box", {27, kMenuShulkerBox, 0, "Shulker Box"}},
    {"minecraft:light_blue_shulker_box", {27, kMenuShulkerBox, 0, "Shulker Box"}},
    {"minecraft:yellow_shulker_box", {27, kMenuShulkerBox, 0, "Shulker Box"}},
    {"minecraft:lime_shulker_box", {27, kMenuShulkerBox, 0, "Shulker Box"}},
    {"minecraft:pink_shulker_box", {27, kMenuShulkerBox, 0, "Shulker Box"}},
    {"minecraft:gray_shulker_box", {27, kMenuShulkerBox, 0, "Shulker Box"}},
    {"minecraft:light_gray_shulker_box", {27, kMenuShulkerBox, 0, "Shulker Box"}},
    {"minecraft:cyan_shulker_box", {27, kMenuShulkerBox, 0, "Shulker Box"}},
    {"minecraft:purple_shulker_box", {27, kMenuShulkerBox, 0, "Shulker Box"}},
    {"minecraft:blue_shulker_box", {27, kMenuShulkerBox, 0, "Shulker Box"}},
    {"minecraft:brown_shulker_box", {27, kMenuShulkerBox, 0, "Shulker Box"}},
    {"minecraft:green_shulker_box", {27, kMenuShulkerBox, 0, "Shulker Box"}},
    {"minecraft:red_shulker_box", {27, kMenuShulkerBox, 0, "Shulker Box"}},
    {"minecraft:black_shulker_box", {27, kMenuShulkerBox, 0, "Shulker Box"}},
    // Dispensers and droppers are a 3x3.
    {"minecraft:dispenser", {9, kMenuGeneric3x3, 0, "Dispenser"}},
    {"minecraft:dropper", {9, kMenuGeneric3x3, 0, "Dropper"}},
    {"minecraft:hopper", {5, kMenuHopper, 0, "Hopper"}},
    // Furnace family: 3 slots (input, fuel, output). The smelting tick lands
    // with milestone E; the screen and its contents work now.
    {"minecraft:furnace", {3, kMenuFurnace, 0, "Furnace"}},
    {"minecraft:blast_furnace", {3, kMenuBlastFurnace, 0, "Blast Furnace"}},
    {"minecraft:smoker", {3, kMenuSmoker, 0, "Smoker"}},
    {"minecraft:brewing_stand", {5, kMenuBrewingStand, 0, "Brewing Stand"}},
};

} // namespace

std::optional<ContainerSpec> container_spec_for_block(std::string_view block) {
  for (const Entry& e : kContainers)
    if (e.block == block)
      return e.spec;
  return std::nullopt;
}

std::vector<ItemStack> BlockContainer::part_items(int index) const {
  std::vector<ItemStack> out;
  if (index < 0 || index >= static_cast<int>(parts.size()))
    return out;
  const int base = index * spec.slots;
  out.reserve(static_cast<size_t>(spec.slots));
  for (int i = 0; i < spec.slots; ++i)
    out.push_back(inventory.get(base + i));
  return out;
}

bool is_double_block(std::string_view block) {
  auto spec = container_spec_for_block(block);
  return spec && spec->double_menu_id != 0;
}

namespace {
// The value of `key` in a canonical "a=1,b=2" properties string.
std::string prop_value(std::string_view props, std::string_view key) {
  size_t pos = 0;
  while (pos < props.size()) {
    size_t comma = props.find(',', pos);
    if (comma == std::string_view::npos)
      comma = props.size();
    std::string_view pair = props.substr(pos, comma - pos);
    size_t eq = pair.find('=');
    if (eq != std::string_view::npos && pair.substr(0, eq) == key)
      return std::string(pair.substr(eq + 1));
    pos = comma + 1;
  }
  return {};
}
} // namespace

bool chest_type_is(std::string_view props, std::string_view type) {
  return prop_value(props, "type") == type;
}

std::string chest_facing(std::string_view props) {
  return prop_value(props, "facing");
}

bool chest_waterlogged(std::string_view props) {
  return prop_value(props, "waterlogged") == "true";
}

std::optional<BlockPosKey> chest_partner_pos(const BlockPosKey& pos, std::string_view props) {
  const std::string type = prop_value(props, "type");
  const std::string facing = prop_value(props, "facing");
  if (facing.empty() || (type != "left" && type != "right"))
    return std::nullopt;
  // Vanilla's ChestBlock.getConnectedDirection. Horizontal directions, so
  // clockwise is NORTH -> EAST -> SOUTH -> WEST.
  //   left  -> facing clockwise
  //   right -> facing counter-clockwise
  int dx = 0, dz = 0;
  if (facing == "north") {
    dx = (type == "left") ? 1 : -1;
  } else if (facing == "south") {
    dx = (type == "left") ? -1 : 1;
  } else if (facing == "west") {
    dz = (type == "left") ? -1 : 1;
  } else { // east
    dz = (type == "left") ? 1 : -1;
  }
  return BlockPosKey{pos.x + dx, pos.y, pos.z + dz};
}

std::string chest_props(std::string_view facing, std::string_view type, bool waterlogged) {
  std::string out = "facing=";
  out += facing;
  out += ",type=";
  out += type;
  out += waterlogged ? ",waterlogged=true" : ",waterlogged=false";
  return out;
}

std::string horizontal_direction(float yaw) {
  // Direction.fromYRot: floor(yaw / 90 + 0.5) & 3 into BY_2D_DATA
  // = {SOUTH, WEST, NORTH, EAST}.
  const int index = static_cast<int>(std::floor(yaw / 90.0f + 0.5f)) & 3;
  static constexpr const char* kBy2d[] = {"south", "west", "north", "east"};
  return kBy2d[index];
}

std::string placement_facing(float yaw) {
  // BlockPlaceContext.getHorizontalDirection().getOpposite(): a block faces the
  // player who placed it.
  const std::string dir = horizontal_direction(yaw);
  if (dir == "north")
    return "south";
  if (dir == "south")
    return "north";
  if (dir == "east")
    return "west";
  return "east";
}

std::string clockwise_direction(std::string_view facing) {
  if (facing == "north")
    return "east";
  if (facing == "east")
    return "south";
  if (facing == "south")
    return "west";
  return "north";
}

std::string counter_clockwise_direction(std::string_view facing) {
  if (facing == "north")
    return "west";
  if (facing == "west")
    return "south";
  if (facing == "south")
    return "east";
  return "north";
}

void horizontal_step(std::string_view facing, int* dx, int* dz) {
  *dx = 0;
  *dz = 0;
  if (facing == "north")
    *dz = -1;
  else if (facing == "south")
    *dz = 1;
  else if (facing == "west")
    *dx = -1;
  else if (facing == "east")
    *dx = 1;
}

bool block_entity_at_pos(const nbt::Value& be, int x, int y, int z) {
  if (be.type != nbt::Tag::Compound)
    return false;
  auto read = [&](const char* name, int fallback) -> int {
    const nbt::Value* v = nbt::child(be, name);
    if (v == nullptr)
      return fallback;
    auto iv = nbt::as_int(*v);
    return iv ? static_cast<int>(*iv) : fallback;
  };
  return read("x", 0) == x && read("y", 0) == y && read("z", 0) == z;
}

namespace {

// One `ItemStackWithSlot` entry: Slot, id, count, and the damage component when
// the stack is worn.
nbt::Value item_to_nbt(const ItemStack& stack, int slot) {
  using namespace nbt;
  std::vector<std::pair<std::string, Value>> fields;
  fields.emplace_back("Slot", make_byte(static_cast<int8_t>(slot)));
  fields.emplace_back("id", make_string(std::string(ItemRegistry::instance().name_of(stack.item))));
  fields.emplace_back("count", make_int(stack.count));
  if (stack.damage > 0) {
    std::vector<std::pair<std::string, Value>> comps;
    comps.emplace_back("minecraft:damage", make_int(stack.damage));
    fields.emplace_back("components", make_compound(std::move(comps)));
  }
  return make_compound(std::move(fields));
}

} // namespace

std::vector<ItemStack> read_block_entity_items(const nbt::Value& be, int size) {
  std::vector<ItemStack> out(static_cast<size_t>(size > 0 ? size : 0));
  const nbt::Value* items = nbt::child(be, "Items");
  if (items == nullptr || items->type != nbt::Tag::List)
    return out;
  const auto& registry = ItemRegistry::instance();
  for (const nbt::Value& entry : items->items) {
    if (entry.type != nbt::Tag::Compound)
      continue;
    const nbt::Value* slotv = nbt::child(entry, "Slot");
    const nbt::Value* idv = nbt::child(entry, "id");
    if (slotv == nullptr || idv == nullptr)
      continue;
    auto slot = nbt::as_int(*slotv);
    auto id_name = nbt::as_string(*idv);
    if (!slot || !id_name || *slot < 0 || *slot >= size)
      continue;
    auto item_id = registry.id_of(*id_name);
    if (!item_id)
      continue;
    ItemStack stack = ItemStack::of_id(*item_id, 1);
    if (const nbt::Value* cv = nbt::child(entry, "count"); cv != nullptr) {
      if (auto c = nbt::as_int(*cv); c && *c > 0)
        stack.count = static_cast<int32_t>(*c);
    }
    if (const nbt::Value* comps = nbt::child(entry, "components");
        comps != nullptr && comps->type == nbt::Tag::Compound) {
      if (const nbt::Value* dmg = nbt::child(*comps, "minecraft:damage"); dmg != nullptr) {
        if (auto d = nbt::as_int(*dmg))
          stack.damage = static_cast<int32_t>(*d);
      }
    }
    out[static_cast<size_t>(*slot)] = stack;
  }
  return out;
}

void write_block_entity_items(nbt::Value* be, const std::vector<ItemStack>& items) {
  if (be == nullptr || be->type != nbt::Tag::Compound)
    return;
  std::vector<nbt::Value> list;
  for (size_t i = 0; i < items.size(); ++i) {
    if (!items[i].empty())
      list.push_back(item_to_nbt(items[i], static_cast<int>(i)));
  }
  nbt::Value encoded = nbt::make_list(nbt::Tag::Compound, std::move(list));
  for (auto& [name, value] : be->fields) {
    if (name == "Items") {
      value = std::move(encoded);
      return;
    }
  }
  be->fields.emplace_back("Items", std::move(encoded));
}

nbt::Value make_container_block_entity(std::string_view id, const BlockPosKey& pos,
                                       const std::vector<ItemStack>& items) {
  using namespace nbt;
  std::vector<std::pair<std::string, Value>> fields;
  fields.emplace_back("id", make_string(std::string(id)));
  fields.emplace_back("x", make_int(pos.x));
  fields.emplace_back("y", make_int(pos.y));
  fields.emplace_back("z", make_int(pos.z));
  Value be = make_compound(std::move(fields));
  write_block_entity_items(&be, items);
  return be;
}

} // namespace mc::world
