// SPDX-License-Identifier: GPL-3.0-or-later

#include "container_screen.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <string_view>

#include "gui_textures.h"
#include "pixel_font.h"
#include "slot_draw.h"

namespace mc::client {
namespace {

// Fallback flat greys used only when the installed 26.3 container sprites are
// absent (for example a synthetic test cache); no generated art is drawn.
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
constexpr int kInventoryWidth = 176;
constexpr int kInventoryHeight = 166;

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
               const ItemStack& stack, const BlockAtlas& atlas, ContainerScreenStats* stats,
               const ItemIconAtlas* icons = nullptr) {
  draw_slot_frame(pixels, width, height, left, top, kSlotEdge, kSlotFill, &stats->pixels);
  ++stats->slots;
  if (stack.empty())
    return;
  ++stats->items;
  if (draw_slot_stack(pixels, width, height, left, top, stack, atlas, &stats->pixels, 1, icons))
    ++stats->icons;
}

// A real panel slot: the panel texture already draws the 18x18 slot frame, so
// only the 16x16 item icon (two logical pixels inside that frame) and the
// stack count are drawn. `slot_x`/`slot_y` are the 26.3 Slot.x/Slot.y values
// (top-left of the 16x16 item area relative to the panel).
void draw_panel_stack(std::uint32_t* pixels, int width, int height, int panel_left, int panel_top,
                      int slot_x, int slot_y, int scale, const ItemStack& stack,
                      const BlockAtlas& atlas, ContainerScreenStats* stats,
                      const ItemIconAtlas* icons) {
  ++stats->slots;
  if (stack.empty())
    return;
  ++stats->items;
  if (draw_slot_stack(pixels, width, height, panel_left + (slot_x - 2) * scale,
                      panel_top + (slot_y - 2) * scale, stack, atlas, &stats->pixels, scale,
                      icons))
    ++stats->icons;
}

// The 24x24 slot highlight is drawn at Slot.x-4/Slot.y-4 (Slot.x/y are the
// 16x16 icon origin), so it is exactly centred on the 18x18 slot frame.
void draw_panel_highlight(std::uint32_t* pixels, int width, int height, int panel_left,
                          int panel_top, int slot_x, int slot_y, int scale, const Image& image,
                          long long* pixels_written) {
  if (!image.valid())
    return;
  draw_image_region(pixels, width, height, panel_left + (slot_x - 4) * scale,
                    panel_top + (slot_y - 4) * scale, image, 0, 0, image.width, image.height,
                    scale, pixels_written);
}

// Vanilla extractCarriedItem renders the cursor's stack 8 logical pixels up and
// left of the mouse: the 16x16 icon is centred on the pointer. The slot cell
// our stack helper uses has a 2-pixel inset, so its top-left is 10 logical
// pixels up/left of the cursor. Without a cursor position the stack is placed
// just outside the panel's top-right corner so smoke frames still see it.
void draw_carried_stack(std::uint32_t* pixels, int width, int height, const ItemStack& carried,
                        const BlockAtlas& atlas, ContainerScreenStats* stats, int scale,
                        int cursor_x, int cursor_y, int panel_left, int panel_top,
                        int panel_w, const ItemIconAtlas* icons) {
  if (carried.empty() || width <= 0 || height <= 0 || scale < 1)
    return;
  int cell_x = 0, cell_y = 0;
  if (cursor_x >= 0 && cursor_y >= 0) {
    cell_x = cursor_x - 10 * scale;
    cell_y = cursor_y - 10 * scale;
  } else {
    cell_x = panel_left + panel_w * scale + 2 * scale;
    if (cell_x + kSlotCell * scale > width)
      cell_x = panel_left - (kSlotCell + 2) * scale;
    cell_y = panel_top;
  }
  if (cell_x < -kSlotCell * scale || cell_x > width || cell_y < -kSlotCell * scale ||
      cell_y > height)
    return;
  if (draw_slot_stack(pixels, width, height, cell_x, cell_y, carried, atlas, &stats->pixels,
                      scale, icons))
    stats->carried_drawn = true;
}

// ---------------------------------------------------------------------------
// Real 26.3 container screens, from the player's own GUI textures.
//
// Coordinates mirror the vanilla classes: ContainerScreen slices generic_54
// (top rows*18+17 then the 96-high player section from y=126), ChestMenu puts
// the container grid at (8,18) and the player main inventory at 18+rows*18+13;
// the furnace family draws at 176x166 with the input/fuel/result slots at
// (56,17)/(56,53)/(116,35) and the player inventory at y=84; HopperMenu uses
// (44+col*18,20) and player y=51; DispenserMenu uses the 3x3 grid at (62,17);
// BrewingStandMenu uses its three bottle/fuel/ingredient coordinates; and the
// shulker box is a 3-row panel with the player inventory at y=84.
// ---------------------------------------------------------------------------

enum class PanelKind {
  GenericChest,
  Furnace,
  BlastFurnace,
  Smoker,
  Hopper,
  ShulkerBox,
  Dispenser,
  BrewingStand,
  CraftingTable,
  Anvil,
  Enchantment,
  Beacon,
  Loom,
  CartographyTable,
  Smithing,
  Stonecutter,
  Grindstone,
  Crafter
};

struct RealPanel {
  PanelKind kind = PanelKind::GenericChest;
  const Image* image = nullptr;
  int image_width = 176;
  int image_height = 166;
  int rows = 3;
  int own_capacity = 0;
  int player_main_top = 84;
};

bool resolve_real_panel(const ContainerWindow& window, int own, const GuiTextures& gui,
                        RealPanel* out) {
  const auto set = [&](PanelKind kind, const Image* image, int width, int height, int capacity,
                       int player_top, int rows) {
    if (image == nullptr || !image->valid() || own != capacity)
      return false;
    out->kind = kind;
    out->image = image;
    out->image_width = width;
    out->image_height = height;
    out->rows = rows;
    out->own_capacity = capacity;
    out->player_main_top = player_top;
    return true;
  };
  const int menu = window.menu_type;
  if (menu == 10)
    return set(PanelKind::BlastFurnace, &gui.blast_furnace, 176, 166, 3, 84, 0);
  if (menu == 14)
    return set(PanelKind::Furnace, &gui.furnace, 176, 166, 3, 84, 0);
  if (menu == 22)
    return set(PanelKind::Smoker, &gui.smoker, 176, 166, 3, 84, 0);
  if (menu == 16)
    return set(PanelKind::Hopper, &gui.hopper, 176, 133, 5, 51, 0);
  if (menu == 20)
    return set(PanelKind::ShulkerBox, &gui.shulker_box, 176, 166, 27, 84, 3);
  if (menu == 6)
    return set(PanelKind::Dispenser, &gui.dispenser, 176, 166, 9, 84, 0);
  if (menu == 11)
    return set(PanelKind::BrewingStand, &gui.brewing_stand, 176, 166, 5, 84, 0);
  if (menu == 12)
    return set(PanelKind::CraftingTable, &gui.crafting_table, 176, 166, 10, 84, 0);
  if (menu == 8)
    return set(PanelKind::Anvil, &gui.anvil, 176, 166, 3, 84, 0);
  if (menu == 13)
    return set(PanelKind::Enchantment, &gui.enchanting_table, 176, 166, 2, 84, 0);
  if (menu == 9)
    return set(PanelKind::Beacon, &gui.beacon, 230, 219, 1, 137, 0);
  if (menu == 18)
    return set(PanelKind::Loom, &gui.loom, 176, 166, 4, 84, 0);
  if (menu == 23)
    return set(PanelKind::CartographyTable, &gui.cartography_table, 176, 166, 3, 84, 0);
  if (menu == 21)
    return set(PanelKind::Smithing, &gui.smithing, 176, 166, 4, 84, 0);
  if (menu == 24)
    return set(PanelKind::Stonecutter, &gui.stonecutter, 176, 166, 2, 84, 0);
  if (menu == 15)
    return set(PanelKind::Grindstone, &gui.grindstone, 176, 166, 3, 84, 0);
  if (menu == 7)
    return set(PanelKind::Crafter, &gui.crafter, 176, 166, 10, 84, 0);
  if ((menu >= 0 && menu <= 5) ||
      (own > 0 && own % 9 == 0 && own / 9 >= 1 && own / 9 <= 6)) {
    int rows = own > 0 && own % 9 == 0 && own / 9 >= 1 && own / 9 <= 6 ? own / 9 : menu + 1;
    if (rows < 1 || rows > 6)
      return false;
    return set(PanelKind::GenericChest, &gui.generic_54, 176, 114 + rows * 18, rows * 9,
               18 + rows * 18 + 13, rows);
  }
  return false;
}

bool own_slot_position(PanelKind kind, int rows, int index, int* out_x, int* out_y) {
  switch (kind) {
    case PanelKind::GenericChest:
    case PanelKind::ShulkerBox: {
      const int row_count = kind == PanelKind::ShulkerBox ? 3 : rows;
      if (index < 0 || index >= row_count * 9)
        return false;
      *out_x = 8 + (index % 9) * 18;
      *out_y = 18 + (index / 9) * 18;
      return true;
    }
    case PanelKind::Furnace:
    case PanelKind::BlastFurnace:
    case PanelKind::Smoker: {
      if (index == 0) {
        *out_x = 56;
        *out_y = 17;
      } else if (index == 1) {
        *out_x = 56;
        *out_y = 53;
      } else if (index == 2) {
        *out_x = 116;
        *out_y = 35;
      } else {
        return false;
      }
      return true;
    }
    case PanelKind::Hopper:
      if (index < 0 || index >= 5)
        return false;
      *out_x = 44 + index * 18;
      *out_y = 20;
      return true;
    case PanelKind::Dispenser:
      if (index < 0 || index >= 9)
        return false;
      *out_x = 62 + (index % 3) * 18;
      *out_y = 17 + (index / 3) * 18;
      return true;
    case PanelKind::BrewingStand: {
      static constexpr int kX[5] = {56, 79, 102, 79, 17};
      static constexpr int kY[5] = {51, 58, 51, 17, 17};
      if (index < 0 || index >= 5)
        return false;
      *out_x = kX[index];
      *out_y = kY[index];
      return true;
    }
    case PanelKind::CraftingTable:
      if (index == 0) {
        *out_x = 124;
        *out_y = 35;
      } else if (index >= 1 && index <= 9) {
        const int grid = index - 1;
        *out_x = 30 + (grid % 3) * 18;
        *out_y = 17 + (grid / 3) * 18;
      } else {
        return false;
      }
      return true;
    case PanelKind::Anvil:
      if (index == 0) {
        *out_x = 27;
        *out_y = 47;
      } else if (index == 1) {
        *out_x = 76;
        *out_y = 47;
      } else if (index == 2) {
        *out_x = 134;
        *out_y = 47;
      } else {
        return false;
      }
      return true;
    case PanelKind::Enchantment:
      if (index == 0) {
        *out_x = 15;
        *out_y = 47;
      } else if (index == 1) {
        *out_x = 35;
        *out_y = 47;
      } else {
        return false;
      }
      return true;
    case PanelKind::Beacon:
      if (index == 0) {
        *out_x = 136;
        *out_y = 110;
      } else {
        return false;
      }
      return true;
    case PanelKind::Loom:
      if (index == 0) {
        *out_x = 13;
        *out_y = 26;
      } else if (index == 1) {
        *out_x = 33;
        *out_y = 26;
      } else if (index == 2) {
        *out_x = 23;
        *out_y = 45;
      } else if (index == 3) {
        *out_x = 143;
        *out_y = 57;
      } else {
        return false;
      }
      return true;
    case PanelKind::CartographyTable:
      if (index == 0) {
        *out_x = 15;
        *out_y = 15;
      } else if (index == 1) {
        *out_x = 15;
        *out_y = 52;
      } else if (index == 2) {
        *out_x = 145;
        *out_y = 39;
      } else {
        return false;
      }
      return true;
    case PanelKind::Smithing:
      if (index == 0) {
        *out_x = 8;
        *out_y = 48;
      } else if (index == 1) {
        *out_x = 26;
        *out_y = 48;
      } else if (index == 2) {
        *out_x = 44;
        *out_y = 48;
      } else if (index == 3) {
        *out_x = 98;
        *out_y = 48;
      } else {
        return false;
      }
      return true;
    case PanelKind::Stonecutter:
      if (index == 0) {
        *out_x = 20;
        *out_y = 33;
      } else if (index == 1) {
        *out_x = 143;
        *out_y = 33;
      } else {
        return false;
      }
      return true;
    case PanelKind::Grindstone:
      if (index == 0) {
        *out_x = 49;
        *out_y = 19;
      } else if (index == 1) {
        *out_x = 49;
        *out_y = 40;
      } else if (index == 2) {
        *out_x = 129;
        *out_y = 34;
      } else {
        return false;
      }
      return true;
    case PanelKind::Crafter:
      if (index == 9) {
        *out_x = 134;
        *out_y = 35;
      } else if (index >= 0 && index <= 8) {
        *out_x = 26 + (index % 3) * 18;
        *out_y = 17 + (index / 3) * 18;
      } else {
        return false;
      }
      return true;
  }
  return false;
}

bool real_panel_slot_position(const RealPanel& panel, int own, int total, int index, int* x,
                              int* y) {
  if (index < 0 || index >= total)
    return false;
  if (index < own)
    return own_slot_position(panel.kind, panel.rows, index, x, y);
  const int p = index - own;
  if (p >= kPlayerSlots)
    return false;
  if (p < kPlayerMainRows * 9) {
    *x = 8 + (p % 9) * 18;
    *y = panel.player_main_top + (p / 9) * 18;
  } else {
    *x = 8 + (p - kPlayerMainRows * 9) * 18;
    *y = panel.player_main_top + kPlayerMainRows * 18 + 4;
  }
  return true;
}

int meter_fill_pixels(int value, int total, int width) {
  if (total <= 0)
    return 0; // matches draw_meter(): no fill until the server sends a total
  const int clamped = std::min(std::max(value, 0), total);
  return clamped * width / total * kDataHeight;
}

bool draw_real_container(std::uint32_t* pixels, int width, int height,
                         const ContainerWindow& window, const BlockAtlas& atlas,
                         const GuiTextures& gui, int gui_scale,
                         std::string_view player_inventory_label, int hovered_slot, int cursor_x,
                         int cursor_y, const ItemIconAtlas* icons, ContainerScreenStats* stats) {
  if (gui_scale < 1)
    return false;
  const int scale = gui_scale;
  const int total = static_cast<int>(window.slots.size());
  const int own = total >= kPlayerSlots ? total - kPlayerSlots : total;
  const int player = total - own;
  RealPanel panel;
  if (!resolve_real_panel(window, own, gui, &panel))
    return false;
  if (player > kPlayerSlots || player < 0)
    return false;

  const int logical_w = width / scale;
  const int logical_h = height / scale;
  const int ox = (width - logical_w * scale) / 2;
  const int oy = (height - logical_h * scale) / 2;
  const int left = ox + ((logical_w - panel.image_width) / 2) * scale;
  const int top = oy + ((logical_h - panel.image_height) / 2) * scale;

  // The panel, exactly as ContainerScreen slices generic_54 or blits the fixed
  // 176x166 / 176x133 textures.
  if (panel.kind == PanelKind::GenericChest) {
    const int top_strip = panel.rows * 18 + 17;
    draw_image_region(pixels, width, height, left, top, *panel.image, 0, 0, 176, top_strip,
                      scale, &stats->pixels);
    draw_image_region(pixels, width, height, left, top + top_strip * scale, *panel.image, 0,
                      126, 176, 96, scale, &stats->pixels);
  } else {
    draw_image_region(pixels, width, height, left, top, *panel.image, 0, 0, panel.image_width,
                      panel.image_height, scale, &stats->pixels);
  }

  draw_text(pixels, width, height, left + 8 * scale, top + 6 * scale, window.title, scale,
            0x404040, false, &stats->pixels);
  if (!player_inventory_label.empty())
    draw_text(pixels, width, height, left + 8 * scale,
              top + (panel.image_height - 94) * scale, player_inventory_label, scale, 0x404040,
              false, &stats->pixels);

  // Where a hovered menu slot sits on the real panel, for both the window's own
  // slots and the player's encoded 36 (main 27 + hotbar 9).
  int hover_x = 0, hover_y = 0;
  bool hover_ok = false;
  if (hovered_slot >= 0 && hovered_slot < total) {
    hover_ok = real_panel_slot_position(panel, own, total, hovered_slot, &hover_x, &hover_y);
    if (hover_ok)
      stats->hovered_slot = hovered_slot;
  }
  if (hover_ok)
    draw_panel_highlight(pixels, width, height, left, top, hover_x, hover_y, scale,
                         gui.slot_highlight_back, &stats->pixels);

  for (int index = 0; index < total; ++index) {
    int slot_x = 0, slot_y = 0;
    if (!real_panel_slot_position(panel, own, total, index, &slot_x, &slot_y))
      return false;
    draw_panel_stack(pixels, width, height, left, top, slot_x, slot_y, scale,
                     window.slots[static_cast<std::size_t>(index)], atlas, stats, icons);
  }
  if (hover_ok)
    draw_panel_highlight(pixels, width, height, left, top, hover_x, hover_y, scale,
                         gui.slot_highlight_front, &stats->pixels);
  draw_carried_stack(pixels, width, height, window.carried, atlas, stats, scale, cursor_x,
                     cursor_y, left, top, panel.image_width, icons);

  const bool furnace_data = is_furnace_menu(window.menu_type) && window.data.size() >= 4;
  if (furnace_data) {
    stats->data_slots = static_cast<int>(window.data.size());
    stats->flame_pixels = meter_fill_pixels(window.data[0], window.data[1], kFlameWidth);
    stats->progress_pixels = meter_fill_pixels(window.data[2], window.data[3], kCookWidth);
    const Image* lit = nullptr;
    const Image* burn = nullptr;
    if (panel.kind == PanelKind::BlastFurnace) {
      lit = &gui.blast_furnace_lit;
      burn = &gui.blast_furnace_burn;
    } else if (panel.kind == PanelKind::Smoker) {
      lit = &gui.smoker_lit;
      burn = &gui.smoker_burn;
    } else {
      lit = &gui.furnace_lit;
      burn = &gui.furnace_burn;
    }
    if (lit != nullptr && lit->valid() && window.data[1] > 0 && window.data[0] > 0) {
      const float progress = std::clamp(
          static_cast<float>(window.data[0]) / static_cast<float>(window.data[1]), 0.0f, 1.0f);
      const int height_px = std::clamp(static_cast<int>(std::ceil(progress * 13.0f)) + 1, 1, 14);
      draw_image_region(pixels, width, height, left + 56 * scale,
                        top + (36 + 14 - height_px) * scale, *lit, 0, 14 - height_px, 14,
                        height_px, scale, &stats->pixels);
    }
    if (burn != nullptr && burn->valid() && window.data[3] > 0 && window.data[2] > 0) {
      const float progress = std::clamp(
          static_cast<float>(window.data[2]) / static_cast<float>(window.data[3]), 0.0f, 1.0f);
      const int width_px = std::clamp(static_cast<int>(std::ceil(progress * 24.0f)), 0, 24);
      if (width_px > 0)
        draw_image_region(pixels, width, height, left + 79 * scale, top + 34 * scale, *burn, 0,
                          0, width_px, 16, scale, &stats->pixels);
    }
  }

  stats->title = window.title;
  stats->own_slots = own;
  stats->player_slots = player;
  stats->drawn = true;
  return true;
}

// The synthetic fallback panel's geometry, shared by draw, hit-testing and the
// hover highlight so they can never disagree about where a slot is.
struct FlatLayout {
  int total = 0;
  int own = 0;
  int player = 0;
  int panel_w = 0;
  int panel_h = 0;
  int panel_x = 0;
  int panel_y = 0;
  int left = 0;
  int body_top = 0;
  int player_top = 0;
  int own_height = 0;
  int data_height = 0;
  bool furnace_data = false;
};

FlatLayout flat_layout(const ContainerWindow& window, int width, int height) {
  FlatLayout layout;
  layout.total = static_cast<int>(window.slots.size());
  layout.own = layout.total >= kPlayerSlots ? layout.total - kPlayerSlots : layout.total;
  layout.player = layout.total - layout.own;
  const int own_rows = (layout.own + 8) / 9;
  layout.panel_w = 9 * kSlotCell + 2 * kPad;
  layout.own_height = own_rows * kSlotCell;
  const int player_height =
      layout.player > 0 ? kPlayerMainRows * kSlotCell + kHotbarGap + kSlotCell : 0;
  layout.furnace_data = is_furnace_menu(window.menu_type) && window.data.size() >= 4;
  layout.data_height = layout.furnace_data ? kDataGap + kDataHeight : 0;
  const int body_height = layout.own_height + layout.data_height +
                          (own_rows > 0 && layout.player > 0 ? kPlayerGap : 0) + player_height;
  layout.panel_h = kPad + kTitleHeight + kTitleGap + body_height + kPad;
  layout.panel_x = std::max(0, (width - layout.panel_w) / 2);
  layout.panel_y = std::max(0, (height - layout.panel_h) / 2);
  layout.left = layout.panel_x + kPad;
  layout.body_top = layout.panel_y + kPad + kTitleHeight + kTitleGap;
  layout.player_top = layout.body_top + layout.own_height + layout.data_height +
                      (own_rows > 0 ? kPlayerGap : 0);
  return layout;
}

bool flat_slot_rect(const FlatLayout& layout, int index, int* out_x, int* out_y) {
  if (index < 0 || index >= layout.total)
    return false;
  if (index < layout.own) {
    *out_x = layout.left + (index % 9) * kSlotCell;
    *out_y = layout.body_top + (index / 9) * kSlotCell;
  } else {
    const int p = index - layout.own;
    if (p < kPlayerMainRows * 9) {
      *out_x = layout.left + (p % 9) * kSlotCell;
      *out_y = layout.player_top + (p / 9) * kSlotCell;
    } else {
      *out_x = layout.left + (p - kPlayerMainRows * 9) * kSlotCell;
      *out_y = layout.player_top + kPlayerMainRows * kSlotCell + kHotbarGap;
    }
  }
  return true;
}

} // namespace

