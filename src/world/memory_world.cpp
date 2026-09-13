// SPDX-License-Identifier: GPL-3.0-or-later
#include "world/memory_world.h"

#include "world/block_states.h"
#include "world/chunk.h"
#include "world/item.h"

namespace mc::world {

namespace {

int floor_div16(int v) {
  return v >= 0 ? v / 16 : (v - 15) / 16;
}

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
    // Must match the void_chunk wire body (the_void id 58 in the advertised
    // biome registry), so clients see the same biome for MemoryWorld and
    // void_chunk fallbacks. Flat generation always advertises plain biomes;
    // this is the void column, not a plains column.
    sec.biome_palette = {"minecraft:the_void"};
    sec.biome_cells.assign(64, 0);
  }
  // Zero-heightmaps (all air columns).
  chunk.heightmaps.emplace_back(HeightmapType::MotionBlockingNoLeaves, std::vector<int64_t>(37, 0));
  chunk.heightmaps.emplace_back(HeightmapType::MotionBlocking, std::vector<int64_t>(37, 0));
  chunk.heightmaps.emplace_back(HeightmapType::WorldSurface, std::vector<int64_t>(37, 0));
  return chunk;
}

} // namespace

std::optional<Chunk> MemoryWorld::load_chunk(int cx, int cz) const {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = chunks_.find(key(cx, cz));
  if (it != chunks_.end()) {
    lru_tick_[key(cx, cz)] = ++lru_clock_;
    return it->second;
  }
  return make_air_chunk(cx, cz, min_section_y_, section_count_);
}

std::optional<std::reference_wrapper<Chunk>> MemoryWorld::modify_chunk(int cx, int cz) {
  std::lock_guard<std::mutex> lock(mu_);
  auto k = key(cx, cz);
  auto it = chunks_.find(k);
  if (it == chunks_.end()) {
    evict_if_needed_locked();
    auto [ins, _] = chunks_.emplace(k, make_air_chunk(cx, cz, min_section_y_, section_count_));
    lru_tick_[k] = ++lru_clock_;
    return ins->second;
  }
  lru_tick_[k] = ++lru_clock_;
  return it->second;
}

BlockStateKey MemoryWorld::get_block_state(int cx, int cz, int x, int y, int z) const {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = chunks_.find(key(cx, cz));
  if (it == chunks_.end())
    return BlockStateKey{"minecraft:air", ""}; // generated-but-unmodified = air
  lru_tick_[key(cx, cz)] = ++lru_clock_;
  return it->second.block_state_at(x, y, z);
}

bool MemoryWorld::set_block_state(int cx, int cz, int x, int y, int z, const BlockStateKey& key) {
  std::lock_guard<std::mutex> lock(mu_);
  // A block change removes any container that lived there (vanilla drops the
  // block entity with the block).
  containers_.erase(BlockPosKey{cx * 16 + x, y, cz * 16 + z});
  const int64_t k = this->key(cx, cz);
  auto it = chunks_.find(k);
  if (it == chunks_.end()) {
    evict_if_needed_locked();
    auto [ins, _] = chunks_.emplace(k, make_air_chunk(cx, cz, min_section_y_, section_count_));
    ins->second.set_block_state(x, y, z, key);
    lru_tick_[k] = ++lru_clock_;
    return true;
  }
  lru_tick_[k] = ++lru_clock_;
  return it->second.set_block_state(x, y, z, key);
}

std::shared_ptr<BlockContainer> MemoryWorld::container_at(int x, int y, int z,
                                                          std::string_view block) {
  auto spec = container_spec_for_block(block);
  if (!spec)
    return nullptr;
  std::lock_guard<std::mutex> lock(mu_);
  const BlockPosKey pos{x, y, z};
  auto it = containers_.find(pos);
  if (it != containers_.end())
    return it->second;
  std::vector<ItemStack> items(static_cast<size_t>(spec->slots));
  const int cx = floor_div16(x);
  const int cz = floor_div16(z);
  auto cit = chunks_.find(key(cx, cz));
  if (cit != chunks_.end()) {
    const int lx = x - cx * 16;
    const int lz = z - cz * 16;
    for (const nbt::Value& be : cit->second.block_entities) {
      if (block_entity_at_pos(be, lx, y, lz)) {
        items = read_block_entity_items(be, spec->slots);
        break;
      }
    }
  }
  auto container = std::make_shared<BlockContainer>(std::string(block), *spec, pos);
  for (size_t i = 0; i < items.size(); ++i)
    container->inventory.set(static_cast<int>(i), items[i]);
  containers_.emplace(pos, container);
  return container;
}

} // namespace mc::world
