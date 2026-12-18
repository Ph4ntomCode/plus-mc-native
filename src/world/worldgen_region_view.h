// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "world/chunk.h"

#include <cstddef>
#include <cstdint>

namespace mc::world {

// A small view over the 3x3 chunk region a feature stage is currently writing
// to. It owns the thread-local column-height cache that used to live inside
// worldgen_feature.cpp, so the feature file only asks questions of the view.
//
// `mode` selects the heightmap predicate:
//   0 = WORLD_SURFACE (not air)
//   1 = OCEAN_FLOOR (blocksMotion)
//   2 = MOTION_BLOCKING_NO_LEAVES
class WgRegionView {
public:
  void install(const Chunk* const* region);
  void reset();
  const Chunk* const* region() const {
    return region_;
  }

  int slot_for_world(int wx, int wz) const;
  const Chunk* chunk_at(int wx, int wz) const;

  // First free cell above the highest matching cell in the column. When no
  // region is installed this scans the supplied fallback chunk directly.
  int height(int mode, int wx, int wz, const Chunk& fallback) const;

  void invalidate(int wx, int wz);

  // Scan one column without touching the cache. Useful for callers that already
  // know they are outside the active region.
  static int scan_column(const Chunk& source, int lx, int lz, int mode);

private:
  const Chunk* const* region_ = nullptr;

  struct Cache {
    int32_t value[3][9][256];
    uint8_t valid[3][9][256];
  };
  mutable Cache cache_{};
};

// The view is thread-local: each generation worker owns its own region and
// cache, matching the old thread-local globals.
WgRegionView& wg_region_view();

} // namespace mc::world