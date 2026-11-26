// SPDX-License-Identifier: GPL-3.0-or-later
//
// The title screen from docs/VANILLA_CLIENT_UI.md §2-§3. The geometry is the
// 26.3 one: a 256x44 wordmark at y=30, three 200x20 main buttons at
// H/4+48/72/96, a centred row of three 20x20 icons at H/4+120, and the split
// 98x20 Options/Quit row at H/4+144. All of it is laid out in logical GUI
// pixels, so the same numbers hold at every GUI scale.
//
// There is one rendering of that geometry: the player's own textures (wordmark,
// edition, the six panorama faces, the widget sprites, the icons and the GUI
// font), read from their Minecraft install by client/assets.cpp. Nothing is
// bundled, so the build redistributes no Mojang art — and nothing is generated
// to stand in for it. Without those textures the menu refuses to draw rather
// than substitute art that is not the player's.

#include "menu.h"

#include "assets.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(PLUSMC_HAVE_SDL3)
#include <SDL3/SDL.h>
#endif

namespace mc::client {
namespace {

constexpr int kMainWidth = 200;
constexpr int kMainHeight = 20;
constexpr int kMainStride = 24;
constexpr int kIconSize = 20;
constexpr int kIconGap = 4;
constexpr int kIconRowWidth = 3 * kIconSize + 2 * kIconGap; // 68
constexpr int kBottomWidth = 98;

// Title order from the reference: the three main rows, then Friends, Language
// and Accessibility, then the split Options/Quit row. The empty labels belong
// to the icon buttons, which carry no text.
constexpr const char* kTitleLabels[8] = {"Singleplayer", "Play Multiplayer", "Minecraft Realms",
                                         "",             "",                 "",
                                         "Options...",   "Quit Game"};
constexpr MenuIcon kTitleIcons[8] = {MenuIcon::None,     MenuIcon::None,        MenuIcon::Realms,
                                     MenuIcon::Friends,  MenuIcon::Language,    MenuIcon::Accessibility,
                                     MenuIcon::None,     MenuIcon::None};

// SelectWorldScreen's footer, from the 26.3 layout: a four-column grid (8 across,
// 4 down) where the two 150-wide buttons of the top row each span two columns.
constexpr const char* kSelectWorldLabels[6] = {"Play Selected World", "Create New World", "Edit",
                                               "Delete", "Re-Create", "Cancel"};
// JoinMultiplayerScreen's footer: two centred rows, 100-wide buttons above and
// 74-wide ones below.
constexpr const char* kMultiplayerLabels[7] = {"Join Server", "Direct Connection", "Add Server",
                                               "Edit", "Delete", "Refresh", "Cancel"};
constexpr MenuIcon kPlainIcons[7] = {MenuIcon::None, MenuIcon::None, MenuIcon::None,
                                     MenuIcon::None, MenuIcon::None, MenuIcon::None,
                                     MenuIcon::None};

} // namespace

int menu_scale(int width, int height) {
  // The game's auto rule: the largest scale that still leaves at least 320x240
  // logical pixels. No four-step cap — a 4K window legitimately reaches 9.
  return std::max(1, std::min(width / 320, height / 240));
}

int menu_button_count(MenuScreen screen) {
  switch (screen) {
    case MenuScreen::Title:
      return 8;
    case MenuScreen::SelectWorld:
      return 6;
    case MenuScreen::Multiplayer:
      return 7;
  }
  return 0;
}

const char* menu_button_label(MenuScreen screen, int index) {
  if (index < 0 || index >= menu_button_count(screen))
    return "";
  switch (screen) {
    case MenuScreen::Title:
      return kTitleLabels[index];
    case MenuScreen::SelectWorld:
      return kSelectWorldLabels[index];
    case MenuScreen::Multiplayer:
      return kMultiplayerLabels[index];
  }
  return "";
}

MenuIcon menu_button_icon(MenuScreen screen, int index) {
  if (index < 0 || index >= menu_button_count(screen))
    return MenuIcon::None;
  return screen == MenuScreen::Title ? kTitleIcons[index] : kPlainIcons[index];
}

bool menu_button_enabled(MenuScreen screen, int index) {
  if (index < 0 || index >= menu_button_count(screen))
    return false;
  // With no worlds and no servers, the game greys out everything that needs a
  // selection; the rest really are live.
  if (screen == MenuScreen::SelectWorld)
    return index == 1 || index == 5; // Create New World, Back
  if (screen == MenuScreen::Multiplayer)
    return index == 1 || index == 2 || index >= 5; // Direct, Add, Refresh, Cancel
  return true;
}

MenuLayout menu_layout(int width, int height, MenuScreen screen) {
  MenuLayout layout;
  layout.scale = menu_scale(width, height);
  const int scale = layout.scale;
  const int logical_w = width / scale;
  const int logical_h = height / scale;
  // A window that is not a multiple of the scale leaves a strip; centre the
  // logical canvas in it, as the game's GUI does.
  const int ox = (width - logical_w * scale) / 2;
  const int oy = (height - logical_h * scale) / 2;
  const int cx = logical_w / 2;

  const auto place = [&](int index, int lx, int ly, int lw, int lh) {
    layout.buttons[index] = RectPx{static_cast<float>(ox + lx * scale),
                                   static_cast<float>(oy + ly * scale),
                                   static_cast<float>(lw * scale),
                                   static_cast<float>(lh * scale)};
  };

  if (screen == MenuScreen::Title) {
    const int top = logical_h / 4 + 48;
    for (int i = 0; i < 3; ++i)
      place(i, cx - kMainWidth / 2, top + i * kMainStride, kMainWidth, kMainHeight);
    for (int i = 0; i < 3; ++i)
      place(3 + i, cx - kIconRowWidth / 2 + i * (kIconSize + kIconGap), logical_h / 4 + 120,
            kIconSize, kIconSize);
    place(6, cx - kMainWidth / 2, logical_h / 4 + 144, kBottomWidth, kMainHeight);
    place(7, cx + 2, logical_h / 4 + 144, kBottomWidth, kMainHeight);
    layout.count = 8;
  } else if (screen == MenuScreen::SelectWorld) {
    // SelectWorldScreen: a footer 60 high holding the four-column grid, so the
    // two rows sit at height-52 and height-28 (20 high, 4 apart, centred).
    const int left = cx - 154;
    place(0, left, logical_h - 52, 150, 20);       // Play Selected World
    place(1, left + 158, logical_h - 52, 150, 20); // Create New World
    place(2, left, logical_h - 28, 71, 20);        // Edit
    place(3, left + 79, logical_h - 28, 71, 20);   // Delete
    place(4, left + 158, logical_h - 28, 71, 20);  // Re-Create
    place(5, left + 237, logical_h - 28, 71, 20);  // Cancel
    layout.count = 6;
  } else {
    // JoinMultiplayerScreen: a 60-high footer with two centred rows 4 apart.
    // The top row is three 100-wide buttons (Join, Direct, Add); the bottom is
    // four 74-wide ones (Edit, Delete, Refresh, Cancel). Both rows total 308.
    const int upper_left = cx - 154;
    place(0, upper_left, logical_h - 52, 100, 20);       // Join Server
    place(1, upper_left + 104, logical_h - 52, 100, 20); // Direct Connection
    place(2, upper_left + 208, logical_h - 52, 100, 20); // Add Server
    place(3, upper_left, logical_h - 28, 74, 20);        // Edit
    place(4, upper_left + 78, logical_h - 28, 74, 20);   // Delete
    place(5, upper_left + 156, logical_h - 28, 74, 20);  // Refresh
    place(6, upper_left + 234, logical_h - 28, 74, 20);  // Cancel
    layout.count = 7;
  }
  return layout;
}

int menu_button_at(const MenuLayout& layout, float x, float y) {
  for (int i = 0; i < layout.count; ++i)
    if (layout.buttons[i].contains(x, y))
      return i;
  return -1;
}

#if defined(PLUSMC_HAVE_SDL3)

namespace {

struct Gui {
  SDL_Renderer* renderer = nullptr;
  int scale = 1;
  int ox = 0;
  int oy = 0;
  int width = 0;  // logical pixels
  int height = 0; // logical pixels

