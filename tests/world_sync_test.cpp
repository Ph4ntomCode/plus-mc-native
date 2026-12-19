// SPDX-License-Identifier: GPL-3.0-or-later
//
// Gate for src/bridge/world_sync.h (docs/PAPER_100_PLAN.md §2.3/§3.1).
//
// The fake provider is an in-memory engine: a chunk is present or absent, a
// load copies its blocks, and an applied write bumps its generation. That is
// enough to prove the two contracts the plan cares about: a write is queued
// and drained in order, and a projection never serves the pre-write block
// after an invalidation.
//
// Run: c++ -std=c++20 -Wall -Wextra -I src tests/world_sync_test.cpp -o /tmp/world_sync_test && /tmp/world_sync_test
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <map>
#include <random>
#include <string>
#include <tuple>
#include <vector>

#include "bridge/world_sync.h"

namespace {

using mc::bridge::BlockPos;
using mc::bridge::BlockRead;
using mc::bridge::BlockStateId;
using mc::bridge::ChunkPos;
using mc::bridge::ProjectionCache;
using mc::bridge::ProjectionConfig;
using mc::bridge::kUnloadedBlockState;
using mc::bridge::Weather;
using mc::bridge::WorldSync;
using mc::bridge::WriteRecord;
using mc::bridge::WriteStatus;

int failures = 0;

void expect(bool condition, const char* name, const char* what, int line) {
  if (condition) return;
  ++failures;
  std::printf("FAIL %s: %s (line %d)\n", name, what, line);
}

#define EXPECT(cond, name) expect((cond), name, #cond, __LINE__)

void pass(const char* name) { std::printf("PASS %s\n", name); }

// An in-memory engine with a fixed chunk height and no eviction.
class FakeWorld : public ProjectionCache::Provider {
 public:
  explicit FakeWorld(int height) : height_(height) {}

  using Key = std::tuple<std::uint64_t, int, int>;

  static Key key(std::uint64_t world_id, ChunkPos chunk) {
    return Key{world_id, chunk.x, chunk.z};
  }

  std::size_t index(BlockPos pos) const {
    const ChunkPos chunk = ProjectionCache::chunk_of(pos);
    const int local_x = pos.x - chunk.x * 16;
    const int local_z = pos.z - chunk.z * 16;
    return ((static_cast<std::size_t>(pos.y) * 16u +
             static_cast<std::size_t>(local_z)) *
                16u +
            static_cast<std::size_t>(local_x));
  }

  // Creates a present chunk filled with `state`.
  void ensure(std::uint64_t world_id, int cx, int cz,
              BlockStateId state = 1) {
    Chunk& chunk = chunks_[key(world_id, ChunkPos{cx, cz})];
    chunk.present = true;
    chunk.blocks.assign(static_cast<std::size_t>(height_) * 16u * 16u, state);
    chunk.generation = 0;
    chunk.loads = 0;
  }

  bool present(std::uint64_t world_id, ChunkPos chunk) const {
    const auto it = chunks_.find(key(world_id, chunk));
    return it != chunks_.end() && it->second.present;
  }

  std::size_t loads(std::uint64_t world_id, ChunkPos chunk) const {
    const auto it = chunks_.find(key(world_id, chunk));
    return it == chunks_.end() ? 0 : it->second.loads;
  }

  std::size_t total_loads() const {
    std::size_t total = 0;
    for (const auto& entry : chunks_) total += entry.second.loads;
    return total;
  }

  bool load_chunk(std::uint64_t world_id, ChunkPos pos,
                  std::span<BlockStateId> blocks,
                  std::uint64_t* generation) override {
    const auto it = chunks_.find(key(world_id, pos));
    if (it == chunks_.end() || !it->second.present) return false;
    Chunk& chunk = it->second;
    const std::size_t count = blocks.size();
    for (std::size_t i = 0; i < count; ++i) blocks[i] = chunk.blocks[i];
    *generation = chunk.generation;
    ++chunk.loads;
    return true;
  }

  bool apply(const WriteRecord& record) {
    const ChunkPos pos = ProjectionCache::chunk_of(record.pos);
    const auto it = chunks_.find(key(record.world_id, pos));
    if (it == chunks_.end() || !it->second.present) return false;
    Chunk& chunk = it->second;
    chunk.blocks[index(record.pos)] = record.state;
    // The engine's contents changed: every future load must carry a newer
    // generation than the invalidation required.
    ++chunk.generation;
    return true;
  }

