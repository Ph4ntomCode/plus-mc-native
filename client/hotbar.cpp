// SPDX-License-Identifier: GPL-3.0-or-later

#include "hotbar.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>

#include "gui_textures.h"
#include "pixel_font.h"
#include "slot_draw.h"
#include "world/item.h"

namespace mc::client {
namespace {

constexpr int kMargin = 4;

// Fallback greys used only when the installed 26.3 hotbar sprites are absent
// (for example a synthetic test cache); no generated art is drawn.
constexpr std::uint32_t kSlotFill = 0x6E6E6E;
constexpr std::uint32_t kSlotEdge = 0x242424;
constexpr std::uint32_t kSelectedEdge = 0xFFFFFF;

struct HudCanvas {
  int scale = 1;
  int logical_w = 0;
  int logical_h = 0;
  int ox = 0;
  int oy = 0;
};

bool hud_canvas(int width, int height, int gui_scale, HudCanvas* out) {
  if (width <= 0 || height <= 0 || out == nullptr)
    return false;
  const int scale = std::max(1, gui_scale);
  const int logical_w = width / scale;
  const int logical_h = height / scale;
  if (logical_w <= 0 || logical_h <= 0)
    return false;
  out->scale = scale;
  out->logical_w = logical_w;
  out->logical_h = logical_h;
  out->ox = (width - logical_w * scale) / 2;
  out->oy = (height - logical_h * scale) / 2;
  return true;
}

// Blits one real sprite at a logical GUI coordinate, clipped to the frame.
bool blit_hud_sprite(std::uint32_t* pixels, int width, int height, const HudCanvas& canvas,
                     const Image& image, int logical_x, int logical_y) {
  if (!image.valid())
    return false;
  draw_image_region(pixels, width, height, canvas.ox + logical_x * canvas.scale,
                    canvas.oy + logical_y * canvas.scale, image, 0, 0, image.width, image.height,
                    canvas.scale, nullptr);
  return true;
}

// Blits a horizontal slice of a real sprite (the XP progress fill).
bool blit_hud_slice(std::uint32_t* pixels, int width, int height, const HudCanvas& canvas,
                    const Image& image, int logical_x, int logical_y, int source_width) {
  if (!image.valid() || source_width <= 0)
    return false;
  draw_image_region(pixels, width, height, canvas.ox + logical_x * canvas.scale,
                    canvas.oy + logical_y * canvas.scale, image, 0, 0,
                    std::min(source_width, image.width), image.height, canvas.scale, nullptr);
  return true;
}

} // namespace

int hotbar_tile_for(const BlockAtlas& atlas, std::string_view item_name) {
  return item_icon_tile(atlas, item_name);
}

void draw_hotbar(std::uint32_t* pixels, int width, int height, const PlayerInventory& inventory,
                 const BlockAtlas& atlas, HotbarStats* out, const GuiTextures* gui,
                 int gui_scale, const ItemIconAtlas* icons) {
  HotbarStats stats;
  if (pixels == nullptr || width <= 0 || height <= 0) {
    if (out != nullptr)
      *out = stats;
    return;
  }
  const int scale = std::max(1, gui_scale);
  const bool real_hotbar = gui != nullptr && gui->has_hotbar();
  if (real_hotbar) {
    // Vanilla Hud: hotbar 182x22 at (guiWidth/2 - 91, guiHeight - 22), the
    // selection frame 24x23 one logical pixel left/up of the held slot, and
    // each item icon 16x16 at (left + 3 + slot*20, top + 3).
    const int logical_w = width / scale;
    const int logical_h = height / scale;
    const int ox = (width - logical_w * scale) / 2;
    const int oy = (height - logical_h * scale) / 2;
    const int left = ox + (logical_w / 2 - 91) * scale;
    const int top = oy + (logical_h - 22) * scale;
    const int hotbar_w = gui->hotbar.width;
    const int hotbar_h = gui->hotbar.height;
    if (logical_w < hotbar_w || logical_h < hotbar_h) {
      if (out != nullptr)
        *out = stats;
      return;
    }
    draw_image_region(pixels, width, height, left, top, gui->hotbar, 0, 0, hotbar_w, hotbar_h,
                      scale, &stats.pixels);
    const int held = std::clamp(inventory.held_slot, 0, kHotbarSlots - 1);
    draw_image_region(pixels, width, height, left - scale + held * kSlotCell * scale,
                      top - scale, gui->hotbar_selection, 0, 0, gui->hotbar_selection.width,
                      gui->hotbar_selection.height, scale, &stats.pixels);
    stats.slots = kHotbarSlots;
    for (int slot = 0; slot < kHotbarSlots; ++slot) {
      const ItemStack stack = inventory.hotbar(slot);
      if (stack.empty())
        continue;
      ++stats.items;
      const int cell_x = left + (1 + slot * kSlotCell) * scale;
      const int cell_y = top + scale;
      if (draw_slot_stack(pixels, width, height, cell_x, cell_y, stack, atlas, &stats.pixels,
                          scale, icons))
        ++stats.icons;
    }
    stats.held_item =
        std::string(mc::world::ItemRegistry::instance().name_of(inventory.held().item));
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
    if (draw_slot_stack(pixels, width, height, cell_x, top, stack, atlas, &stats.pixels, 1, icons))
      ++stats.icons;
  }
  stats.held_item = std::string(mc::world::ItemRegistry::instance().name_of(inventory.held().item));
  if (out != nullptr)
    *out = stats;
}

bool draw_hud_bars(std::uint32_t* pixels, int width, int height, const HudStatus& status,
                   const GuiTextures* gui, int gui_scale) {
  if (pixels == nullptr || gui == nullptr)
    return false;
  HudCanvas canvas;
  if (!hud_canvas(width, height, gui_scale, &canvas))
    return false;
  // The bars share the hotbar's 182-pixel logical width; a frame too small for
  // that canvas has no room for them (the hotbar itself draws nothing there).
  if (canvas.logical_w < 182 || canvas.logical_h < 22)
    return false;

  bool drew = false;
  const int x_left = canvas.logical_w / 2 - 91;
  const int x_right = canvas.logical_w / 2 + 91;
  const int y_line = canvas.logical_h - 39;
  const int xp_y = canvas.logical_h - 29; // ContextualBar: height - 24 - 5

  // Experience bar: 182x5 background, progress clipped to floor(progress*183)
  // (vanilla's own width), then the outlined level number centred above it.
  if (blit_hud_sprite(pixels, width, height, canvas, gui->experience_bar_background, x_left,
                      xp_y))
    drew = true;
  const float progress = std::clamp(status.xp_progress, 0.0f, 1.0f);
  const int progress_px = std::clamp(static_cast<int>(progress * 183.0f), 0, 182);
  if (progress_px > 0 &&
      blit_hud_slice(pixels, width, height, canvas, gui->experience_bar_progress, x_left, xp_y,
                     progress_px))
    drew = true;
  if (status.xp_level > 0) {
    const std::string level = std::to_string(status.xp_level);
    const int level_w = text_width(level, 1);
    const int lx = canvas.ox + ((canvas.logical_w - level_w) / 2) * canvas.scale;
    const int ly = canvas.oy + (canvas.logical_h - 35) * canvas.scale; // height - 24 - 9 - 2
    const int s = canvas.scale;
    // Vanilla draws a 1-pixel black outline on all four sides, then the green
    // number (#80FF20) on top.
    draw_text(pixels, width, height, lx - s, ly, level, s, 0x000000, false, nullptr);
    draw_text(pixels, width, height, lx + s, ly, level, s, 0x000000, false, nullptr);
    draw_text(pixels, width, height, lx, ly - s, level, s, 0x000000, false, nullptr);
    draw_text(pixels, width, height, lx, ly + s, level, s, 0x000000, false, nullptr);
    draw_text(pixels, width, height, lx, ly, level, s, 0x80FF20, false, nullptr);
    drew = true;
  }

  // Health and absorption hearts. Vanilla lays out ceil(maxHealth/2) hearts
  // plus ceil(absorption/2) absorption hearts, ten per row, 8 pixels apart.
  const float max_health = std::max(0.0f, status.max_health);
  const float health = std::clamp(status.health, 0.0f, max_health);
  const float absorption = std::max(0.0f, status.absorption);
  const int max_hearts = std::max(1, static_cast<int>(std::ceil(max_health / 2.0f)));
  const int absorption_hearts = static_cast<int>(std::ceil(absorption / 2.0f));
  const int total_hearts = max_hearts + absorption_hearts;
  const int heart_rows = std::max(1, static_cast<int>(std::ceil((max_health + absorption) / 20.0f)));
  const int health_points = static_cast<int>(std::ceil(health));
  const int absorption_points = static_cast<int>(std::ceil(absorption));
  for (int heart = total_hearts - 1; heart >= 0; --heart) {
    const int row = heart / 10;
    const int column = heart % 10;
    const int hx = x_left + column * 8;
    const int hy = y_line - row * 10;
    if (blit_hud_sprite(pixels, width, height, canvas, gui->heart_container, hx, hy))
      drew = true;
    if (heart < max_hearts) {
      if (2 * heart < health_points) {
        const bool half = 2 * heart + 1 == health_points;
        const Image& fill = half ? gui->heart_half : gui->heart_full;
        if (blit_hud_sprite(pixels, width, height, canvas, fill, hx, hy))
          drew = true;
      }
    } else {
      const int points = 2 * (heart - max_hearts);
      if (points < absorption_points) {
        const bool half = points + 1 == absorption_points;
        const Image& fill = half ? gui->heart_absorbing_half : gui->heart_absorbing_full;
        if (blit_hud_sprite(pixels, width, height, canvas, fill, hx, hy))
          drew = true;
      }
    }
  }

  // Armour row above the hearts, only when the player wears armour.
  const int armor_points = std::clamp(status.armor, 0, 20);
  if (armor_points > 0) {
    const int armor_y = y_line - (heart_rows - 1) * 10 - 10;
    for (int i = 0; i < 10; ++i) {
      const int ax = x_left + i * 8;
      const Image* sprite = nullptr;
      if (2 * i + 1 < armor_points)
        sprite = &gui->armor_full;
      else if (2 * i + 1 == armor_points)
        sprite = &gui->armor_half;
      else
        sprite = &gui->armor_empty;
      if (blit_hud_sprite(pixels, width, height, canvas, *sprite, ax, armor_y))
        drew = true;
    }
  }

  // Food row above the hotbar's right end, drawn right-to-left.
  const int food_points = std::clamp(status.food, 0, 20);
  const Image& food_empty =
      status.hunger_effect && gui->food_empty_hunger.valid() ? gui->food_empty_hunger
                                                             : gui->food_empty;
  const Image& food_full = status.hunger_effect && gui->food_full_hunger.valid()
                               ? gui->food_full_hunger
                               : gui->food_full;
  const Image& food_half = status.hunger_effect && gui->food_half_hunger.valid()
                               ? gui->food_half_hunger
                               : gui->food_half;
  for (int i = 0; i < 10; ++i) {
    const int fx = x_right - i * 8 - 9;
    if (blit_hud_sprite(pixels, width, height, canvas, food_empty, fx, y_line))
      drew = true;
    if (2 * i + 1 < food_points) {
      if (blit_hud_sprite(pixels, width, height, canvas, food_full, fx, y_line))
        drew = true;
    } else if (2 * i + 1 == food_points) {
      if (blit_hud_sprite(pixels, width, height, canvas, food_half, fx, y_line))
        drew = true;
    }
  }

  // Air bubbles above the food, shown underwater or whenever air is missing.
  if (status.max_air > 0 && (status.underwater || status.air < status.max_air)) {
    const int max_air = std::max(1, status.max_air);
    const int current = std::clamp(status.air, 0, max_air);
    const auto bubble_count = [max_air](int value) {
      return static_cast<int>(
          std::ceil(static_cast<float>(value) * 10.0f / static_cast<float>(max_air)));
    };
    const int full = std::clamp(bubble_count(current - 2), 0, 10);
    const int popping = std::clamp(bubble_count(current), 0, 10);
    const int delay = (current != 0 && status.underwater) ? 1 : 0;
    const int empty_after = std::clamp(bubble_count(current + delay), 0, 10);
    const int air_y = y_line - (heart_rows - 1) * 10 - 10;
    for (int i = 1; i <= 10; ++i) {
      const int bx = x_right - (i - 1) * 8 - 9;
      const Image* sprite = nullptr;
      if (i <= full)
        sprite = &gui->air;
      else if (i == popping)
        sprite = &gui->air_bursting;
      else if (i > empty_after)
        sprite = &gui->air_empty;
      if (sprite != nullptr && blit_hud_sprite(pixels, width, height, canvas, *sprite, bx, air_y))
        drew = true;
    }
  }
  return drew;
}

bool draw_crosshair_image(std::uint32_t* pixels, int width, int height, const GuiTextures* gui,
                          int gui_scale) {
  if (pixels == nullptr || width <= 0 || height <= 0 || gui == nullptr ||
      !gui->has_crosshair())
    return false;
  const int scale = std::max(1, gui_scale);
  const int logical_w = width / scale;
  const int logical_h = height / scale;
  const int ox = (width - logical_w * scale) / 2;
  const int oy = (height - logical_h * scale) / 2;
  const int sprite_w = gui->crosshair.width;
  const int sprite_h = gui->crosshair.height;
  if (logical_w < sprite_w || logical_h < sprite_h)
    return false;
  const int x = ox + ((logical_w - sprite_w) / 2) * scale;
  const int y = oy + ((logical_h - sprite_h) / 2) * scale;
  long long written = 0;
  draw_image_region(pixels, width, height, x, y, gui->crosshair, 0, 0, sprite_w, sprite_h,
                    scale, &written);
  return written > 0;
}

} // namespace mc::client
