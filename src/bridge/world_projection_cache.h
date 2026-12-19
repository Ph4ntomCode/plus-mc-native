// SPDX-License-Identifier: GPL-3.0-or-later
//
// docs/PAPER_100_PLAN.md §2.3: the projection's hot path.
//
// A plugin asks for one block at a time (`World#getBlock` is the common call).
// Sending every read across the JNI/FFM boundary would make a 10,000-block
// WorldEdit scan 10,000 native calls. This cache sits between the Java
// projection and the engine and turns those reads into one provider load per
// distinct chunk: the gate is 99% cache hits and at most 1% provider loads at
// chunk granularity on a 10,000-block scan, and 65,536 reads in 50 ms.
//
// Design rules, from the plan:
//
//   * **Chunk granular, flat.** A chunk's blocks live in one contiguous run of
//     `16 * 16 * chunk_height` `BlockStateId`s, stored in a table that is
//     allocated once in the constructor. A hit touches no allocator, no lock
//     and no provider.
//   * **Bounded.** The table never grows past `chunk_capacity` entries (the
//     `(view_distance + 2)²` square by default). When it is full, the entry
//     farthest from its world's focus point is evicted; the focus is set with
//     `set_center`, and defaults to block 0,0.
//   * **Fails closed.** A chunk that has not loaded, or whose provider
//     generation is older than a required generation, returns
//     `kUnloadedBlockState` with `loaded == false`. It never returns an old
//     block after `invalidate_chunk`.
//   * **Single-threaded.** `get_block` and `invalidate_chunk` run on the tick
//     thread (the thread that owns the world). The provider is called from
//     that same call. There are no locks and the class is not safe for
//     concurrent use.
//
// Memory is `chunk_capacity * 16 * 16 * chunk_height * sizeof(BlockStateId)`,
// allocated once: with the defaults (view distance 8, height 384) that is
// 100 chunks × 393,216 bytes ≈ 37.5 MiB per cache. A bridge that hosts several
// worlds creates one cache per world, or sets `chunk_capacity` explicitly and
// creates them asynchronously.
//
// Not here, deliberately: writing blocks, block entities, biomes, lighting and
// section palettes. The cache is the read projection only; writes go through
// the engine's own path and then `invalidate_chunk`.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <span>
#include <vector>

namespace mc::bridge {

using BlockStateId = std::uint32_t;

// The value returned when a block is not available. Real block-state ids are
// dense and far below this value, so it cannot alias one.
inline constexpr BlockStateId kUnloadedBlockState = 0xFFFFFFFFu;

struct BlockPos {
  int x = 0;
  int y = 0;
  int z = 0;
};

struct ChunkPos {
  int x = 0;
  int z = 0;

  friend constexpr bool operator==(ChunkPos a, ChunkPos b) {
    return a.x == b.x && a.z == b.z;
  }
};

struct ProjectionConfig {
  // Chunks cached per world is `(view_distance + 2)²` when `chunk_capacity`
  // is 0. The plan's default is view distance 8, height 384, min_y -64.
  int view_distance = 8;
  int chunk_height = 384;
  int min_y = -64;
  // 0 means derive from `view_distance`; anything else is clamped to [4, 4096].
  std::size_t chunk_capacity = 0;
  // Focus point for eviction, in block coordinates. Only used when the table
  // is full; a miss never evicts while there is an empty slot.
  BlockPos center{};
};

struct BlockRead {
  BlockStateId state = kUnloadedBlockState;
  // The state is real (the provider loaded the chunk and any required
  // generation was met).
  bool loaded = false;
  // The state came from the cache, so no provider call happened.
  bool hit = false;
};

class ProjectionCache {
 public:
  // The engine implements this. `blocks` has exactly `blocks_per_chunk()`
  // entries, laid out y-major, then z, then x relative to the chunk:
  //
  //   index = ((y - min_y) * 16 + local_z) * 16 + local_x
  //
  // `generation` is the provider's version for that chunk's contents. It must
  // increase whenever the blocks change. Return false when the chunk is not
  // loaded (out of range, not generated, world unloaded): the cache then
  // reports `loaded == false` and does not serve the old data.
  class Provider {
   public:
    virtual ~Provider() = default;
    virtual bool load_chunk(std::uint64_t world_id, ChunkPos pos,
                            std::span<BlockStateId> blocks,
                            std::uint64_t* generation) = 0;
  };

  ProjectionCache(Provider& provider, ProjectionConfig config)
      : provider_(provider), config_(normalize(config)) {
    blocks_per_chunk_ =
        static_cast<std::size_t>(config_.chunk_height) * 16u * 16u;
    blocks_.assign(config_.chunk_capacity * blocks_per_chunk_,
                   kUnloadedBlockState);
    slots_.resize(config_.chunk_capacity);
    scratch_.reserve(config_.chunk_capacity);
    free_buffers_.reserve(config_.chunk_capacity);
    for (std::size_t i = config_.chunk_capacity; i > 0; --i)
      free_buffers_.push_back(i - 1);
    set_center(0, config_.center);
  }

