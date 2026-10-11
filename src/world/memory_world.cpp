// SPDX-License-Identifier: GPL-3.0-or-later
#include "world/memory_world.h"

#include <algorithm>
#include <memory>
#include <unordered_set>
#include <vector>

#include "world/block_states.h"
#include "world/chunk.h"
#include "world/generated_chunk.h"
#include "world/item.h"
#include "world/world_light.h"
#include "world/worldgen_chunk.h"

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
  const int64_t k = key(cx, cz);
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = chunks_.find(k);
    if (it != chunks_.end()) {
      lru_tick_[k] = ++lru_clock_;
      // The copy escapes (the wire encoder, the light ring) and carries
      // heightmaps current with its blocks — `Chunk::snapshot` is that boundary
      // everywhere.
      return it->second.snapshot();
    }
  }
  if (generator_ == nullptr)
    return make_air_chunk(cx, cz, min_section_y_, section_count_);
  // A generated column nobody has needed yet: built as a value (outside the
  // lock, unlike the map hit above) and not stored — a load is a read, and the
  // first write to the position, or the send path's relight taking a live
  // reference, is what stores it (see the header note on load_chunk).
  return generate_chunk(cx, cz);
}

std::optional<std::reference_wrapper<Chunk>> MemoryWorld::modify_chunk(int cx, int cz) {
  if (Chunk* stored = stored_chunk(cx, cz))
    return *stored;
  Chunk fresh = fresh_chunk(cx, cz);
  std::lock_guard<std::mutex> lock(mu_);
  // The reference is *live*: a marked column answers through the query helpers
  // (chunk.h), which is the one place it comes current.
  return *store_or_find_locked(key(cx, cz), std::move(fresh));
}

Chunk* MemoryWorld::stored_chunk(int cx, int cz) {
  const int64_t k = key(cx, cz);
  std::lock_guard<std::mutex> lock(mu_);
  auto it = chunks_.find(k);
  if (it == chunks_.end())
    return nullptr;
  // The newest tick, which is also what makes the returned pointer safe to use
  // after a caller re-takes the lock for its write: eviction takes the
  // LRU-oldest entry, and this one was just moved to the front.
  lru_tick_[k] = ++lru_clock_;
  return &it->second;
}

Chunk* MemoryWorld::store_or_find_locked(int64_t k, Chunk&& fresh) {
  auto it = chunks_.find(k);
  if (it != chunks_.end()) {
    lru_tick_[k] = ++lru_clock_;
    return &it->second;
  }
  evict_if_needed_locked();
  auto [ins, _] = chunks_.emplace(k, std::move(fresh));
  lru_tick_[k] = ++lru_clock_;
  return &ins->second;
}

Chunk MemoryWorld::generate_chunk(int cx, int cz) const {
  Chunk chunk;
  fill_generated_chunk(*generator_, cx, cz, chunk);
  return chunk;
}

Chunk MemoryWorld::fresh_chunk(int cx, int cz) const {
  if (generator_ != nullptr)
    return generate_chunk(cx, cz);
  return make_air_chunk(cx, cz, min_section_y_, section_count_);
}

BlockStateKey MemoryWorld::get_block_state(int cx, int cz, int x, int y, int z) const {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = chunks_.find(key(cx, cz));
  if (it == chunks_.end())
    return BlockStateKey{"minecraft:air", ""}; // generated-but-unmodified = air
  lru_tick_[key(cx, cz)] = ++lru_clock_;
  return it->second.block_state_at(x, y, z);
}

