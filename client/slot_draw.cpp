// SPDX-License-Identifier: GPL-3.0-or-later

#include "slot_draw.h"

#include <cstddef>
#include <string>
#include <string_view>

#include "pixel_font.h"
#include "world/item.h"

namespace mc::client {
namespace {

constexpr std::uint32_t kCountText = 0xFFFFFF;
constexpr std::uint32_t kCountShadow = 0x101010;

void put(std::uint32_t* pixels, int width, int height, int x, int y, std::uint32_t rgb,
         long long* pixels_written) {
  if (x < 0 || y < 0 || x >= width || y >= height)
    return;
  pixels[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
         static_cast<std::size_t>(x)] = 0xFF000000u | rgb;
  if (pixels_written != nullptr)
    ++*pixels_written;
}

// The item's name without its namespace ("minecraft:stone" -> "stone").
std::string_view short_name(std::string_view name) {
  const std::size_t colon = name.find(':');
  return colon == std::string_view::npos ? name : name.substr(colon + 1);
}

void blit_tile(std::uint32_t* pixels, int width, int height, int x, int y, const BlockAtlas& atlas,
               int tile, long long* pixels_written) {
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
      if (atlas.image.rgba[index + 3] == 0)
        continue; // a cut-out texture leaves the slot frame showing
      const std::uint32_t rgb = (static_cast<std::uint32_t>(atlas.image.rgba[index]) << 16) |
                                (static_cast<std::uint32_t>(atlas.image.rgba[index + 1]) << 8) |
                                static_cast<std::uint32_t>(atlas.image.rgba[index + 2]);
      put(pixels, width, height, x + tx, y + ty, rgb, pixels_written);
    }
  }
}

} // namespace

int item_icon_tile(const BlockAtlas& atlas, std::string_view item_name) {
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

void draw_text(std::uint32_t* pixels, int width, int height, int x, int y, std::string_view text,
               int scale, std::uint32_t colour, bool shadow, long long* pixels_written) {
  if (scale <= 0)
    return;
  if (shadow) {
    draw_text(pixels, width, height, x + scale, y + scale, text, scale, kCountShadow, false,
              pixels_written);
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
              put(pixels, width, height, pen + col * scale + dx, y + row * scale + dy, colour,
                  pixels_written);
          }
        }
      }
    }
    pen += 6 * scale; // five columns and the glyph gap
  }
}

void draw_slot_frame(std::uint32_t* pixels, int width, int height, int left, int top,
                     std::uint32_t edge, std::uint32_t fill, long long* pixels_written) {
  for (int y = 0; y < kSlotCell; ++y) {
    for (int x = 0; x < kSlotCell; ++x) {
      const bool on_edge = x == 0 || y == 0 || x == kSlotCell - 1 || y == kSlotCell - 1;
      put(pixels, width, height, left + x, top + y, on_edge ? edge : fill, pixels_written);
    }
  }
}

bool draw_slot_stack(std::uint32_t* pixels, int width, int height, int left, int top,
                     const ItemStack& stack, const BlockAtlas& atlas,
                     long long* pixels_written) {
  if (stack.empty())
    return false;
  const std::string_view name = mc::world::ItemRegistry::instance().name_of(stack.item);
  const int tile = item_icon_tile(atlas, name);
  bool icon = false;
  if (tile >= 0) {
    blit_tile(pixels, width, height, left + kSlotIconInset, top + kSlotIconInset, atlas, tile,
              pixels_written);
    icon = true;
  }
  if (stack.count > 1) {
    const std::string count = std::to_string(stack.count);
    const int text_x = left + kSlotCell - 1 - text_width(count, 1);
    const int text_y = top + kSlotCell - 1 - text_height(1);
    draw_text(pixels, width, height, text_x, text_y, count, 1, kCountText, true,
              pixels_written);
  }
  return icon;
}

} // namespace mc::client