  float sx(float logical) const { return static_cast<float>(ox) + logical * scale; }
  float sy(float logical) const { return static_cast<float>(oy) + logical * scale; }
  int tx(int logical) const { return ox + logical * scale; }
  int ty(int logical) const { return oy + logical * scale; }
};

void rect(SDL_Renderer* renderer, float x, float y, float w, float h, Rgb8 colour,
          std::uint8_t alpha = 0xFF) {
  SDL_SetRenderDrawColor(renderer, colour.r, colour.g, colour.b, alpha);
  const SDL_FRect filled{x, y, w, h};
  SDL_RenderFillRect(renderer, &filled);
}

// Trims a status line to the logical width rather than letting it run off the
// screen at 320 pixels wide.
template <typename Measure>
std::string fit_text(std::string_view text, int max_width, Measure measure) {
  if (max_width <= 0)
    return {};
  if (measure(text, 1) <= max_width)
    return std::string(text);
  std::string cut(text);
  while (!cut.empty() && measure(cut + "...", 1) > max_width)
    cut.pop_back();
  if (cut.empty())
    return {};
  cut += "...";
  return cut;
}

// ---------------------------------------------------------------------------
// Vanilla: the player's own textures.
// ---------------------------------------------------------------------------

constexpr int kVanillaTextHeight = 8; // the bitmap provider's glyph box

SDL_Texture* make_texture(SDL_Renderer* renderer, const Image& image, bool streaming = false) {
  if (!image.valid())
    return nullptr;
  SDL_Texture* texture =
      SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32,
                        streaming ? SDL_TEXTUREACCESS_STREAMING : SDL_TEXTUREACCESS_STATIC,
                        image.width, image.height);
  if (texture == nullptr)
    return nullptr;
  if (!streaming)
    SDL_UpdateTexture(texture, nullptr, image.rgba.data(), image.width * 4);
  SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_NEAREST);
  SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
  return texture;
}

void blit(SDL_Renderer* renderer, SDL_Texture* texture, float x, float y, float w, float h) {
  if (texture == nullptr)
    return;
  const SDL_FRect destination{x, y, w, h};
  SDL_RenderTexture(renderer, texture, nullptr, &destination);
}

float vanilla_advance(const MenuAssets& assets, unsigned char code) {
  return static_cast<float>(code < 128 ? assets.font.advance[code] : 6);
}

float vanilla_width(const MenuAssets& assets, std::string_view text, float scale) {
  float total = 0.0f;
  for (const char ch : text)
    total += vanilla_advance(assets, static_cast<unsigned char>(ch)) * scale;
  return total;
}

