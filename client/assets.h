// SPDX-License-Identifier: GPL-3.0-or-later
//
// The title screen's textures, read from the prepared asset cache.
//
// docs/VANILLA_CLIENT_UI.md §6 Mode A: the client loads the same files the game
// loads — `textures/gui/title/minecraft.png`, `edition.png`, the six panorama
// faces, the widget button sprites, the icon sprites and `textures/font/ascii.png`
// — but from the cache the preparation step derived from the player's own copy
// (`asset_cache.h`), never from the jar itself at startup. Nothing is copied,
// bundled or committed, so publishing +MC redistributes no Mojang asset. The menu
// has no generated stand-in: when the cache is absent or fails hash validation
// the load fails and says why.

#pragma once

#include <string>

#include "png.h"

namespace mc::client {

struct FontAtlas {
  Image image;
  // Advance per ASCII code point, in font pixels. Vanilla's bitmap provider
  // measures the ink in each 8x8 cell; the space comes from its space provider.
  int advance[128] = {};
};

struct MenuAssets {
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
  std::string splash;
};

// Reads the prepared cache under `cache_root` (empty = the default user cache,
// `default_asset_cache_root()`), preparing one from `where` when there is none or
// when an entry no longer matches its digest. `where` may be a Minecraft game
// directory, a client jar, or empty to look in the usual places
// (PLUSMC_MINECRAFT_DIR, Dawn's cache, the official launcher). Reads only what it
// prepared; the jar is parsed only inside preparation.
bool load_menu_assets(const std::string& where, const std::string& cache_root,
                      MenuAssets* out);

} // namespace mc::client