  ProjectionCache(const ProjectionCache&) = delete;
  ProjectionCache& operator=(const ProjectionCache&) = delete;

  const ProjectionConfig& config() const { return config_; }
  std::size_t chunk_capacity() const { return config_.chunk_capacity; }
  std::size_t resident_chunks() const { return occupied_; }
  std::size_t blocks_per_chunk() const { return blocks_per_chunk_; }
  int chunk_height() const { return config_.chunk_height; }
  int min_y() const { return config_.min_y; }

  // Telemetry, monotonically increasing. `misses` counts every read that
  // needed the provider, including reads of chunks that are not loaded.
  std::size_t chunk_loads() const { return chunk_loads_; }
  std::size_t hits() const { return hits_; }
  std::size_t misses() const { return misses_; }

  // The eviction focus for one world. The last sixteen worlds are remembered;
  // beyond that the oldest entry is replaced. A world with no entry uses the
  // chunk containing block 0,0.
  void set_center(std::uint64_t world_id, BlockPos center) {
    const ChunkPos chunk = chunk_of(center);
    for (CenterEntry& entry : centers_) {
      if (entry.set && entry.world == world_id) {
        entry.chunk = chunk;
        return;
      }
    }
    for (CenterEntry& entry : centers_) {
      if (!entry.set) {
        entry = CenterEntry{world_id, chunk, true};
        return;
      }
    }
    centers_[0] = CenterEntry{world_id, chunk, true};
  }

  BlockRead get_block(std::uint64_t world_id, BlockPos pos) {
    BlockRead read;
    if (pos.y < config_.min_y ||
        pos.y >= config_.min_y + config_.chunk_height)
      return read;

    const ChunkPos chunk = chunk_of(pos);
    const int local_x = pos.x - chunk.x * 16;
    const int local_z = pos.z - chunk.z * 16;
    const std::size_t index = find(world_id, chunk);
    if (index != kNoSlot) {
      Slot& entry = slots_[index];
      if (entry.valid && entry.generation >= entry.required) {
        ++hits_;
        read.state = blocks_[entry.buffer * blocks_per_chunk_ +
                             local_index(local_x, pos.y, local_z)];
        read.loaded = true;
        read.hit = true;
        return read;
      }
    }

    ++misses_;
    const std::size_t slot = index != kNoSlot ? index : insert(world_id, chunk);
    Slot& entry = slots_[slot];
    std::uint64_t generation = 0;
    const std::size_t base = entry.buffer * blocks_per_chunk_;
    const bool loaded =
        provider_.load_chunk(world_id, chunk,
                             std::span<BlockStateId>(&blocks_[base],
                                                     blocks_per_chunk_),
                             &generation);
    ++chunk_loads_;
    if (!loaded) {
      entry.valid = false;
      return read;
    }
    entry.generation = generation;
    // A provider that is behind the generation an invalidation required has
    // stale contents: fail closed instead of serving them.
    if (generation < entry.required) {
      entry.valid = false;
      return read;
    }
    entry.valid = true;
    read.state = blocks_[base + local_index(local_x, pos.y, local_z)];
    read.loaded = true;
    return read;
  }

  // The chunk changed: the next read reloads it. When the chunk is not
  // resident there is nothing stale to drop; a future load is already fresh.
  void invalidate_chunk(std::uint64_t world_id, ChunkPos chunk) {
    const std::size_t index = find(world_id, chunk);
    if (index == kNoSlot)
      return;
    Slot& entry = slots_[index];
    entry.required =
        std::max(entry.required, entry.generation + std::uint64_t{1});
    entry.valid = false;
  }

  static constexpr int floor_div_16(int value) {
    return value >= 0 ? value / 16 : -((15 - value) / 16);
  }

  static ChunkPos chunk_of(BlockPos pos) {
    return ChunkPos{floor_div_16(pos.x), floor_div_16(pos.z)};
  }

 private:
  static constexpr std::size_t kNoSlot = std::numeric_limits<std::size_t>::max();

  struct Slot {
    std::uint64_t world = 0;
    std::uint64_t generation = 0;
    // The smallest provider generation this entry may serve. Raised by
    // `invalidate_chunk`, never lowered.
    std::uint64_t required = 0;
    std::uint32_t buffer = 0;
    int cx = 0;
    int cz = 0;
    bool occupied = false;
    bool valid = false;
  };

  struct CenterEntry {
    std::uint64_t world = 0;
    ChunkPos chunk{};
    bool set = false;
  };