void draw_container_screen(std::uint32_t* pixels, int width, int height,
                           const ContainerWindow& window, const BlockAtlas& atlas,
                           ContainerScreenStats* out, const GuiTextures* gui, int gui_scale,
                           std::string_view player_inventory_label, int hovered_slot,
                           int cursor_x, int cursor_y, const ItemIconAtlas* icons) {
  ContainerScreenStats stats;
  if (out != nullptr)
    *out = stats;
  if (pixels == nullptr || width <= 0 || height <= 0 || !window.open())
    return;
  if (gui != nullptr && gui_scale >= 1 &&
      draw_real_container(pixels, width, height, window, atlas, *gui, gui_scale,
                          player_inventory_label, hovered_slot, cursor_x, cursor_y, icons,
                          &stats)) {
    if (out != nullptr)
      *out = stats;
    return;
  }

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
              window.slots[static_cast<std::size_t>(index)], atlas, &stats, icons);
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
                window.slots[static_cast<std::size_t>(own + index)], atlas, &stats, icons);
    }
  }
  // A flat hover outline for the synthetic fallback (the real screens use the
  // installed Slot highlight sprites). The carried stack draws over it.
  if (hovered_slot >= 0) {
    const FlatLayout layout = flat_layout(window, width, height);
    int hx = 0, hy = 0;
    if (flat_slot_rect(layout, hovered_slot, &hx, &hy)) {
      stats.hovered_slot = hovered_slot;
      for (int i = 0; i < kSlotCell; ++i) {
        put(pixels, width, height, hx + i, hy, 0xFFFFFF, &stats.pixels);
        put(pixels, width, height, hx + i, hy + kSlotCell - 1, 0xFFFFFF, &stats.pixels);
        put(pixels, width, height, hx, hy + i, 0xFFFFFF, &stats.pixels);
        put(pixels, width, height, hx + kSlotCell - 1, hy + i, 0xFFFFFF, &stats.pixels);
      }
    }
  }
  // The flat debug panel has no Sprite highlight, but the carried stack is the
  // same and is drawn at the same cursor offset as the real screen.
  draw_carried_stack(pixels, width, height, window.carried, atlas, &stats, 1, cursor_x,
                     cursor_y, panel_x, panel_y, panel_w, icons);

  stats.own_slots = own;
  stats.player_slots = player;
  stats.drawn = true;
  if (out != nullptr)
    *out = stats;
}

