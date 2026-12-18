// SPDX-License-Identifier: GPL-3.0-or-later
//
// The player's own 26.3 GUI sprites for the in-world HUD and container screens.
//
// These are decoded from the prepared asset cache at runtime by
// `gui_textures_loader.h`; nothing is bundled or generated. Every draw helper
// falls back to its original debug drawing only when a texture is absent (for
// example a synthetic test cache with block textures but no GUI sprites).

#pragma once

#include "png.h"

namespace mc::client {

struct GuiTextures {
  // HUD sprites (`textures/gui/sprites/hud/`).
  Image hotbar;           // 182x22 hotbar.png
  Image hotbar_selection; // 24x23 hotbar_selection.png
  Image crosshair;        // 15x15 crosshair.png

  // Player status bars (`textures/gui/sprites/hud/`). Every sprite is the
  // game's own 9x9 icon (or 182x5 bar); nothing here is generated.
  Image heart_container;           // heart/container.png
  Image heart_full;                // heart/full.png
  Image heart_half;                // heart/half.png
  Image heart_absorbing_full;      // heart/absorbing_full.png
  Image heart_absorbing_half;      // heart/absorbing_half.png
  Image armor_empty;               // armor_empty.png
  Image armor_full;                // armor_full.png
  Image armor_half;                // armor_half.png
  Image food_empty;                // food_empty.png
  Image food_full;                 // food_full.png
  Image food_half;                 // food_half.png
  Image food_empty_hunger;         // food_empty_hunger.png
  Image food_full_hunger;          // food_full_hunger.png
  Image food_half_hunger;          // food_half_hunger.png
  Image air;                       // air.png
  Image air_empty;                 // air_empty.png
  Image air_bursting;              // air_bursting.png
  Image experience_bar_background; // experience_bar_background.png (182x5)
  Image experience_bar_progress;   // experience_bar_progress.png (182x5)

  // Container support sprites (`textures/gui/sprites/container/`).
  Image slot; // 18x18 slot.png
  Image slot_highlight_back;
  Image slot_highlight_front;

  // Container panels (`textures/gui/container/`). Each is the full 256x256
  // sheet; the draw code blits only the opaque 176-wide panel region.
  Image generic_54;        // chest panels, 176x222 (rows are cropped as vanilla does)
  Image furnace;           // 176x166
  Image blast_furnace;     // 176x166
  Image smoker;            // 176x166
  Image hopper;            // 176x133
  Image shulker_box;       // 176x166
  Image dispenser;         // 176x166
  Image brewing_stand;     // 176x166
  Image crafting_table;    // 176x166
  Image anvil;             // 176x166
  Image enchanting_table;  // 176x166
  Image beacon;            // 230x219
  Image loom;              // 176x166
  Image cartography_table; // 176x166
  Image smithing;          // 176x166
  Image stonecutter;       // 176x166
  Image grindstone;        // 176x166
  Image crafter;           // 176x166
  Image inventory;         // 176x166 (reserved for the player inventory screen)

  // Furnace-family progress sprites (`textures/gui/sprites/container/.../`).
  Image furnace_lit;        // 14x14
  Image furnace_burn;       // 24x16
  Image blast_furnace_lit;  // 14x14
  Image blast_furnace_burn; // 24x16
  Image smoker_lit;         // 14x14
  Image smoker_burn;        // 24x16

  bool loaded = false;

  bool has_hotbar() const {
    return hotbar.valid() && hotbar_selection.valid();
  }
  bool has_crosshair() const {
    return crosshair.valid();
  }
  // True when the installed cache supplied the complete real status-bar set.
  // A partial set is still drawn sprite-by-sprite by draw_hud_bars().
  bool has_hud_bars() const {
    return heart_container.valid() && heart_full.valid() && heart_half.valid() &&
           armor_empty.valid() && armor_full.valid() && armor_half.valid() && food_empty.valid() &&
           food_full.valid() && food_half.valid() && air.valid() && air_empty.valid() &&
           air_bursting.valid() && experience_bar_background.valid() &&
           experience_bar_progress.valid();
  }
  bool has_container() const {
    return generic_54.valid() || furnace.valid() || blast_furnace.valid() || smoker.valid() ||
           hopper.valid() || shulker_box.valid() || dispenser.valid() || brewing_stand.valid() ||
           crafting_table.valid() || anvil.valid() || enchanting_table.valid() || beacon.valid() ||
           loom.valid() || cartography_table.valid() || smithing.valid() || stonecutter.valid() ||
           grindstone.valid() || crafter.valid();
  }
};

} // namespace mc::client
