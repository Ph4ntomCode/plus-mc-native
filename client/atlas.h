// SPDX-License-Identifier: GPL-3.0-or-later
//
// The block texture atlas (Phase 14B, `docs/PHASE14.md` §4 step 2).
//
// Built from the prepared asset cache (the installed game read-only; block
// textures come from the verified cache manifest, and the biome colour table
// is decoded in memory from the installed jar's worldgen JSON), this is the
// game's own 16x16 block textures packed into a grid of tiles with a mip
// chain. Every tile is the
// texture's pixels, unscaled and unfiltered: nearest sampling at 1:1 reproduces
// the file exactly, which is what "vanilla-equivalence" means for a texture.
//
// Animated block textures (`water_still.png` and friends) are 16xN strips of
// 16x16 frames; the atlas takes the first frame, as a static view of the block
// would. Anything that is not a 16-wide, 16-multiple-tall image is skipped and
// reported instead of guessed at.
//
// The mip levels are built **per tile**, so a filtered texel never averages
// across a tile boundary; that is the usual atlas-bleeding bug, and the grid
// layout is what makes it avoidable. Cutout tiles (every texel is fully opaque
// or fully transparent, e.g. leaves and plants) use coverage-preserving alpha
// at every lower level, so holes stay holes instead of becoming solid blobs.
// Translucent tiles (water, glass, ice, grass overlay) keep smooth average
// alpha instead.

#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "png.h"

namespace mc::client {

// How a tile takes its colour from the block's biome (real 26.3 biome data:
// `effects.water_color`, `effects.grass_color` / grass colormap, and
// `effects.foliage_color` / foliage colormap).
enum class BiomeTint : std::uint8_t { None = 0, Grass = 1, Foliage = 2, Water = 3 };

struct BiomeColors {
  std::uint32_t water = 0x3F76E4;   // vanilla default / plains water colour
  std::uint32_t grass = 0x91BD59;   // vanilla default / plains grass colour
  std::uint32_t foliage = 0x77AB2F; // vanilla default / plains foliage colour
  // `BiomeSpecialEffects.GrassColorModifier`: 0 none, 1 dark_forest, 2 swamp.
  std::uint8_t grass_modifier = 0;
};

struct AtlasTile {
  // Cache-relative, e.g. "assets/minecraft/textures/block/stone.png".
  std::string path;
  // "block/stone", the name the models use.
  std::string name;
  // RGB multiplier the rasteriser applies on top of the raw tile. White for
  // normal textures; grass, foliage and water carry their vanilla tint when
  // the installed texture is the usual greyscale mask. For biome-tinted tiles
  // this stays the plains/default tint and `biome_tint` selects the per-biome
  // colour when the chunk knows its biome.
  std::uint32_t tint = 0xFFFFFF;
  BiomeTint biome_tint = BiomeTint::None;
};

struct BlockAtlas {
  static constexpr int kTileSize = 16;
  // The grid a small cache gets: 16x16 = 256 tiles, one 256x256 image. A real
  // 26.3 cache holds ~1500 block textures, so a fixed 16x16 grid would leave
  // `stone`, `dirt` and most of the world without a tile (the mesher's
  // missing-texture report found exactly that). The grid therefore grows: 32
  // columns once the cache needs more than 256, with as many rows as it takes.
  static constexpr int kColumns = 16;
  static constexpr int kRows = 16;

  int columns = kColumns;        // grid the atlas was built with
  int rows = kRows;
  Image image;                   // columns*kTileSize by rows*kTileSize, RGBA
  std::vector<Image> mips;       // level 1..N, each half the level above
  std::vector<AtlasTile> tiles;  // in placement order, row-major
  // Name -> tile index, filled by build_block_atlas so model-driven meshing
  // (thousands of face texture lookups) does not scan the whole tile list.
  // Left empty for hand-built test atlases, which use the linear fallback.
  std::unordered_map<std::string, int> tile_index;
  // Canonical biome name -> real 26.3 colours loaded from the installed
  // `data/minecraft/worldgen/biome/*.json` (and colormap textures). Empty for
  // hand-built/synthetic atlases, whose tints fall back to the plains values.
  std::unordered_map<std::string, BiomeColors> biome_colors;
  bool real_biome_colors = false;

  const BiomeColors& biome_for(const std::string& biome) const {
    static const BiomeColors kDefault;
    if (!biome.empty()) {
      auto found = biome_colors.find(biome);
      if (found != biome_colors.end())
        return found->second;
      if (biome.find(':') == std::string::npos) {
        found = biome_colors.find("minecraft:" + biome);
        if (found != biome_colors.end())
          return found->second;
      }
    }
    const auto plains = biome_colors.find("minecraft:plains");
    return plains != biome_colors.end() ? plains->second : kDefault;
  }

  // The tint for one tile in one biome cell. Tiles without a biome tint keep
  // their own static tint; biome-tinted tiles use the real biome colour.
  std::uint32_t tint_for(const AtlasTile& tile, const std::string& biome, int block_x,
                         int block_z) const {
    if (tile.biome_tint == BiomeTint::None)
      return tile.tint;
    const BiomeColors& colours = biome_for(biome);
    switch (tile.biome_tint) {
    case BiomeTint::Water:
      return colours.water & 0xFFFFFFu;
    case BiomeTint::Foliage:
      return colours.foliage & 0xFFFFFFu;
    case BiomeTint::Grass: {
      std::uint32_t grass = colours.grass & 0xFFFFFFu;
      if (colours.grass_modifier == 1) {
        // BiomeSpecialEffects.GrassColorModifier.DARK_FOREST:
        // ARGB.opaque(((colour & 0xFEFEFE) + 0x28340A) >> 1).
        grass = (((grass & 0xFEFEFEu) + 0x28340Au) >> 1) & 0xFFFFFFu;
      } else if (colours.grass_modifier == 2) {
        // SWAMP blends two fixed colours from a biome-info noise field; use a
        // stable position hash for the same 0x4C763C / 0x6A7039 pair instead
        // of building the whole worldgen noise just for a grass tint.
        std::uint32_t h = static_cast<std::uint32_t>(block_x) * 374761393u +
                          static_cast<std::uint32_t>(block_z) * 668265263u;
        h = (h ^ (h >> 13)) * 1274126177u;
        grass = ((h ^ (h >> 16)) & 0xFFu) < 32u ? 0x4C763Cu : 0x6A7039u;
      }
      return grass;
    }
    default:
      return tile.tint;
    }
  }

  bool valid() const {
    return image.valid() && !tiles.empty();
  }
  // Tile index for "block/stone"; -1 when the cache does not have it. Inline
  // because the mesher asks it for every block name it resolves and a test can
  // build a small atlas without linking the cache reader.
  int index_of(const std::string& name) const {
    if (!tile_index.empty()) {
      const auto found = tile_index.find(name);
      return found == tile_index.end() ? -1 : found->second;
    }
    for (std::size_t i = 0; i < tiles.size(); ++i) {
      if (tiles[i].name == name)
        return static_cast<int>(i);
    }
    return -1;
  }
};

// Reads the block textures out of the prepared cache, hash-checking each file
// against its manifest entry before decoding it. `error` names the file when the
// cache is missing, edited or holds no usable block texture.
struct AssetCacheManifest;
bool build_block_atlas(const AssetCacheManifest& manifest, BlockAtlas* out, std::string* error);

} // namespace mc::client
