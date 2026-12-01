// SPDX-License-Identifier: GPL-3.0-or-later

#include "container_screen.h"

#include <algorithm>
#include <cstddef>
#include <string>

#include "pixel_font.h"
#include "slot_draw.h"

namespace mc::client {
namespace {

// The panel's flat greys. Like the hotbar this is a debug-grade HUD rather than
// a copy of the game's widget sprites, and no generated art is drawn.
constexpr std::uint32_t kPanelFill = 0xC6C6C6;
constexpr std::uint32_t kPanelEdge = 0x555555;
constexpr std::uint32_t kTitleText = 0x3F3F3F;
constexpr std::uint32_t kSlotFill = 0x8B8B8B;
constexpr std::uint32_t kSlotEdge = 0x373737;

// The furnace band under the window's own slots: the flame (the fuel left, out of
// the fuel's total) then the cooking meter (the smelt's progress, out of its
// total). The data-slot order is the block entity's ContainerData order, which is
// what `world/inventory.h` numbers the four as.
constexpr int kDataGap = 4;
constexpr int kDataHeight = 8;
constexpr int kFlameWidth = 18;
constexpr int kCookWidth = 100;
constexpr std::uint32_t kMeterTrack = 0x5A5A5A;
constexpr std::uint32_t kFlameFill = 0xFF9A20;
constexpr std::uint32_t kCookFill = 0xF0F0F0;

constexpr int kPad = 8;
constexpr int kTitleHeight = 7; // the pixel face's rows at scale 1
constexpr int kTitleGap = 8;
constexpr int kPlayerGap = 6;    // the window's slots to the player's main rows
constexpr int kHotbarGap = 4;    // the main rows to the hotbar
constexpr int kPlayerSlots = 36; // 27 main + 9 hotbar
constexpr int kPlayerMainRows = 3;

// The panel is the one surface here that is not a slot, so it keeps its own
// fill; the frames, icons and counts inside it are `slot_draw`'s.
void put(std::uint32_t* pixels, int width, int height, int x, int y, std::uint32_t rgb,
         long long* pixels_written) {
  if (x < 0 || y < 0 || x >= width || y >= height)
    return;
  pixels[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
         static_cast<std::size_t>(x)] = 0xFF000000u | rgb;
  if (pixels_written != nullptr)
    ++*pixels_written;
}

// The furnace family's menu ids in the static `MenuType` order (the same ids
// `world/container.cpp` puts on the wire): blast furnace 10, furnace 14, smoker
// 22. All three report the same four timers, so all three draw the same band.
bool is_furnace_menu(int menu_type) {
  return menu_type == 10 || menu_type == 14 || menu_type == 22;
}

// A flat meter: a track with its left portion filled to `value / total`.
// Returns the filled pixels drawn.
int draw_meter(std::uint32_t* pixels, int width, int height, int left, int top, int w, int h,
               int value, int total, std::uint32_t track, std::uint32_t fill,
               long long* pixels_written) {
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x)
      put(pixels, width, height, left + x, top + y, track, pixels_written);
  }
  if (total <= 0)
    return 0; // nothing has burned or cooked yet: the track alone is the truth
  const int clamped = std::min(std::max(value, 0), total);
  const int filled = clamped * w / total;
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < filled; ++x)
      put(pixels, width, height, left + x, top + y, fill, pixels_written);
  }
  return filled * h;
}

void draw_slot(std::uint32_t* pixels, int width, int height, int left, int top,
               const ItemStack& stack, const BlockAtlas& atlas, ContainerScreenStats* stats) {
  draw_slot_frame(pixels, width, height, left, top, kSlotEdge, kSlotFill, &stats->pixels);
  ++stats->slots;
  if (stack.empty())
    return;
  ++stats->items;
  if (draw_slot_stack(pixels, width, height, left, top, stack, atlas, &stats->pixels))
    ++stats->icons;
}

} // namespace

