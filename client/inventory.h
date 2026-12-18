// SPDX-License-Identifier: GPL-3.0-or-later
//
// The player's inventory off the wire (Phase 14C, `docs/PHASE14.md` §2j).
//
// The server sends the player menu twice over: the whole 46-slot menu in
// `container_set_content` when the session starts, and one `container_set_slot`
// for every mutation. The menu numbering is the server's own (`world/inventory.h`
// in `src/`): 0 result, 1..4 the 2x2 grid, 5..8 armour, 9..35 main, 36..44
// hotbar, 45 offhand. The hotbar the HUD draws is slots 36..44.
//
// A clientbound ItemStack is `count, item, added components, removed
// components, ...` and, unlike the serverbound form, **the component values are
// not length-prefixed** — the reader must consume each one's bytes from its own
// stream codec. That is why this file carries a skip for every component id the
// 26.3 item registry can put on the wire (the same eleven
// `tools/player_session.py` decodes); an id it does not know is refused with a
// readable error rather than left to shift every following slot.
//
// Only the item and the count are kept. The HUD needs an icon and a number, and
// a component's value has no bearing on either, so keeping it would be storage
// nobody reads.
//
// The player's own vitals (`PlayerVitals`) are the three numbers `set_health`
// sends (health, food, saturation), the experience values `set_experience`
// sends, and the local air supply. The four HUD bars draw from one of these.

#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "net/byte_buffer.h"

namespace mc::client {

// One slot's stack, as much as the client keeps: `item` is the item registry id
// and -1 when the slot is empty (the wire's count 0).
struct ItemStack {
  int item = -1;
  int count = 0;
  bool empty() const {
    return count <= 0;
  }
};

// The player menu (`InventoryMenu`): the numbering container_set_content and
// container_set_slot speak for window 0.
constexpr int kPlayerMenuSlots = 46;
constexpr int kHotbarSlots = 9;
constexpr int kHotbarMenuFirst = 36;
// InventoryMenu slot ranges (26.3's InventoryMenu constants).
constexpr int kCraftResultSlot = 0;
constexpr int kCraftGridFirst = 1;
constexpr int kCraftGridSlots = 4;
constexpr int kArmorMenuFirst = 5;
constexpr int kArmorSlots = 4;
constexpr int kMainMenuFirst = 9;
constexpr int kMainSlots = 27;
constexpr int kOffhandSlot = 45;

// The player's own survival display state. Defaults are a fresh survival
// player; a server overwrites health/food/saturation and experience with the
// clientbound packets as they arrive. Air is not carried by a dedicated packet
// in this server, so it stays full unless the caller tracks it locally.
struct PlayerVitals {
  float health = 20.0f;
  float max_health = 20.0f;
  float absorption = 0.0f;
  int food = 20;
  float saturation = 5.0f;
  int air = 300;
  int max_air = 300;
  float experience_progress = 0.0f; // 0..1 across the current level
  int experience_level = 0;
  int experience_total = 0;

  void reset() {
    *this = PlayerVitals{};
  }
};

struct PlayerInventory {
  ItemStack slots[kPlayerMenuSlots];
  ItemStack carried;
  // The last content packet's container id and state id, kept so a mismatched
  // slot update can be recognised instead of applied blind.
  int window = -1;
  int state_id = 0;
  // The hotbar slot the player has selected (0..8); 36 + this is its menu slot.
  int held_slot = 0;
  // Content packets received, slots applied, and the slot count the last
  // content packet carried.
  int syncs = 0;
  int updates = 0;
  int slots_reported = 0;

  int non_empty() const;
  ItemStack held() const;
  ItemStack& hotbar(int slot);
  const ItemStack& hotbar(int slot) const;
  // Clears every slot and the carried stack, but not the selection or counters.
  void clear();
};

// Reads one ItemStack, consuming every component's value so the next stack in
// the same body stays aligned. Returns false with `error` on truncation or a
// component this build has no decoder for.
bool read_item_stack(mc::net::Reader& reader, ItemStack* out, std::string* error);

// ---------------------------------------------------------------------------
// The player inventory screen's pure layout and click rules
// ---------------------------------------------------------------------------
//
// Slot coordinates are relative to the 176x166 inventory panel, using 26.3's
// InventoryMenu placement (the 16x16 item area's top-left, which is what the
// highlight sprite and the hover test use). They are the same numbers the
// real `InventoryScreen`/`InventoryMenu` use:
//   0 result (154,28); 1..4 2x2 grid (98,18),(98,36),(116,18),(116,36);
//   5..8 armour helmet/chestplate/leggings/boots (8,8/26/44/62);
//   9..35 main inventory (8,84 + col*18,row*18);
//   36..44 hotbar (8,142 + col*18); 45 offhand (77,62).
bool player_inventory_slot_xy(int menu_slot, int* out_x, int* out_y);

// The menu slot at a logical point inside the 176x166 panel, or -1. A slot's
// hover area is its 16x16 item square, matching Slot.isHovering.
int player_inventory_slot_at(int logical_x, int logical_y, int panel_left, int panel_top);

// True when a slot accepts `item_id`: the result slot never accepts placement,
// armour slots take their own equipment kind, and every other slot takes any
// item. Used by both left/right clicks and shift-click moves.
bool player_inventory_slot_accepts(int menu_slot, int item_id);

// One click on the player's own menu (window 0). `button` is 0 (left) or 1
// (right); `quick_move` is shift-click. Left click picks up/places/merges/swaps,
// right click takes half/places one, and shift-click moves the stack between the
// main inventory and hotbar. Returns true when the inventory or cursor changed.
bool player_inventory_click(PlayerInventory* inventory, int slot, int button, bool quick_move);

// Number-key swap (ClickType.SWAP, button 0..8) from a hovered menu slot to that
// hotbar slot, when the cursor is empty. Returns true when something moved.
bool player_inventory_swap_with_hotbar(PlayerInventory* inventory, int slot, int hotbar_slot);

// Fills a useful local creative inventory: nine hotbar building blocks and a
// variety of real building blocks, tools and armour in the 27 main slots. Only
// ids the installed 26.3 item registry actually knows are written; when
// `keep_existing` is true, occupied slots are left alone. Returns slots written.
int seed_creative_inventory(PlayerInventory* inventory, bool keep_existing = false);

// Maximum stack size for an item id (64 for most items, 16 for a few, 1 for
// unstackable ones). Exposed for local container click handling.
int stack_limit(int item_id);

// A window the server opened over the player menu (Phase 14C, the container
// screens): `open_screen` names it, `container_set_content` fills it, a
// `container_set_slot` mutates it and `container_close` ends it. A chest is 27
// slots followed by the player's 36; a furnace is 3 followed by the same 36.
// The client keeps the contents so the screen has something to draw, and so a
// slot packet addressed to this window is not mistaken for the player's.
struct ContainerWindow {
  int window = -1;    // -1 when no window is open
  int menu_type = -1; // the menu registry id open_screen named
  int state_id = 0;
  std::string title; // the component's text (a literal, or a known translate key)
  std::vector<ItemStack> slots;
  // The menu's cursor, as the window's content packet or a set_cursor_item last
  // gave it. A click sends it back because the server compares it with its own
  // cursor before applying anything — a mismatch means the client is working
  // from a view the server has already moved past.
  ItemStack carried;
  // The menu's data slots (container_set_data), indexed by the wire's data-slot
  // number: the furnace family's four timers, the brewing stand's two, the
  // stonecutter's selected recipe. A slot the menu has not sent stays 0, which is
  // what an unlit furnace reports anyway.
  std::vector<int> data;
  int slots_reported = 0;
  int updates = 0;