// One draw per glyph. The atlas is the game's own ascii sheet, tinted for the
// colour and for the shadow, so the pixels and the advances are the game's; a
// filled rect per font pixel cost about a thousand draw calls a frame.
void vanilla_text(SDL_Renderer* renderer, const MenuResources& resources, float x, float y,
                  std::string_view text, float scale, Rgb8 colour) {
  if (resources.font == nullptr || resources.assets == nullptr)
    return;
  const MenuAssets& assets = *resources.assets;
  const Image& image = assets.font.image;
  const int cell_w = std::max(1, image.width / 16);
  const int cell_h = std::max(1, image.height / 16);
  const Rgb8 shadow{static_cast<std::uint8_t>(colour.r / 4),
                    static_cast<std::uint8_t>(colour.g / 4),
                    static_cast<std::uint8_t>(colour.b / 4)};
  // Land every glyph on a whole physical pixel. A fractional destination makes
  // the nearest sampler drop a column of the glyph cell, which thins the strokes.
  const float base_x = std::round(x);
  const float base_y = std::round(y);
  const auto pass = [&](float offset, Rgb8 tint) {
    SDL_SetTextureColorMod(resources.font, tint.r, tint.g, tint.b);
    float pen = base_x + offset;
    for (const char ch : text) {
      const unsigned char code = static_cast<unsigned char>(ch);
      const SDL_FRect source{static_cast<float>((code % 16) * cell_w),
                             static_cast<float>((code / 16) * cell_h),
                             static_cast<float>(cell_w), static_cast<float>(cell_h)};
      const SDL_FRect destination{std::round(pen), base_y + offset,
                                  static_cast<float>(cell_w) * scale,
                                  static_cast<float>(cell_h) * scale};
      SDL_RenderTexture(renderer, resources.font, &source, &destination);
      pen += vanilla_advance(assets, code) * scale;
    }
  };
  pass(scale, shadow);
  pass(0.0f, colour);
  SDL_SetTextureColorMod(resources.font, 0xFF, 0xFF, 0xFF);
}

// SplashRenderer: the line is centred on the pivot, scaled to the text's own
// width, and tilted -20 degrees. The line is composed once at 1x
// (`create_menu_resources`), so a fractional scale resamples the finished line
// instead of duplicating individual font pixels apart from each other, and the
// tilted draw is a single rotated blit.
void vanilla_text_rotated(SDL_Renderer* renderer, const MenuResources& resources, float pivot_x,
                          float pivot_y, float scale, Rgb8 colour, float degrees) {
  if (resources.splash == nullptr || resources.splash_width <= 0)
    return;
  const float width = static_cast<float>(resources.splash_width) * scale;
  const float height = static_cast<float>(resources.splash_height) * scale;
  const SDL_FRect destination{pivot_x - width / 2.0f, pivot_y - 8.0f * scale, width, height};
  SDL_SetTextureColorMod(resources.splash, colour.r, colour.g, colour.b);
  SDL_RenderTextureRotated(renderer, resources.splash, nullptr, &destination,
                           static_cast<double>(degrees), nullptr, SDL_FLIP_NONE);
  SDL_SetTextureColorMod(resources.splash, 0xFF, 0xFF, 0xFF);
}

