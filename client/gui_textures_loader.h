// SPDX-License-Identifier: GPL-3.0-or-later
//
// Runtime loading of the GUI sprites in `gui_textures.h` from the prepared
// asset cache. Header-only so the existing test targets that link only
// hotbar.cpp / container_screen.cpp need no new translation unit; include this
// from the window (which already links asset_cache.cpp and png.cpp) and call
// `load_gui_textures`.
//
// Each file is looked up in the cache manifest, hash-checked by
// `read_installed_asset`, and decoded in memory. Nothing is copied to disk and
// no replacement art is generated. Missing sprites leave their Image invalid;
// callers then keep the old flat debug drawing (used by synthetic test caches).

#pragma once

#include <string>
#include <utility>

#include "asset_cache.h"
#include "gui_textures.h"
#include "item_icons.h"
#include "png.h"

namespace mc::client {
namespace gui_textures_detail {

inline bool load_one(const AssetCacheManifest& manifest, const char* path, Image* out) {
  if (out == nullptr)
    return false;
  const AssetCacheFile* entry = find_asset_cache_file(manifest, path);
  if (entry == nullptr)
    return false;
  std::string bytes;
  std::string error;
  if (!read_installed_asset(manifest, *entry, &bytes, &error))
    return false;
  Image decoded;
  if (!decode_png(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size(), &decoded,
                  &error))
    return false;
  if (!decoded.valid())
    return false;
  *out = std::move(decoded);
  return true;
}

} // namespace gui_textures_detail

// Loads every known 26.3 HUD/container sprite that the installed cache holds.
// Returns true when at least one sprite loaded; leaves absent sprites invalid.
inline bool load_gui_textures(const AssetCacheManifest& manifest, GuiTextures* out) {
  using gui_textures_detail::load_one;
  if (out == nullptr)
    return false;
  *out = GuiTextures{};
  load_one(manifest, "assets/minecraft/textures/gui/sprites/hud/hotbar.png", &out->hotbar);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/hud/hotbar_selection.png",
           &out->hotbar_selection);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/hud/crosshair.png",
           &out->crosshair);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/hud/heart/container.png",
           &out->heart_container);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/hud/heart/full.png",
           &out->heart_full);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/hud/heart/half.png",
           &out->heart_half);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/hud/heart/absorbing_full.png",
           &out->heart_absorbing_full);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/hud/heart/absorbing_half.png",
           &out->heart_absorbing_half);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/hud/armor_empty.png",
           &out->armor_empty);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/hud/armor_full.png",
           &out->armor_full);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/hud/armor_half.png",
           &out->armor_half);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/hud/food_empty.png",
           &out->food_empty);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/hud/food_full.png",
           &out->food_full);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/hud/food_half.png",
           &out->food_half);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/hud/food_empty_hunger.png",
           &out->food_empty_hunger);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/hud/food_full_hunger.png",
           &out->food_full_hunger);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/hud/food_half_hunger.png",
           &out->food_half_hunger);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/hud/air.png", &out->air);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/hud/air_empty.png",
           &out->air_empty);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/hud/air_bursting.png",
           &out->air_bursting);
  load_one(manifest,
           "assets/minecraft/textures/gui/sprites/hud/experience_bar_background.png",
           &out->experience_bar_background);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/hud/experience_bar_progress.png",
           &out->experience_bar_progress);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/container/slot.png", &out->slot);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/container/slot_highlight_back.png",
           &out->slot_highlight_back);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/container/slot_highlight_front.png",
           &out->slot_highlight_front);

  load_one(manifest, "assets/minecraft/textures/gui/container/generic_54.png",
           &out->generic_54);
  load_one(manifest, "assets/minecraft/textures/gui/container/furnace.png", &out->furnace);
  load_one(manifest, "assets/minecraft/textures/gui/container/blast_furnace.png",
           &out->blast_furnace);
  load_one(manifest, "assets/minecraft/textures/gui/container/smoker.png", &out->smoker);
  load_one(manifest, "assets/minecraft/textures/gui/container/hopper.png", &out->hopper);
  load_one(manifest, "assets/minecraft/textures/gui/container/shulker_box.png",
           &out->shulker_box);
  load_one(manifest, "assets/minecraft/textures/gui/container/dispenser.png",
           &out->dispenser);
  load_one(manifest, "assets/minecraft/textures/gui/container/brewing_stand.png",
           &out->brewing_stand);
  load_one(manifest, "assets/minecraft/textures/gui/container/crafting_table.png",
           &out->crafting_table);
  load_one(manifest, "assets/minecraft/textures/gui/container/anvil.png", &out->anvil);
  load_one(manifest, "assets/minecraft/textures/gui/container/enchanting_table.png",
           &out->enchanting_table);
  load_one(manifest, "assets/minecraft/textures/gui/container/beacon.png", &out->beacon);
  load_one(manifest, "assets/minecraft/textures/gui/container/loom.png", &out->loom);
  load_one(manifest, "assets/minecraft/textures/gui/container/cartography_table.png",
           &out->cartography_table);
  load_one(manifest, "assets/minecraft/textures/gui/container/smithing.png", &out->smithing);
  load_one(manifest, "assets/minecraft/textures/gui/container/stonecutter.png",
           &out->stonecutter);
  load_one(manifest, "assets/minecraft/textures/gui/container/grindstone.png",
           &out->grindstone);
  load_one(manifest, "assets/minecraft/textures/gui/container/crafter.png", &out->crafter);
  load_one(manifest, "assets/minecraft/textures/gui/container/inventory.png",
           &out->inventory);

  load_one(manifest, "assets/minecraft/textures/gui/sprites/container/furnace/lit_progress.png",
           &out->furnace_lit);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/container/furnace/burn_progress.png",
           &out->furnace_burn);
  load_one(manifest,
           "assets/minecraft/textures/gui/sprites/container/blast_furnace/lit_progress.png",
           &out->blast_furnace_lit);
  load_one(manifest,
           "assets/minecraft/textures/gui/sprites/container/blast_furnace/burn_progress.png",
           &out->blast_furnace_burn);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/container/smoker/lit_progress.png",
           &out->smoker_lit);
  load_one(manifest, "assets/minecraft/textures/gui/sprites/container/smoker/burn_progress.png",
           &out->smoker_burn);

  out->loaded = out->has_hotbar() || out->has_crosshair() || out->has_hud_bars() ||
                out->has_container();
  return out->loaded;
}

} // namespace mc::client
