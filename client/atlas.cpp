// SPDX-License-Identifier: GPL-3.0-or-later

#include "atlas.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "asset_cache.h"

namespace mc::client {
namespace {

namespace fs = std::filesystem;

constexpr const char* kBlockPrefix = "assets/minecraft/textures/block/";

bool ends_with(const std::string& text, const char* suffix) {
  const std::size_t length = std::char_traits<char>::length(suffix);
  return text.size() >= length && text.compare(text.size() - length, length, suffix) == 0;
}

bool read_bytes(const fs::path& path, std::string* out) {
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return false;
  out->assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  return true;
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
                   source.rgba.begin() + static_cast<std::ptrdiff_t>(
                       BlockAtlas::kTileSize * BlockAtlas::kTileSize * 4));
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

// One mip level down, tile by tile, with alpha-weighted colour so a transparent
// texel does not drag its neighbours toward black. Every tile stays inside its
// own 16-texel cell, so no filtering crosses a tile boundary.
Image halve(const Image& source, int columns) {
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
          std::uint8_t* texel =
              &out.rgba[(static_cast<std::size_t>(ty * tile_out + y) * out.width +
                         tx * tile_out + x) * 4];
          if (weight == 0) {
            texel[0] = texel[1] = texel[2] = texel[3] = 0;
          } else {
            texel[0] = static_cast<std::uint8_t>(sum[0] / weight);
            texel[1] = static_cast<std::uint8_t>(sum[1] / weight);
            texel[2] = static_cast<std::uint8_t>(sum[2] / weight);
            texel[3] = static_cast<std::uint8_t>(sum[3] / 4);
          }
        }
      }
    }
  }
  return out;
}

} // namespace

bool build_block_atlas(const std::string& cache_dir, BlockAtlas* out, std::string* error) {
  if (cache_dir.empty()) {
    *error = "no asset cache to build the block atlas from";
    return false;
  }
  AssetCacheManifest manifest;
  if (!read_asset_cache(cache_dir, &manifest, error))
    return false;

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
  atlas.columns = textures.size() <= static_cast<std::size_t>(BlockAtlas::kColumns * BlockAtlas::kRows)
                      ? BlockAtlas::kColumns
                      : 32;
  atlas.rows = textures.size() <= static_cast<std::size_t>(BlockAtlas::kColumns * BlockAtlas::kRows)
                   ? BlockAtlas::kRows
                   : static_cast<int>((textures.size() + static_cast<std::size_t>(atlas.columns) - 1) /
                                      static_cast<std::size_t>(atlas.columns));
  atlas.image.width = atlas.columns * BlockAtlas::kTileSize;
  atlas.image.height = atlas.rows * BlockAtlas::kTileSize;
  atlas.image.rgba.assign(
      static_cast<std::size_t>(atlas.image.width) * atlas.image.height * 4, 0);

  std::string skipped;
  int count_skipped = 0;
  for (const AssetCacheFile* entry : textures) {
    if (atlas.tiles.size() >=
        static_cast<std::size_t>(atlas.columns * atlas.rows))
      break; // full grid: the rest of the cache's textures have no slot
    if (!verify_asset_cache_file(cache_dir, *entry, error))
      return false;
    std::string bytes;
    if (!read_bytes(fs::path(cache_dir) / entry->path, &bytes)) {
      *error = "cannot read " + (fs::path(cache_dir) / entry->path).string();
      return false;
    }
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
    slot.name = "block/" + entry->path.substr(
                               std::char_traits<char>::length(kBlockPrefix),
                               entry->path.size() -
                                   std::char_traits<char>::length(kBlockPrefix) -
                                   std::char_traits<char>::length(".png"));
    blit_tile(&atlas.image, atlas.columns, static_cast<int>(atlas.tiles.size()), tile);
    atlas.tiles.push_back(std::move(slot));
  }

  if (atlas.tiles.empty()) {
    *error = cache_dir + ": no 16x16 block textures in the cache" +
             (skipped.empty() ? "" : " (first skip: " + skipped + ")");
    return false;
  }
  // Four levels beyond the base: 8, 4, 2 and 1 texels per tile — enough for a
  // ground plane that recedes to the horizon.
  Image current = atlas.image;
  for (int level = 0; level < 4; ++level) {
    current = halve(current, atlas.columns);
    atlas.mips.push_back(current);
  }

  *out = std::move(atlas);
  return true;
}

} // namespace mc::client