// The panorama is the six faces seen through an 85-degree camera that spins,
// the way the game's CubeMap does it. The 26.3 faces are a horizontal ring of
// four (0..3, in that order, no flips) plus the sky and ground caps (4 and 5).
// The camera also tilts the ten degrees up that PanoramaRenderer applies, which
// lowers the horizon in the frame and puts the top of a 16:9 window inside the
// sky cap.
//
// Each pixel is a ray: its face, the place along that face and the height into
// it all come from the ray, and the tilt mixes the row into the azimuth, so the
// work is per pixel rather than per column. The read is a bilinear tap, because
// the faces are 1024 square and shrink by roughly two texels a pixel at these
// window sizes, where a nearest read sparkles. The raster is kept until the
// view has moved far enough to show it, rather than rebuilt every frame.
// Projects the cube into `pixels` (width x height, RGBA) for this spin. Shared
// by the title's own panorama and by the blurred backdrop the menus sit on.
void raster_panorama(const MenuAssets& assets, int width, int height, float yaw,
                     std::uint8_t* pixels) {
  constexpr float kPi = 3.14159265f;
  constexpr float kPitch = 10.0f * kPi / 180.0f; // PanoramaRenderer's tilt
  const float aspect = static_cast<float>(width) / static_cast<float>(std::max(1, height));
  const float tan_half = std::tan(42.5f * kPi / 180.0f);
  const float cos_yaw = std::cos(yaw);
  const float sin_yaw = std::sin(yaw);
  const float pitch_cos = std::cos(kPitch);
  const float pitch_sin = std::sin(kPitch);
  const auto render_rows = [&](int first, int last) {
    for (int y = first; y < last; ++y) {
      const float dy = (1.0f - 2.0f * (static_cast<float>(y) + 0.5f) / height) * tan_half;
      // The tilt splits the row's rise into the ray's height and its reach.
      const float up = dy * pitch_cos + pitch_sin;
      const float forward = pitch_cos - dy * pitch_sin;
      std::uint8_t* out = pixels + static_cast<std::size_t>(y) * width * 4;
      for (int x = 0; x < width; ++x, out += 4) {
        const float vx = (2.0f * (static_cast<float>(x) + 0.5f) / width - 1.0f) * aspect * tan_half;
        // Camera space is +x right, +y up, forward +z; the spin turns it.
        const float rx = vx * cos_yaw - forward * sin_yaw;
        const float rz = -(vx * sin_yaw + forward * cos_yaw);
        const float ax = std::fabs(rx);
        const float az = std::fabs(rz);
        // A cube face is a plane a unit from the centre, so the ray lands on it
        // at (side / depth, up / depth). Both coordinates divide by that one
        // depth, and the face is the one its axis dominates: no square root, and
        // the picture is projected onto the plane rather than onto a cylinder.
        int face;
        float depth;
        float u;
        float v;
        if (up > ax && up > az) { // the sky cap
          face = 4;
          depth = up;
          u = 0.5f + 0.5f * rx / depth;
          v = 0.5f + 0.5f * rz / depth;
        } else if (-up > ax && -up > az) { // the ground cap
          face = 5;
          depth = -up;
          u = 0.5f + 0.5f * rx / depth;
          v = 0.5f - 0.5f * rz / depth;
        } else {
          if (rz > 0.0f && rz >= ax) { // centred on +z
            face = 0;
            depth = rz;
            u = 0.5f + 0.5f * rx / depth;
          } else if (rx > 0.0f && rx >= az) { // centred on +x
            face = 1;
            depth = rx;
            u = 0.5f - 0.5f * rz / depth;
          } else if (rz < 0.0f) { // centred on -z
            face = 2;
            depth = -rz;
            u = 0.5f + 0.5f * rx / depth;
          } else { // centred on -x
            face = 3;
            depth = -rx;
            u = 0.5f - 0.5f * rz / depth;
          }
          v = 0.5f - 0.5f * up / depth;
        }
        const Image& image = assets.panorama[face];
        // Sample at texel centres and blend: the game reads this cube through a
        // filtered sampler, so a nearest read sparkles as it moves.
        const float tex_x = std::clamp(u * static_cast<float>(image.width) - 0.5f, 0.0f,
                                       static_cast<float>(image.width - 1));
        const float tex_y = std::clamp(v * static_cast<float>(image.height) - 0.5f, 0.0f,
                                       static_cast<float>(image.height - 1));
        const int x0 = static_cast<int>(tex_x);
        const int y0 = static_cast<int>(tex_y);
        const int x1 = std::min(x0 + 1, image.width - 1);
        const int y1 = std::min(y0 + 1, image.height - 1);
        const float fx = tex_x - static_cast<float>(x0);
        const float fy = tex_y - static_cast<float>(y0);
        const std::uint8_t* top = &image.rgba[static_cast<std::size_t>(y0) * image.width * 4];
        const std::uint8_t* bottom = &image.rgba[static_cast<std::size_t>(y1) * image.width * 4];
        for (int channel = 0; channel < 3; ++channel) {
          const float a = static_cast<float>(top[x0 * 4 + channel]);
          const float b = static_cast<float>(top[x1 * 4 + channel]);
          const float c = static_cast<float>(bottom[x0 * 4 + channel]);
          const float d = static_cast<float>(bottom[x1 * 4 + channel]);
          const float upper = a + (b - a) * fx;
          const float lower = c + (d - c) * fx;
          out[channel] = static_cast<std::uint8_t>(upper + (lower - upper) * fy + 0.5f);
        }
        out[3] = 0xFF;
      }
    }
  };
  // The raster is the most expensive thing in the frame and its rows are
  // independent, so it is spread across the cores: a full-resolution rebuild
  // then fits inside one frame instead of spilling into the next.
  const unsigned cores = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
  const int band = (height + static_cast<int>(cores) - 1) / static_cast<int>(cores);
  if (cores <= 1 || height < 64) {
    render_rows(0, height);
  } else {
    std::vector<std::thread> workers;
    workers.reserve(cores - 1);
    for (unsigned i = 1; i < cores; ++i) {
      const int first = static_cast<int>(i) * band;
      if (first >= height)
        break;
      workers.emplace_back([&render_rows, first, band, height]() {
        render_rows(first, std::min(height, first + band));
      });
    }
    render_rows(0, std::min(height, band));
    for (std::thread& worker : workers)
      worker.join();
  }
}

// PanoramaRenderer: spin += delta * speed * 0.1 degrees a tick, twenty ticks a
// second, so two degrees a second at the default speed. The opening frame looks
// at the camp under the big green tree, half a turn in.
float panorama_yaw(const MenuAssets& assets, float seconds) {
  return 3.14159265f + seconds * assets.panorama_speed * 0.0349066f;
}

// Both drawings need all six faces; the vanilla path loads them, so this is the
// one place that has to say so.
bool panorama_ready(const MenuResources& resources) {
  if (resources.assets == nullptr)
    return false;
  for (const Image& face : resources.assets->panorama)
    if (!face.valid())
      return false;
  return true;
}

void vanilla_panorama(SDL_Renderer* renderer, const MenuResources& resources, float seconds,
                      int window_width, int window_height) {
  if (resources.frame == nullptr || resources.frame_buffer.empty() || !panorama_ready(resources))
    return;
  const MenuAssets& assets = *resources.assets;
  const int width = resources.frame_width;
  const int height = resources.frame_height;
  const float yaw = panorama_yaw(assets, seconds);
  // Rebuild only when the view has moved far enough to show, so the rebuild
  // costs less than the change it makes. The threshold is in screen pixels:
  // 1.5 px between rebuilds is still invisible on a slow pan and halves the
  // number of full-resolution rasters a second, which is what keeps a frame
  // from ever meeting a rebuild plus its own drawing.
  const float aspect = static_cast<float>(width) / static_cast<float>(std::max(1, height));
  const float across = 2.0f * std::atan(std::tan(42.5f * 3.14159265f / 180.0f) * aspect);
  const float step = std::max(across / static_cast<float>(window_width) * 1.5f,
                              std::fabs(assets.panorama_speed * 0.0349066f) * 0.05f);
  if (!resources.rastered || std::fabs(yaw - resources.rastered_yaw) >= step) {
    raster_panorama(assets, width, height, yaw, resources.frame_buffer.data());
    SDL_UpdateTexture(resources.frame, nullptr, resources.frame_buffer.data(), width * 4);
    resources.rastered = true;
    resources.rastered_yaw = yaw;
  }
  const SDL_FRect whole{0.0f, 0.0f, static_cast<float>(window_width),
                        static_cast<float>(window_height)};
  SDL_RenderTexture(renderer, resources.frame, nullptr, &whole);
}

