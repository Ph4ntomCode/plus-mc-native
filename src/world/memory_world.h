// SPDX-License-Identifier: GPL-3.0-or-later
//
// In-memory mutable chunk store for the void/flat world mode.  When no --world
// is specified the server generates flat chunks on the fly (void_chunk.cpp) but
// needs somewhere to persist block mutations.  MemoryWorld wraps the flat
// generation and stores any modified chunks in an in-memory map.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <unordered_map>

#include "world/chunk.h"
#include "world/container.h"
#include "world/world_interface.h"

namespace mc::world {

class MemoryWorld : public WorldInterface {
public:
  MemoryWorld(int min_section_y = -4, int section_count = 24)
      : min_section_y_(min_section_y), section_count_(section_count) {}

  // Load a chunk.  Returns a stored copy if one was mutated, otherwise
  // generates a fresh void chunk.
  std::optional<Chunk> load_chunk(int cx, int cz) const override;
  std::optional<std::reference_wrapper<Chunk>> modify_chunk(int cx, int cz) override;
  bool set_block_state(int cx, int cz, int x, int y, int z, const BlockStateKey& key) override;

  int min_section_y() const override {
    return min_section_y_;
  }
  int section_count() const override {
    return section_count_;
  }

  // Cheaper than the default: reads the cached column in place instead of
  // copying it (breaks happen on the session path).
  BlockStateKey get_block_state(int cx, int cz, int x, int y, int z) const override;

  // The same in-place read for weather's two level questions: a chunk never
  // mutated is the generated (all-air, the_void) column, so both answer from
  // the generator's defaults without materialising a chunk.
  int motion_blocking_height(int x, int z) const override;
  int world_surface_height(int x, int z) const override;
  std::string biome_name_at(int x, int y, int z) const override;
  // The random-tick pass's section gate, from the stored column (a chunk that
  // was never mutated is generated air, so nothing ticks in it).
  uint64_t random_tick_sections(int cx, int cz) const override;
  // In-place read for the chunk-send path's light question: a stored column
  // holds light only once the light engine has computed it, and a column that
  // was never mutated is generated air, which has none.
  bool has_chunk_light(int cx, int cz) const override;
  // And the same in-place read for the random-tick pass's light gate: a column
  // that was never mutated is generated air, whose light is the sky above it and
  // nothing else.
  int raw_brightness(int x, int y, int z, int sky_darken) const override;
  // One layer's own value, for the natural spawner's light gate (see the note on
  // WorldInterface::light_level).
  int light_level(LightLayer layer, int x, int y, int z) const override;

  // Block-backed containers (Phase 3 milestone C). MemoryWorld has no region
  // file to write back to, so the live map is the whole story: a chest keeps
  // its contents for the process lifetime even though its column is
  // regenerated on every load. mark_container_dirty is therefore a no-op.
  std::shared_ptr<BlockContainer> container_at(int x, int y, int z,
                                               const BlockStateKey& state) override;
  void mark_container_dirty(int, int, int) override {}
  std::vector<ItemStack> detach_container_part(int x, int y, int z,
                                               const BlockStateKey& state) override;
  // Every live container (one entry per container, not per part), for the
  // furnace tick.
  std::vector<std::shared_ptr<BlockContainer>> live_containers() const override;

  // Drops every cached (possibly mutated) column. Used by tests and by a
  // future world-import path.
  void clear() {
    std::lock_guard<std::mutex> lock(mu_);
    chunks_.clear();
    lru_tick_.clear();
  }

private:
  // Registers a live container under every position it occupies (callers hold
  // the lock).
  void register_container_locked(const std::shared_ptr<BlockContainer>& c);
  void unregister_container_locked(const BlockContainer& c);

  mutable std::mutex mu_;
  mutable std::unordered_map<int64_t, Chunk> chunks_;
  // Live containers by absolute block position (see container_at).
  std::map<BlockPosKey, std::shared_ptr<BlockContainer>> containers_;
  // LRU eviction for unbounded worlds (same budget as AnvilWorld: 4096).
  mutable std::unordered_map<int64_t, uint64_t> lru_tick_;
  mutable uint64_t lru_clock_ = 0;
  static constexpr size_t kMaxChunks = 4096;
  int min_section_y_;
  int section_count_;

  void evict_if_needed_locked() const {
    if (chunks_.size() < kMaxChunks)
      return;
    // Evict LRU entry (linear scan over ticks; hits only when full).
    int64_t victim = 0;
    uint64_t best = UINT64_MAX;
    for (const auto& [k, tick] : lru_tick_) {
      if (tick < best) {
        best = tick;
        victim = k;
      }
    }
    chunks_.erase(victim);
    lru_tick_.erase(victim);
  }
  static int64_t key(int cx, int cz) {
    // Pack two int32 coords into an int64 without UB (shifting a negative
    // signed value is UB). Cast through uint32 first, then reinterpret.
    return (static_cast<int64_t>(static_cast<uint32_t>(cx)) << 32) | static_cast<uint32_t>(cz);
  }
};

} // namespace mc::world