void draw_container_screen(std::uint32_t* pixels, int width, int height,
                           const ContainerWindow& window, const BlockAtlas& atlas,
                           ContainerScreenStats* out) {
  ContainerScreenStats stats;
  if (out != nullptr)
    *out = stats;
  if (pixels == nullptr || width <= 0 || height <= 0 || !window.open())
    return;

  // The wire carries the window's own slots first, then the player's 36 (a
  // single chest is 63, a furnace 39). A window smaller than the player's 36 is
  // all its own — no real menu is, but nothing here assumes one.
  const int total = static_cast<int>(window.slots.size());
  const int own = total >= kPlayerSlots ? total - kPlayerSlots : total;
  const int player = total - own;
  const int own_rows = (own + 8) / 9;

  const int cells_width = 9 * kSlotCell;
  const int panel_w = cells_width + 2 * kPad;
  const int own_height = own_rows * kSlotCell;
  const int player_height = player > 0 ? kPlayerMainRows * kSlotCell + kHotbarGap + kSlotCell : 0;
  // The furnace family's four timers are drawn as one band under its three
  // slots; a menu without them (a chest, a hopper) grows by nothing.
  const bool furnace_data = is_furnace_menu(window.menu_type) && window.data.size() >= 4;
  const int data_height = furnace_data ? kDataGap + kDataHeight : 0;
  const int body_height =
      own_height + data_height + (own_rows > 0 && player > 0 ? kPlayerGap : 0) + player_height;
  const int panel_h = kPad + kTitleHeight + kTitleGap + body_height + kPad;

  const int panel_x = std::max(0, (width - panel_w) / 2);
  const int panel_y = std::max(0, (height - panel_h) / 2);

  for (int y = 0; y < panel_h; ++y) {
    for (int x = 0; x < panel_w; ++x) {
      const bool edge = x == 0 || y == 0 || x == panel_w - 1 || y == panel_h - 1;
      put(pixels, width, height, panel_x + x, panel_y + y, edge ? kPanelEdge : kPanelFill,
          &stats.pixels);
    }
  }

  stats.title = window.title;
  const int title_x = panel_x + std::max(kPad, (panel_w - text_width(window.title, 1)) / 2);
  const int title_y = panel_y + kPad;
  draw_text(pixels, width, height, title_x, title_y, window.title, 1, kTitleText, false,
            &stats.pixels);

  const int body_top = title_y + kTitleHeight + kTitleGap;
  const int left = panel_x + kPad;
  for (int index = 0; index < own; ++index) {
    const int row = index / 9;
    const int column = index % 9;
    draw_slot(pixels, width, height, left + column * kSlotCell, body_top + row * kSlotCell,
              window.slots[static_cast<std::size_t>(index)], atlas, &stats);
  }
  if (furnace_data) {
    const int band_top = body_top + own_height + kDataGap;
    stats.data_slots = static_cast<int>(window.data.size());
    stats.flame_pixels = draw_meter(pixels, width, height, left, band_top, kFlameWidth,
                                    kDataHeight, window.data[0], window.data[1], kMeterTrack,
                                    kFlameFill, &stats.pixels);
    stats.progress_pixels = draw_meter(pixels, width, height, left + kFlameWidth + kDataGap,
                                       band_top, kCookWidth, kDataHeight, window.data[2],
                                       window.data[3], kMeterTrack, kCookFill, &stats.pixels);
  }
  if (player > 0) {
    const int player_top =
        body_top + own_height + data_height + (own_rows > 0 ? kPlayerGap : 0);
    for (int index = 0; index < kPlayerSlots && own + index < total; ++index) {
      const int row = index < kPlayerMainRows * 9 ? index / 9 : kPlayerMainRows;
      const int column = index < kPlayerMainRows * 9 ? index % 9 : index - kPlayerMainRows * 9;
      const int y = index < kPlayerMainRows * 9
                        ? player_top + row * kSlotCell
                        : player_top + kPlayerMainRows * kSlotCell + kHotbarGap;
      draw_slot(pixels, width, height, left + column * kSlotCell, y,
                window.slots[static_cast<std::size_t>(own + index)], atlas, &stats);
    }
  }

  stats.own_slots = own;
  stats.player_slots = player;
  stats.drawn = true;
  if (out != nullptr)
    *out = stats;
}

} // namespace mc::client
