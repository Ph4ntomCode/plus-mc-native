// SPDX-License-Identifier: GPL-3.0-or-later
#include "world/memory_world.h"

#include <algorithm>
#include <memory>
#include <vector>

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
  const int64_t k = this->key(cx, cz);
  auto it = chunks_.find(k);
  if (it == chunks_.end()) {
    evict_if_needed_locked();
    auto [ins, _] = chunks_.emplace(k, make_air_chunk(cx, cz, min_section_y_, section_count_));
    ins->second.set_block_state(x, y, z, key);
    lru_tick_[k] = ++lru_clock_;
    return true;
  }
  // A real block change removes any container that lived there (vanilla drops
  // the block entity with the block); re-typing the same block keeps it.
  const BlockStateKey previous = it->second.block_state_at(x, y, z);
  if (previous.name != key.name) {
    const BlockPosKey bep{cx * 16 + x, y, cz * 16 + z};
    auto cit = containers_.find(bep);
    if (cit != containers_.end())
      unregister_container_locked(*cit->second);
  }
  lru_tick_[k] = ++lru_clock_;
  return it->second.set_block_state(x, y, z, key);
}

void MemoryWorld::register_container_locked(const std::shared_ptr<BlockContainer>& c) {
  for (const BlockPosKey& p : c->parts)
    containers_[p] = c;
}

void MemoryWorld::unregister_container_locked(const BlockContainer& c) {
  for (const BlockPosKey& p : c.parts) {
    auto it = containers_.find(p);
    if (it != containers_.end() && it->second.get() == &c)
      containers_.erase(it);
  }
}

namespace {
// The item list a position's persisted block entity holds (empty when there is
// none). Callers hold the world lock.
std::vector<ItemStack> be_items(const std::unordered_map<int64_t, Chunk>& chunks, int64_t key,
                                int x, int y, int z, int size) {
  std::vector<ItemStack> items(static_cast<size_t>(size));
  auto cit = chunks.find(key);
  if (cit == chunks.end())
    return items;
  for (const nbt::Value& be : cit->second.block_entities) {
    // x/z are absolute here (the caller passes world coordinates); a legacy
    // chunk-local record is accepted too. `y` is absolute.
    if (block_entity_matches(be, x, y, z))
      return read_block_entity_items(be, size);
  }
  return items;
}

// The positions the container at (x, y, z) must cover for `state`.
std::vector<BlockPosKey> container_parts(const std::unordered_map<int64_t, Chunk>& chunks, int x,
                                         int y, int z, const BlockStateKey& state) {
  const BlockPosKey pos{x, y, z};
  std::vector<BlockPosKey> parts{pos};
  if (!is_double_block(state.name) || chest_type_is(state.properties, "single"))
    return parts;
  const auto partner = chest_partner_pos(pos, state.properties);
  if (!partner)
    return parts;
  const int pcx = floor_div16(partner->x);
  const int pcz = floor_div16(partner->z);
  const int64_t pkey =
      (static_cast<int64_t>(static_cast<uint32_t>(pcx)) << 32) | static_cast<uint32_t>(pcz);
  auto cit = chunks.find(pkey);
  if (cit == chunks.end())
    return parts;
  const BlockStateKey other =
      cit->second.block_state_at(partner->x - pcx * 16, partner->y, partner->z - pcz * 16);
  if (other.name != state.name)
    return parts;
  const std::string my_type = chest_type_is(state.properties, "left") ? "left" : "right";
  const std::string want = my_type == "left" ? "right" : "left";
  if (!chest_type_is(other.properties, want))
    return parts;
  const std::string facing = chest_facing(state.properties);
  if (facing.empty() || chest_facing(other.properties) != facing)
    return parts;
  if (my_type == "right")
    parts = {pos, *partner};
  else
    parts = {*partner, pos};
  return parts;
}
} // namespace

std::shared_ptr<BlockContainer> MemoryWorld::container_at(int x, int y, int z,
                                                          const BlockStateKey& state) {
  auto spec = container_spec_for_block(state.name);
  if (!spec)
    return nullptr;
  std::lock_guard<std::mutex> lock(mu_);
  const BlockPosKey pos{x, y, z};
  const std::vector<BlockPosKey> parts = container_parts(chunks_, x, y, z, state);
  auto it = containers_.find(pos);
  if (it != containers_.end() && it->second->parts == parts)
    return it->second;
  std::shared_ptr<BlockContainer> existing = it != containers_.end() ? it->second : nullptr;
  auto container = std::make_shared<BlockContainer>(std::string(state.name), *spec, parts);
  for (size_t i = 0; i < parts.size(); ++i) {
    std::vector<ItemStack> items;
    const int idx = existing ? existing->part_index(parts[i]) : -1;
    if (idx >= 0) {
      items = existing->part_items(idx);
    } else {
      auto lit = containers_.find(parts[i]);
      if (lit != containers_.end() && lit->second->total_slots() == spec->slots) {
        items = lit->second->inventory.slots();
      } else {
        items = be_items(chunks_, key(floor_div16(parts[i].x), floor_div16(parts[i].z)), parts[i].x,
                         parts[i].y, parts[i].z, spec->slots);
      }
    }
    const int base = static_cast<int>(i) * spec->slots;
    for (int s = 0; s < spec->slots && s < static_cast<int>(items.size()); ++s)
      container->inventory.set(base + s, items[s]);
  }
  if (existing)
    unregister_container_locked(*existing);
  for (const BlockPosKey& p : parts) {
    auto lit = containers_.find(p);
    if (lit != containers_.end() && lit->second != container)
      unregister_container_locked(*lit->second);
  }
  register_container_locked(container);
  return container;
}

std::vector<std::shared_ptr<BlockContainer>> MemoryWorld::live_containers() const {
  std::vector<std::shared_ptr<BlockContainer>> out;
  std::lock_guard<std::mutex> lock(mu_);
  out.reserve(containers_.size());
  for (const auto& entry : containers_) {
    const std::shared_ptr<BlockContainer>& c = entry.second;
    if (std::find(out.begin(), out.end(), c) == out.end())
      out.push_back(c);
  }
  return out;
}

std::vector<ItemStack> MemoryWorld::detach_container_part(int x, int y, int z,
                                                          const BlockStateKey& state) {
  std::lock_guard<std::mutex> lock(mu_);
  const BlockPosKey pos{x, y, z};
  auto it = containers_.find(pos);
  if (it == containers_.end()) {
    auto spec = container_spec_for_block(state.name);
    if (!spec)
      return {};
    return be_items(chunks_, key(floor_div16(x), floor_div16(z)), x, y, z, spec->slots);
  }
  auto container = it->second;
  const int idx = container->part_index(pos);
  if (idx < 0)
    return {};
  std::vector<ItemStack> dropped = container->part_items(idx);
  unregister_container_locked(*container);
  if (container->is_double()) {
    const BlockPosKey survivor = container->parts[1 - idx];
    auto single = std::make_shared<BlockContainer>(container->block, container->spec,
                                                   std::vector<BlockPosKey>{survivor});
    const std::vector<ItemStack> kept = container->part_items(1 - idx);
    for (int i = 0; i < single->spec.slots && i < static_cast<int>(kept.size()); ++i)
      single->inventory.set(i, kept[i]);
    register_container_locked(single);
  }
  return dropped;
}

} // namespace mc::world
