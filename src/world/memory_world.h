// SPDX-License-Identifier: GPL-3.0-or-later
//
// In-memory mutable chunk store for the void/flat world mode, and for the
// generated overworld (--worldgen).  When no --world is specified the server
// generates terrain on the fly but needs somewhere to persist block mutations;
// MemoryWorld owns that generation and stores any modified chunk in an
// in-memory map.  Without a generator the fabrication is the void air column
// (void_chunk.cpp's world-side twin); with one it is the noise stage's real
// terrain (world/generated_chunk.h).  The difference reaches every read that
// used to answer "generated air": with a generator an unstored position is
// terrain the world has not needed yet, so `has_chunk` says it is there and a
// write builds it before applying.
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

class WgOverworldGenerator;

class MemoryWorld : public WorldInterface {
public:
  // `generator` is the overworld noise stage, when this world has one
  // (--worldgen).  The type lives in world/worldgen_chunk.h, which is why it
  // is passed as an incomplete shared_ptr here; the .cpp owns the bridge.
  MemoryWorld(int min_section_y = -4, int section_count = 24,
              std::shared_ptr<const WgOverworldGenerator> generator = nullptr)
      : min_section_y_(min_section_y), section_count_(section_count),
        generator_(std::move(generator)) {}

  // Whether this world fabricates real terrain (rather than air) at positions
  // it has never stored — the question the light ring and the chunk-send path
  // are really asking when they read `has_chunk`/`can_load_chunk`.
  bool generates_terrain() const {
    return generator_ != nullptr;
  }

  // Load a chunk.  Returns a stored copy if one has been mutated, otherwise
  // generates a fresh column: the noise stage's terrain when a generator is
  // configured, the void air column otherwise.  A generated load is a *read*
  // and is not stored — the first write to the position (or the send path's
  // relight, which takes a live reference) is what puts it in the map.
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
  // The light kinds of a cell, from the stored section's palette entry: the
  // same answer as the read above, with the two strings left where they are
  // (world/world_interface.h says why this exists).
  int light_kinds_at(int cx, int cz, int x, int y, int z) const override;

  // The same in-place read for weather's two level questions: a chunk never
  // mutated is the generated (all-air, the_void) column, so both answer from
  // the generator's defaults without materialising a chunk.
  int motion_blocking_height(int x, int z) const override;
  int world_surface_height(int x, int z) const override;
  // With a generator, an unstored position answers the biome source's own
  // biome for the cell the block falls in instead of materialising a column for
  // a lookup the climate alone decides; without one it is the void column's
  // own `minecraft:the_void`.
  std::string biome_name_at(int x, int y, int z) const override;
  // The random-tick pass's section gate, from the stored column.  A chunk the
  // world has not stored yet has nothing the pass can tick — generated air has
  // no sections at all, and a generated column's ticking sections are only
  // known once it is materialised (which sending it does).  Answering 0 here is
  // also what keeps the pass from *forcing* a generation for every chunk in
  // view: this is asked once per chunk per tick.
  uint64_t random_tick_sections(int cx, int cz) const override;
  // In-place read for the chunk-send path's light question: a stored column
  // holds light only once the light engine has computed it, and a column the
  // world has not stored yet — generated air, or generated terrain nobody has
  // sent/relit — carries none either.
  bool has_chunk_light(int cx, int cz) const override;
  // And the same in-place read for the random-tick pass's light gate: a column
  // that was never mutated is generated air, whose light is the sky above it and
  // nothing else.
  int raw_brightness(int x, int y, int z, int sky_darken) const override;
  // One layer's own value, for the natural spawner's light gate (see the note on
  // WorldInterface::light_level).
  int light_level(LightLayer layer, int x, int y, int z) const override;

  // Whether a column is "there": stored, or — with a generator — terrain this
  // world would fabricate on demand.  In the void mode an unmodified chunk is
  // generated air, so a caller that only asks whether anything is there gets an
  // answer from the map instead of a fabricated ~100 KiB column; with a
  // generator there *is* a real column at every position, and a caller that
  // would otherwise read an absent one as air (the light ring) must build it
  // instead of skipping it.  The build happens through `modify_chunk`, so this
  // stays a cheap map lookup.
  bool has_chunk(int cx, int cz) const override;
  // The other half of that pair: whether a *load* yields a column. It always
  // does here — `load_chunk` fabricates the generated (all-air) column for
  // terrain this world has never stored — so the answer is the constant, and a
  // caller asking it pays neither the fabrication nor the copy that reading the
  // expression out of `load_chunk` would cost (world/world_interface.h).
  bool can_load_chunk(int cx, int cz) const override;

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
  // The storing paths' two phases.  `stored_chunk` takes the lock, finds (and
  // touches) the stored column or returns null; the caller then builds a fresh
  // column outside the lock — a fill is tens of milliseconds of noise and the
  // lock is every connection's — and `store_or_find_locked` (caller holds the
  // lock) stores it
  // or answers with the column that won the race.
  Chunk* stored_chunk(int cx, int cz);
  Chunk* store_or_find_locked(int64_t k, Chunk&& fresh);
  // The fresh column a storing path stores when there is none: generated
  // terrain when this world has a generator, the air column otherwise.
  Chunk fresh_chunk(int cx, int cz) const;
  // The same fabrication `fresh_chunk` does, for `load_chunk`, which hands out
  // the column without storing it.
  Chunk generate_chunk(int cx, int cz) const;

  // Registers a live container under every position it occupies (callers hold
  // the lock).
  void register_container_locked(const std::shared_ptr<BlockContainer>& c);
  void unregister_container_locked(const BlockContainer& c);

  mutable std::mutex mu_;
  // Not `mutable`: a const read only reads it (the copy a caller escapes with is
  // `Chunk::snapshot`, chunk.h), so the compiler keeps `get_block_state`, the
  // light and biome reads and `has_chunk` from writing into a stored column. The
  // two height reads are the exception and say so through the borrow below.
  std::unordered_map<int64_t, Chunk> chunks_;
  // Live containers by absolute block position (see container_at).
  std::map<BlockPosKey, std::shared_ptr<BlockContainer>> containers_;
  // LRU eviction for unbounded worlds (same budget as AnvilWorld: 4096).
  mutable std::unordered_map<int64_t, uint64_t> lru_tick_;
  mutable uint64_t lru_clock_ = 0;
  static constexpr size_t kMaxChunks = 4096;
  int min_section_y_;
  int section_count_;
  // Null for the void world; set for --worldgen (see the class comment).
  std::shared_ptr<const WgOverworldGenerator> generator_;

  // The borrow for the two height reads, which bring the column's lazy
  // heightmaps current before they answer (chunk.h). Nothing else calls it —
  // every other reader binds the const column the map hands a const method. The
  // cast is sound: the map is the world's own mutable state under `mu_`, the
  // same reason `mu_` and the LRU clock are `mutable`. Callers hold `mu_`.
  Chunk* refreshable_chunk_locked(int64_t k) const {
    auto it = chunks_.find(k);
    return it == chunks_.end() ? nullptr : const_cast<Chunk*>(&it->second);
  }

  void evict_if_needed_locked() {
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