bool container_screen_panel_origin(const ContainerWindow& window, const GuiTextures* gui,
                                   int width, int height, int gui_scale, int* left, int* top) {
  if (!window.open() || width <= 0 || height <= 0)
    return false;
  const int total = static_cast<int>(window.slots.size());
  const int own = total >= kPlayerSlots ? total - kPlayerSlots : total;
  const int player = total - own;
  if (player > kPlayerSlots || player < 0)
    return false;
  if (gui != nullptr && gui_scale >= 1) {
    RealPanel panel;
    if (resolve_real_panel(window, own, *gui, &panel)) {
      const int scale = gui_scale;
      const int logical_w = width / scale;
      const int logical_h = height / scale;
      const int ox = (width - logical_w * scale) / 2;
      const int oy = (height - logical_h * scale) / 2;
      if (left != nullptr)
        *left = ox + ((logical_w - panel.image_width) / 2) * scale;
      if (top != nullptr)
        *top = oy + ((logical_h - panel.image_height) / 2) * scale;
      return true;
    }
  }
  const FlatLayout layout = flat_layout(window, width, height);
  if (left != nullptr)
    *left = layout.panel_x;
  if (top != nullptr)
    *top = layout.panel_y;
  return true;
}

int container_screen_slot_at_frame(const ContainerWindow& window, const GuiTextures* gui,
                                   int mouse_x, int mouse_y, int width, int height,
                                   int gui_scale) {
  if (!window.open() || width <= 0 || height <= 0 || gui_scale < 1)
    return -1;
  const int total = static_cast<int>(window.slots.size());
  const int own = total >= kPlayerSlots ? total - kPlayerSlots : total;
  const int player = total - own;
  if (player > kPlayerSlots || player < 0)
    return -1;
  if (gui != nullptr) {
    RealPanel panel;
    if (resolve_real_panel(window, own, *gui, &panel)) {
      const int scale = gui_scale;
      const int logical_w = width / scale;
      const int logical_h = height / scale;
      const int ox = (width - logical_w * scale) / 2;
      const int oy = (height - logical_h * scale) / 2;
      const int left = ox + ((logical_w - panel.image_width) / 2) * scale;
      const int top = oy + ((logical_h - panel.image_height) / 2) * scale;
      if (mouse_x < left || mouse_y < top)
        return -1;
      const int lx = (mouse_x - left) / scale;
      const int ly = (mouse_y - top) / scale;
      if (lx < 0 || ly < 0 || lx >= panel.image_width || ly >= panel.image_height)
        return -1;
      for (int index = 0; index < total; ++index) {
        int sx = 0, sy = 0;
        if (!real_panel_slot_position(panel, own, total, index, &sx, &sy))
          continue;
        if (lx >= sx && lx < sx + 16 && ly >= sy && ly < sy + 16)
          return index;
      }
      return -1;
    }
  }
  const FlatLayout layout = flat_layout(window, width, height);
  for (int index = 0; index < layout.total; ++index) {
    int sx = 0, sy = 0;
    if (!flat_slot_rect(layout, index, &sx, &sy))
      continue;
    if (mouse_x >= sx && mouse_x < sx + kSlotCell && mouse_y >= sy && mouse_y < sy + kSlotCell)
      return index;
  }
  return -1;
}

