// SPDX-License-Identifier: GPL-3.0-or-later
//
// docs/PAPER_100_PLAN.md §2.3/§3.1: the native side of `CraftWorld` and
// `ServerLevel`. The engine owns blocks, time and weather; the Java Projection
// only reads them. `WorldSync` is the one object that turns Bukkit's
// `Block#setType` and `World#setTime`/`setStorm` calls into engine work.
//
// Design rules, from the plan:
//
//   * **The engine is authoritative.** A block write never edits the
//     projection in place. It is appended to a bounded queue that the tick
//     thread drains into the engine. The chunk the write touches is marked
//     dirty: every read of that chunk fails closed until the queue drains, so
//     the projection can never serve the pre-write block.
//   * **Invalidate once per batch, not once per block.** A pending write does
//     not invalidate the read cache immediately; that would force a failed
//     provider reload for every later write in the batch. Instead the cache
//     stays valid for the *previous-state* lookup while the dirty list blocks
//     reads, and `drain` invalidates each dirty chunk exactly once as it hands
//     the batch to the engine. A batch of writes into one chunk therefore
//     costs one provider load in total, not one per block.
//   * **Fail closed.** A write to a chunk the provider does not have, a
//     sentinel state, a full write queue, and a 65th dirty chunk in one batch
//     are refused with a reason; they do not half-apply. A read of a dirty
//     chunk reports `loaded == false`, never the pre-write block.
//   * **Bounded.** The queue, the dirty-chunk table and the per-world state
//     table are fixed at construction. Nothing on the write path allocates.
//   * **Single-threaded.** The class is owned by the bridge worker thread, the
//     thread that owns the projection cache. There are no locks.
//
// Read-your-writes is deliberate but *deferred*: a plugin's `setType` is
// visible when the engine applies the queued write, not inside the same call.
// That is the plan's "sync write-back, then event": the bridge drains at the
// tick boundary and the block event fires with the new state. Serving the old
// block in between would be the silent drift the plan forbids.
//
// Drain contract: after `drain` removes the last record it invalidates every
// dirty chunk in the cache. The caller must apply the batch to the engine
// before its next `set_block` for those chunks; the next read then reloads
// them once from the provider, which now has the writes.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "bridge/world_projection_cache.h"

namespace mc::bridge {

enum class Weather {
  Clear = 0,
  Rain = 1,
  Thunder = 2,
};

enum class WriteStatus {
  Ok = 0,
  UnloadedChunk,
  BadState,
  QueueFull,
  TooManyDirtyChunks,
};

// One block write the tick thread must apply to the engine, in acceptance
// order. `previous` is what the engine had before this write; it is the payload
// a block event uses for `getBlockReplacedState`.
struct WriteRecord {
  std::uint64_t world_id = 0;
  BlockPos pos{};
  BlockStateId previous = kUnloadedBlockState;
  BlockStateId state = kUnloadedBlockState;
};

struct WriteResult {
  WriteStatus status = WriteStatus::Ok;
  // Only meaningful when `status == Ok`.
  BlockStateId previous = kUnloadedBlockState;

  bool ok() const { return status == WriteStatus::Ok; }

  std::string_view reason() const {
    switch (status) {
      case WriteStatus::Ok:
        return "ok";
      case WriteStatus::UnloadedChunk:
        return "the chunk is not loaded, so a write cannot create it";
      case WriteStatus::BadState:
        return "the block state is the unloaded sentinel";
      case WriteStatus::QueueFull:
        return "the write queue is full; drain it before writing again";
      case WriteStatus::TooManyDirtyChunks:
        return "more than 64 dirty chunks in one batch; drain before writing "
               "to another chunk";
    }
    return "unknown";
  }
};

class WorldSync {
 public:
  static constexpr std::int64_t kDayLength = 24000;
  static constexpr std::size_t kMaxWorlds = 16;
  static constexpr std::size_t kMaxDirtyChunks = 64;
  static constexpr std::size_t kDefaultQueueCapacity = 4096;

  // `cache` must outlive this object. It is the projection the bridge reads
  // from; `WorldSync` invalidates its chunks at drain time.
  explicit WorldSync(ProjectionCache& cache,
                     std::size_t queue_capacity = kDefaultQueueCapacity)
      : cache_(cache),
        capacity_(std::clamp<std::size_t>(queue_capacity, 1, 1u << 20)),
        records_(capacity_) {}

