// SPDX-License-Identifier: GPL-3.0-or-later

#include "hotbar.h"

#include <algorithm>
#include <cstddef>
#include <string>

#include "slot_draw.h"
#include "world/item.h"

namespace mc::client {
namespace {

constexpr int kMargin = 4;

// The hotbar's own greys. Deliberately flat: this is a debug-grade HUD, not a
// recreation of the game's widget sprites, and no generated art is drawn.
constexpr std::uint32_t kSlotFill = 0x6E6E6E;
constexpr std::uint32_t kSlotEdge = 0x242424;
constexpr std::uint32_t kSelectedEdge = 0xFFFFFF;

} // namespace

int hotbar_tile_for(const BlockAtlas& atlas, std::string_view item_name) {
  return item_icon_tile(atlas, item_name);
}

void draw_hotbar(std::uint32_t* pixels, int width, int height, const PlayerInventory& inventory,
                 const BlockAtlas& atlas, HotbarStats* out) {
  HotbarStats stats;
  if (pixels == nullptr || width <= 0 || height <= 0) {
    if (out != nullptr)
      *out = stats;
    return;
  }
  const int row_width = kHotbarSlots * kSlotCell;
  const int left = std::max(0, (width - row_width) / 2);
  const int top = height - kSlotCell - kMargin;
  if (top < 0)
    return; // a frame shorter than the hotbar draws no HUD

  for (int slot = 0; slot < kHotbarSlots; ++slot) {
    const int cell_x = left + slot * kSlotCell;
    const bool selected = slot == inventory.held_slot;
    // One slot frame, the same drawing the container screens use; the only
    // difference is the selected slot's white edge.
    draw_slot_frame(pixels, width, height, cell_x, top, selected ? kSelectedEdge : kSlotEdge,
                    kSlotFill, &stats.pixels);
    ++stats.slots;

    const ItemStack stack = inventory.hotbar(slot);
    if (stack.empty())
      continue;
    ++stats.items;
    if (draw_slot_stack(pixels, width, height, cell_x, top, stack, atlas, &stats.pixels))
      ++stats.icons;
  }
  stats.held_item = std::string(mc::world::ItemRegistry::instance().name_of(inventory.held().item));
  if (out != nullptr)
    *out = stats;
}

} // namespace mc::client