bool player_inventory_panel_origin(int width, int height, int gui_scale, int* left, int* top) {
  if (gui_scale < 1 || width <= 0 || height <= 0)
    return false;
  const int logical_w = width / gui_scale;
  const int logical_h = height / gui_scale;
  const int ox = (width - logical_w * gui_scale) / 2;
  const int oy = (height - logical_h * gui_scale) / 2;
  if (left != nullptr)
    *left = ox + ((logical_w - kInventoryWidth) / 2) * gui_scale;
  if (top != nullptr)
    *top = oy + ((logical_h - kInventoryHeight) / 2) * gui_scale;
  return true;
}

int player_inventory_slot_at_frame(int mouse_x, int mouse_y, int width, int height,
                                   int gui_scale) {
  if (gui_scale < 1)
    return -1;
  int left = 0, top = 0;
  if (!player_inventory_panel_origin(width, height, gui_scale, &left, &top))
    return -1;
  const int dx = mouse_x - left;
  const int dy = mouse_y - top;
  if (dx < 0 || dy < 0)
    return -1;
  const int local_x = dx / gui_scale;
  const int local_y = dy / gui_scale;
  if (local_x >= kInventoryWidth || local_y >= kInventoryHeight)
    return -1;
  return player_inventory_slot_at(local_x, local_y, 0, 0);
}

