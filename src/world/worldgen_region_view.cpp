// SPDX-License-Identifier: GPL-3.0-or-later
#include "world/worldgen_region_view.h"

#include "world/chunk.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace mc::world {

namespace {

int floor_div16(int value) {
  const int quotient = value / 16;
  return value % 16 < 0 ? quotient - 1 : quotient;
}

int floor_mod16(int value) {
  const int remainder = value % 16;
  return remainder < 0 ? remainder + 16 : remainder;
}

int chunk_min_y(const Chunk& chunk) {
  return chunk.min_section_y * 16;
}

bool column_predicate(const BlockStateKey& state, int mode) {
  const std::string_view name = state.name;
  if (mode == 0)
    return !(name == "minecraft:air" || name == "minecraft:cave_air" ||
             name == "minecraft:void_air");
  if (!block_blocks_motion(name))
    return false;
  if (mode == 1)
    return true;
  return !(name.size() > 7 && name.substr(name.size() - 7) == "_leaves");
}

} // namespace

void WgRegionView::install(const Chunk* const* region) {
  region_ = region;
  reset();
}

void WgRegionView::reset() {
  std::memset(cache_.valid, 0, sizeof(cache_.valid));
}

int WgRegionView::slot_for_world(int wx, int wz) const {
  if (region_ == nullptr)
    return -1;
  const int centre_x = region_[4]->x;
  const int centre_z = region_[4]->z;
  const int dx = floor_div16(wx) - centre_x + 1;
  const int dz = floor_div16(wz) - centre_z + 1;
  if (dx < 0 || dx > 2 || dz < 0 || dz > 2)
    return -1;
  return dz * 3 + dx;
}

const Chunk* WgRegionView::chunk_at(int wx, int wz) const {
  const int slot = slot_for_world(wx, wz);
  return slot >= 0 ? region_[slot] : nullptr;
}

int WgRegionView::scan_column(const Chunk& source, int lx, int lz, int mode) {
  const int min_y = chunk_min_y(source);
  for (int si = static_cast<int>(source.sections.size()) - 1; si >= 0; --si) {
    const Section& section = source.sections[static_cast<size_t>(si)];
    if (!section.has_blocks || section.block_palette.empty() || section.block_cells.empty())
      continue;
    const int size = static_cast<int>(section.block_cells.size());
    const int base_y = (source.min_section_y + si) * 16;
    if (section.block_cells.uniform()) {
      const int pi = section.block_cells.uniform_value();
      if (pi < 0 || static_cast<size_t>(pi) >= section.block_palette.size() ||
          !column_predicate(section.block_palette[static_cast<size_t>(pi)], mode))
        continue;
      for (int ly = 15; ly >= 0; --ly) {
        const int cell = ((ly * 16) + lz) * 16 + lx;
        if (cell < size && section.block_cells[static_cast<size_t>(cell)] == pi)
          return base_y + ly + 1;
      }
      continue;
    }
    std::array<int8_t, 128> flags;
    flags.fill(-1);
    for (int ly = 15; ly >= 0; --ly) {
      const int cell = ((ly * 16) + lz) * 16 + lx;
      if (cell >= size)
        continue;
      const int pi = section.block_cells[static_cast<size_t>(cell)];
      if (pi < 0 || static_cast<size_t>(pi) >= section.block_palette.size())
        continue;
      bool hit;
      if (pi < static_cast<int>(flags.size())) {
        int8_t& flag = flags[static_cast<size_t>(pi)];
        if (flag < 0)
          flag = column_predicate(section.block_palette[static_cast<size_t>(pi)], mode) ? 1 : 0;
        hit = flag != 0;
      } else {
        hit = column_predicate(section.block_palette[static_cast<size_t>(pi)], mode);
      }
      if (hit)
        return base_y + ly + 1;
    }
  }
  return min_y;
}

int WgRegionView::height(int mode, int wx, int wz, const Chunk& fallback) const {
  const int slot = slot_for_world(wx, wz);
  const Chunk* source = nullptr;
  int lx = 0, lz = 0;
  if (slot >= 0) {
    source = region_[slot];
    lx = floor_mod16(wx);
    lz = floor_mod16(wz);
  } else {
    source = &fallback;
    lx = wx - fallback.x * 16;
    lz = wz - fallback.z * 16;
    if (lx < 0 || lx >= 16 || lz < 0 || lz >= 16)
      return chunk_min_y(fallback);
  }
  if (source == nullptr)
    return chunk_min_y(fallback);

  if (slot >= 0) {
    const int col = (lz << 4) | lx;
    int32_t& cached = cache_.value[mode][slot][col];
    if (cache_.valid[mode][slot][col])
      return cached;
    cached = scan_column(*source, lx, lz, mode);
    cache_.valid[mode][slot][col] = 1;
    return cached;
  }
  return scan_column(*source, lx, lz, mode);
}

void WgRegionView::invalidate(int wx, int wz) {
  const int slot = slot_for_world(wx, wz);
  if (slot < 0)
    return;
  const int col = (floor_mod16(wz) << 4) | floor_mod16(wx);
  for (int mode = 0; mode < 3; ++mode)
    cache_.valid[mode][slot][col] = 0;
}

WgRegionView& wg_region_view() {
  thread_local WgRegionView view;
  return view;
}

} // namespace mc::world