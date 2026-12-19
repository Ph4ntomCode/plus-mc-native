// SPDX-License-Identifier: GPL-3.0-or-later
//
// Real 26.3 item icons, decoded in memory from the player's prepared asset
// cache. Nothing is bundled or generated: every icon is the game's own
// `assets/minecraft/textures/item/<name>.png`, hash-checked by
// `read_installed_asset` before it is decoded.
//
// The loader is header-only so the existing client test targets that link
// `slot_draw.cpp` need no new translation unit. Call `load_item_icons` while
// the manifest's installed-jar source is still open (window.cpp releases it
// after loading the GUI sprites); the decoded images stay in memory after that.

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "asset_cache.h"
#include "png.h"

namespace mc::client {

struct ItemIconAtlas {
  // Keyed by the item's short name: "apple", "diamond_sword", "stone".
  std::unordered_map<std::string, Image> items;
  bool loaded = false;

  static std::string_view short_name(std::string_view name) {
    const std::size_t colon = name.find(':');
    return colon == std::string_view::npos ? name : name.substr(colon + 1);
  }

  const Image* find(std::string_view item_name) const {
    const std::string_view key = short_name(item_name);
    if (key.empty())
      return nullptr;
    const auto it = items.find(std::string(key));
    return it == items.end() ? nullptr : &it->second;
  }
};

// Loads every real item texture the manifest lists under
// `assets/minecraft/textures/item/*.png`. Returns true when at least one
// decoded; absent or malformed entries are skipped (the block-atlas fallback
// still covers block items). `error` is filled only when nothing loaded.
inline bool load_item_icons(const AssetCacheManifest& manifest, ItemIconAtlas* out,
                            std::string* error = nullptr) {
  if (out == nullptr)
    return false;
  *out = ItemIconAtlas{};
  if (!manifest.source) {
    if (error != nullptr)
      *error = "the installed asset source is closed";
    return false;
  }
  constexpr std::string_view kPrefix = "assets/minecraft/textures/item/";
  constexpr std::string_view kSuffix = ".png";
  for (const AssetCacheFile& entry : manifest.files) {
    if (entry.path.size() <= kPrefix.size() + kSuffix.size() ||
        entry.path.compare(0, kPrefix.size(), kPrefix) != 0 ||
        entry.path.compare(entry.path.size() - kSuffix.size(), kSuffix.size(), kSuffix) != 0)
      continue;
    const std::string key = entry.path.substr(
        kPrefix.size(), entry.path.size() - kPrefix.size() - kSuffix.size());
    if (key.empty() || key.find('/') != std::string::npos)
      continue;
    std::string bytes;
    std::string read_error;
    if (!read_installed_asset(manifest, entry, &bytes, &read_error))
      continue;
    Image decoded;
    std::string decode_error;
    if (!decode_png(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size(), &decoded,
                    &decode_error) ||
        !decoded.valid())
      continue;
    out->items.emplace(key, std::move(decoded));
  }
  out->loaded = !out->items.empty();
  if (!out->loaded && error != nullptr)
    *error = "no installed item textures were decoded";
  return out->loaded;
}

} // namespace mc::client
