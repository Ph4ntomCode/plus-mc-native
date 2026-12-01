// SPDX-License-Identifier: GPL-3.0-or-later
//
// One slot, drawn the same way wherever the HUD shows one (Phase 14C).
//
// The hotbar and the container screens draw the same thing: a 20-pixel slot
// frame, the stack's block texture from the prepared-cache atlas inset two
// pixels, and the stack's count in the pixel face's bottom-right corner. This
// file owns that drawing so the two canvases cannot drift apart — `hotbar.cpp`
// and `container_screen.cpp` differ only in where they put the slots and what
// edge colour the selected one takes.
//
// Everything here is a pure function of the pixel buffer, its size, the stack
// and the atlas: no SDL, no clock, so a test can call it directly.

#pragma once

#include <cstdint>
#include <string_view>

#include "atlas.h"
#include "inventory.h"

namespace mc::client {

// Vanilla's GUI grid: a 20-pixel cell with an 18-pixel inner frame, so a 16x16
// block texture sits inside it with two pixels of background on each side.
constexpr int kSlotCell = 20;
constexpr int kSlotIconInset = 2;

// The atlas tile an item's icon comes from: "minecraft:stone" -> "block/stone",
// falling back to the model conventions ("_top" then "_side") the mesher uses.
// -1 when the cache has no such block texture.
int item_icon_tile(const BlockAtlas& atlas, std::string_view item_name);

// One glyph run into a raw RGBA32 buffer at a whole-pixel scale, with the game's
// drop shadow when `shadow` is set. `pixels_written` (optional) counts the
// pixels actually written.
void draw_text(std::uint32_t* pixels, int width, int height, int x, int y, std::string_view text,
               int scale, std::uint32_t colour, bool shadow, long long* pixels_written);

// A slot's frame: `fill` inside, a one-pixel `edge` (white when the slot is the
// selected hotbar slot, the dark frame otherwise).
void draw_slot_frame(std::uint32_t* pixels, int width, int height, int left, int top,
                     std::uint32_t edge, std::uint32_t fill, long long* pixels_written);

// A stack's icon and count, drawn inside the frame at `left`,`top`. Does nothing
// for an empty stack; returns true when an atlas tile was drawn (an item the
// cache has no block texture for keeps the frame and its count and draws no
// invented icon).
bool draw_slot_stack(std::uint32_t* pixels, int width, int height, int left, int top,
                     const ItemStack& stack, const BlockAtlas& atlas,
                     long long* pixels_written);

} // namespace mc::client