  BlockStateId block(std::uint64_t world_id, BlockPos pos) const {
    const ChunkPos chunk = ProjectionCache::chunk_of(pos);
    const auto it = chunks_.find(key(world_id, chunk));
    if (it == chunks_.end() || !it->second.present) return kUnloadedBlockState;
    return it->second.blocks[index(pos)];
  }

  int height() const { return height_; }

 private:
  struct Chunk {
    std::vector<BlockStateId> blocks;
    std::uint64_t generation = 0;
    std::size_t loads = 0;
    bool present = false;
  };

  int height_ = 0;
  std::map<Key, Chunk> chunks_;
};

ProjectionConfig small_config(int chunks = 16) {
  ProjectionConfig config;
  config.view_distance = 0;
  config.chunk_height = 32;
  config.min_y = 0;
  config.chunk_capacity = static_cast<std::size_t>(chunks);
  return config;
}

struct Fixture {
  explicit Fixture(std::size_t queue = WorldSync::kDefaultQueueCapacity,
                   int cache_chunks = 16)
      : world(32),
        cache(world, small_config(cache_chunks)),
        sync(cache, queue) {}

  FakeWorld world;
  ProjectionCache cache;
  WorldSync sync;
};

void test_read_initial() {
  Fixture fixture;
  fixture.world.ensure(1, 0, 0);
  const BlockRead first = fixture.sync.get_block(1, BlockPos{3, 4, 5});
  EXPECT(first.loaded && !first.hit && first.state == 1, "read-initial");
  EXPECT(fixture.cache.chunk_loads() == 1, "read-initial");
  const BlockRead second = fixture.sync.get_block(1, BlockPos{3, 4, 5});
  EXPECT(second.loaded && second.hit && second.state == 1, "read-initial");
  EXPECT(fixture.cache.chunk_loads() == 1, "read-initial");
  pass("read-initial");
}

void test_write_invalidates_and_reloads() {
  Fixture fixture;
  fixture.world.ensure(1, 0, 0);
  fixture.sync.get_block(1, BlockPos{2, 3, 4});
  EXPECT(fixture.cache.chunk_loads() == 1, "write-invalidates");

  const auto result = fixture.sync.set_block(1, BlockPos{2, 3, 4}, 7);
  EXPECT(result.ok() && result.previous == 1, "write-invalidates");
  EXPECT(fixture.sync.pending() == 1, "write-invalidates");

  // While the write is queued the chunk is dirty: a read fails closed from
  // the dirty list, without even asking the cache for the old block.
  const BlockRead dirty = fixture.sync.get_block(1, BlockPos{2, 3, 4});
  EXPECT(!dirty.loaded, "write-invalidates");
  EXPECT(fixture.cache.chunk_loads() == 1, "write-invalidates");

  WriteRecord drained[4];
  const std::size_t count =
      fixture.sync.drain(std::span<WriteRecord>(drained), 4);
  EXPECT(count == 1, "write-invalidates");
  EXPECT(fixture.sync.pending() == 0, "write-invalidates");
  EXPECT(drained[0].previous == 1 && drained[0].state == 7,
         "write-invalidates");

  // Drain invalidated the chunk in the cache. Before the engine applies the
  // batch the stale provider contents must not be served.
  const BlockRead stale = fixture.sync.get_block(1, BlockPos{2, 3, 4});
  EXPECT(!stale.loaded, "write-invalidates");
  EXPECT(fixture.cache.chunk_loads() == 2, "write-invalidates");

  EXPECT(fixture.world.apply(drained[0]), "write-invalidates");

  // Exactly one provider load brings the new state back.
  const BlockRead fresh = fixture.sync.get_block(1, BlockPos{2, 3, 4});
  EXPECT(fresh.loaded && !fresh.hit && fresh.state == 7, "write-invalidates");
  EXPECT(fixture.cache.chunk_loads() == 3, "write-invalidates");
  const BlockRead hit = fixture.sync.get_block(1, BlockPos{2, 3, 4});
  EXPECT(hit.loaded && hit.hit && hit.state == 7, "write-invalidates");
  EXPECT(fixture.cache.chunk_loads() == 3, "write-invalidates");
  pass("write-invalidates");
}

void test_write_chain() {
  Fixture fixture;
  fixture.world.ensure(1, 0, 0);
  const auto first = fixture.sync.set_block(1, BlockPos{1, 1, 1}, 10);
  const auto second = fixture.sync.set_block(1, BlockPos{1, 1, 1}, 11);
  EXPECT(first.ok() && first.previous == 1, "write-chain");
  EXPECT(second.ok() && second.previous == 10, "write-chain");

  WriteRecord drained[4];
  const std::size_t count = fixture.sync.drain(drained, 4);
  EXPECT(count == 2, "write-chain");
  EXPECT(drained[0].state == 10 && drained[1].state == 11, "write-chain");
  EXPECT(fixture.world.apply(drained[0]), "write-chain");
  EXPECT(fixture.world.apply(drained[1]), "write-chain");
  const BlockRead read = fixture.sync.get_block(1, BlockPos{1, 1, 1});
  EXPECT(read.loaded && read.state == 11, "write-chain");
  pass("write-chain");
}

void test_dirty_chunk_writes() {
  Fixture fixture;
  fixture.world.ensure(1, 0, 0);
  const auto first = fixture.sync.set_block(1, BlockPos{0, 0, 0}, 2);
  EXPECT(first.ok(), "dirty-writes");
  // Later writes in the same chunk answer `previous` from the still-valid
  // cache; only the first write touched the provider.
  const auto second = fixture.sync.set_block(1, BlockPos{5, 6, 7}, 3);
  EXPECT(second.ok() && second.previous == 1, "dirty-writes");
  const auto third = fixture.sync.set_block(1, BlockPos{9, 10, 11}, 4);
  EXPECT(third.ok() && third.previous == 1, "dirty-writes");
  EXPECT(fixture.world.loads(1, ChunkPos{0, 0}) == 1, "dirty-writes");
  EXPECT(fixture.sync.dirty_chunks() == 1, "dirty-writes");
  // Every position in a dirty chunk fails closed, written or not.
  const BlockRead other = fixture.sync.get_block(1, BlockPos{1, 2, 3});
  EXPECT(!other.loaded, "dirty-writes");
  pass("dirty-writes");
}

void test_dirty_chunk_limit() {
  Fixture fixture(WorldSync::kDefaultQueueCapacity, 128);
  for (int chunk = 0; chunk < 64; ++chunk) fixture.world.ensure(1, chunk, 0);
  for (int chunk = 0; chunk < 64; ++chunk) {
    const auto result =
        fixture.sync.set_block(1, BlockPos{chunk * 16 + 1, 0, 1}, 2);
    EXPECT(result.ok(), "dirty-limit");
  }
  EXPECT(fixture.sync.dirty_chunks() == 64, "dirty-limit");

  fixture.world.ensure(1, 64, 0);
  const auto refused =
      fixture.sync.set_block(1, BlockPos{64 * 16 + 1, 0, 1}, 2);
  EXPECT(refused.status == WriteStatus::TooManyDirtyChunks, "dirty-limit");
  EXPECT(fixture.sync.pending() == 64, "dirty-limit");

  WriteRecord batch[64];
  EXPECT(fixture.sync.drain(batch, 64) == 64, "dirty-limit");
  EXPECT(fixture.sync.dirty_chunks() == 0, "dirty-limit");
  EXPECT(fixture.sync.set_block(1, BlockPos{64 * 16 + 1, 0, 1}, 2).ok(),
         "dirty-limit");
  pass("dirty-limit");
}

void test_write_refusals() {
  Fixture fixture;
  fixture.world.ensure(1, 0, 0);
  const auto sentinel =
      fixture.sync.set_block(1, BlockPos{0, 0, 0}, kUnloadedBlockState);
  EXPECT(sentinel.status == WriteStatus::BadState, "refusals");
  EXPECT(fixture.sync.pending() == 0, "refusals");

  // Chunk (5,5) was never generated: a write must not create it.
  const auto unloaded = fixture.sync.set_block(1, BlockPos{80, 1, 80}, 2);
  EXPECT(unloaded.status == WriteStatus::UnloadedChunk, "refusals");
  EXPECT(fixture.sync.pending() == 0, "refusals");
  EXPECT(!fixture.world.present(1, ChunkPos{5, 5}), "refusals");

  // Out-of-range y is not a write that can be projected.
  const auto high = fixture.sync.set_block(1, BlockPos{0, 40, 0}, 2);
  EXPECT(high.status == WriteStatus::UnloadedChunk, "refusals");
  EXPECT(fixture.sync.pending() == 0, "refusals");
  pass("refusals");
}

void test_queue_full() {
  Fixture fixture(4);
  fixture.world.ensure(1, 0, 0);
  for (int x = 0; x < 4; ++x) {
    const auto result =
        fixture.sync.set_block(1, BlockPos{x, 0, 0},
                               static_cast<BlockStateId>(10 + x));
    EXPECT(result.ok(), "queue-full");
  }
  EXPECT(fixture.sync.pending() == 4, "queue-full");
  const auto refused = fixture.sync.set_block(1, BlockPos{8, 0, 0}, 20);
  EXPECT(refused.status == WriteStatus::QueueFull, "queue-full");
  EXPECT(fixture.sync.dropped() == 1, "queue-full");
  EXPECT(fixture.sync.pending() == 4, "queue-full");

  WriteRecord drained[4];
  std::size_t count = fixture.sync.drain(drained, 2);
  EXPECT(count == 2 && fixture.sync.pending() == 2, "queue-full");
  const std::size_t rest = fixture.sync.drain(
      std::span<WriteRecord>(drained).subspan(2), 2);
  EXPECT(rest == 2 && fixture.sync.pending() == 0, "queue-full");
  for (std::size_t i = 0; i < 4; ++i) {
    EXPECT(fixture.world.apply(drained[i]), "queue-full");
  }
  for (int x = 0; x < 4; ++x) {
    const BlockRead read = fixture.sync.get_block(1, BlockPos{x, 0, 0});
    EXPECT(read.loaded && read.state == static_cast<BlockStateId>(10 + x),
           "queue-full");
  }
  // A drained queue accepts writes again.
  EXPECT(fixture.sync.set_block(1, BlockPos{8, 0, 0}, 20).ok(), "queue-full");
  pass("queue-full");
}

void test_thousand_writes() {
  Fixture fixture(128);
  fixture.world.ensure(1, 0, 0);
  fixture.world.ensure(1, 1, 0);
  fixture.world.ensure(1, 0, 1);
  fixture.world.ensure(1, 1, 1);

  std::mt19937 random(20261212);
  std::map<std::tuple<int, int, int>, BlockStateId> expected;
  std::vector<std::tuple<int, int, int>> order;
  std::size_t applied = 0;
  std::size_t accepted = 0;

  auto drain_and_apply = [&]() {
    WriteRecord batch[128];
    for (;;) {
      const std::size_t count = fixture.sync.drain(batch, 128);
      if (count == 0) break;
      for (std::size_t i = 0; i < count; ++i) {
        EXPECT(fixture.world.apply(batch[i]), "thousand-writes");
        ++applied;
      }
    }
  };

  for (int i = 0; i < 1000; ++i) {
    const int x = static_cast<int>(random() % 32);
    const int z = static_cast<int>(random() % 32);
    const int y = static_cast<int>(random() % 32);
    const BlockStateId state = static_cast<BlockStateId>(1000 + i);
    const auto result = fixture.sync.set_block(1, BlockPos{x, y, z}, state);
    if (!result.ok()) {
      ++failures;
      std::printf("FAIL thousand-writes: write %d refused: %s\n", i,
                  std::string(result.reason()).c_str());
      break;
    }
    ++accepted;
    expected[std::make_tuple(x, y, z)] = state;
    order.emplace_back(x, y, z);
    if ((i + 1) % 64 == 0) drain_and_apply();
  }
  drain_and_apply();
  EXPECT(accepted == 1000, "thousand-writes");
  EXPECT(applied == accepted, "thousand-writes");
  EXPECT(fixture.sync.pending() == 0, "thousand-writes");

  std::size_t drifted = 0;
  for (const auto& entry : expected) {
    const int x = std::get<0>(entry.first);
    const int y = std::get<1>(entry.first);
    const int z = std::get<2>(entry.first);
    const BlockRead read = fixture.sync.get_block(1, BlockPos{x, y, z});
    if (!read.loaded || read.state != entry.second) ++drifted;
  }
  EXPECT(drifted == 0, "thousand-writes");
  std::printf("INFO thousand-writes: %zu writes, %zu cache loads, %zu provider "
              "loads, %zu drifted\n",
              accepted, fixture.cache.chunk_loads(), fixture.world.total_loads(),
              drifted);
  pass("thousand-writes");
}

void test_time() {
  Fixture fixture;
  EXPECT(fixture.sync.day_time(7) == 0, "time");
  std::int64_t delta = 0;
  EXPECT(fixture.sync.set_day_time(7, 6000, &delta) && delta == 6000, "time");
  EXPECT(fixture.sync.day_time(7) == 6000, "time");
  EXPECT(fixture.sync.set_day_time(7, 23999, &delta) && delta == 17999, "time");
  EXPECT(fixture.sync.set_day_time(7, 24000, &delta) && delta == -23999, "time");
  EXPECT(fixture.sync.day_time(7) == 0, "time");
  EXPECT(fixture.sync.set_day_time(7, 25000, &delta) && delta == 1000, "time");
  EXPECT(fixture.sync.set_day_time(7, -1, &delta) && delta == 22999, "time");
  EXPECT(fixture.sync.day_time(7) == 23999, "time");

  const std::int64_t low = WorldSync::normalize_day_time(INT64_MIN);
  EXPECT(low >= 0 && low < WorldSync::kDayLength, "time");
  EXPECT(fixture.sync.set_day_time(7, INT64_MIN, &delta), "time");
  EXPECT(fixture.sync.day_time(7) == low, "time");
  const std::int64_t high = WorldSync::normalize_day_time(INT64_MAX);
  EXPECT(high >= 0 && high < WorldSync::kDayLength, "time");
  EXPECT(fixture.sync.set_day_time(7, INT64_MAX, &delta), "time");
  EXPECT(fixture.sync.day_time(7) == high, "time");
  pass("time");
}

void test_weather() {
  Fixture fixture;
  std::string error;
  EXPECT(fixture.sync.weather(3) == Weather::Clear, "weather");
  EXPECT(fixture.sync.weather_ticks(3) == 0, "weather");
  EXPECT(!fixture.sync.set_weather(3, Weather::Thunder, 100, &error),
         "weather");
  EXPECT(fixture.sync.weather(3) == Weather::Clear, "weather");

  EXPECT(fixture.sync.set_weather(3, Weather::Rain, 1200, &error), "weather");
  EXPECT(fixture.sync.weather(3) == Weather::Rain, "weather");
  EXPECT(fixture.sync.weather_ticks(3) == 1200, "weather");
  EXPECT(fixture.sync.set_weather(3, Weather::Thunder, 300, &error), "weather");
  EXPECT(fixture.sync.weather(3) == Weather::Thunder, "weather");
  EXPECT(fixture.sync.weather_ticks(3) == 300, "weather");
  EXPECT(fixture.sync.set_weather(3, Weather::Rain, 500, &error), "weather");
  EXPECT(fixture.sync.weather(3) == Weather::Rain, "weather");
  EXPECT(fixture.sync.set_weather(3, Weather::Clear, 400, &error), "weather");
  EXPECT(fixture.sync.weather(3) == Weather::Clear, "weather");
  EXPECT(fixture.sync.weather_ticks(3) == 0, "weather");
  EXPECT(!fixture.sync.set_weather(3, Weather::Rain, -1, &error), "weather");
  EXPECT(fixture.sync.weather(3) == Weather::Clear, "weather");
  pass("weather");
}

void test_world_capacity() {
  Fixture fixture;
  for (std::uint64_t world = 1; world <= WorldSync::kMaxWorlds; ++world) {
    EXPECT(fixture.sync.set_day_time(world, static_cast<std::int64_t>(world),
                                     nullptr),
           "world-capacity");
  }
  std::string error;
  EXPECT(!fixture.sync.set_day_time(99, 1, nullptr, &error), "world-capacity");
  EXPECT(!error.empty(), "world-capacity");
  EXPECT(fixture.sync.day_time(99) == 0, "world-capacity");
  EXPECT(fixture.sync.weather(99) == Weather::Clear, "world-capacity");
  pass("world-capacity");
}

void test_read_budget() {
  Fixture fixture(WorldSync::kDefaultQueueCapacity, 32);
  fixture.world.ensure(1, 0, 0);
  fixture.world.ensure(1, 1, 0);
  fixture.world.ensure(1, 0, 1);
  fixture.world.ensure(1, 1, 1);

  std::mt19937 random(7);
  constexpr int kReads = 100000;
  std::uint64_t sum = 0;
  const std::clock_t start = std::clock();
  for (int i = 0; i < kReads; ++i) {
    const int x = static_cast<int>(random() % 32);
    const int z = static_cast<int>(random() % 32);
    const int y = static_cast<int>(random() % 32);
    sum += fixture.sync.get_block(1, BlockPos{x, y, z}).state;
  }
  const double milliseconds =
      1000.0 * static_cast<double>(std::clock() - start) / CLOCKS_PER_SEC;
  EXPECT(sum > 0, "read-budget");
  EXPECT(milliseconds < 500.0, "read-budget");
  std::printf("INFO read-budget: %d reads in %.2f ms CPU (%zu cache loads)\n",
              kReads, milliseconds, fixture.cache.chunk_loads());
  pass("read-budget");
}

}  // namespace

int main() {
  test_read_initial();
  test_write_invalidates_and_reloads();
  test_write_chain();
  test_dirty_chunk_writes();
  test_dirty_chunk_limit();
  test_write_refusals();
  test_queue_full();
  test_thousand_writes();
  test_time();
  test_weather();
  test_world_capacity();
  test_read_budget();

  if (failures != 0) {
    std::printf("FAIL world-sync: %d failed checks\n", failures);
    return 1;
  }
  std::printf("PASS world-sync: all checks\n");
  return 0;
}