// Every screen behind the title sits on the same panorama, blurred to a wash and
// dimmed, which is what the game's menu background is. The blur is this same
// projection drawn at a sixteenth of the window and stretched with linear
// filtering: 1/256 of the pixels, and it reads as a real blur.
void vanilla_backdrop(SDL_Renderer* renderer, const MenuResources& resources, float seconds,
                      int window_width, int window_height) {
  if (resources.backdrop != nullptr && !resources.backdrop_buffer.empty() &&
      panorama_ready(resources)) {
    const MenuAssets& assets = *resources.assets;
    const float yaw = panorama_yaw(assets, seconds);
    if (!resources.backdrop_rastered || std::fabs(yaw - resources.backdrop_yaw) >= 0.02f) {
      raster_panorama(assets, resources.backdrop_width, resources.backdrop_height, yaw,
                      resources.backdrop_buffer.data());
      SDL_UpdateTexture(resources.backdrop, nullptr, resources.backdrop_buffer.data(),
                        resources.backdrop_width * 4);
      resources.backdrop_rastered = true;
      resources.backdrop_yaw = yaw;
    }
    const SDL_FRect whole{0.0f, 0.0f, static_cast<float>(window_width),
                          static_cast<float>(window_height)};
    SDL_RenderTexture(renderer, resources.backdrop, nullptr, &whole);
  }
  // Screen.renderTransparentBackground: 0xC0101010 over the blurred panorama.
  rect(renderer, 0.0f, 0.0f, static_cast<float>(window_width),
       static_cast<float>(window_height), Rgb8{0x10, 0x10, 0x10}, 0xC0);
}

// The widget sprite's nine-slice: its border is three *texels* of the 200x20
// sprite (what the sprite's .mcmeta declares), so it covers 3 * scale pixels on
// screen, and the middle stretches into whatever is left. That is how the same
// sprite becomes a 98-wide button or a 20x20 icon button.
void blit_nine(SDL_Renderer* renderer, SDL_Texture* texture, const RectPx& r, float scale) {
  if (texture == nullptr)
    return;
  float tex_w = 0.0f;
  float tex_h = 0.0f;
  if (!SDL_GetTextureSize(texture, &tex_w, &tex_h) || tex_w <= 0.0f || tex_h <= 0.0f)
    return;
  const float b = std::min({3.0f, tex_w / 3.0f, tex_h / 3.0f});
  const float border = b * scale; // the border's size in window pixels
  const float xs[4] = {0.0f, b, tex_w - b, tex_w};
  const float ys[4] = {0.0f, b, tex_h - b, tex_h};
  const float dxs[4] = {r.x, r.x + border, r.x + r.w - border, r.x + r.w};
  const float dys[4] = {r.y, r.y + border, r.y + r.h - border, r.y + r.h};
  for (int row = 0; row < 3; ++row) {
    for (int column = 0; column < 3; ++column) {
      const SDL_FRect source{xs[column], ys[row], xs[column + 1] - xs[column],
                             ys[row + 1] - ys[row]};
      const SDL_FRect destination{dxs[column], dys[row], dxs[column + 1] - dxs[column],
                                  dys[row + 1] - dys[row]};
      if (destination.w <= 0.0f || destination.h <= 0.0f)
        continue;
      SDL_RenderTexture(renderer, texture, &source, &destination);
    }
  }
}

void vanilla_widget(SDL_Renderer* renderer, const MenuResources& resources, const RectPx& r,
                    int scale, MenuScreen screen, int index, bool enabled, bool focused) {
  const MenuAssets& assets = *resources.assets;
  SDL_Texture* texture = !enabled ? resources.button_disabled
                                  : (focused ? resources.button_highlighted : resources.button);
  blit_nine(renderer, texture, r, static_cast<float>(scale));

  const MenuIcon icon = menu_button_icon(screen, index);
  if (icon == MenuIcon::Friends)
    blit(renderer, resources.friends_icon,
         r.x + (r.w - static_cast<float>(assets.friends_icon.width) * scale) * 0.5f,
         r.y + (r.h - static_cast<float>(assets.friends_icon.height) * scale) * 0.5f,
         static_cast<float>(assets.friends_icon.width) * scale,
         static_cast<float>(assets.friends_icon.height) * scale);
  else if (icon == MenuIcon::Language)
    blit(renderer, resources.language_icon,
         r.x + (r.w - static_cast<float>(assets.language_icon.width) * scale) * 0.5f,
         r.y + (r.h - static_cast<float>(assets.language_icon.height) * scale) * 0.5f,
         static_cast<float>(assets.language_icon.width) * scale,
         static_cast<float>(assets.language_icon.height) * scale);
  else if (icon == MenuIcon::Accessibility)
    blit(renderer, resources.accessibility_icon,
         r.x + (r.w - static_cast<float>(assets.accessibility_icon.width) * scale) * 0.5f,
         r.y + (r.h - static_cast<float>(assets.accessibility_icon.height) * scale) * 0.5f,
         static_cast<float>(assets.accessibility_icon.width) * scale,
         static_cast<float>(assets.accessibility_icon.height) * scale);
  else if (icon == MenuIcon::Realms) {
    // 26.3 keeps the plain button sprite for Realms and puts its two badges
    // against the right edge: the gem, then the news page.
    const float news_w = static_cast<float>(assets.news_icon.width) * scale;
    const float news_h = static_cast<float>(assets.news_icon.height) * scale;
    const float news_x = r.x + r.w - 3.0f * scale - news_w;
    blit(renderer, resources.news_icon, news_x, r.y + 3.0f * scale, news_w, news_h);
    // The badge is a 6-frame 8x8 strip; the first frame is the gem.
    const float gem = 8.0f * scale;
    const SDL_FRect gem_source{0.0f, 0.0f, 8.0f, 8.0f};
    const SDL_FRect gem_destination{news_x - 4.0f * scale - gem,
                                    r.y + (r.h - gem) * 0.5f, gem, gem};
    if (resources.realms_badge != nullptr)
      SDL_RenderTexture(renderer, resources.realms_badge, &gem_source, &gem_destination);
  }

  const char* label = menu_button_label(screen, index);
  if (label[0] == '\0')
    return;
  const float text_scale = static_cast<float>(scale);
  // AbstractButton centres in logical pixels with integer halves, then the GUI
  // scale multiplies the result. Centring at physical scale instead would shift
  // an odd-width label by a pixel at scale 3.
  const int label_w =
      static_cast<int>(std::lround(vanilla_width(assets, label, 1.0f)));
  const int button_w = static_cast<int>(r.w) / scale;
  const int text_x =
      static_cast<int>(r.x) + ((button_w - label_w) / 2) * scale;
  const int text_y =
      static_cast<int>(r.y) + (static_cast<int>(r.h) - kVanillaTextHeight * scale) / 2;
  vanilla_text(renderer, resources, static_cast<float>(text_x), static_cast<float>(text_y),
               label, text_scale,
               enabled ? Rgb8{0xFF, 0xFF, 0xFF} : Rgb8{0xA0, 0xA0, 0xA0});
}