void draw_player_inventory_screen(std::uint32_t* pixels, int width, int height,
                                  const PlayerInventory& inventory, const BlockAtlas& atlas,
                                  ContainerScreenStats* out, const GuiTextures* gui,
                                  int gui_scale, std::string_view title,
                                  std::string_view player_inventory_label, int hovered_slot,
                                  int cursor_x, int cursor_y, const ItemIconAtlas* icons) {
  ContainerScreenStats stats;
  if (out != nullptr)
    *out = stats;
  if (pixels == nullptr || width <= 0 || height <= 0 || gui_scale < 1 || gui == nullptr ||
      !gui->inventory.valid())
    return; // no installed inventory texture: nothing generated stands in for it
  int left = 0, top = 0;
  if (!player_inventory_panel_origin(width, height, gui_scale, &left, &top))
    return;
  const int scale = gui_scale;

  // The real 26.3 inventory panel: InventoryScreen blits 176x166 out of the
  // 256x256 inventory.png sheet at the centre of the logical GUI.
  draw_image_region(pixels, width, height, left, top, gui->inventory, 0, 0, kInventoryWidth,
                    kInventoryHeight, scale, &stats.pixels);

  // Labels: InventoryScreen sets titleLabelX=97, titleLabelY=6 (titleLabelY's
  // default), while AbstractContainerScreen puts the player inventory label at
  // (8, imageHeight - 94) = (8, 72). Both use colour 0x404040 with no shadow.
  if (!title.empty())
    draw_text(pixels, width, height, left + 97 * scale, top + 6 * scale, title, scale,
              0x404040, false, &stats.pixels);
  if (!player_inventory_label.empty())
    draw_text(pixels, width, height, left + 8 * scale, top + (kInventoryHeight - 94) * scale,
              player_inventory_label, scale, 0x404040, false, &stats.pixels);

  int hover_x = 0, hover_y = 0;
  const bool hover_ok = hovered_slot >= 0 && hovered_slot < kPlayerMenuSlots &&
                        player_inventory_slot_xy(hovered_slot, &hover_x, &hover_y);
  if (hover_ok) {
    stats.hovered_slot = hovered_slot;
    draw_panel_highlight(pixels, width, height, left, top, hover_x, hover_y, scale,
                         gui->slot_highlight_back, &stats.pixels);
  }

  // All 46 menu slots, at the exact InventoryMenu coordinates. The panel
  // texture draws the slot frames themselves, so each slot only draws its stack.
  for (int slot = 0; slot < kPlayerMenuSlots; ++slot) {
    int slot_x = 0, slot_y = 0;
    if (!player_inventory_slot_xy(slot, &slot_x, &slot_y))
      continue;
    draw_panel_stack(pixels, width, height, left, top, slot_x, slot_y, scale,
                     inventory.slots[slot], atlas, &stats, icons);
  }
  if (hover_ok)
    draw_panel_highlight(pixels, width, height, left, top, hover_x, hover_y, scale,
                         gui->slot_highlight_front, &stats.pixels);
  draw_carried_stack(pixels, width, height, inventory.carried, atlas, &stats, scale, cursor_x,
                     cursor_y, left, top, kInventoryWidth, icons);

  stats.own_slots = 0;
  stats.player_slots = kPlayerMenuSlots;
  stats.drawn = true;
  if (out != nullptr)
    *out = stats;
}

} // namespace mc::client