  WorldSync(const WorldSync&) = delete;
  WorldSync& operator=(const WorldSync&) = delete;

  // ---------------------------------------------------------------------
  // Blocks
  // ---------------------------------------------------------------------

  // A cached read. There is no pending-write overlay by design: see the
  // header comment. A chunk with queued writes reports `loaded == false`
  // until the engine has applied them and the cache reloaded it.
  BlockRead get_block(std::uint64_t world_id, BlockPos pos) {
    if (dirty_count_ != 0 && is_dirty(world_id, ProjectionCache::chunk_of(pos)))
      return BlockRead{};
    return cache_.get_block(world_id, pos);
  }

  WriteResult set_block(std::uint64_t world_id, BlockPos pos,
                        BlockStateId state) {
    if (state == kUnloadedBlockState)
      return WriteResult{WriteStatus::BadState, kUnloadedBlockState};
    if (count_ == capacity_) {
      ++dropped_;
      return WriteResult{WriteStatus::QueueFull, kUnloadedBlockState};
    }
    const ChunkPos chunk = ProjectionCache::chunk_of(pos);
    const bool already_dirty = is_dirty(world_id, chunk);
    if (!already_dirty && dirty_count_ == kMaxDirtyChunks)
      return WriteResult{WriteStatus::TooManyDirtyChunks,
                         kUnloadedBlockState};

    BlockStateId previous = kUnloadedBlockState;
    if (!previous_state(world_id, pos, &previous))
      return WriteResult{WriteStatus::UnloadedChunk, kUnloadedBlockState};

    WriteRecord& record = records_[(head_ + count_) % capacity_];
    record.world_id = world_id;
    record.pos = pos;
    record.previous = previous;
    record.state = state;
    ++count_;
    if (!already_dirty) mark_dirty(world_id, chunk);
    return WriteResult{WriteStatus::Ok, previous};
  }

  // Oldest writes first. Removes them from the queue; the caller applies them
  // to the engine, then the projection reloads each chunk on its next read.
  // Returns the number written into `out`.
  //
  // Removing the last record invalidates every dirty chunk in the cache, so
  // the next read reloads exactly once and cannot see the pre-write block.
  // The caller must apply the batch before its next `set_block` for those
  // chunks; if it does not, the write still fails closed (the cache is
  // invalid), it does not corrupt state.
  std::size_t drain(std::span<WriteRecord> out, std::size_t max) {
    const std::size_t requested = std::min({out.size(), max, count_});
    for (std::size_t index = 0; index < requested; ++index)
      out[index] = records_[(head_ + index) % capacity_];
    head_ = (head_ + requested) % capacity_;
    count_ -= requested;
    if (count_ == 0 && dirty_count_ != 0) {
      for (DirtyChunk& entry : dirty_) {
        if (!entry.used) continue;
        cache_.invalidate_chunk(entry.world_id, ChunkPos{entry.cx, entry.cz});
        entry.used = false;
      }
      dirty_count_ = 0;
    }
    return requested;
  }

  std::size_t pending() const { return count_; }
  std::size_t capacity() const { return capacity_; }
  std::size_t dropped() const { return dropped_; }
  std::size_t dirty_chunks() const { return dirty_count_; }

  // ---------------------------------------------------------------------
  // Time and weather
  // ---------------------------------------------------------------------

  // Day time is a game tick in [0, 24000) on both read and write, as Bukkit's
  // `World#getTime`/`setTime` define it. An unknown world reads as 0.
  std::int64_t day_time(std::uint64_t world_id) const {
    const WorldState* state = find_world(world_id);
    return state ? state->day_time : 0;
  }

  // Sets the time and reports how far it moved, so the caller can resend it to
  // clients. `delta` may be null. Refuses only when the 16-world table is full.
  bool set_day_time(std::uint64_t world_id, std::int64_t ticks,
                    std::int64_t* delta, std::string* error = nullptr) {
    WorldState* state = state_for(world_id);
    if (!state) {
      if (error) *error = "the world-state table is full (16 worlds)";
      return false;
    }
    const std::int64_t normalized = normalize_day_time(ticks);
    if (delta) *delta = normalized - state->day_time;
    state->day_time = normalized;
    return true;
  }

  // An unknown world reads as clear weather with no timer.
  Weather weather(std::uint64_t world_id) const {
    const WorldState* state = find_world(world_id);
    return state ? state->weather : Weather::Clear;
  }