void vanilla_title(SDL_Renderer* renderer, const MenuResources& resources, const Gui& gui,
                   const MenuState& state) {
  const MenuAssets& assets = *resources.assets;
  const int s = gui.scale;
  // The panorama always covers the whole window, not just the logical canvas.
  vanilla_panorama(renderer, resources, state.animation_seconds,
                   std::lround(gui.sx(static_cast<float>(gui.width))),
                   std::lround(gui.sy(static_cast<float>(gui.height))));

  blit(renderer, resources.wordmark, gui.sx(static_cast<float>(gui.width / 2 - 128)),
       gui.sy(30.0f), static_cast<float>(256 * s), static_cast<float>(44 * s));
  blit(renderer, resources.edition, gui.sx(static_cast<float>(gui.width / 2 - 64)),
       gui.sy(67.0f), static_cast<float>(128 * s), static_cast<float>(14 * s));

  if (!assets.splash.empty()) {
    // SplashRenderer: pulse = 1.8 - |sin(seconds * 2pi)| * 0.1, scaled so the
    // line is always about the same width whatever its text is.
    const float phase =
        1.8f - std::fabs(std::sin(std::fmod(state.animation_seconds, 1.0f) * 6.2831853f)) * 0.1f;
    const float text_width = vanilla_width(assets, assets.splash, 1.0f);
    const float splash_scale = text_width > 0.0f ? phase * 100.0f / (text_width + 32.0f) : 1.0f;
    vanilla_text_rotated(renderer, resources, gui.sx(static_cast<float>(gui.width / 2 + 123)),
                         gui.sy(67.0f), splash_scale, Rgb8{0xFF, 0xFF, 0x00}, -20.0f);
  }

  vanilla_text(renderer, resources, gui.sx(2.0f), gui.sy(static_cast<float>(gui.height - 10)),
               "Minecraft 26.3", static_cast<float>(s), Rgb8{0xFF, 0xFF, 0xFF});
  constexpr std::string_view kCopyright = "Copyright Mojang AB. Do not distribute!";
  const float copyright_w = vanilla_width(assets, kCopyright, static_cast<float>(s));
  vanilla_text(renderer, resources,
               gui.sx(static_cast<float>(gui.width)) - copyright_w - 2.0f * s,
               gui.sy(static_cast<float>(gui.height - 10)), kCopyright, static_cast<float>(s),
               Rgb8{0xFF, 0xFF, 0xFF});
}

// Both list screens open with a centered heading. Select World also has the
// game's own 200x20 search field under it; the box is focused and empty when the
// screen opens, and EditBox does not draw its hint while focused, so it reads
// blank in vanilla.
void vanilla_heading(const MenuResources& resources, const Gui& gui, std::string_view heading,
                     int top) {
  const MenuAssets& assets = *resources.assets;
  const int s = gui.scale;
  const int heading_w =
      static_cast<int>(std::lround(vanilla_width(assets, heading, static_cast<float>(s))));
  vanilla_text(gui.renderer, resources,
               static_cast<float>(gui.tx((gui.width - heading_w / s) / 2)),
               gui.sy(static_cast<float>(top)), heading, static_cast<float>(s),
               Rgb8{0xFF, 0xFF, 0xFF});
}

void vanilla_search_field(const MenuResources& resources, const Gui& gui, int top) {
  if (resources.text_field == nullptr)
    return;
  const int s = gui.scale;
  const RectPx field{static_cast<float>(gui.tx((gui.width - 200) / 2)),
                     static_cast<float>(gui.ty(top)), 200.0f * s, 20.0f * s};
  blit_nine(gui.renderer, resources.text_field, field, static_cast<float>(s));
}

