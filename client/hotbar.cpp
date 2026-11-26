// SPDX-License-Identifier: GPL-3.0-or-later

#include "hotbar.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>

#include "pixel_font.h"
#include "world/item.h"

namespace mc::client {
namespace {

// Vanilla's GUI grid: a 20-pixel slot with an 18-pixel inner frame, so a 16x16
// block texture sits inside it with two pixels of background on each side.
constexpr int kCell = 20;
constexpr int kIconInset = 2;
constexpr int kMargin = 4;

// The hotbar's own greys. Deliberately flat: this is a debug-grade HUD, not a
// recreation of the game's widget sprites, and no generated art is drawn.
constexpr std::uint32_t kSlotFill = 0x6E6E6E;
constexpr std::uint32_t kSlotEdge = 0x242424;
constexpr std::uint32_t kSelectedEdge = 0xFFFFFF;
constexpr std::uint32_t kCountText = 0xFFFFFF;
constexpr std::uint32_t kCountShadow = 0x101010;

void put(std::uint32_t* pixels, int width, int height, int x, int y, std::uint32_t rgb) {
  if (x < 0 || y < 0 || x >= width || y >= height)
    return;
  pixels[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
         static_cast<std::size_t>(x)] = 0xFF000000u | rgb;
}

// The item's name without its namespace ("minecraft:stone" -> "stone").
std::string_view short_name(std::string_view name) {
  const std::size_t colon = name.find(':');
  return colon == std::string_view::npos ? name : name.substr(colon + 1);
}

// One glyph into a raw RGBA32 buffer, at whole-pixel scale. The menu's own
// font helper draws through SDL; a world frame is a CPU buffer, so the glyph
// rows are blitted directly.
void blit_text(std::uint32_t* pixels, int width, int height, int x, int y, std::string_view text,
               int scale, std::uint32_t colour, bool shadow) {
  if (scale <= 0)
    return;
  if (shadow) {
    blit_text(pixels, width, height, x + scale, y + scale, text, scale, kCountShadow, false);
  }
  int pen = x;
  for (const char ch : text) {
    const std::uint8_t* rows = glyph_rows(ch);
    if (rows != nullptr) {
      for (int row = 0; row < 7; ++row) {
        for (int col = 0; col < 5; ++col) {
          if ((rows[row] & (1u << (4 - col))) == 0)
            continue;
          for (int dy = 0; dy < scale; ++dy) {
            for (int dx = 0; dx < scale; ++dx)
              put(pixels, width, height, pen + col * scale + dx, y + row * scale + dy, colour);
          }
        }
      }
    }
    pen += 6 * scale; // five columns and the glyph gap
  }
}

void blit_tile(std::uint32_t* pixels, int width, int height, int x, int y, const BlockAtlas& atlas,
               int tile) {
  if (!atlas.image.valid() || tile < 0)
    return;
  const int columns = atlas.columns > 0 ? atlas.columns : BlockAtlas::kColumns;
  const int tile_x = (tile % columns) * BlockAtlas::kTileSize;
  const int tile_y = (tile / columns) * BlockAtlas::kTileSize;
  for (int ty = 0; ty < BlockAtlas::kTileSize; ++ty) {
    for (int tx = 0; tx < BlockAtlas::kTileSize; ++tx) {
      const std::size_t index =
          (static_cast<std::size_t>(tile_y + ty) * static_cast<std::size_t>(atlas.image.width) +
           static_cast<std::size_t>(tile_x + tx)) *
          4;
      if (index + 3 >= atlas.image.rgba.size())
        continue;
      const std::uint8_t alpha = atlas.image.rgba[index + 3];
      if (alpha == 0)
        continue; // a cut-out texture leaves the slot frame showing
      const std::uint32_t rgb = (static_cast<std::uint32_t>(atlas.image.rgba[index]) << 16) |
                                (static_cast<std::uint32_t>(atlas.image.rgba[index + 1]) << 8) |
                                static_cast<std::uint32_t>(atlas.image.rgba[index + 2]);
      put(pixels, width, height, x + tx, y + ty, rgb);
    }
  }
}

} // namespace

int hotbar_tile_for(const BlockAtlas& atlas, std::string_view item_name) {
  const std::string_view name = short_name(item_name);
  if (name.empty())
    return -1;
  const std::string base("block/");
  const std::string plain = base + std::string(name);
  const int direct = atlas.index_of(plain);
  if (direct >= 0)
    return direct;
  // The model conventions the mesher uses: grass_block draws its top, a log its
  // bark sides (both of which the game's item model uses too).
  const int top = atlas.index_of(plain + "_top");
  if (top >= 0)
    return top;
  return atlas.index_of(plain + "_side");
}

void draw_hotbar(std::uint32_t* pixels, int width, int height, const PlayerInventory& inventory,
                 const BlockAtlas& atlas, HotbarStats* out) {
  HotbarStats stats;
  if (pixels == nullptr || width <= 0 || height <= 0) {
    if (out != nullptr)
      *out = stats;
    return;
  }
  const int row_width = kHotbarSlots * kCell;
  const int left = std::max(0, (width - row_width) / 2);
  const int top = height - kCell - kMargin;
  if (top < 0)
    return; // a frame shorter than the hotbar draws no HUD

  const auto mark = [&](int x, int y, std::uint32_t rgb) {
    if (x < 0 || y < 0 || x >= width || y >= height)
      return;
    pixels[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
           static_cast<std::size_t>(x)] = 0xFF000000u | rgb;
    ++stats.pixels;
  };

  for (int slot = 0; slot < kHotbarSlots; ++slot) {
    const int cell_x = left + slot * kCell;
    const bool selected = slot == inventory.held_slot;
    // The frame: a filled cell with a one-pixel edge, white when selected.
    for (int y = 0; y < kCell; ++y) {
      for (int x = 0; x < kCell; ++x) {
        const bool edge = x == 0 || y == 0 || x == kCell - 1 || y == kCell - 1;
        mark(cell_x + x, top + y, edge ? (selected ? kSelectedEdge : kSlotEdge) : kSlotFill);
      }
    }
    ++stats.slots;

    const ItemStack stack = inventory.hotbar(slot);
    if (stack.empty())
      continue;
    ++stats.items;
    const std::string_view name = mc::world::ItemRegistry::instance().name_of(stack.item);
    const int tile = hotbar_tile_for(atlas, name);
    if (tile >= 0) {
      blit_tile(pixels, width, height, cell_x + kIconInset, top + kIconInset, atlas, tile);
      ++stats.icons;
      stats.pixels += BlockAtlas::kTileSize * BlockAtlas::kTileSize;
    }
    if (stack.count > 1) {
      const std::string count = std::to_string(stack.count);
      const int text_x = cell_x + kCell - 1 - text_width(count, 1);
      const int text_y = top + kCell - 1 - text_height(1);
      blit_text(pixels, width, height, text_x, text_y, count, 1, kCountText, true);
      stats.pixels += static_cast<long long>(text_width(count, 1)) * text_height(1);
    }
  }
  stats.held_item = std::string(mc::world::ItemRegistry::instance().name_of(inventory.held().item));
  if (out != nullptr)
    *out = stats;
}

} // namespace mc::client
