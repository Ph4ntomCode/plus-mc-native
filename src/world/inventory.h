// SPDX-License-Identifier: GPL-3.0-or-later
//
// Containers: a fixed-size slot vector plus the vanilla player layout.
//
// There are two numbering systems and mixing them up is the classic
// container-protocol bug, so both live here as named constants:
//
//   player *inventory* (net.minecraft.world.entity.player.Inventory), 41 slots
//     0..8   hotbar
//     9..35  main
//     36..39 armour, ordered feet, legs, chest, head
//     40     offhand
//
//   player *menu* (InventoryMenu), 46 slots — this is the numbering the wire
//   uses, for set_creative_mode_slot, container_click and
//   container_set_content:
//     0      crafting result (derived)
//     1..4   2x2 crafting grid
//     5..8   armour, ordered head, chest, legs, feet (the reverse of the
//            inventory's order)
//     9..35  main
//     36..44 hotbar
//     45     offhand
#pragma once

#include <cstddef>
#include <vector>

#include "world/item.h"

namespace mc::world {

// --- player inventory slots -------------------------------------------------
constexpr int kHotbarSlots = 9;
constexpr int kMainSlots = 27;
constexpr int kArmorSlots = 4; // feet, legs, chest, head
constexpr int kOffhandSlots = 1;
constexpr int kPlayerInventorySize = kHotbarSlots + kMainSlots + kArmorSlots + kOffhandSlots;
constexpr int kHotbarFirstSlot = 0;
constexpr int kMainFirstSlot = kHotbarFirstSlot + kHotbarSlots; // 9
constexpr int kArmorFirstSlot = kMainFirstSlot + kMainSlots;    // 36
constexpr int kFeetSlot = kArmorFirstSlot;                      // 36
constexpr int kLegsSlot = kArmorFirstSlot + 1;                  // 37
constexpr int kChestSlot = kArmorFirstSlot + 2;                 // 38
constexpr int kHeadSlot = kArmorFirstSlot + 3;                  // 39
constexpr int kOffhandSlot = kArmorFirstSlot + kArmorSlots;     // 40

// --- player menu slots (what the wire speaks) -------------------------------
constexpr int kPlayerMenuSize = 46;
constexpr int kMenuResultSlot = 0;
constexpr int kMenuCraftFirstSlot = 1;
constexpr int kMenuCraftSlots = 4;
constexpr int kMenuArmorFirstSlot = kMenuCraftFirstSlot + kMenuCraftSlots; // 5
constexpr int kMenuMainFirstSlot = kMenuArmorFirstSlot + kArmorSlots;      // 9
constexpr int kMenuHotbarFirstSlot = kMenuMainFirstSlot + kMainSlots;      // 36
constexpr int kMenuOffhandSlot = kMenuHotbarFirstSlot + kHotbarSlots;      // 45

// --- crafting table menu (CraftingMenu) -------------------------------------
// Same 46 slots as the player menu, but a different layout: the result and the
// 3x3 grid are followed by main and hotbar with *no* armour, offhand or 2x2, so
// the player slots shift (main starts at 10, not 9). MenuType.CRAFTING is the
// 13th entry of the static menu registry, so its wire id is 12 — the same
// static-order rule the container menus use (the menu registry is not synced
// with the client; see world/container.h).
constexpr int kCraftingMenuSize = kMenuResultSlot + 1 + 9 + kMainSlots + kHotbarSlots; // 46
constexpr int kCraftingMenuGridSlots = 9;
constexpr int kCraftingMenuMainFirstSlot = kMenuCraftFirstSlot + kCraftingMenuGridSlots; // 10
constexpr int kCraftingMenuHotbarFirstSlot = kCraftingMenuMainFirstSlot + kMainSlots;    // 37
constexpr int kMenuCraftingTypeId = 12;

// Menu slot -> player inventory slot, or -1 for the crafting result/grid
// (which are backed by the menu's own 5-slot craft area, not the inventory).
int menu_slot_to_inventory_slot(int menu_slot);
// Player inventory slot -> menu slot, or -1 when out of range.
int inventory_slot_to_menu_slot(int inv_slot);

// Armour menu slot (5..8, head-first) -> inventory slot (39..36), or -1.
int armor_menu_slot_to_inventory_slot(int menu_slot);

// A fixed-size container of stacks. Out-of-range access is a no-op rather than
// undefined: every caller here works from network input.
class Inventory {
public:
  explicit Inventory(int size) : slots_(static_cast<size_t>(size > 0 ? size : 0)) {}

  int size() const {
    return static_cast<int>(slots_.size());
  }
  bool valid(int slot) const {
    return slot >= 0 && slot < size();
  }
  const ItemStack& get(int slot) const;
  void set(int slot, const ItemStack& stack);
  void set_empty(int slot) {
    set(slot, ItemStack{});
  }
  void clear_all();
  bool empty() const;

  // Vanilla's Inventory.add(): the *selected* slot is preferred when it already
  // holds this item and has room, then any stack with room, then the first
  // empty slot scanning from slot 0 (hotbar first). Returns how many items
  // could not be placed (0 when everything fit).
  int add(const ItemStack& stack, int selected = 0);
  // Merges into matching stacks inside [first, first + count), then fills empty
  // slots in that window. Used by container fills. Returns the remainder.
  int add_in_range(int first, int count, const ItemStack& stack);

  // Index of a slot holding this item with room for more, or -1.
  int slot_with_remaining_space(const ItemStack& stack) const;

  // Index of the first slot holding an identical stack, or -1.
  int find(const ItemStack& stack) const;
  // Index of the first empty slot in [first, first + count), or -1.
  int first_empty_in_range(int first, int count) const;

  std::vector<ItemStack>& slots() {
    return slots_;
  }
  const std::vector<ItemStack>& slots() const {
    return slots_;
  }

private:
  std::vector<ItemStack> slots_;
};

} // namespace mc::world
