// SPDX-License-Identifier: GPL-3.0-or-later

#include "slot_draw.h"

#include <algorithm>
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

// Source-over alpha blend of one decoded RGBA texel into the ARGB8888 frame.
void blend_pixel(std::uint32_t* pixels, int width, int height, int x, int y, std::uint32_t rgb,
                 std::uint32_t alpha, long long* pixels_written) {
  if (x < 0 || y < 0 || x >= width || y >= height || alpha == 0)
    return;
  std::size_t index =
      static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x);
  if (alpha == 255) {
    pixels[index] = 0xFF000000u | rgb;
  } else {
    const std::uint32_t dst = pixels[index];
    const auto mix = [alpha](std::uint32_t src, std::uint32_t dst_channel) {
      return (src * alpha + dst_channel * (255u - alpha) + 127u) / 255u;
    };
    const std::uint32_t r = mix((rgb >> 16) & 0xFFu, (dst >> 16) & 0xFFu);
    const std::uint32_t g = mix((rgb >> 8) & 0xFFu, (dst >> 8) & 0xFFu);
    const std::uint32_t b = mix(rgb & 0xFFu, dst & 0xFFu);
    pixels[index] = 0xFF000000u | (r << 16) | (g << 8) | b;
  }
  if (pixels_written != nullptr)
    ++*pixels_written;
}

// The item's name without its namespace ("minecraft:stone" -> "stone").
std::string_view short_name(std::string_view name) {
  const std::size_t colon = name.find(':');
  return colon == std::string_view::npos ? name : name.substr(colon + 1);
}

void blit_tile(std::uint32_t* pixels, int width, int height, int x, int y, const BlockAtlas& atlas,
               int tile, int scale, long long* pixels_written) {
  if (!atlas.image.valid() || tile < 0 || scale <= 0)
    return;
  const int columns = atlas.columns > 0 ? atlas.columns : BlockAtlas::kColumns;
  const int tile_x = (tile % columns) * BlockAtlas::kTileSize;
  const int tile_y = (tile / columns) * BlockAtlas::kTileSize;
  std::uint32_t tint = 0xFFFFFFu;
  if (static_cast<std::size_t>(tile) < atlas.tiles.size())
    tint = atlas.tiles[static_cast<std::size_t>(tile)].tint;
  for (int ty = 0; ty < BlockAtlas::kTileSize; ++ty) {
    for (int tx = 0; tx < BlockAtlas::kTileSize; ++tx) {
      const std::size_t index =
          (static_cast<std::size_t>(tile_y + ty) * static_cast<std::size_t>(atlas.image.width) +
           static_cast<std::size_t>(tile_x + tx)) *
          4;
      if (index + 3 >= atlas.image.rgba.size())
        continue;
      const std::uint32_t alpha = atlas.image.rgba[index + 3];
      if (alpha == 0)
        continue; // a cut-out texture leaves the slot frame showing
      std::uint32_t r = atlas.image.rgba[index];
      std::uint32_t g = atlas.image.rgba[index + 1];
      std::uint32_t b = atlas.image.rgba[index + 2];
      if (tint != 0xFFFFFFu) {
        r = r * ((tint >> 16) & 0xFFu) / 255u;
        g = g * ((tint >> 8) & 0xFFu) / 255u;
        b = b * (tint & 0xFFu) / 255u;
      }
      const std::uint32_t rgb = (r << 16) | (g << 8) | b;
      for (int dy = 0; dy < scale; ++dy)
        for (int dx = 0; dx < scale; ++dx)
          blend_pixel(pixels, width, height, x + tx * scale + dx, y + ty * scale + dy, rgb, alpha,
                      pixels_written);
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

void draw_image_region(std::uint32_t* pixels, int width, int height, int x, int y,
                       const Image& image, int source_x, int source_y, int source_width,
                       int source_height, int scale, long long* pixels_written) {
  if (pixels == nullptr || width <= 0 || height <= 0 || !image.valid() || scale <= 0 ||
      source_width <= 0 || source_height <= 0)
    return;
  // Clamp the requested source rectangle to the decoded image.
  const int sx0 = std::max(0, source_x);
  const int sy0 = std::max(0, source_y);
  const int sx1 = std::min(image.width, source_x + source_width);
  const int sy1 = std::min(image.height, source_y + source_height);
  if (sx0 >= sx1 || sy0 >= sy1)
    return;
  const int dest_x0 = x + (sx0 - source_x) * scale;
  const int dest_y0 = y + (sy0 - source_y) * scale;
  const int dest_x1 = x + (sx1 - source_x) * scale;
  const int dest_y1 = y + (sy1 - source_y) * scale;
  const int clip_x0 = std::max(0, dest_x0);
  const int clip_y0 = std::max(0, dest_y0);
  const int clip_x1 = std::min(width, dest_x1);
  const int clip_y1 = std::min(height, dest_y1);
  for (int py = clip_y0; py < clip_y1; ++py) {
    const int ty = sy0 + (py - dest_y0) / scale;
    for (int px = clip_x0; px < clip_x1; ++px) {
      const int tx = sx0 + (px - dest_x0) / scale;
      const std::size_t at = (static_cast<std::size_t>(ty) * static_cast<std::size_t>(image.width) +
                              static_cast<std::size_t>(tx)) *
                             4;
      if (at + 3 >= image.rgba.size())
        continue;
      const std::uint32_t alpha = image.rgba[at + 3];
      if (alpha == 0)
        continue;
      const std::uint32_t rgb = (static_cast<std::uint32_t>(image.rgba[at]) << 16) |
                                (static_cast<std::uint32_t>(image.rgba[at + 1]) << 8) |
                                static_cast<std::uint32_t>(image.rgba[at + 2]);
      blend_pixel(pixels, width, height, px, py, rgb, alpha, pixels_written);
    }
  }
}

bool draw_slot_stack(std::uint32_t* pixels, int width, int height, int left, int top,
                     const ItemStack& stack, const BlockAtlas& atlas, long long* pixels_written,
                     int scale, const ItemIconAtlas* icons) {
  if (stack.empty() || scale <= 0)
    return false;
  const std::string_view name = mc::world::ItemRegistry::instance().name_of(stack.item);
  const int icon_x = left + kSlotIconInset * scale;
  const int icon_y = top + kSlotIconInset * scale;
  bool icon = false;
  const Image* item_image = icons != nullptr ? icons->find(name) : nullptr;
  if (item_image != nullptr && item_image->valid()) {
    // Real item textures are 16x16; draw the icon box at the GUI scale with
    // the sprite's own alpha (glass bottles, tools, potions and so on).
    draw_image_region(pixels, width, height, icon_x, icon_y, *item_image, 0, 0,
                      std::min(item_image->width, BlockAtlas::kTileSize),
                      std::min(item_image->height, BlockAtlas::kTileSize), scale, pixels_written);
    icon = true;
  } else {
    const int tile = item_icon_tile(atlas, name);
    if (tile >= 0) {
      blit_tile(pixels, width, height, icon_x, icon_y, atlas, tile, scale, pixels_written);
      icon = true;
    }
  }
  if (stack.count > 1) {
    const std::string count = std::to_string(stack.count);
    const int text_x = left + (kSlotCell - 1) * scale - text_width(count, scale);
    const int text_y = top + (kSlotCell - 1) * scale - text_height(scale);
    draw_text(pixels, width, height, text_x, text_y, count, scale, kCountText, true,
              pixels_written);
  }
  return icon;
}

} // namespace mc::client
