// SPDX-License-Identifier: GPL-3.0-or-later
//
// The block texture atlas (Phase 14B, `docs/PHASE14.md` §4 step 2).
//
// Built from the prepared asset cache — never from the client jar, which only
// preparation reads — this is the game's own 16x16 block textures packed into
// one 16x16 grid of tiles (256x256 texels) with a mip chain. Every tile is the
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
// layout is what makes it avoidable.

#pragma once

#include <string>
#include <vector>

#include "png.h"

namespace mc::client {

struct AtlasTile {
  // Cache-relative, e.g. "assets/minecraft/textures/block/stone.png".
  std::string path;
  // "block/stone", the name the models use.
  std::string name;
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

  bool valid() const {
    return image.valid() && !tiles.empty();
  }
  // Tile index for "block/stone"; -1 when the cache does not have it. Inline
  // because the mesher asks it for every block name it resolves and a test can
  // build a small atlas without linking the cache reader.
  int index_of(const std::string& name) const {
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
bool build_block_atlas(const std::string& cache_dir, BlockAtlas* out, std::string* error);

} // namespace mc::client
