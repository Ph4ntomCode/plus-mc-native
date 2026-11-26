// SPDX-License-Identifier: GPL-3.0-or-later

#include "assets.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include "asset_cache.h"

namespace mc::client {
namespace {

namespace fs = std::filesystem;

// The cache paths the title screen and its submenus read. They are the jar's own
// names, so the manifest can be compared with the store's index by hand.
constexpr const char* kTextures = "assets/minecraft/textures/";
constexpr const char* kGui = "assets/minecraft/textures/gui/";

struct Needed {
  std::string path;
  Image* image;
};

bool read_bytes(const fs::path& path, std::string* out) {
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return false;
  out->assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  return true;
}

void measure_font(FontAtlas* font) {
  const Image& image = font->image;
  const int cell_w = image.width / 16;
  const int cell_h = image.height / 16;
  for (int c = 0; c < 128; ++c)
    font->advance[c] = 1;
  for (int c = 32; c < 127; ++c) {
    const int col = c % 16;
    const int row = c / 16;
    int right = -1;
    for (int gx = cell_w - 1; gx >= 0 && right < 0; --gx) {
      for (int gy = 0; gy < cell_h; ++gy) {
        const int x = col * cell_w + gx;
        const int y = row * cell_h + gy;
        if (x >= image.width || y >= image.height)
          continue;
        if (image.rgba[(static_cast<std::size_t>(y) * image.width + x) * 4 + 3] != 0) {
          right = gx;
          break;
        }
      }
    }
    // Vanilla's bitmap provider measures the ink and adds one pixel of spacing;
    // measured against the 26.3 reference this reproduces "Singleplayer" at 62
    // logical pixels exactly. The space glyph is empty, so it comes from the
    // space provider's advance instead.
    font->advance[c] = c == ' ' ? 4 : right + 2;
  }
}

std::string pick_splash(const std::string& text, const FontAtlas& font) {
  std::vector<std::string> lines;
  std::size_t start = 0;
  while (start <= text.size()) {
    std::size_t end = text.find('\n', start);
    if (end == std::string::npos)
      end = text.size();
    std::string line = text.substr(start, end - start);
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    if (!line.empty())
      lines.push_back(std::move(line));
    start = end + 1;
  }
  if (lines.empty())
    return {};
  // Vanilla picks one at random per load; a fixed pick keeps `--menu-smoke`
  // byte-identical across runs. Of the fixed choices, the line closest to the
  // splash's design width is the one that stays readable at vanilla's own
  // scale formula (a very long line shrinks it to an unreadable smear).
  std::size_t pick = 0;
  int closest = -1;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    // The title renders from the game's ASCII sheet, so a line whose letters
    // are not in it would come out as garbage; the game's own non-Latin fonts
    // are not part of the menu atlas.
    if (std::any_of(lines[i].begin(), lines[i].end(),
                    [](char ch) { return static_cast<unsigned char>(ch) >= 128; }))
      continue;
    int width = 0;
    for (const char ch : lines[i]) {
      const unsigned char code = static_cast<unsigned char>(ch);
      width += font.advance[code];
    }
    const int delta = width > 110 ? width - 110 : 110 - width;
    if (closest < 0 || delta < closest) {
      closest = delta;
      pick = i;
    }
  }
  return lines[pick];
}

} // namespace

