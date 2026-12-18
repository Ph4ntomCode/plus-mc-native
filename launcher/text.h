// SPDX-License-Identifier: GPL-3.0-or-later
//
// Text for the launcher shell. When FreeType and a platform UI face are
// available, this uses that proportional face; otherwise it falls back to the
// repository's 5x7 bitmap font. The fallback keeps the GUI buildable on a
// machine with no font dependency, while the supported desktop gets the design's
// typography instead of a terminal approximation.

#pragma once

#include "pixel_font.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

struct SDL_Renderer;
struct SDL_Texture;

#if defined(PLUSMC_LAUNCHER_FREETYPE)
#include <ft2build.h>
#include FT_FREETYPE_H
#endif

namespace mc::launcher {

class TextRenderer {
public:
  TextRenderer() = default;
  ~TextRenderer();

  TextRenderer(const TextRenderer&) = delete;
  TextRenderer& operator=(const TextRenderer&) = delete;

  bool init(SDL_Renderer* renderer);
  void shutdown();
  [[nodiscard]] bool ready() const {
    return ready_;
  }
  [[nodiscard]] int width(std::string_view text, int style);
  [[nodiscard]] int height(int style);
  void draw(SDL_Renderer* renderer, std::string_view text, int x, int y, int style,
            mc::client::Rgb8 colour);

private:
#if defined(PLUSMC_LAUNCHER_FREETYPE)
  struct Glyph {
    int width = 0;
    int height = 0;
    int bearing_x = 0;
    int bearing_y = 0;
    int advance = 0;
    SDL_Texture* texture = nullptr;
  };

  bool load_font();
  void set_style(int style);
  [[nodiscard]] FT_Face face_for_style(int style) const;
  const Glyph* glyph(std::uint32_t codepoint, int style);

  FT_Library library_ = nullptr;
  FT_Face face_ = nullptr;
  FT_Face bold_face_ = nullptr;
  FT_Face loaded_face_ = nullptr;
  int loaded_style_ = 0;
  std::unordered_map<std::uint64_t, Glyph> glyphs_;
#endif

  SDL_Renderer* renderer_ = nullptr;
  bool ready_ = false;
};

TextRenderer& text_renderer();

} // namespace mc::launcher