  static ProjectionConfig normalize(ProjectionConfig config) {
    config.chunk_height = std::clamp(config.chunk_height, 1, 1024);
    config.view_distance = std::clamp(config.view_distance, 0, 32);
    if (config.chunk_capacity == 0) {
      const std::size_t side =
          static_cast<std::size_t>(config.view_distance) + 2;
      config.chunk_capacity = side * side;
    }
    config.chunk_capacity = std::clamp<std::size_t>(config.chunk_capacity, 4,
                                                    4096);
    return config;
  }

  static std::uint64_t mix(std::uint64_t value) {
    value += 0x9E3779B97F4A7C15ull;
    value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ull;
    value = (value ^ (value >> 27)) * 0x94D049BB133111EBull;
    return value ^ (value >> 31);
  }

  static std::uint64_t hash(std::uint64_t world_id, ChunkPos chunk) {
    const std::uint64_t x =
        static_cast<std::uint64_t>(static_cast<std::uint32_t>(chunk.x));
    const std::uint64_t z =
        static_cast<std::uint64_t>(static_cast<std::uint32_t>(chunk.z));
    return mix(world_id ^ (x << 32) ^ z);
  }

  std::size_t local_index(int local_x, int y, int local_z) const {
    return ((static_cast<std::size_t>(y - config_.min_y) * 16u +
             static_cast<std::size_t>(local_z)) *
                16u +
            static_cast<std::size_t>(local_x));
  }

  // Open addressing, linear probing. Entries are never erased individually;
  // eviction rebuilds the table, so a probe stops at the first empty slot.
  std::size_t find(std::uint64_t world_id, ChunkPos chunk) const {
    std::size_t slot = hash(world_id, chunk) % config_.chunk_capacity;
    for (std::size_t probe = 0; probe < config_.chunk_capacity; ++probe) {
      const Slot& entry = slots_[slot];
      if (!entry.occupied)
        return kNoSlot;
      if (entry.world == world_id && entry.cx == chunk.x &&
          entry.cz == chunk.z)
        return slot;
      slot = (slot + 1) % config_.chunk_capacity;
    }
    return kNoSlot;
  }

  std::size_t probe_for_empty(std::uint64_t world_id, ChunkPos chunk) const {
    std::size_t slot = hash(world_id, chunk) % config_.chunk_capacity;
    while (slots_[slot].occupied)
      slot = (slot + 1) % config_.chunk_capacity;
    return slot;
  }

  std::size_t insert(std::uint64_t world_id, ChunkPos chunk) {
    if (occupied_ == config_.chunk_capacity)
      evict_one();
    const std::size_t slot = probe_for_empty(world_id, chunk);
    Slot& entry = slots_[slot];
    entry = Slot{};
    entry.world = world_id;
    entry.cx = chunk.x;
    entry.cz = chunk.z;
    entry.buffer = free_buffers_.back();
    free_buffers_.pop_back();
    entry.occupied = true;
    ++occupied_;
    return slot;
  }

  // The table is full: drop the chunk farthest (Chebyshev, in chunks) from its
  // world's focus, then rebuild the probe chains. Rebuilding moves only the
  // slots, not the block buffers, and uses a vector reserved in the
  // constructor, so the miss path does not allocate.
  void evict_one() {
    std::size_t victim = kNoSlot;
    int farthest = -1;
    for (std::size_t i = 0; i < slots_.size(); ++i) {
      const Slot& entry = slots_[i];
      if (!entry.occupied)
        continue;
      const ChunkPos center = center_of(entry.world);
      const int distance =
          std::max(std::abs(entry.cx - center.x), std::abs(entry.cz - center.z));
      if (distance > farthest) {
        farthest = distance;
        victim = i;
      }
    }
    if (victim == kNoSlot)
      return;
    free_buffers_.push_back(slots_[victim].buffer);
    slots_[victim].occupied = false;
    --occupied_;
    rebuild();
  }

  void rebuild() {
    scratch_.clear();
    for (Slot& entry : slots_) {
      if (!entry.occupied)
        continue;
      scratch_.push_back(entry);
      entry = Slot{};
    }
    occupied_ = 0;
    for (const Slot& entry : scratch_) {
      const std::size_t slot =
          probe_for_empty(entry.world, ChunkPos{entry.cx, entry.cz});
      slots_[slot] = entry;
      ++occupied_;
    }
  }

  ChunkPos center_of(std::uint64_t world_id) const {
    for (const CenterEntry& entry : centers_) {
      if (entry.set && entry.world == world_id)
        return entry.chunk;
    }
    return ChunkPos{};
  }

  Provider& provider_;
  ProjectionConfig config_;
  std::size_t blocks_per_chunk_ = 0;
  std::vector<BlockStateId> blocks_;
  std::vector<Slot> slots_;
  std::vector<Slot> scratch_;
  std::vector<std::size_t> free_buffers_;
  std::array<CenterEntry, 16> centers_{};
  std::size_t occupied_ = 0;
  std::size_t chunk_loads_ = 0;
  std::size_t hits_ = 0;
  std::size_t misses_ = 0;
};

}  // namespace mc::bridge
