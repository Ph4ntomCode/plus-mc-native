// SPDX-License-Identifier: GPL-3.0-or-later
#include "world/container.h"

#include <array>
#include <utility>

#include "world/item.h"

namespace mc::world {
namespace {

// Menu ids from the static `MenuType` registration order (see the header for
// why these are static ids).
constexpr int kMenuGeneric9x3 = 2;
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
    // Chests and barrels: one 9x3 chest menu.
    {"minecraft:chest", {27, kMenuGeneric9x3, "Chest"}},
    {"minecraft:trapped_chest", {27, kMenuGeneric9x3, "Trapped Chest"}},
    {"minecraft:barrel", {27, kMenuGeneric9x3, "Barrel"}},
    // Shulker boxes (all 17 colours share the menu and size).
    {"minecraft:shulker_box", {27, kMenuShulkerBox, "Shulker Box"}},
    {"minecraft:white_shulker_box", {27, kMenuShulkerBox, "Shulker Box"}},
    {"minecraft:orange_shulker_box", {27, kMenuShulkerBox, "Shulker Box"}},
    {"minecraft:magenta_shulker_box", {27, kMenuShulkerBox, "Shulker Box"}},
    {"minecraft:light_blue_shulker_box", {27, kMenuShulkerBox, "Shulker Box"}},
    {"minecraft:yellow_shulker_box", {27, kMenuShulkerBox, "Shulker Box"}},
    {"minecraft:lime_shulker_box", {27, kMenuShulkerBox, "Shulker Box"}},
    {"minecraft:pink_shulker_box", {27, kMenuShulkerBox, "Shulker Box"}},
    {"minecraft:gray_shulker_box", {27, kMenuShulkerBox, "Shulker Box"}},
    {"minecraft:light_gray_shulker_box", {27, kMenuShulkerBox, "Shulker Box"}},
    {"minecraft:cyan_shulker_box", {27, kMenuShulkerBox, "Shulker Box"}},
    {"minecraft:purple_shulker_box", {27, kMenuShulkerBox, "Shulker Box"}},
    {"minecraft:blue_shulker_box", {27, kMenuShulkerBox, "Shulker Box"}},
    {"minecraft:brown_shulker_box", {27, kMenuShulkerBox, "Shulker Box"}},
    {"minecraft:green_shulker_box", {27, kMenuShulkerBox, "Shulker Box"}},
    {"minecraft:red_shulker_box", {27, kMenuShulkerBox, "Shulker Box"}},
    {"minecraft:black_shulker_box", {27, kMenuShulkerBox, "Shulker Box"}},
    // Dispensers and droppers are a 3x3.
    {"minecraft:dispenser", {9, kMenuGeneric3x3, "Dispenser"}},
    {"minecraft:dropper", {9, kMenuGeneric3x3, "Dropper"}},
    {"minecraft:hopper", {5, kMenuHopper, "Hopper"}},
    // Furnace family: 3 slots (input, fuel, output). The smelting tick lands
    // with milestone E; the screen and its contents work now.
    {"minecraft:furnace", {3, kMenuFurnace, "Furnace"}},
    {"minecraft:blast_furnace", {3, kMenuBlastFurnace, "Blast Furnace"}},
    {"minecraft:smoker", {3, kMenuSmoker, "Smoker"}},
    {"minecraft:brewing_stand", {5, kMenuBrewingStand, "Brewing Stand"}},
};

} // namespace

std::optional<ContainerSpec> container_spec_for_block(std::string_view block) {
  for (const Entry& e : kContainers)
    if (e.block == block)
      return e.spec;
  return std::nullopt;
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
