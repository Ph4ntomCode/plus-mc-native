// SPDX-License-Identifier: GPL-3.0-or-later
//
// The client's title screen, laid out from the 26.3 reference in
// docs/VANILLA_CLIENT_UI.md: the wordmark, a subtitle under it, one tilted
// splash line, a three-button main column, a centred icon row, and a split
// Options/Quit row. Options, Accessibility and Language are real screens on
// top of the same blurred panorama.
//
// Drawing is pure for a given `MenuState` (and `MenuSettings`): the same state,
// including the animation clock, always produces the same pixels. `--menu-smoke`
// renders at t=0 so its output stays byte-identical, which is what lets the
// window test compare two runs.

#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "pixel_font.h"

struct SDL_Renderer;
struct SDL_Surface;
struct SDL_Texture;

namespace mc::client {

struct MenuAssets;

enum class MenuScreen {
  Title,
  SelectWorld,
  Multiplayer,
  Language,
  Options,
  Accessibility,
  Video
};

// The small pictograms used by the title screen's icon row and the Realms
// button. None means an ordinary text button.
enum class MenuIcon { None, Friends, Language, Accessibility, Realms };

// The player's persisted client settings (client-options.txt beside the
// launcher settings file).
struct MenuSettings {
  int gui_scale = 0;  // 0 = Auto, otherwise 1..menu_auto_scale()
  bool hide_splash = false;
  bool reduce_motion = false;
  int panorama_speed = 100; // percent: 0, 25, 50, 75, 100
  int fov = 70;
  bool fullscreen = false;
  std::string language = "en_us";
};

// A button rect in window pixels.
struct RectPx {
  float x = 0, y = 0, w = 0, h = 0;
  bool contains(float px, float py) const {
    return px >= x && py >= y && px < x + w && py < y + h;
  }
};

enum class ServerDialog { None, Direct, Add, Edit, Delete, Optional };
struct ServerRow {
  std::string name, address, status;
};
struct MenuState {
  ServerDialog dialog = ServerDialog::None;
  std::vector<ServerRow> servers;
  int server = -1, scroll = 0;
  bool busy = false, probing = false;
  std::string name, address, filter;
  int field = -1;
  MenuScreen screen = MenuScreen::Title;
  // Where a submenu's Done/Back button or Escape returns to. Vanilla keeps the
  // opening screen as lastScreen, so Options -> Language returns to Options.
  MenuScreen return_screen = MenuScreen::Title;
  // Keyboard selection, and the index the mouse is over (-1 when it is over
  // nothing). The highlighted sprite covers both hover and keyboard focus.
  // The title opens with nothing focused, as vanilla's does.
  int selected = -1;
  int hovered = -1;
  // The Language search box starts focused, like the real EditBox.
  bool search_focused = false;
  // Scroll offset for the OptionsList screens (Accessibility and Video), in
  // logical pixels. The list screens and Language keep using `scroll` as a row
  // index.
  int option_scroll = 0;
  // Mouse position in surface pixels, for hovered list rows and tooltips.
  float mouse_x = 0.0f;
  float mouse_y = 0.0f;
  // One line above the button column: what a press did, or what is not wired
  // yet. The title screen has no vanilla equivalent for this, so it stays in
  // the gap between the subtitle and the first button.
  std::string status;
  // Seconds since the menu opened. Zero is the deterministic screenshot pose.
  float animation_seconds = 0.0f;
};

struct MenuLayout {
  static constexpr int kMaxButtons = 64;
  int scale = 1;
  int count = 0;
  RectPx fields[2], list;
  // Content rectangle that clips list widgets (Accessibility and Video).
  RectPx clip;
  int visible_rows = 0;
  int row_height = 0;
  // Largest logical-pixel option-list scroll for this window size.
  int option_max_scroll = 0;
  RectPx buttons[kMaxButtons];
  // True for widgets inside the clipped OptionsList (scrolls with
  // `MenuState::option_scroll`).
  bool clipped[kMaxButtons] = {};
};

// GUI scale from the window size. Vanilla chooses the largest scale that still
// leaves at least 320x240 logical pixels; there is no artificial four-step cap.
int menu_scale(int width, int height);
// The automatic choice alone, ignoring the player's override.
int menu_auto_scale(int width, int height);
// 0 restores Auto; a positive value is clamped to the automatic maximum.
void set_menu_gui_scale_override(int scale);

// Button rects for a screen. The title screen uses the 26.3 column; the
// multiplayer screen keeps the same column lower down, under its list.
MenuLayout menu_layout(int width, int height, MenuScreen screen,
                       ServerDialog dialog = ServerDialog::None, int scroll = 0,
                       int option_scroll = 0);

int menu_button_count(MenuScreen screen);
MenuIcon menu_button_icon(MenuScreen screen, int index);
// True for the numeric options drawn with the real slider sprites.
bool menu_button_is_slider(MenuScreen screen, int index);
// 0..1 handle position for a slider widget.
float menu_slider_fraction(const MenuState& state, const MenuSettings& settings, int index);
// Installed languages that match the Language screen's search box, as indices
// into MenuAssets::languages.
std::vector<int> menu_filtered_languages(const MenuState& state, const MenuAssets& assets);

// Controls this client has no implementation for at all. They are drawn with
// the disabled sprite, a "Not Available" label (or real disabled tooltip) and
// never show invented live values. Selection-dependent disables (no world or
// server selected) are not unsupported: they become live once a row is chosen.
bool menu_button_unsupported(MenuScreen screen, int index);

// A widget is enabled when it is implemented and currently applicable.
bool menu_button_enabled(const MenuState& state, int index);

// Index of the button under a point, or -1.
int menu_button_at(const MenuLayout& layout, float x, float y);

// One cached panorama view: the projection is rasterised into `raster`,
// filtered and upscaled into the full-window `frame` only when the view has
// turned far enough to matter. `frame` is laid out as ARGB8888 pixels for the
// software render target, so drawing it is one row copy per row.
struct PanoramaLayer {
  std::vector<std::uint8_t> raster;
  std::vector<std::uint8_t> frame;
  int raster_width = 0;
  int raster_height = 0;
  int width = 0;
  int height = 0;
  bool rastered = false;
  float rastered_yaw = 0.0f;
  // Skip a rebuild for one draw after any rebuild: on a slow frame the spin
  // moves past the threshold every frame, which would otherwise rebuild
  // forever and make the frame time worse.
  bool rebuilt_previous_draw = false;
};

// GPU-side counterparts of the decoded textures, plus the two cached panorama
// views. Created once, after the renderer exists.
struct MenuResources {
  const MenuAssets* assets = nullptr;
  SDL_Texture* wordmark = nullptr;
  SDL_Texture* edition = nullptr;
  SDL_Texture* button = nullptr;
  SDL_Texture* button_highlighted = nullptr;
  SDL_Texture* button_disabled = nullptr;
  SDL_Texture* realms_badge = nullptr;
  SDL_Texture* news_icon = nullptr;
  SDL_Texture* friends_icon = nullptr;
  SDL_Texture* language_icon = nullptr;
  SDL_Texture* accessibility_icon = nullptr;
  SDL_Texture* text_field = nullptr;
  SDL_Texture* text_field_highlighted = nullptr;
  SDL_Texture* slider = nullptr;
  SDL_Texture* slider_highlighted = nullptr;
  SDL_Texture* slider_handle = nullptr;
  SDL_Texture* slider_handle_highlighted = nullptr;
  SDL_Texture* scroller = nullptr;
  SDL_Texture* scroller_background = nullptr;
  SDL_Texture* list_background = nullptr;
  SDL_Texture* header_separator = nullptr;
  SDL_Texture* footer_separator = nullptr;
  SDL_Texture* font = nullptr;
  // Uploaded copies of the game's non-ASCII font sheets, parallel to
  // MenuAssets::font_sheets.
  std::vector<SDL_Texture*> font_sheets;
  // Lazily built white-on-transparent textures for GNU Unifont glyphs, keyed
  // by code point. Owned by this resource set and destroyed with it. The half
  // set is the 2x2-filtered 8-pixel-tall copy used at GUI scale 1.
  mutable std::unordered_map<std::uint32_t, SDL_Texture*> unifont_textures;
  mutable std::unordered_map<std::uint32_t, SDL_Texture*> unifont_half_textures;
  // The splash line, composed once at 1x so the tilted draw is one rotated
  // blit rather than a rectangle per font pixel.
  SDL_Texture* splash = nullptr;
  int splash_width = 0;
  int splash_height = 0;
  // Nearest-neighbour copies of the installed textures at the last integer
  // GUI scale used, so widgets and glyphs draw 1:1 instead of going through
  // the software renderer's slow generic scaler at high GUI scales. Rebuilt
  // when the GUI scale changes.
  mutable int scaled_gui_scale = 0;
  mutable std::unordered_map<SDL_Texture*, SDL_Texture*> scaled_textures;
  // The title panorama (upscaled bilinearly from a bounded raster) and the
  // submenus' backdrop (blurred, dimmed and upscaled). Both stay cached
  // between rebuilds, and drawing either copies the cached frame to the
  // render target directly.
  mutable PanoramaLayer panorama;
  mutable PanoramaLayer backdrop;
};

bool create_menu_resources(SDL_Renderer* renderer, const MenuAssets& assets, int width, int height,
                           MenuResources* out, std::string* error);
void destroy_menu_resources(MenuResources* resources);

// Draws the title screen from the player's own textures. There is no generated
// fallback: with no resources (or no vanilla assets) nothing is drawn, and
// `run_window` refuses such a run instead.
void draw_menu(SDL_Renderer* renderer, SDL_Surface* target, int width, int height,
               const MenuState& state, const MenuResources* resources = nullptr,
               const MenuSettings* settings = nullptr);

// Public text and button helpers so the in-world pause overlay can draw with
// the same installed font and widget sprites as the menus. Coordinates are
// surface pixels; `scale` is the GUI scale.
float menu_text_width(const MenuResources& resources, const std::string& text, float scale);
void draw_menu_text(SDL_Renderer* renderer, const MenuResources& resources, float x, float y,
                    const std::string& text, float scale, Rgb8 colour);
void draw_menu_button(SDL_Renderer* renderer, const MenuResources& resources, const RectPx& rect,
                      int scale, bool enabled, bool focused, const std::string& label);

} // namespace mc::client