// AbstractSelectionList.extractListBackground covers the whole content rect with
// menu_list_background.png; extractListSeparators then blits a two-pixel strip at
// getY()-2 and at getBottom(). In 26.3 the panel is 16x16 black at alpha 112.
void vanilla_list_panel(SDL_Renderer* renderer, const MenuResources& resources, const Gui& gui,
                        int top, int bottom) {
  const float x = static_cast<float>(gui.ox);
  const float width = static_cast<float>(gui.width * gui.scale);
  const float y = static_cast<float>(gui.ty(top));
  const float height = static_cast<float>(gui.ty(bottom) - gui.ty(top));
  SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
  blit(renderer, resources.list_background, x, y, width, height);
  blit(renderer, resources.header_separator, x,
       static_cast<float>(gui.ty(top) - 2 * gui.scale), width,
       static_cast<float>(2 * gui.scale));
  blit(renderer, resources.footer_separator, x, static_cast<float>(gui.ty(bottom)), width,
       static_cast<float>(2 * gui.scale));
  SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
}

// SelectWorldScreen's header sits 8 below the top of its 49-high strip, with the
// search field under the title.
void vanilla_select_world(const MenuResources& resources, const Gui& gui) {
  vanilla_heading(resources, gui, "Select World", 8);
  vanilla_search_field(resources, gui, 21);
}

// JoinMultiplayerScreen has no search field in vanilla; its 33-high header only
// centers the title, so the title sits at (33 - 9) / 2 = 12.
void vanilla_multiplayer(const MenuResources& resources, const Gui& gui) {
  vanilla_heading(resources, gui, "Play Multiplayer", 12);
}

void vanilla_screen(SDL_Renderer* renderer, const MenuResources& resources,
                    const MenuLayout& layout, const Gui& gui, const MenuState& state) {
  const MenuAssets& assets = *resources.assets;
  const int s = layout.scale;
  if (state.screen == MenuScreen::Title) {
    vanilla_title(renderer, resources, gui, state);
  } else {
    // A submenu sits on the game's blurred, dimmed panorama, with no title art.
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
    vanilla_backdrop(renderer, resources, state.animation_seconds,
                     std::lround(gui.sx(static_cast<float>(gui.width))),
                     std::lround(gui.sy(static_cast<float>(gui.height))));
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
    if (state.screen == MenuScreen::SelectWorld) {
      vanilla_list_panel(renderer, resources, gui, 49, gui.height - 60);
      vanilla_select_world(resources, gui);
    } else {
      vanilla_list_panel(renderer, resources, gui, 33, gui.height - 60);
      vanilla_multiplayer(resources, gui);
    }
  }

  for (int i = 0; i < layout.count; ++i) {
    const bool enabled = menu_button_enabled(state.screen, i);
    const bool focused = enabled && (state.hovered == i || state.selected == i);
    vanilla_widget(renderer, resources, layout.buttons[i], s, state.screen, i, enabled, focused);
  }

  if (!state.status.empty()) {
    const auto measure = [&](std::string_view text, int scale) {
      return static_cast<int>(std::lround(vanilla_width(assets, text, static_cast<float>(scale))));
    };
    const std::string line = fit_text(state.status, gui.width - 12, measure);
    if (!line.empty()) {
      // The title reports above its button column; a list screen reports under
      // its search field, where the game would show the (empty) list.
      const int y = state.screen == MenuScreen::Title ? gui.height / 4 + 33 : 44;
      const int width =
          static_cast<int>(std::lround(vanilla_width(assets, line, static_cast<float>(s))));
      vanilla_text(renderer, resources,
                   static_cast<float>(gui.tx((gui.width - width / s) / 2)), gui.ty(y), line,
                   static_cast<float>(s), Rgb8{0xFF, 0xFF, 0xFF});
    }
  }
}

} // namespace