bool load_menu_assets(const std::string& where, const std::string& cache_root,
                      MenuAssets* out) {
  MenuAssets assets;
  assets.panorama_speed = install_panorama_speed(resolve_install_root(where));
  const std::string root = cache_root.empty() ? default_asset_cache_root() : cache_root;

  float panorama_speed = assets.panorama_speed;
  std::string last_error;
  // Reads and hash-validates every file the menu draws from `dir`. Returns false
  // with `last_error` naming the first file that is missing or does not match
  // its manifest digest; the menu then has nothing to draw.
  const auto load_from = [&](const std::string& dir) {
    AssetCacheManifest manifest;
    if (!read_asset_cache(dir, &manifest, &last_error))
      return false;
    const fs::path base(dir);
    const Needed needed[] = {
        {std::string(kGui) + "title/minecraft.png", &assets.wordmark},
        {std::string(kGui) + "title/edition.png", &assets.edition},
        {std::string(kGui) + "sprites/widget/button.png", &assets.button},
        {std::string(kGui) + "sprites/widget/button_highlighted.png",
         &assets.button_highlighted},
        {std::string(kGui) + "sprites/widget/button_disabled.png",
         &assets.button_disabled},
        {std::string(kGui) + "sprites/widget/text_field.png", &assets.text_field},
        {std::string(kGui) + "menu_list_background.png", &assets.list_background},
        {std::string(kGui) + "header_separator.png", &assets.header_separator},
        {std::string(kGui) + "footer_separator.png", &assets.footer_separator},
        {std::string(kGui) + "sprites/icon/trial_available.png", &assets.realms_badge},
        {std::string(kGui) + "sprites/icon/news.png", &assets.news_icon},
        {std::string(kGui) + "sprites/friends/friends.png", &assets.friends_icon},
        {std::string(kGui) + "sprites/icon/language.png", &assets.language_icon},
        {std::string(kGui) + "sprites/icon/accessibility.png",
         &assets.accessibility_icon},
        {std::string(kTextures) + "font/ascii.png", &assets.font.image},
    };
    for (const Needed& item : needed) {
      const AssetCacheFile* entry = find_asset_cache_file(manifest, item.path);
      if (entry == nullptr) {
        last_error = "asset cache has no " + item.path;
        return false;
      }
      if (!verify_asset_cache_file(dir, *entry, &last_error))
        return false;
      std::string bytes;
      if (!read_bytes(base / entry->path, &bytes)) {
        last_error = "cannot read " + (base / entry->path).string();
        return false;
      }
      std::string error;
      if (!decode_png(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size(),
                      item.image, &error)) {
        last_error = item.path + ": " + error;
        return false;
      }
    }
    for (int i = 0; i < 6; ++i) {
      const std::string path = std::string(kGui) + "title/background/panorama_" +
                               std::to_string(i) + ".png";
      const AssetCacheFile* entry = find_asset_cache_file(manifest, path);
      if (entry == nullptr) {
        last_error = "asset cache has no " + path;
        return false;
      }
      if (!verify_asset_cache_file(dir, *entry, &last_error))
        return false;
      std::string bytes;
      if (!read_bytes(base / entry->path, &bytes)) {
        last_error = "cannot read " + (base / entry->path).string();
        return false;
      }
      std::string error;
      if (!decode_png(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size(),
                      &assets.panorama[i], &error)) {
        last_error = path + ": " + error;
        return false;
      }
    }
    const std::string splash_path = "assets/minecraft/texts/splashes.txt";
    if (const AssetCacheFile* entry = find_asset_cache_file(manifest, splash_path)) {
      if (verify_asset_cache_file(dir, *entry, &last_error)) {
        std::string bytes;
        if (read_bytes(base / entry->path, &bytes))
          assets.splash = pick_splash(bytes, assets.font);
      }
    }
    measure_font(&assets.font);
    assets.vanilla = true;
    assets.cache_dir = dir;
    assets.source = dir + " (version " + manifest.version;
    if (!manifest.asset_index.empty())
      assets.source += ", index " + manifest.asset_index;
    assets.source += ")";
    return true;
  };

  std::string dir = find_asset_cache(root, "");
  bool loaded = !dir.empty() && load_from(dir);
  if (!loaded) {
    // One preparation attempt. A missing cache is built; a cache whose bytes no
    // longer match their digests is replaced by a fresh one, which is what makes
    // a half-written or edited cache harmless. When there is no install to
    // prepare from, the load fails rather than drawing substitute art.
    PrepareAssetsOptions options;
    options.minecraft_dir = where;
    options.cache_dir = root;
    PrepareAssetsSummary summary;
    if (prepare_asset_cache(options, &summary)) {
      dir = summary.cache_dir;
      loaded = load_from(dir);
    } else if (!last_error.empty()) {
      last_error += "; ";
      last_error += summary.error;
    } else {
      last_error = summary.error;
    }
  }
  if (!loaded) {
    if (last_error.empty())
      last_error = "no asset cache";
    assets.error = last_error +
                   " — run `plusmc-client --prepare-assets` with your Minecraft install";
    assets.panorama_speed = panorama_speed;
    *out = std::move(assets);
    return false;
  }
  assets.panorama_speed = panorama_speed;
  *out = std::move(assets);
  return true;
}

} // namespace mc::client