// The same read as `get_block_state` with the value left in the palette: the
// cell is found the same way (`Chunk::cell_index_at`, the cheap half of
// `block_state_at`) and the palette entry's kinds are answered in place, so
// nothing is copied and nothing beyond the entry's own strings is touched.
// The two answers cannot drift: this is the read's state with `light_kinds`
// applied to it, and every branch that answers air below answers the read's
// synthetic air state.
int MemoryWorld::light_kinds_at(int cx, int cz, int x, int y, int z) const {
  static const BlockStateKey kAir{"minecraft:air", ""};
  std::lock_guard<std::mutex> lock(mu_);
  auto it = chunks_.find(key(cx, cz));
  if (it == chunks_.end())
    return light_kinds(kAir); // generated-but-unmodified = air
  lru_tick_[key(cx, cz)] = ++lru_clock_;
  const Chunk& chunk = it->second;
  const Chunk::CellIndex index = chunk.cell_index_at(x, y, z);
  if (index.section < 0 || index.palette < 0)
    return light_kinds(kAir);
  return light_kinds(chunk.sections[static_cast<size_t>(index.section)]
                         .block_palette[static_cast<size_t>(index.palette)]);
}

// The stored-column question, without the generation `load_chunk` does for a
// chunk it does not have.  In the void mode a column this world has never been
// asked to mutate is generated air, which is what a caller that reads "no
// column" as air already expects; with a generator there is real terrain at
// every position, so the same caller must build the column instead of skipping
// it (world/world_interface.h's `has_chunk` note, world/world_light.cpp's
// light ring).
bool MemoryWorld::has_chunk(int cx, int cz) const {
  std::lock_guard<std::mutex> lock(mu_);
  const int64_t k = key(cx, cz);
  if (chunks_.find(k) == chunks_.end())
    return generator_ != nullptr;
  lru_tick_[k] = ++lru_clock_;
  return true;
}

// `load_chunk` fabricates the generated column whenever the map has nothing at
// (cx, cz) — `make_air_chunk` cannot fail — so a load yields a column at every
// position, which is the constant this answers with (world/world_interface.h).
// It is *not* `has_chunk`: that asks whether a column is stored, and for terrain
// this world was never asked to mutate the two answers differ.
bool MemoryWorld::can_load_chunk(int /*cx*/, int /*cz*/) const {
  return true;
}

uint64_t MemoryWorld::random_tick_sections(int cx, int cz) const {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = chunks_.find(key(cx, cz));
  if (it == chunks_.end())
    return 0; // generated-but-unmodified = air, which never ticks
  lru_tick_[key(cx, cz)] = ++lru_clock_;
  uint64_t mask = 0;
  const int count = std::min(section_count_, 64);
  for (int i = 0; i < count; ++i) {
    if (static_cast<size_t>(i) < it->second.sections.size() &&
        it->second.sections[static_cast<size_t>(i)].random_tick_blocks > 0)
      mask |= (1ull << i);
  }
  return mask;
}

bool MemoryWorld::has_chunk_light(int cx, int cz) const {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = chunks_.find(key(cx, cz));
  if (it == chunks_.end())
    return false; // generated-but-unmodified = air, which carries no light
  lru_tick_[key(cx, cz)] = ++lru_clock_;
  return chunk_has_light(it->second);
}

int MemoryWorld::raw_brightness(int x, int y, int z, int sky_darken) const {
  const int cx = floor_div16(x);
  const int cz = floor_div16(z);
  std::lock_guard<std::mutex> lock(mu_);
  auto it = chunks_.find(key(cx, cz));
  if (it == chunks_.end())
    return 0; // generated-but-unmodified = air, which carries no light
  lru_tick_[key(cx, cz)] = ++lru_clock_;
  return chunk_raw_brightness(it->second, x - cx * 16, y, z - cz * 16, sky_darken);
}

int MemoryWorld::light_level(LightLayer layer, int x, int y, int z) const {
  const int cx = floor_div16(x);
  const int cz = floor_div16(z);
  std::lock_guard<std::mutex> lock(mu_);
  auto it = chunks_.find(key(cx, cz));
  if (it == chunks_.end())
    return 0; // generated-but-unmodified = air, which carries no light
  lru_tick_[key(cx, cz)] = ++lru_clock_;
  return chunk_light_level(it->second, x - cx * 16, y, z - cz * 16, layer);
}

