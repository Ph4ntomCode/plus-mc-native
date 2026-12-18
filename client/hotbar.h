// SPDX-License-Identifier: GPL-3.0-or-later
//
// The world view's hotbar (Phase 14C, `docs/PHASE14.md` §2j).
//
// The nine slots are the server's, not a local sample: `PlayerInventory` is
// filled from `container_set_content` and `container_set_slot`, so the icon a
// slot draws is the item the server says is there and the number under it is
// the stack it holds. A block item's icon is its own texture out of the same
// prepared-cache atlas the terrain is drawn from; an item the cache has no
// block texture for keeps an empty slot frame rather than a made-up pixel.
//
// The drawing is a pure function of the buffer, the size, the inventory and the
// atlas — no SDL, no clock — so a test can call it on a hand-built buffer and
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

struct HotbarStats {
  int slots = 0;        // slot frames drawn
  int items = 0;        // slots that held a stack
  int icons = 0;        // stacks that drew a block texture
  long long pixels = 0; // pixels written
  std::string held_item;
};

// The atlas tile an item's icon comes from: "minecraft:stone" -> "block/stone",
// falling back to the model conventions ("_top" then "_side") the mesher uses.
// -1 when the cache has no such block texture.
int hotbar_tile_for(const BlockAtlas& atlas, std::string_view item_name);

// Draws the nine-slot hotbar centred at the bottom of a `width` x `height`
// frame, with the selected slot outlined and every stack's count drawn under
// its icon. `atlas` may be invalid: the slot frames and the numbers are still
// drawn, the icons are not. When `gui` holds the player's real 26.3 hotbar and
// selection sprites, they are drawn at `gui_scale` (182x22 hotbar, 24x23
// selection frame one pixel left/up of the held slot, 20-pixel cells); without
// them the original flat debug hotbar (at 1:1) is kept for synthetic tests.
void draw_hotbar(std::uint32_t* pixels, int width, int height, const PlayerInventory& inventory,
                 const BlockAtlas& atlas, HotbarStats* out, const GuiTextures* gui = nullptr,
                 int gui_scale = 1, const ItemIconAtlas* icons = nullptr);

// The player's live status bars, as the server's set_health / set_experience
// packets and the player's armour slots describe them. Defaults are a full,
// unhurt player (20 health, 20 food, 300 air, no armour, no XP).
struct HudStatus {
  float health = 20.0f;
  float max_health = 20.0f;
  float absorption = 0.0f;
  int food = 20;
  int armor = 0; // armour points, 0..20 (10 chestplate icons)
  int air = 300;
  int max_air = 300;
  float xp_progress = 0.0f; // 0..1 toward the next level
  int xp_level = 0;
  int xp_total = 0;
  bool hunger_effect = false; // use the real hunger-tinted food sprites
  bool underwater = false;    // show the air row even at full air
};

// Draws the real 26.3 status bars at vanilla's own logical coordinates on the
// same GUI canvas as draw_hotbar: 10 hearts above the hotbar's left end, 10
// food icons above its right end, an armour row above the hearts when armour
// is worn, an air-bubble row above the food when underwater or low on air, and
// the 182x5 experience bar with its outlined level number. Every sprite comes
// from `gui` (the installed 26.3 textures); missing sprites are skipped, never
// replaced with generated art. Returns true when at least one bar was drawn.
bool draw_hud_bars(std::uint32_t* pixels, int width, int height, const HudStatus& status,
                   const GuiTextures* gui = nullptr, int gui_scale = 1);

// Draws the real 26.3 15x15 crosshair centred in the frame at `gui_scale`.
// Returns false when no real crosshair texture is available, so the caller can
// keep its inverse-colour fallback.
bool draw_crosshair_image(std::uint32_t* pixels, int width, int height,
                          const GuiTextures* gui = nullptr, int gui_scale = 1);

} // namespace mc::client