  bool open() const {
    return window >= 0;
  }
  int non_empty() const;
  void clear();
};

// open_screen: [varint container id][varint menu type][text component]. The id
// comes first — ClientboundOpenScreenPacket's own field order, and reading the
// menu id as the window id is the mistake `docs/PHASE14.md` §2j records.
bool read_open_screen(const std::vector<std::uint8_t>& body, ContainerWindow* out,
                      std::string* error);

// container_close (clientbound): [varint container id]. Clears the matching
// window; another id's close is ignored.
bool read_container_close(const std::vector<std::uint8_t>& body, ContainerWindow* out,
                          std::string* error);

// container_set_content: [varint window][varint state][varint count]
// [stacks...][carried stack]. Applies the menu only when the window is the
// player menu (container 0), and only then records the player menu's state id
// and slot count. Another window's content is decoded into `window` when that is
// the window it names, and dropped otherwise; `out->window` still records that it
// was not the player's.
bool read_container_content(const std::vector<std::uint8_t>& body, PlayerInventory* out,
                            std::string* error, ContainerWindow* window = nullptr);

// container_set_slot: [varint window][varint state][i16 slot][stack]. The state
// id and the stack belong to the window the packet names: a chest's update
// mutates the chest's window and leaves the player menu's state id alone.
bool read_container_slot(const std::vector<std::uint8_t>& body, PlayerInventory* out,
                         std::string* error, ContainerWindow* window = nullptr);

// The data slots a single menu can have: the furnace family's four, the
// enchanting table's five and a few one-off menus below that. A packet naming a
// slot past this is refused rather than resizing the store.
constexpr int kMaxWindowDataSlots = 16;

// container_set_data: [varint window][i16 data slot][i16 value] — the two shorts
// are the odd ones out among the window packets, which use varints for their
// ids. Writes the open window's data slot and drops another window's.
bool read_container_data(const std::vector<std::uint8_t>& body, ContainerWindow* out,
                         std::string* error);

// set_cursor_item: one clientbound ItemStack and nothing else — the menu's
// cursor, which has no window id because there is one cursor for the player. It
// replaces the window's carried stack, so a window that has just taken something
// onto the cursor holds it before the next click goes out.
bool read_cursor_item(const std::vector<std::uint8_t>& body, ContainerWindow* out,
                      std::string* error);

// container_click (serverbound, 777): [varint window][varint state][u16 slot]
// [u8 button][varint click type][varint changed count]
// [u16 slot + hashed stack]... [carried hashed stack].
//
// `slot` is a menu slot, -1 for a click outside the window. The click type is the
// vanilla ClickType ordinal (0 PICKUP, 1 QUICK_MOVE, 2 SWAP, 3 CLONE, ...). The
// server recomputes the result from its own state and only compares `carried`
// with its cursor, so `changed` is the client's prediction rather than an
// instruction — each entry names a slot and the stack the click should leave
// there. `carried` must be the cursor the client holds *before* the click.
std::vector<std::uint8_t>
write_container_click(int window, int state_id, int slot, int button, int click_type,
                      const ItemStack& carried,
                      const std::vector<std::pair<int, ItemStack>>& changed);

// QUICK_CRAFT is one gesture in three clicks, and vanilla packs each one's button
// with two fields: the header in the low two bits (start, sweep a slot, end) and
// the drag's kind above them (0 left, 1 right, 2 middle). Both the start and the
// end name no slot on the wire — only a sweep does.
constexpr int kDragStart = 0;
constexpr int kDragSweep = 1;
constexpr int kDragEnd = 2;
constexpr int kDragLeft = 0;
constexpr int kDragRight = 1;
constexpr int kDragMiddle = 2;
constexpr int drag_button(int kind, int header) {
  return (kind << 2) | header;
}

} // namespace mc::client
