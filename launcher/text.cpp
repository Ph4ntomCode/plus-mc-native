// SPDX-License-Identifier: GPL-3.0-or-later

#include "text.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <SDL3/SDL.h>

namespace mc::launcher {
namespace {

constexpr int kStyleCount = 6;
constexpr int kPixelSizes[kStyleCount] = {0, 13, 16, 20, 30, 56};

int clamped_style(int style) {
  return std::clamp(style, 1, kStyleCount - 1);
}

// Optional test trace of strings that reach the text renderer. It records the
// post-truncation text and its draw origin so a test can verify that an
// identity is rendered in full and inside its panel.
void trace_drawn_text(std::string_view text, int x, int y, int style) {
  const char* path = std::getenv("PLUSMC_LAUNCHER_TEXT_TRACE");
  if (path == nullptr || *path == '\0')
    return;
  std::ofstream out(path, std::ios::binary | std::ios::app);
  if (!out)
    return;
  out << x << '\t' << y << '\t' << style << '\t';
  for (const char ch : text) {
    if (ch == '\t' || ch == '\n' || ch == '\r')
      out << ' ';
    else
      out << ch;
  }
  out << '\n';
}

std::uint32_t next_codepoint(std::string_view text, std::size_t* index) {
  const auto byte = [&](std::size_t at) { return static_cast<std::uint8_t>(text[at]); };
  const std::uint8_t first = byte(*index);
  if (first < 0x80) {
    ++*index;
    return first;
  }
  int extra = 0;
  std::uint32_t value = 0;
  if ((first & 0xE0) == 0xC0) {
    extra = 1;
    value = first & 0x1F;
  } else if ((first & 0xF0) == 0xE0) {
    extra = 2;
    value = first & 0x0F;
  } else if ((first & 0xF8) == 0xF0) {
    extra = 3;
    value = first & 0x07;
  } else {
    ++*index;
    return '?';
  }
  if (*index + static_cast<std::size_t>(extra) >= text.size()) {
    ++*index;
    return '?';
  }
  for (int i = 1; i <= extra; ++i) {
    const std::uint8_t continuation = byte(*index + static_cast<std::size_t>(i));
    if ((continuation & 0xC0) != 0x80) {
      ++*index;
      return '?';
    }
    value = (value << 6) | (continuation & 0x3F);
  }
  *index += static_cast<std::size_t>(extra) + 1;
  return value;
}

struct FontChoice {
  const char* path = nullptr;
  int regular_index = 0;
  // -1 means the regular face is the only face in the file.
  int bold_index = -1;
};

std::vector<FontChoice> font_candidates() {
#if defined(__APPLE__)
  return {{"/System/Library/Fonts/Avenir Next.ttc", 7, 2},
          {"/System/Library/Fonts/Helvetica.ttc", 0, 1},
          {"/System/Library/Fonts/SFNS.ttf", 0, -1},
          {"/System/Library/Fonts/Supplemental/Arial.ttf", 0, -1}};
#elif defined(_WIN32)
  return {{"C:\\Windows\\Fonts\\segoeui.ttf", 0, -1}, {"C:\\Windows\\Fonts\\arial.ttf", 0, -1}};
#else
  return {{"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 0, -1},
          {"/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf", 0, -1},
          {"/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf", 0, -1},
          {"/usr/share/fonts/truetype/freefont/FreeSans.ttf", 0, -1}};
#endif
}

} // namespace

TextRenderer& text_renderer() {
  static TextRenderer renderer;
  return renderer;
}

TextRenderer::~TextRenderer() {
  shutdown();
}

bool TextRenderer::init(SDL_Renderer* renderer) {
  renderer_ = renderer;
#if defined(PLUSMC_LAUNCHER_FREETYPE)
  if (renderer_ == nullptr)
    return false;
  if (FT_Init_FreeType(&library_) != 0) {
    library_ = nullptr;
    ready_ = false;
    return false;
  }
  if (!load_font()) {
    if (bold_face_ != nullptr && bold_face_ != face_) {
      FT_Done_Face(bold_face_);
      bold_face_ = nullptr;
    }
    if (face_ != nullptr) {
      FT_Done_Face(face_);
      face_ = nullptr;
    }
    FT_Done_FreeType(library_);
    library_ = nullptr;
    ready_ = false;
    return false;
  }
  ready_ = true;
  return true;
#else
  (void)renderer;
  ready_ = false;
  return false;
#endif
}

void TextRenderer::shutdown() {
#if defined(PLUSMC_LAUNCHER_FREETYPE)
  for (auto& [key, glyph] : glyphs_) {
    (void)key;
    if (glyph.texture != nullptr)
      SDL_DestroyTexture(glyph.texture);
  }
  glyphs_.clear();
  if (bold_face_ != nullptr && bold_face_ != face_) {
    FT_Done_Face(bold_face_);
    bold_face_ = nullptr;
  }
  if (face_ != nullptr) {
    FT_Done_Face(face_);
    face_ = nullptr;
  }
  if (library_ != nullptr) {
    FT_Done_FreeType(library_);
    library_ = nullptr;
  }
  bold_face_ = nullptr;
  loaded_face_ = nullptr;
  loaded_style_ = 0;
#endif
  renderer_ = nullptr;
  ready_ = false;
}

#if defined(PLUSMC_LAUNCHER_FREETYPE)
bool TextRenderer::load_font() {
  for (const FontChoice& choice : font_candidates()) {
    if (choice.path == nullptr || !std::filesystem::exists(choice.path))
      continue;
    if (FT_New_Face(library_, choice.path, choice.regular_index, &face_) != 0) {
      face_ = nullptr;
      continue;
    }
    FT_Select_Charmap(face_, FT_ENCODING_UNICODE);
    bold_face_ = face_;
    if (choice.bold_index >= 0 && choice.bold_index != choice.regular_index) {
      if (FT_New_Face(library_, choice.path, choice.bold_index, &bold_face_) != 0)
        bold_face_ = face_;
      else
        FT_Select_Charmap(bold_face_, FT_ENCODING_UNICODE);
    }
    loaded_face_ = face_;
    loaded_style_ = 0;
    return true;
  }
  return false;
}

FT_Face TextRenderer::face_for_style(int style) const {
  style = clamped_style(style);
  return style >= 3 && bold_face_ != nullptr ? bold_face_ : face_;
}

void TextRenderer::set_style(int style) {
  style = clamped_style(style);
  FT_Face target = face_for_style(style);
  if (loaded_style_ == style && loaded_face_ == target)
    return;
  FT_Set_Pixel_Sizes(target, 0, static_cast<FT_UInt>(kPixelSizes[style]));
  loaded_face_ = target;
  loaded_style_ = style;
}

const TextRenderer::Glyph* TextRenderer::glyph(std::uint32_t codepoint, int style) {
  style = clamped_style(style);
  set_style(style);
  const std::uint64_t key = (static_cast<std::uint64_t>(style) << 32) | codepoint;
  const auto found = glyphs_.find(key);
  if (found != glyphs_.end())
    return &found->second;

  FT_Face face = face_for_style(style);
  FT_UInt index = FT_Get_Char_Index(face, codepoint);
  if (index == 0 && codepoint != '?')
    index = FT_Get_Char_Index(face, '?');
  if (index == 0)
    return nullptr;
  if (FT_Load_Glyph(face, index, FT_LOAD_DEFAULT) != 0)
    return nullptr;
  if (FT_Render_Glyph(face->glyph, FT_RENDER_MODE_NORMAL) != 0)
    return nullptr;
  const FT_GlyphSlot slot = face->glyph;
  const FT_Bitmap& bitmap = slot->bitmap;

  Glyph glyph;
  glyph.width = static_cast<int>(bitmap.width);
  glyph.height = static_cast<int>(bitmap.rows);
  glyph.bearing_x = slot->bitmap_left;
  glyph.bearing_y = slot->bitmap_top;
  glyph.advance = static_cast<int>(slot->advance.x >> 6);
  if (glyph.width > 0 && glyph.height > 0 && bitmap.buffer != nullptr && renderer_ != nullptr) {
    std::vector<std::uint32_t> pixels(static_cast<std::size_t>(glyph.width) * glyph.height);
    for (int y = 0; y < glyph.height; ++y) {
      const auto* source = bitmap.buffer + static_cast<std::ptrdiff_t>(y) * bitmap.pitch;
      for (int x = 0; x < glyph.width; ++x) {
        pixels[static_cast<std::size_t>(y) * glyph.width + x] =
            (static_cast<std::uint32_t>(source[x]) << 24) | 0x00FFFFFFu;
      }
    }
    glyph.texture = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC,
                                      glyph.width, glyph.height);
    if (glyph.texture != nullptr) {
      SDL_UpdateTexture(glyph.texture, nullptr, pixels.data(), glyph.width * 4);
      SDL_SetTextureBlendMode(glyph.texture, SDL_BLENDMODE_BLEND);
    }
  }
  return &glyphs_.emplace(key, std::move(glyph)).first->second;
}
#endif

int TextRenderer::width(std::string_view text, int style) {
#if defined(PLUSMC_LAUNCHER_FREETYPE)
  if (ready_ && face_ != nullptr) {
    style = clamped_style(style);
    set_style(style);
    int total = 0;
    std::size_t index = 0;
    while (index < text.size()) {
      const std::uint32_t codepoint = next_codepoint(text, &index);
      const Glyph* loaded = glyph(codepoint, style);
      if (loaded != nullptr)
        total += loaded->advance;
    }
    return total;
  }
#endif
  return mc::client::text_width(text, style);
}

int TextRenderer::height(int style) {
#if defined(PLUSMC_LAUNCHER_FREETYPE)
  if (ready_ && face_ != nullptr) {
    style = clamped_style(style);
    set_style(style);
    return static_cast<int>(face_for_style(style)->size->metrics.height >> 6);
  }
#endif
  return mc::client::text_height(style);
}

void TextRenderer::draw(SDL_Renderer* renderer, std::string_view text, int x, int y, int style,
                        mc::client::Rgb8 colour) {
  trace_drawn_text(text, x, y, style);
#if defined(PLUSMC_LAUNCHER_FREETYPE)
  if (!ready_ || face_ == nullptr || renderer == nullptr) {
    mc::client::draw_text(renderer, x, y, text, style, colour, false);
    return;
  }
  style = clamped_style(style);
  set_style(style);
  FT_Face face = face_for_style(style);
  const int baseline = y + static_cast<int>(face->size->metrics.ascender >> 6);
  int pen = x;
  std::size_t index = 0;
  while (index < text.size()) {
    const std::uint32_t codepoint = next_codepoint(text, &index);
    const Glyph* loaded = glyph(codepoint, style);
    if (loaded == nullptr)
      continue;
    if (loaded->texture == nullptr) {
      pen += loaded->advance;
      continue;
    }
    SDL_SetTextureColorMod(loaded->texture, colour.r, colour.g, colour.b);
    const SDL_FRect destination{static_cast<float>(pen + loaded->bearing_x),
                                static_cast<float>(baseline - loaded->bearing_y),
                                static_cast<float>(loaded->width),
                                static_cast<float>(loaded->height)};
    SDL_RenderTexture(renderer, loaded->texture, nullptr, &destination);
    pen += loaded->advance;
  }
#else
  (void)renderer_;
  mc::client::draw_text(renderer, x, y, text, style, colour, false);
#endif
}

} // namespace mc::launcher
