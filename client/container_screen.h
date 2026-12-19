// SPDX-License-Identifier: GPL-3.0-or-later
//
// The container screens (Phase 14C, `docs/PHASE14.md` §2k) — a chest's, a
// furnace's or another block menu's window drawn over the world.
//
// 14C-3 taught the client to keep the player menu; this slice keeps the window
// the server opens over it. `open_screen` names the window and its menu, the
// content packet fills it with the container's own slots followed by the
// player's 36, and this file draws them: a titled panel, the window's own grid
// (27 slots for a chest, 3 for a furnace) and the player's main inventory and
// hotbar below it, every stack's icon from the same prepared-cache atlas the
// terrain and the hotbar use.
//
// The drawing is a pure function of the buffer, the size, the window and the
// atlas — no SDL, no clock — so a test can call it on a hand-built window and
// compare the pixels.

#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "atlas.h"
#include "gui_textures.h"
#include "inventory.h"

namespace mc::client {

struct ItemIconAtlas;

struct ContainerScreenStats {
  bool drawn = false;
  int own_slots = 0;    // the window's own slots (27 for a single chest; 0 for the player inventory)
  int player_slots = 0; // the player's 36 slots (46 for the player's own inventory screen)
  int slots = 0;        // slot frames actually drawn
  int items = 0;        // slots that held a stack
  int icons = 0;        // stacks that drew a real texture
  int data_slots = 0;      // data slots the window holds (the furnace's four)
  int flame_pixels = 0;    // the furnace band's flame, filled
  int progress_pixels = 0; // the furnace band's cooking meter, filled
  bool carried_drawn = false; // the cursor stack was drawn
  int hovered_slot = -1;      // highlighted menu slot, or -1
  long long pixels = 0;    // pixels written
  std::string title;
};

// Draws the open window's screen centred in a `width` x `height` frame.
// `atlas` may be invalid: the frames and counts are still drawn, the icons are
// not. A window that is not open draws nothing.
//
// When `gui` holds the player's real 26.3 container textures, the matching
// vanilla panel is drawn at `gui_scale` (generic_54 sliced like ContainerScreen
// for chests, furnace/blast furnace/smoker with their lit/burn progress
// sprites, hopper, shulker box, dispenser and brewing stand), with the window
// and player slot grids at the game's own coordinates. Without those textures
// the original flat debug panel is kept at 1:1 for synthetic tests. The
// optional `player_inventory_label` draws the localised "Inventory" caption at
// the panel's inventory label position.
// Optional hover/held-item additions: `hovered_slot` is a menu slot in the
// window (same numbering as container_set_content), and cursor_x/cursor_y are
// frame pixels where the carried stack is drawn (top-left of the 16x16 icon is
// offset 8 logical pixels up/left of the cursor, as vanilla's
// extractCarriedItem does). With negative cursor coordinates the carried stack
// is drawn just outside the panel's top-right corner so it is still visible in
// an offscreen frame. `icons` optionally supplies the installed item textures;
// without it the block atlas fallback used before is kept.
void draw_container_screen(std::uint32_t* pixels, int width, int height,
                           const ContainerWindow& window, const BlockAtlas& atlas,
                           ContainerScreenStats* out, const GuiTextures* gui = nullptr,
                           int gui_scale = 1,
                           std::string_view player_inventory_label = {},
                           int hovered_slot = -1, int cursor_x = -1, int cursor_y = -1,
                           const ItemIconAtlas* icons = nullptr);

// Draws the player's own inventory menu (InventoryScreen / InventoryMenu,
// window 0) from the real 26.3 `textures/gui/container/inventory.png` panel:
// 176x166, with the 2x2 crafting grid and result slot, four armour slots, the
// off-hand slot, the 27-slot main inventory and the nine-slot hotbar at the
// game's own coordinates. `title` is the 26.3 `container.crafting` label at
// (97, 6); `player_inventory_label` is `container.inventory` at (8, 72). The
// panel's 46 menu slots accept hover highlighting (`hovered_slot`) and the
// carried stack is drawn at the cursor (`cursor_x`/`cursor_y`, frame pixels) or
// just outside the panel when no cursor position is given. Without the real
// inventory texture nothing is drawn (no generated fallback art).
void draw_player_inventory_screen(std::uint32_t* pixels, int width, int height,
                                  const PlayerInventory& inventory, const BlockAtlas& atlas,
                                  ContainerScreenStats* out, const GuiTextures* gui = nullptr,
                                  int gui_scale = 1, std::string_view title = {},
                                  std::string_view player_inventory_label = {},
                                  int hovered_slot = -1, int cursor_x = -1, int cursor_y = -1,
                                  const ItemIconAtlas* icons = nullptr);

// The top-left frame pixel of the 176x166 panel after centring it in the
// logical GUI canvas, using the same rounding as the draw functions. False when
// gui_scale < 1. The main loop uses this for mouse hit-testing so the panel and
// the clicks can never disagree about where a slot is.
bool player_inventory_panel_origin(int width, int height, int gui_scale, int* left, int* top);

// The menu slot under a frame-pixel point, using the same panel origin and GUI
// scale as draw_player_inventory_screen. Returns -1 outside every slot. This is
// the hit-test the main loop should pair with the draw call.
int player_inventory_slot_at_frame(int mouse_x, int mouse_y, int width, int height, int gui_scale);

// The top-left frame pixel of an open block container's panel, using the same
// real-panel or synthetic fallback geometry as draw_container_screen. Returns
// false for a closed window, an invalid size, or a negative GUI scale.
bool container_screen_panel_origin(const ContainerWindow& window, const GuiTextures* gui,
                                   int width, int height, int gui_scale, int* left, int* top);

// The menu slot under a frame-pixel point for an open ContainerWindow, matching
// draw_container_screen's real 26.3 panel layout (16x16 Slot.isHovering area) or
// its 1:1 synthetic fallback (20x20 slot frames). Returns -1 outside every slot,
// including clicks on the panel background.
int container_screen_slot_at_frame(const ContainerWindow& window, const GuiTextures* gui,
                                   int mouse_x, int mouse_y, int width, int height,
                                   int gui_scale);

// The frame-pixel centre of a menu slot, using the same geometry as
// container_screen_slot_at_frame. Returns false when the slot does not exist.
bool container_screen_slot_center_frame(const ContainerWindow& window, const GuiTextures* gui,
                                        int slot, int width, int height, int gui_scale,
                                        int* out_x, int* out_y);

} // namespace mc::client