int MemoryWorld::motion_blocking_height(int x, int z) const {
  const int cx = floor_div16(x);
  const int cz = floor_div16(z);
  const int64_t k = key(cx, cz);
  std::lock_guard<std::mutex> lock(mu_);
  // The refreshable borrow: the read brings a marked column current (chunk.h).
  Chunk* chunk = refreshable_chunk_locked(k);
  if (chunk == nullptr)
    return min_section_y_ * 16; // generated-but-unmodified = all air
  lru_tick_[k] = ++lru_clock_;
  return chunk_motion_blocking_height(*chunk, x - cx * 16, z - cz * 16);
}

int MemoryWorld::world_surface_height(int x, int z) const {
  const int cx = floor_div16(x);
  const int cz = floor_div16(z);
  const int64_t k = key(cx, cz);
  std::lock_guard<std::mutex> lock(mu_);
  Chunk* chunk = refreshable_chunk_locked(k); // the same refreshable borrow
  if (chunk == nullptr)
    return min_section_y_ * 16;
  lru_tick_[k] = ++lru_clock_;
  return chunk_world_surface_height(*chunk, x - cx * 16, z - cz * 16);
}

std::string MemoryWorld::biome_name_at(int x, int y, int z) const {
  const int cx = floor_div16(x);
  const int cz = floor_div16(z);
  std::lock_guard<std::mutex> lock(mu_);
  auto it = chunks_.find(key(cx, cz));
  if (it == chunks_.end()) {
    // The unstored column's own answer: with a generator that is the biome
    // source's answer for the cell this block falls in (`QuartPos.fromBlock`,
    // then the block origin of that cell), which the climate alone decides —
    // no terrain needed. Without one it is the void column's
    // `minecraft:the_void`.
    return generator_ != nullptr ? generator_->biome_at_quart(x >> 2, y >> 2, z >> 2)
                                 : "minecraft:the_void";
  }
  lru_tick_[key(cx, cz)] = ++lru_clock_;
  return chunk_biome_at(it->second, x - cx * 16, y, z - cz * 16);
}

bool MemoryWorld::set_block_state(int cx, int cz, int x, int y, int z, const BlockStateKey& key) {
  const int64_t k = MemoryWorld::key(cx, cz);
  // Phase one: the stored column, or the fresh one the write lands on (built
  // outside the lock; see the header note on `stored_chunk` for why the
  // pointer stays valid across the re-lock below).  With a generator the fresh
  // column is real terrain, so a write into a region nobody has visited yet
  // lands on the surface instead of at the bottom of an air column.
  Chunk* chunk = stored_chunk(cx, cz);
  std::optional<Chunk> fresh;
  if (chunk == nullptr)
    fresh = fresh_chunk(cx, cz);
  std::lock_guard<std::mutex> lock(mu_);
  if (chunk == nullptr)
    chunk = store_or_find_locked(k, std::move(*fresh));
  // A real block change removes any container that lived there (vanilla drops
  // the block entity with the block); re-typing the same block keeps it.
  const BlockStateKey previous = chunk->block_state_at(x, y, z);
  if (previous.name != key.name) {
    const BlockPosKey bep{cx * 16 + x, y, cz * 16 + z};
    auto cit = containers_.find(bep);
    if (cit != containers_.end())
      unregister_container_locked(*cit->second);
  }
  return chunk->set_block_state(x, y, z, key);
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
  // Hash-set dedup, not a linear scan (see AnvilWorld::live_containers): the
  // tick calls this every tick and a scan is O(containers^2).
  std::unordered_set<const BlockContainer*> seen;
  seen.reserve(containers_.size());
  for (const auto& entry : containers_) {
    const std::shared_ptr<BlockContainer>& c = entry.second;
    if (seen.insert(c.get()).second)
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
