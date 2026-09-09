// SPDX-License-Identifier: GPL-3.0-or-later
#include "world/memory_world.h"

#include "world/chunk.h"
#include "world/block_states.h"

namespace mc::world {

namespace {

// Generates an all-air Chunk object with the correct section layout for the
// vanilla overworld (min_y=-64, 24 sections).  Biome defaults to plains (id 0)
// and block state defaults to air (id 0).
Chunk make_air_chunk(int cx, int cz, int min_section_y, int section_count) {
  Chunk chunk;
  chunk.x = cx;
  chunk.z = cz;
  chunk.min_section_y = min_section_y;
  chunk.sections.resize(section_count);
  for (int i = 0; i < section_count; ++i) {
    auto& sec = chunk.sections[i];
    sec.y = min_section_y + i;
    sec.has_blocks = true;
    sec.block_palette = {{"minecraft:air", ""}};
    sec.block_cells.assign(4096, 0);
    sec.has_biomes = true;
    sec.biome_palette = {"minecraft:plains"};
    sec.biome_cells.assign(64, 0);
  }
  // Zero-heightmaps (all air columns).
  chunk.heightmaps.emplace_back(HeightmapType::MotionBlockingNoLeaves,
                                std::vector<int64_t>(37, 0));
  chunk.heightmaps.emplace_back(HeightmapType::MotionBlocking,
                                std::vector<int64_t>(37, 0));
  chunk.heightmaps.emplace_back(HeightmapType::WorldSurface,
                                std::vector<int64_t>(37, 0));
  return chunk;
}

}  // namespace

std::optional<Chunk> MemoryWorld::load_chunk(int cx, int cz) const {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = chunks_.find(key(cx, cz));
  if (it != chunks_.end())
    return it->second;
  return make_air_chunk(cx, cz, min_section_y_, section_count_);
}

std::optional<std::reference_wrapper<Chunk>> MemoryWorld::modify_chunk(int cx,
                                                                      int cz) {
  std::lock_guard<std::mutex> lock(mu_);
  auto k = key(cx, cz);
  auto it = chunks_.find(k);
  if (it == chunks_.end()) {
    auto [ins, _] = chunks_.emplace(
        k, make_air_chunk(cx, cz, min_section_y_, section_count_));
    return ins->second;
  }
  return it->second;
}

}  // namespace mc::world