namespace mc::client {

bool container_screen_slot_center_frame(const ContainerWindow& window, const GuiTextures* gui,
                                        int slot, int width, int height, int gui_scale,
                                        int* out_x, int* out_y) {
  if (!window.open() || width <= 0 || height <= 0 || gui_scale < 1)
    return false;
  const int total = static_cast<int>(window.slots.size());
  const int own = total >= kPlayerSlots ? total - kPlayerSlots : total;
  const int player = total - own;
  if (slot < 0 || slot >= total || player > kPlayerSlots || player < 0)
    return false;
  if (gui != nullptr) {
    RealPanel panel;
    if (resolve_real_panel(window, own, *gui, &panel)) {
      int sx = 0, sy = 0;
      if (!real_panel_slot_position(panel, own, total, slot, &sx, &sy))
        return false;
      const int scale = gui_scale;
      const int logical_w = width / scale;
      const int logical_h = height / scale;
      const int ox = (width - logical_w * scale) / 2;
      const int oy = (height - logical_h * scale) / 2;
      const int left = ox + ((logical_w - panel.image_width) / 2) * scale;
      const int top = oy + ((logical_h - panel.image_height) / 2) * scale;
      if (out_x != nullptr)
        *out_x = left + (sx + 8) * scale;
      if (out_y != nullptr)
        *out_y = top + (sy + 8) * scale;
      return true;
    }
  }
  const FlatLayout layout = flat_layout(window, width, height);
  int sx = 0, sy = 0;
  if (!flat_slot_rect(layout, slot, &sx, &sy))
    return false;
  if (out_x != nullptr)
    *out_x = sx + kSlotCell / 2;
  if (out_y != nullptr)
    *out_y = sy + kSlotCell / 2;
  return true;
}

}  // namespace mc::client