bool create_menu_resources(SDL_Renderer* renderer, const MenuAssets& assets, int width, int height,
                           MenuResources* out, std::string* error) {
  MenuResources resources;
  resources.assets = &assets;
  if (!assets.vanilla) {
    if (error != nullptr)
      *error = "the menu needs the player's own Minecraft textures; no generated art is shipped";
    *out = MenuResources{};
    return false;
  }
  resources.wordmark = make_texture(renderer, assets.wordmark);
  resources.edition = make_texture(renderer, assets.edition);
  for (int i = 0; i < 6; ++i)
    resources.panorama[i] = make_texture(renderer, assets.panorama[i]);
  resources.button = make_texture(renderer, assets.button);
  resources.button_highlighted = make_texture(renderer, assets.button_highlighted);
  resources.button_disabled = make_texture(renderer, assets.button_disabled);
  resources.realms_badge = make_texture(renderer, assets.realms_badge);
  resources.news_icon = make_texture(renderer, assets.news_icon);
  resources.friends_icon = make_texture(renderer, assets.friends_icon);
  resources.language_icon = make_texture(renderer, assets.language_icon);
  resources.accessibility_icon = make_texture(renderer, assets.accessibility_icon);
  resources.text_field = make_texture(renderer, assets.text_field);
  resources.list_background = make_texture(renderer, assets.list_background);
  resources.header_separator = make_texture(renderer, assets.header_separator);
  resources.footer_separator = make_texture(renderer, assets.footer_separator);
  resources.font = make_texture(renderer, assets.font.image);
  // The splash line as one texture: the game's own glyph cells laid out with
  // the game's own advances, white so a colour mod can tint it yellow.
  if (!assets.splash.empty() && assets.font.image.valid()) {
    const Image& glyphs = assets.font.image;
    const int cell_w = std::max(1, glyphs.width / 16);
    const int cell_h = std::max(1, glyphs.height / 16);
    const int width = std::max(
        1, static_cast<int>(std::lround(vanilla_width(assets, assets.splash, 1.0f))));
    const int height = 9; // the game's line height
    std::vector<std::uint8_t> line(static_cast<std::size_t>(width) * height * 4, 0);
    float pen = 0.0f;
    for (const char ch : assets.splash) {
      const unsigned char code = static_cast<unsigned char>(ch);
      const int col = code % 16;
      const int row = code / 16;
      const int origin = static_cast<int>(pen);
      for (int gy = 0; gy < cell_h && gy < height; ++gy) {
        for (int gx = 0; gx < cell_w; ++gx) {
          const int sx = col * cell_w + gx;
          const int sy = row * cell_h + gy;
          if (sx >= glyphs.width || sy >= glyphs.height)
            continue;
          const std::uint8_t* texel =
              &glyphs.rgba[(static_cast<std::size_t>(sy) * glyphs.width + sx) * 4];
          const int dx = origin + gx;
          if (texel[3] == 0 || dx < 0 || dx >= width)
            continue;
          std::uint8_t* target = &line[(static_cast<std::size_t>(gy) * width + dx) * 4];
          target[0] = target[1] = target[2] = 0xFF;
          target[3] = texel[3];
        }
      }
      pen += vanilla_advance(assets, code);
    }
    resources.splash = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32,
                                         SDL_TEXTUREACCESS_STATIC, width, height);
    if (resources.splash != nullptr) {
      resources.splash_width = width;
      resources.splash_height = height;
      SDL_SetTextureScaleMode(resources.splash, SDL_SCALEMODE_NEAREST);
      SDL_SetTextureBlendMode(resources.splash, SDL_BLENDMODE_BLEND);
      SDL_UpdateTexture(resources.splash, nullptr, line.data(), width * 4);
    }
  }

  resources.frame = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32,
                                      SDL_TEXTUREACCESS_STREAMING, width, height);
  if (resources.frame != nullptr) {
    resources.frame_width = width;
    resources.frame_height = height;
    resources.frame_buffer.assign(static_cast<std::size_t>(width) * height * 4, 0);
    SDL_SetTextureBlendMode(resources.frame, SDL_BLENDMODE_NONE);
  }

  // The submenus' backdrop: the same panorama at a sixteenth of the window,
  // stretched back up, which is the blur the game puts behind every menu.
  const int backdrop_w = std::max(2, width / 16);
  const int backdrop_h = std::max(2, height / 16);
  resources.backdrop = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32,
                                         SDL_TEXTUREACCESS_STREAMING, backdrop_w, backdrop_h);
  if (resources.backdrop != nullptr) {
    resources.backdrop_width = backdrop_w;
    resources.backdrop_height = backdrop_h;
    resources.backdrop_buffer.assign(static_cast<std::size_t>(backdrop_w) * backdrop_h * 4, 0);
    SDL_SetTextureBlendMode(resources.backdrop, SDL_BLENDMODE_NONE);
    SDL_SetTextureScaleMode(resources.backdrop, SDL_SCALEMODE_LINEAR);
  }

  if (resources.wordmark == nullptr || resources.edition == nullptr ||
      resources.button == nullptr || resources.text_field == nullptr ||
      resources.list_background == nullptr || resources.header_separator == nullptr ||
      resources.footer_separator == nullptr || resources.font == nullptr ||
      resources.frame == nullptr) {
    if (error != nullptr)
      *error = "cannot upload the vanilla textures";
    destroy_menu_resources(&resources);
    *out = MenuResources{};
    return false;
  }
  *out = std::move(resources);
  return true;
}

void destroy_menu_resources(MenuResources* resources) {
  const auto drop = [](SDL_Texture*& texture) {
    if (texture != nullptr) {
      SDL_DestroyTexture(texture);
      texture = nullptr;
    }
  };
  drop(resources->wordmark);
  drop(resources->edition);
  for (SDL_Texture*& face : resources->panorama)
    drop(face);
  drop(resources->button);
  drop(resources->button_highlighted);
  drop(resources->button_disabled);
  drop(resources->realms_badge);
  drop(resources->news_icon);
  drop(resources->friends_icon);
  drop(resources->language_icon);
  drop(resources->accessibility_icon);
  drop(resources->text_field);
  drop(resources->list_background);
  drop(resources->header_separator);
  drop(resources->footer_separator);
  drop(resources->font);
  drop(resources->splash);
  resources->splash_width = 0;
  resources->splash_height = 0;
  drop(resources->backdrop);
  drop(resources->frame);
  resources->backdrop_buffer.clear();
  resources->backdrop_width = 0;
  resources->backdrop_height = 0;
  resources->backdrop_rastered = false;
  resources->frame_buffer.clear();
  resources->frame_width = 0;
  resources->frame_height = 0;
  resources->rastered = false;
  resources->rastered_yaw = 0.0f;
}

#endif // PLUSMC_HAVE_SDL3

void draw_menu(SDL_Renderer* renderer, int width, int height, const MenuState& state,
               const MenuResources* resources) {
#if defined(PLUSMC_HAVE_SDL3)
  const MenuLayout layout = menu_layout(width, height, state.screen);
  const int scale = layout.scale;
  const int logical_w = width / scale;
  const int logical_h = height / scale;
  const Gui gui{renderer, scale, (width - logical_w * scale) / 2, (height - logical_h * scale) / 2,
                logical_w, logical_h};
  if (resources == nullptr || resources->frame == nullptr || resources->assets == nullptr ||
      !resources->assets->vanilla) {
    // No fallback exists: without the player's own textures there is no menu to
    // draw. `run_window` refuses the run before it reaches here.
    return;
  }
  vanilla_screen(renderer, *resources, layout, gui, state);
#else
  (void)renderer;
  (void)width;
  (void)height;
  (void)state;
  (void)resources;
#endif
}

} // namespace mc::client
