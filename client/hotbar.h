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
#include "inventory.h"

namespace mc::client {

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
// drawn, the icons are not.
void draw_hotbar(std::uint32_t* pixels, int width, int height, const PlayerInventory& inventory,
                 const BlockAtlas& atlas, HotbarStats* out);

} // namespace mc::client
