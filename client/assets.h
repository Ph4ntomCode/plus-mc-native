// SPDX-License-Identifier: GPL-3.0-or-later
// The title screen reads the player's installed game in memory.

#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "png.h"
#include "asset_cache.h"

namespace mc::client {

struct FontAtlas {
  Image image;
  // Advance per ASCII code point, in font pixels. Vanilla's bitmap provider
  // measures the ink in each 8x8 cell; the space comes from its space provider.
  int advance[128] = {};
};

// A glyph from one of the game's non-ASCII bitmap providers (accented.png,
// nonlatin_european.png). `sx/sy/sw/sh` are the source cell in its sheet;
// `advance`, `dx` and `dy` are in logical font pixels.
struct FontGlyph {
  int sheet = 0;
  int sx = 0, sy = 0, sw = 0, sh = 0;
  int advance = 0;
  int dx = 0, dy = 0;
};

struct FontSheet {
  Image image;
};

// One GNU Unifont glyph from the installed unifont.zip. The ink is cropped to
// `width` columns starting at `left`; `rows` holds 16 rows of `width` bits with
// the leftmost ink column in bit `width - 1`. Vanilla draws these at half
// size, so 16 source pixels become an 8-pixel-tall logical glyph.
struct UniGlyph {
  std::uint32_t rows[16] = {};
  std::uint8_t left = 0;
  std::uint8_t width = 0;
};

struct LanguageInfo {
  std::string code;
  std::string name;
  std::string region;
};

struct MenuAssets {
  AssetCacheManifest manifest;
  bool vanilla = false;
  // Which cache the textures came from ("<dir> (version 26.3, index 34)"), or
  // why they are unavailable.
  std::string source;
  std::string error;
  // The cache directory these came from, for anything else that reads the same
  // prepared tree (the block atlas). Empty when nothing could be loaded.
  std::string cache_dir;
  // The game's own "Panorama Scroll Speed" (options.txt `panoramaSpeed`), a 0..1
  // multiplier on the drift; 1.0 is vanilla's default.
  float panorama_speed = 1.0f;

  Image wordmark;  // textures/gui/title/minecraft.png
  Image edition;   // textures/gui/title/edition.png
  Image panorama[6];
  Image button;
  Image button_highlighted;
  Image button_disabled;
  // The world list's search box. 26.3's server list has no search field.
  Image text_field;
  Image text_field_highlighted;
  // Real option widgets: slider track/handle and list scrollbar sprites.
  // Optional so older/synthetic caches without them still draw the rest of
  // the menu with the button/text-field sprites as a fallback.
  Image slider;
  Image slider_highlighted;
  Image slider_handle;
  Image slider_handle_highlighted;
  Image scroller;
  Image scroller_background;
  // The list screens' panel (solid black at alpha 112 in 26.3) and the two
  // light/dark separator strips drawn above and below it.
  Image list_background;
  Image header_separator;
  Image footer_separator;
  // The Realms row's two badges. 26.3 keeps the normal button sprite there and
  // puts a gem and the news page at its right; the purple `realms_button`
  // sprite belongs to the Realms screens, not the title. The gem is the first
  // frame of the `trial_available` strip, an 8x8 six-frame animation.
  Image realms_badge;
  Image news_icon;
  Image friends_icon;
  Image language_icon;
  Image accessibility_icon;
  FontAtlas font;
  // The rest of the game's default font chain, read from its own
  // font/include/default.json and the unifont.zip the asset index lists.
  std::vector<FontSheet> font_sheets;
  std::unordered_map<std::uint32_t, FontGlyph> font_glyphs;
  std::unordered_map<std::uint32_t, int> font_advances;
  bool unifont_loaded = false;
  std::unordered_map<std::uint32_t, UniGlyph> unifont;
  // The installed language list (code, native name, region), loaded on first
  // use from the game's index, and the selected language's string table.
  std::vector<LanguageInfo> languages;
  bool languages_loaded = false;
  std::string language_code = "en_us";
  std::unordered_map<std::string, std::string> strings;
  std::unordered_map<std::string, std::string> en_strings;
  std::string splash;
};

// Read installed resources and create a metadata-only index on first use.
bool load_menu_assets(const std::string& where, const std::string& cache_root,
                      MenuAssets* out);

// Load the game's installed languages (names and regions) from its asset
// index. The files are read and verified in memory; nothing is copied.
bool load_menu_languages(MenuAssets* assets, std::string* error);

// Load one installed language's strings. en_us comes from the jar, the others
// from the asset store. On failure the previous language stays active.
bool load_menu_language(MenuAssets* assets, const std::string& code, std::string* error);

// The active language's value for `key`, or English when it is not there.
std::string menu_text(const MenuAssets& assets, const char* key, const char* english);

} // namespace mc::client
