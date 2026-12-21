// SPDX-License-Identifier: GPL-3.0-or-later

#include "atlas.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "asset_cache.h"
#include "content/installed_jar.h"
#include "json.hpp"
#include "png.h"

namespace mc::client {
namespace {

constexpr const char* kBlockPrefix = "assets/minecraft/textures/block/";

bool ends_with(const std::string& text, const char* suffix) {
  const std::size_t length = std::char_traits<char>::length(suffix);
  return text.size() >= length && text.compare(text.size() - length, length, suffix) == 0;
}

// Vanilla ships grass, leaves and water as greyscale masks and expects the
// biome/fluid colour to be multiplied on top. An already coloured resource
// pack texture is left alone, so its pixels keep the artist's colours.
bool mostly_grayscale(const Image& tile) {
  std::int64_t spread = 0;
  int count = 0;
  for (int y = 0; y < tile.height; ++y)
    for (int x = 0; x < tile.width; ++x) {
      const std::size_t at =
          (static_cast<std::size_t>(y) * static_cast<std::size_t>(tile.width) + x) * 4;
      if (tile.rgba[at + 3] == 0)
        continue;
      int low = tile.rgba[at] < tile.rgba[at + 1] ? tile.rgba[at] : tile.rgba[at + 1];
      if (tile.rgba[at + 2] < low)
        low = tile.rgba[at + 2];
      int high = tile.rgba[at] > tile.rgba[at + 1] ? tile.rgba[at] : tile.rgba[at + 1];
      if (tile.rgba[at + 2] > high)
        high = tile.rgba[at + 2];
      spread += high - low;
      ++count;
    }
  return count > 0 && spread <= static_cast<std::int64_t>(count) * 16;
}

// Which tiles take a biome tint. Vanilla's tintindex rules: grass blocks and
// grass-like plants use the grass colour; most leaves use the foliage colour
// (spruce and birch are fixed constants); water uses the biome water colour;
// ice is deliberately absent — 26.3 ice has its own coloured texture and is
// not biome-tinted.
BiomeTint biome_tint_for_tile(const std::string& name) {
  if (name == "block/grass_block_top" || name == "block/grass_block_side_overlay" ||
      name == "block/short_grass" || name == "block/tall_grass" || name == "block/fern" ||
      name == "block/large_fern" || name == "block/vine" || name == "block/lily_pad" ||
      name == "block/sugar_cane")
    return BiomeTint::Grass;
  if (ends_with(name, "_leaves")) {
    if (name == "block/spruce_leaves" || name == "block/birch_leaves")
      return BiomeTint::None; // fixed foliage constants, not biome-coloured
    return BiomeTint::Foliage;
  }
  if (name == "block/water_still" || name == "block/water_flow" || name == "block/water_overlay")
    return BiomeTint::Water;
  return BiomeTint::None;
}

std::uint32_t tint_for_tile(const std::string& name, const Image& tile) {
  if (!mostly_grayscale(tile))
    return 0xFFFFFF;
  switch (biome_tint_for_tile(name)) {
  case BiomeTint::Grass:
    return 0x91BD59; // default/plains grass tint
  case BiomeTint::Foliage:
    return 0x77AB2F; // default/plains foliage tint
  case BiomeTint::Water:
    return 0x3F76E4; // default/plains water tint
  default:
    break;
  }
  if (name == "block/spruce_leaves")
    return 0x619961; // vanilla's fixed spruce foliage colour
  if (name == "block/birch_leaves")
    return 0x80A755; // vanilla's fixed birch foliage colour
  return 0xFFFFFF;
}

// The first 16x16 frame of a texture. Animated strips are 16 wide and a whole
// multiple of 16 tall; anything else is not a block texture the atlas can hold.
bool first_frame(const Image& source, Image* out) {
  if (source.width != BlockAtlas::kTileSize || source.height < BlockAtlas::kTileSize ||
      source.height % BlockAtlas::kTileSize != 0)
    return false;
  out->width = BlockAtlas::kTileSize;
  out->height = BlockAtlas::kTileSize;
  out->rgba.assign(source.rgba.begin(),
                   source.rgba.begin() + static_cast<std::ptrdiff_t>(BlockAtlas::kTileSize *
                                                                     BlockAtlas::kTileSize * 4));
  return true;
}

void blit_tile(Image* atlas, int columns, int index, const Image& tile) {
  const int tile_size = BlockAtlas::kTileSize;
  const int origin_x = (index % columns) * tile_size;
  const int origin_y = (index / columns) * tile_size;
  for (int y = 0; y < tile_size; ++y) {
    const std::size_t source = static_cast<std::size_t>(y) * tile_size * 4;
    const std::size_t destination =
        (static_cast<std::size_t>(origin_y + y) * atlas->width + origin_x) * 4;
    std::copy_n(tile.rgba.begin() + static_cast<std::ptrdiff_t>(source), tile_size * 4,
                atlas->rgba.begin() + static_cast<std::ptrdiff_t>(destination));
  }
}

// True when every texel is fully opaque or fully transparent. Those textures
// (leaves, saplings, flowers, crops, torches, rails) are drawn as cutouts, so
// their mips must keep binary coverage rather than averaging into solid blobs.
// --- real 26.3 biome colours -------------------------------------------------
//
// The cache manifest holds asset textures only; the biome definitions live in
// the installed jar under data/minecraft/worldgen/biome/*.json. Read the jar
// read-only into memory and keep only the derived colours. No file is copied.

bool parse_hex_colour(const std::string& text, std::uint32_t* out) {
  std::string_view value(text);
  if (!value.empty() && value.front() == '#')
    value.remove_prefix(1);
  else if (value.size() > 2 && value[0] == '0' && (value[1] == 'x' || value[1] == 'X'))
    value.remove_prefix(2);
  if (value.size() != 6)
    return false;
  std::uint32_t colour = 0;
  for (char c : value) {
    if (!std::isxdigit(static_cast<unsigned char>(c)))
      return false;
    const int digit = c >= '0' && c <= '9'   ? c - '0'
                      : c >= 'a' && c <= 'f' ? c - 'a' + 10
                                             : c - 'A' + 10;
    colour = (colour << 4) | static_cast<std::uint32_t>(digit);
  }
  *out = colour;
  return true;
}

// ColorMapColorUtil.get: temperature * clamped downfall picks the cell of the
// 256x256 colormap texture. The plains cell of 26.3's textures reproduces the
// historical defaults 0x91BD59 (grass) and 0x77AB2F (foliage).
bool colormap_colour(const Image& map, double temperature, double downfall, std::uint32_t* out) {
  if (!map.valid() || map.width != 256 || map.height != 256)
    return false;
  double t = std::clamp(temperature, 0.0, 1.0);
  double d = std::clamp(downfall, 0.0, 1.0) * t;
  const int i = static_cast<int>((1.0 - t) * 255.0);
  const int j = static_cast<int>((1.0 - d) * 255.0);
  const std::size_t at = (static_cast<std::size_t>(j) * 256u + static_cast<std::size_t>(i)) * 4u;
  if (at + 3 >= map.rgba.size())
    return false;
  *out = (static_cast<std::uint32_t>(map.rgba[at]) << 16) |
         (static_cast<std::uint32_t>(map.rgba[at + 1]) << 8) |
         static_cast<std::uint32_t>(map.rgba[at + 2]);
  return true;
}

void load_biome_colors(const AssetCacheManifest& manifest, BlockAtlas* atlas) {
  if (atlas == nullptr || manifest.source_jar.empty())
    return;
  mc::content::InstalledJar jar;
  std::string jar_error;
  if (!jar.open(manifest.source_jar, &jar_error, {}, true))
    return;

  Image grass_map, foliage_map;
  const auto load_colormap = [&jar](const char* path, Image* out) {
    std::vector<std::uint8_t> bytes;
    std::string error;
    if (!jar.read(path, &bytes))
      return;
    Image decoded;
    if (!decode_png(bytes.data(), bytes.size(), &decoded, &error))
      return;
    if (decoded.valid() && decoded.width == 256 && decoded.height == 256)
      *out = std::move(decoded);
  };
  load_colormap("assets/minecraft/textures/colormap/grass.png", &grass_map);
  load_colormap("assets/minecraft/textures/colormap/foliage.png", &foliage_map);

  constexpr std::string_view kBiomePrefix = "data/minecraft/worldgen/biome/";
  for (const std::string& path : jar.names()) {
    if (path.size() <= kBiomePrefix.size() + 5 ||
        path.compare(0, kBiomePrefix.size(), kBiomePrefix) != 0 ||
        path.compare(path.size() - 5, 5, ".json") != 0)
      continue;
    std::vector<std::uint8_t> bytes;
    if (!jar.read(path, &bytes))
      continue;
    pj::J doc;
    try {
      doc = pj::J::parse(std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    } catch (...) {
      continue;
    }
    if (!doc.is_object())
      continue;
    BiomeColors colours;
    double temperature = 0.5, downfall = 1.0;
    if (const pj::J* value = doc.find("temperature"); value != nullptr && value->is_number())
      temperature = value->as_number();
    if (const pj::J* value = doc.find("downfall"); value != nullptr && value->is_number())
      downfall = value->as_number();
    if (grass_map.valid())
      colormap_colour(grass_map, temperature, downfall, &colours.grass);
    if (foliage_map.valid())
      colormap_colour(foliage_map, temperature, downfall, &colours.foliage);
    if (const pj::J* effects = doc.find("effects"); effects != nullptr && effects->is_object()) {
      if (const pj::J* water = effects->find("water_color"); water != nullptr && water->is_string())
        parse_hex_colour(water->as_string(), &colours.water);
      if (const pj::J* grass = effects->find("grass_color"); grass != nullptr && grass->is_string())
        parse_hex_colour(grass->as_string(), &colours.grass);
      if (const pj::J* foliage = effects->find("foliage_color");
          foliage != nullptr && foliage->is_string())
        parse_hex_colour(foliage->as_string(), &colours.foliage);
      if (const pj::J* modifier = effects->find("grass_color_modifier");
          modifier != nullptr && modifier->is_string()) {
        if (modifier->as_string() == "dark_forest")
          colours.grass_modifier = 1;
        else if (modifier->as_string() == "swamp")
          colours.grass_modifier = 2;
      }
    }
    const std::string stem =
        path.substr(kBiomePrefix.size(), path.size() - kBiomePrefix.size() - 5);
    atlas->biome_colors.emplace("minecraft:" + stem, colours);
  }
  atlas->real_biome_colors = !atlas->biome_colors.empty();
}

bool is_cutout_tile(const Image& tile) {
  for (int y = 0; y < tile.height; ++y) {
    for (int x = 0; x < tile.width; ++x) {
      const std::uint8_t alpha =
          tile.rgba[(static_cast<std::size_t>(y) * static_cast<std::size_t>(tile.width) +
                     static_cast<std::size_t>(x)) *
                        4 +
                    3];
      if (alpha != 0 && alpha != 255)
        return false;
    }
  }
  return true;
}

// One mip level down, tile by tile, with alpha-weighted colour so a transparent
// texel does not drag its neighbours toward black. Every tile stays inside its
// own cell, so no filtering crosses a tile boundary. Cutout tiles use a 50%
// coverage threshold for alpha at every level; translucent tiles average alpha
// smoothly so water, glass, ice and grass overlays keep their transparency.
Image halve(const Image& source, int columns, const std::vector<bool>& cutout) {
  const int tiles_per_row = columns;
  // The tile is as big as this level makes it (16, then 8, 4, 2, 1), not the
  // base level's 16: using the base size here walked past the source's rows on
  // every level below the first.
  const int tile_size = source.width / tiles_per_row;
  if (tile_size < 2)
    return source;
  const int tile_rows = source.height / tile_size;
  Image out;
  out.width = std::max(1, source.width / 2);
  out.height = std::max(1, source.height / 2);
  out.rgba.assign(static_cast<std::size_t>(out.width) * out.height * 4, 0);
  const int tile_out = std::max(1, tile_size / 2);
  for (int ty = 0; ty < tile_rows; ++ty) {
    for (int tx = 0; tx < tiles_per_row; ++tx) {
      const std::size_t tile_id =
          static_cast<std::size_t>(ty) * static_cast<std::size_t>(tiles_per_row) +
          static_cast<std::size_t>(tx);
      const bool binary_alpha = tile_id < cutout.size() && cutout[tile_id];
      for (int y = 0; y < tile_out; ++y) {
        for (int x = 0; x < tile_out; ++x) {
          int sum[4] = {0, 0, 0, 0};
          int weight = 0;
          for (int dy = 0; dy < 2; ++dy) {
            for (int dx = 0; dx < 2; ++dx) {
              const int sx = tx * tile_size + x * 2 + dx;
              const int sy = ty * tile_size + y * 2 + dy;
              const std::uint8_t* texel =
                  &source.rgba[(static_cast<std::size_t>(sy) * source.width + sx) * 4];
              const int alpha = texel[3];
              sum[0] += texel[0] * alpha;
              sum[1] += texel[1] * alpha;
              sum[2] += texel[2] * alpha;
              sum[3] += alpha;
              weight += alpha;
            }
          }
          std::uint8_t* texel = &out.rgba[(static_cast<std::size_t>(ty * tile_out + y) * out.width +
                                           tx * tile_out + x) *
                                          4];
          if (weight == 0) {
            texel[0] = texel[1] = texel[2] = texel[3] = 0;
          } else {
            texel[0] = static_cast<std::uint8_t>(sum[0] / weight);
            texel[1] = static_cast<std::uint8_t>(sum[1] / weight);
            texel[2] = static_cast<std::uint8_t>(sum[2] / weight);
            if (binary_alpha)
              texel[3] = sum[3] >= 4 * 128 ? 255 : 0;
            else
              texel[3] = static_cast<std::uint8_t>(sum[3] / 4);
          }
        }
      }
    }
  }
  return out;
}

} // namespace

bool build_block_atlas(const AssetCacheManifest& manifest, BlockAtlas* out, std::string* error) {
  if (!manifest.source) {
    *error = "no installed assets available";
    return false;
  }
  // Sorted by path, so the grid is identical run to run and two machines with
  // the same client version produce the same atlas.
  std::vector<const AssetCacheFile*> textures;
  for (const AssetCacheFile& entry : manifest.files) {
    if (entry.path.compare(0, std::char_traits<char>::length(kBlockPrefix), kBlockPrefix) == 0 &&
        ends_with(entry.path, ".png"))
      textures.push_back(&entry);
  }
  std::sort(textures.begin(), textures.end(),
            [](const AssetCacheFile* a, const AssetCacheFile* b) { return a->path < b->path; });

  BlockAtlas atlas;
  // The grid: 16 columns for a cache that fits the 16x16 square, 32 once it
  // needs more (a real 26.3 cache is ~1500 textures). Rows follow the count, so
  // every block texture the cache holds gets a slot.
  atlas.columns =
      textures.size() <= static_cast<std::size_t>(BlockAtlas::kColumns * BlockAtlas::kRows)
          ? BlockAtlas::kColumns
          : 32;
  atlas.rows =
      textures.size() <= static_cast<std::size_t>(BlockAtlas::kColumns * BlockAtlas::kRows)
          ? BlockAtlas::kRows
          : static_cast<int>((textures.size() + static_cast<std::size_t>(atlas.columns) - 1) /
                             static_cast<std::size_t>(atlas.columns));
  atlas.image.width = atlas.columns * BlockAtlas::kTileSize;
  atlas.image.height = atlas.rows * BlockAtlas::kTileSize;
  atlas.image.rgba.assign(static_cast<std::size_t>(atlas.image.width) * atlas.image.height * 4, 0);
  atlas.tile_index.reserve(textures.size() * 2);
  std::vector<bool> cutout;
  cutout.reserve(textures.size());

  std::string skipped;
  int count_skipped = 0;
  for (const AssetCacheFile* entry : textures) {
    if (atlas.tiles.size() >= static_cast<std::size_t>(atlas.columns * atlas.rows))
      break; // full grid: the rest of the cache's textures have no slot
    std::string bytes;
    if (!read_installed_asset(manifest, *entry, &bytes, error))
      return false;
    Image decoded;
    std::string png_error;
    if (!decode_png(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size(), &decoded,
                    &png_error)) {
      ++count_skipped;
      if (skipped.empty())
        skipped = entry->path + ": " + png_error;
      continue;
    }
    Image tile;
    if (!first_frame(decoded, &tile)) {
      ++count_skipped;
      if (skipped.empty())
        skipped = entry->path + ": " + std::to_string(decoded.width) + "x" +
                  std::to_string(decoded.height) + " is not a 16x16 block texture";
      continue;
    }
    AtlasTile slot;
    slot.path = entry->path;
    // The model-facing name (`block/stone`), which is what `index_of` is asked
    // for: the cache key is `assets/minecraft/textures/block/stone.png`, so the
    // atlas keeps the `block/` directory and drops the namespace and extension.
    // (Before 14B step 3 this stored `stone`, so every `index_of("block/...")`
    // in the scene's ground and in the mesher missed and fell back to the grid's
    // arbitrary first tiles — a latent bug the mesher's texture check found.)
    slot.name = "block/" + entry->path.substr(std::char_traits<char>::length(kBlockPrefix),
                                              entry->path.size() -
                                                  std::char_traits<char>::length(kBlockPrefix) -
                                                  std::char_traits<char>::length(".png"));
    slot.tint = tint_for_tile(slot.name, tile);
    // Only the greyscale mask textures take a runtime colour multiplier; an
    // already-coloured texture (cherry leaves, etc.) stays as its artist made
    // it, matching vanilla's tint only where the model asks for tintindex.
    slot.biome_tint = mostly_grayscale(tile) ? biome_tint_for_tile(slot.name) : BiomeTint::None;
    const int slot_index = static_cast<int>(atlas.tiles.size());
    atlas.tile_index.emplace(slot.name, slot_index);
    cutout.push_back(is_cutout_tile(tile));
    blit_tile(&atlas.image, atlas.columns, slot_index, tile);
    atlas.tiles.push_back(std::move(slot));
  }

  if (atlas.tiles.empty()) {
    *error = manifest.source_jar + ": no 16x16 block textures" +
             (skipped.empty() ? "" : " (first skip: " + skipped + ")");
    return false;
  }
  // Four levels beyond the base: 8, 4, 2 and 1 texels per tile — enough for a
  // ground plane that recedes to the horizon.
  Image current = atlas.image;
  for (int level = 0; level < 4; ++level) {
    current = halve(current, atlas.columns, cutout);
    atlas.mips.push_back(current);
  }
  // Biome colours for per-face tint. Real installations load all 26.3 biome
  // definitions + the grass/foliage colormaps; synthetic caches keep the
  // plains/default fallbacks above.
  load_biome_colors(manifest, &atlas);

  *out = std::move(atlas);
  return true;
}

} // namespace mc::client
