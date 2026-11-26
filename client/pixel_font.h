// SPDX-License-Identifier: GPL-3.0-or-later
//
// A 5x7 bitmap face for the native client's menus.
//
// The client ships its own font on purpose: vanilla's `ascii.png` is Mojang
// artwork and never goes in this repository, and a real TTF needs a shaper
// (SDL_ttf plus FreeType) for nothing a menu asks for. A 5x7 pixel face is what
// the game's own GUI font is at its core, it scales by whole pixels without
// blurring, and it is a few hundred bytes of table.
//
// Glyphs are seven rows of five bits, most significant bit on the left, so the
// table below reads as the letter itself.

#pragma once

#include <cstdint>
#include <string_view>

struct SDL_Renderer;

namespace mc::client {

struct Rgb8 {
  std::uint8_t r = 0, g = 0, b = 0;
};

// The seven 5-bit rows of `ch` (bit 4 is the leftmost column), or null for a
// character the face does not have. A CPU rasteriser drawing the world's HUD
// blits these itself; the menu helpers below go through SDL.
const std::uint8_t* glyph_rows(char ch);

// Width of `text` in pixels at `scale`, trailing inter-glyph gap excluded.
int text_width(std::string_view text, int scale);

// Height of one line at `scale`.
int text_height(int scale);

// Draws `text` with its top-left corner at (`x`, `y`). With `shadow`, vanilla's
// one-pixel drop shadow is drawn first, offset by one glyph pixel down and
// right. Every pixel is a filled rect, which is what a software renderer wants
// anyway.
void draw_text(SDL_Renderer* renderer, int x, int y, std::string_view text, int scale, Rgb8 colour,
               bool shadow = true, Rgb8 shadow_colour = Rgb8{0x3F, 0x3F, 0x3F});

// Draws `text` centred on (`cx`, `cy`) and rotated by `degrees` clockwise around
// that point: the splash text's tilt. Glyph pixels are squares of `scale`, so a
// rotation leaves them whole.
void draw_text_rotated(SDL_Renderer* renderer, float cx, float cy, std::string_view text, int scale,
                       Rgb8 colour, float degrees, bool shadow = true);

} // namespace mc::client