  std::int64_t weather_ticks(std::uint64_t world_id) const {
    const WorldState* state = find_world(world_id);
    return state ? state->weather_ticks : 0;
  }

  // Bukkit's rule: thunder implies rain. A Thunder request while the world is
  // not already raining is refused; call Rain first. Clear drops the timer to
  // zero because `setStorm(false)` has no duration. A negative duration is
  // refused rather than clamped.
  bool set_weather(std::uint64_t world_id, Weather requested,
                   std::int64_t duration_ticks, std::string* error = nullptr) {
    if (duration_ticks < 0) {
      if (error) *error = "weather duration cannot be negative";
      return false;
    }
    const bool is_raining =
        weather(world_id) == Weather::Rain || weather(world_id) == Weather::Thunder;
    if (requested == Weather::Thunder && !is_raining) {
      if (error) *error = "thunder requires rain; set Rain before Thunder";
      return false;
    }
    WorldState* state = state_for(world_id);
    if (!state) {
      if (error) *error = "the world-state table is full (16 worlds)";
      return false;
    }
    state->weather = requested;
    state->weather_ticks = requested == Weather::Clear ? 0 : duration_ticks;
    return true;
  }

  static std::int64_t normalize_day_time(std::int64_t ticks) {
    const std::int64_t remainder = ticks % kDayLength;
    return remainder < 0 ? remainder + kDayLength : remainder;
  }

 private:
  struct WorldState {
    std::uint64_t world_id = 0;
    std::int64_t day_time = 0;
    Weather weather = Weather::Clear;
    std::int64_t weather_ticks = 0;
    bool used = false;
  };

  struct DirtyChunk {
    std::uint64_t world_id = 0;
    int cx = 0;
    int cz = 0;
    bool used = false;
  };

  // The newest pending write for this exact position, if any. Scanning at most
  // `capacity_` records keeps the write path allocation-free; callers drain in
  // batches, so the scan is short in practice.
  bool pending_state(std::uint64_t world_id, BlockPos pos,
                     BlockStateId* state) const {
    for (std::size_t index = count_; index > 0; --index) {
      const WriteRecord& record = records_[(head_ + index - 1) % capacity_];
      if (record.world_id == world_id && record.pos.x == pos.x &&
          record.pos.y == pos.y && record.pos.z == pos.z) {
        *state = record.state;
        return true;
      }
    }
    return false;
  }

  bool previous_state(std::uint64_t world_id, BlockPos pos,
                      BlockStateId* previous) {
    if (pending_state(world_id, pos, previous)) return true;
    // Still valid: a write does not invalidate the cache, so the previous
    // block of every position without a queued write is a cache hit.
    const BlockRead read = cache_.get_block(world_id, pos);
    if (!read.loaded) return false;
    *previous = read.state;
    return true;
  }

  WorldState* find_world(std::uint64_t world_id) {
    for (WorldState& state : worlds_) {
      if (state.used && state.world_id == world_id) return &state;
    }
    return nullptr;
  }

  const WorldState* find_world(std::uint64_t world_id) const {
    for (const WorldState& state : worlds_) {
      if (state.used && state.world_id == world_id) return &state;
    }
    return nullptr;
  }

  WorldState* state_for(std::uint64_t world_id) {
    if (WorldState* state = find_world(world_id)) return state;
    for (WorldState& state : worlds_) {
      if (!state.used) {
        state = WorldState{world_id, 0, Weather::Clear, 0, true};
        return &state;
      }
    }
    return nullptr;
  }

  void mark_dirty(std::uint64_t world_id, ChunkPos chunk) {
    DirtyChunk& entry = dirty_[dirty_count_];
    entry = DirtyChunk{world_id, chunk.x, chunk.z, true};
    ++dirty_count_;
  }

  bool is_dirty(std::uint64_t world_id, ChunkPos chunk) const {
    for (const DirtyChunk& entry : dirty_) {
      if (entry.used && entry.world_id == world_id && entry.cx == chunk.x &&
          entry.cz == chunk.z)
        return true;
    }
    return false;
  }

  ProjectionCache& cache_;
  std::size_t capacity_ = 0;
  std::vector<WriteRecord> records_;
  std::size_t head_ = 0;
  std::size_t count_ = 0;
  std::size_t dropped_ = 0;

  std::array<DirtyChunk, kMaxDirtyChunks> dirty_{};
  std::size_t dirty_count_ = 0;

  std::array<WorldState, kMaxWorlds> worlds_{};
};

}  // namespace mc::bridge
