// SPDX-License-Identifier: GPL-3.0-or-later
//
// The client's title screen, laid out from the 26.3 reference in
// docs/VANILLA_CLIENT_UI.md: the wordmark, a subtitle under it, one tilted
// splash line, a three-button main column, a centred icon row, and a split
// Options/Quit row.
//
// Drawing is pure for a given `MenuState`: the same state, including the
// animation clock, always produces the same pixels. `--menu-smoke` renders at
// t=0 so its output stays byte-identical, which is what lets the window test
// compare two runs.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "pixel_font.h"

struct SDL_Renderer;
struct SDL_Texture;

namespace mc::client {

struct MenuAssets;

enum class MenuScreen { Title, SelectWorld, Multiplayer };

// The small pictograms used by the title screen's icon row and the Realms
// button. None means an ordinary text button.
enum class MenuIcon { None, Friends, Language, Accessibility, Realms };

// A button rect in window pixels.
struct RectPx {
  float x = 0, y = 0, w = 0, h = 0;
  bool contains(float px, float py) const {
    return px >= x && py >= y && px < x + w && py < y + h;
  }
};

struct MenuState {
  MenuScreen screen = MenuScreen::Title;
  // Keyboard selection, and the index the mouse is over (-1 when it is over
  // nothing). The highlighted sprite covers both hover and keyboard focus.
  // The title opens with nothing focused, as vanilla's does.
  int selected = -1;
  int hovered = -1;
  // One line above the button column: what a press did, or what is not wired
  // yet. The title screen has no vanilla equivalent for this, so it stays in
  // the gap between the subtitle and the first button.
  std::string status;
  // Seconds since the menu opened. Zero is the deterministic screenshot pose.
  float animation_seconds = 0.0f;
};

struct MenuLayout {
  int scale = 1;
  int count = 0;
  // The title has eight rects: three main buttons, three icon buttons, the two
  // halves of the Options/Quit row. The multiplayer screen uses the first
  // three.
  RectPx buttons[8];
};

// GUI scale from the window size. Vanilla chooses the largest scale that still
// leaves at least 320x240 logical pixels; there is no artificial four-step cap.
int menu_scale(int width, int height);

// Button rects for a screen. The title screen uses the 26.3 column; the
// multiplayer screen keeps the same column lower down, under its list.
MenuLayout menu_layout(int width, int height, MenuScreen screen);

int menu_button_count(MenuScreen screen);
const char* menu_button_label(MenuScreen screen, int index);
MenuIcon menu_button_icon(MenuScreen screen, int index);

// Realms and Friends have no service behind them, so they are drawn with the
// disabled sprite and a press reports why instead of pretending to work.
bool menu_button_enabled(MenuScreen screen, int index);

// Index of the button under a point, or -1.
int menu_button_at(const MenuLayout& layout, float x, float y);

// GPU-side counterparts of the decoded textures, plus the streaming target the
// panorama's cube render writes into. Created once, after the renderer exists.
struct MenuResources {
  const MenuAssets* assets = nullptr;
  SDL_Texture* wordmark = nullptr;
  SDL_Texture* edition = nullptr;
  SDL_Texture* panorama[6] = {};
  SDL_Texture* button = nullptr;
  SDL_Texture* button_highlighted = nullptr;
  SDL_Texture* button_disabled = nullptr;
  SDL_Texture* realms_badge = nullptr;
  SDL_Texture* news_icon = nullptr;
  SDL_Texture* friends_icon = nullptr;
  SDL_Texture* language_icon = nullptr;
  SDL_Texture* accessibility_icon = nullptr;
  SDL_Texture* text_field = nullptr;
  SDL_Texture* list_background = nullptr;
  SDL_Texture* header_separator = nullptr;
  SDL_Texture* footer_separator = nullptr;
  SDL_Texture* font = nullptr;
  // The splash line, composed once at 1x so the tilted draw is one rotated
  // blit rather than a rectangle per font pixel.
  SDL_Texture* splash = nullptr;
  int splash_width = 0;
  int splash_height = 0;
  SDL_Texture* frame = nullptr;
  // The menus behind the title sit on the same panorama, blurred to a wash.
  // It is rastered at a sixteenth of the window, so it costs almost nothing.
  SDL_Texture* backdrop = nullptr;
  int backdrop_width = 0;
  int backdrop_height = 0;
  mutable std::vector<std::uint8_t> backdrop_buffer;
  mutable bool backdrop_rastered = false;
  mutable float backdrop_yaw = 0.0f;
  // The panorama is rasterised here at half the window's pixels, then stretched
  // with linear filtering; it is scratch space, not part of the resource's
  // observable state. The view only spins, so the raster is kept until it has
  // drifted far enough to matter.
  mutable std::vector<std::uint8_t> frame_buffer;
  mutable bool rastered = false;
  mutable float rastered_yaw = 0.0f;
  int frame_width = 0;
  int frame_height = 0;
};

bool create_menu_resources(SDL_Renderer* renderer, const MenuAssets& assets, int width, int height,
                           MenuResources* out, std::string* error);
void destroy_menu_resources(MenuResources* resources);

// Draws the title screen from the player's own textures. There is no generated
// fallback: with no resources (or no vanilla assets) nothing is drawn, and
// `run_window` refuses such a run instead.
void draw_menu(SDL_Renderer* renderer, int width, int height, const MenuState& state,
               const MenuResources* resources = nullptr);

} // namespace mc::client
