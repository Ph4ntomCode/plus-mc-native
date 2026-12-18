// SPDX-License-Identifier: GPL-3.0-or-later
//
// docs/PAPER_100_PLAN.md §2.3 and the `bridge-world-read` gate:
//
//   * 99% cache hits and at most 1% provider loads at chunk granularity on a
//     10,000-block scan;
//   * 65,536 reads in 50 ms (the plan's target; this test asserts 200 ms so a
//     loaded host or a debug build does not fail the gate);
//   * a chunk write followed by `invalidate_chunk` reloads and returns the new
//     block;
//   * a provider generation older than the required generation fails closed
//     instead of returning the old block;
//   * eviction never exceeds the configured bound and a miss still returns
//     correct data;
//   * block -1,-1 is chunk -1,-1.
//
// The fake provider has no engine dependency: it fills a chunk from a formula
// and counts every load, so the hit-rate claim is measured, not assumed.
//
// Build and run directly (the parent registers it with CMake):
//   c++ -std=c++20 -O2 -I src tests/world_projection_cache_test.cpp \
//       -o /tmp/world_projection_cache_test
//   /tmp/world_projection_cache_test
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <unordered_map>
#include <vector>

#include "bridge/world_projection_cache.h"

namespace {

using mc::bridge::BlockPos;
using mc::bridge::BlockStateId;
using mc::bridge::ChunkPos;
using mc::bridge::kUnloadedBlockState;
using mc::bridge::ProjectionCache;
using mc::bridge::ProjectionConfig;

int failures = 0;

void check(bool ok, const char* what, int line) {
  if (ok)
    return;
  std::fprintf(stderr, "FAIL line %d: %s\n", line, what);
  ++failures;
}

#define CHECK(cond) check((cond), #cond, __LINE__)

std::uint64_t chunk_key(int x, int z) {
  return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) |
         static_cast<std::uint64_t>(static_cast<std::uint32_t>(z));
}

// A chunk's contents are `base + y * 1000 + local_z * 20 + local_x`, which is
// unique for the heights used here, so a wrong block cannot pass by accident.
struct ChunkState {
  BlockStateId base = 0;
  std::uint64_t generation = 1;
};

class FakeProvider final : public ProjectionCache::Provider {
 public:
  explicit FakeProvider(int chunk_height) : height_(chunk_height) {}

  bool load_chunk(std::uint64_t, ChunkPos pos, std::span<BlockStateId> blocks,
                  std::uint64_t* generation) override {
    if (blocks.size() != static_cast<std::size_t>(height_) * 256u) {
      std::fprintf(stderr, "FAIL provider span is %zu, expected %d\n",
                   blocks.size(), height_ * 256);
      ++failures;
      return false;
    }
    last = pos;
    ++loads;
    const auto found = chunks.find(chunk_key(pos.x, pos.z));
    if (found == chunks.end()) {
      ++missing;
      return false;
    }
    for (int y = 0; y < height_; ++y) {
      for (int local_z = 0; local_z < 16; ++local_z) {
        for (int local_x = 0; local_x < 16; ++local_x) {
          blocks[static_cast<std::size_t>(y * 256 + local_z * 16 + local_x)] =
              found->second.base +
              static_cast<BlockStateId>(y * 1000 + local_z * 20 + local_x);
        }
      }
    }
    *generation = found->second.generation;
    return true;
  }

  void set_chunk(int cx, int cz, BlockStateId base,
                 std::uint64_t generation = 1) {
    chunks[chunk_key(cx, cz)] = ChunkState{base, generation};
  }

  BlockStateId expected(int cx, int cz, int local_x, int y,
                        int local_z) const {
    return chunks.at(chunk_key(cx, cz)).base +
           static_cast<BlockStateId>(y * 1000 + local_z * 20 + local_x);
  }

  int height() const { return height_; }

  ChunkPos last{};
  int loads = 0;
  int missing = 0;

 private:
  int height_ = 0;
  std::unordered_map<std::uint64_t, ChunkState> chunks;
};

BlockStateId expected_at(const FakeProvider& provider, BlockPos pos) {
  const ChunkPos chunk = ProjectionCache::chunk_of(pos);
  return provider.expected(chunk.x, chunk.z, pos.x - chunk.x * 16, pos.y,
                           pos.z - chunk.z * 16);
}

// 10,000 reads over an 8×8-chunk area, no warm-up: every chunk must load
// exactly once, and at least 99% of the reads must be hits.
void check_scan_hit_rate() {
  FakeProvider provider(32);
  for (int cx = -4; cx <= 3; ++cx)
    for (int cz = -4; cz <= 3; ++cz)
      provider.set_chunk(cx, cz, static_cast<BlockStateId>(1000 + (cx + 8) * 100 +
                                                           (cz + 8)));

  ProjectionConfig config;
  config.view_distance = 10;  // (10 + 2)² = 144 slots
  config.chunk_height = 32;
  config.min_y = 0;
  ProjectionCache cache(provider, config);
  CHECK(cache.chunk_capacity() == 144);

  std::size_t reads = 0;
  std::size_t hits = 0;
  bool states_ok = true;
  for (int z = -50; z < 50; ++z) {
    for (int x = -50; x < 50; ++x) {
      const BlockPos pos{x, 5, z};
      const auto read = cache.get_block(7, pos);
      ++reads;
      if (read.hit)
        ++hits;
      if (!read.loaded || read.state != expected_at(provider, pos))
        states_ok = false;
    }
  }
  CHECK(states_ok);
  CHECK(reads == 10000);
  CHECK(provider.loads == 64);
  CHECK(cache.chunk_loads() == 64);
  CHECK(hits * 100 >= reads * 99);
  CHECK(cache.chunk_loads() * 100 <= reads);  // ≤ 1% provider loads
  CHECK(cache.misses() == 64);
  std::printf("scan: %zu reads, %zu hits (%.2f%%), %d chunk loads (%.2f%%)\n",
              reads, hits, 100.0 * static_cast<double>(hits) / reads,
              provider.loads,
              100.0 * static_cast<double>(provider.loads) / reads);
}

void check_read_speed() {
  FakeProvider provider(32);
  for (int cx = -4; cx <= 3; ++cx)
    for (int cz = -4; cz <= 3; ++cz)
      provider.set_chunk(cx, cz, 1000);
  ProjectionConfig config;
  config.view_distance = 10;
  config.chunk_height = 32;
  config.min_y = 0;
  ProjectionCache cache(provider, config);

  // Warm every chunk first, so the timed loop is the hit path.
  for (int cx = -4; cx <= 3; ++cx)
    for (int cz = -4; cz <= 3; ++cz)
      CHECK(cache.get_block(7, BlockPos{cx * 16 + 8, 4, cz * 16 + 8}).loaded);

  std::uint64_t rng = 0x2545F4914F6CDD1Dull;
  const auto next = [&rng]() {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
  };
  constexpr int kReads = 65536;
  std::uint64_t sum = 0;
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < kReads; ++i) {
    const int x = -50 + static_cast<int>(next() % 100);
    const int z = -50 + static_cast<int>(next() % 100);
    const auto read = cache.get_block(7, BlockPos{x, 5, z});
    sum += read.state;
  }
  const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                           std::chrono::steady_clock::now() - start)
                           .count();
  const double milliseconds = static_cast<double>(elapsed) / 1000.0;
  CHECK(sum != 0);
  CHECK(milliseconds <= 200.0);
  std::printf("speed: %d reads in %.2f ms (%.0f ns/read)\n", kReads,
              milliseconds, milliseconds * 1e6 / kReads);
}

void check_invalidate_reloads() {
  FakeProvider provider(16);
  provider.set_chunk(2, 3, 500, 1);
  ProjectionConfig config;
  config.view_distance = 2;
  config.chunk_height = 16;
  config.min_y = 0;
  ProjectionCache cache(provider, config);

  const BlockPos pos{2 * 16 + 1, 3, 3 * 16 + 2};
  const auto before = cache.get_block(1, pos);
  CHECK(before.loaded && before.state == expected_at(provider, pos));

  provider.set_chunk(2, 3, 900, 2);  // the engine changed the chunk
  cache.invalidate_chunk(1, ChunkPos{2, 3});
  const auto after = cache.get_block(1, pos);
  CHECK(after.loaded);
  CHECK(after.state == expected_at(provider, pos));
  CHECK(after.state == 900 + 3 * 1000 + 2 * 20 + 1);
  std::printf("invalidate: old %u, new %u\n", before.state, after.state);
}

// A provider that has not caught up with the required generation is not
// served, even though it still has the old block in its buffer.
void check_stale_generation_fails_closed() {
  FakeProvider provider(16);
  provider.set_chunk(5, 5, 700, 3);
  ProjectionConfig config;
  config.view_distance = 2;
  config.chunk_height = 16;
  config.min_y = 0;
  ProjectionCache cache(provider, config);

  const BlockPos pos{5 * 16, 1, 5 * 16};
  CHECK(cache.get_block(4, pos).loaded);
  // The engine wrote to the chunk, so the cache requires a generation newer
  // than the one the provider has served; the provider has not caught up.
  cache.invalidate_chunk(4, ChunkPos{5, 5});
  const auto stale = cache.get_block(4, pos);
  CHECK(!stale.loaded);
  CHECK(!stale.hit);
  CHECK(stale.state == kUnloadedBlockState);

  provider.set_chunk(5, 5, 800, 4);  // the provider catches up
  const auto fresh = cache.get_block(4, pos);
  CHECK(fresh.loaded);
  CHECK(fresh.state == 800 + 1000);
  CHECK(provider.loads == 3);  // first load, stale reload, fresh reload
  std::printf("stale: refused generation 3, served generation 4\n");
}

void check_eviction_bound() {
  FakeProvider provider(8);
  for (int cx = -6; cx <= 6; ++cx)
    for (int cz = -6; cz <= 6; ++cz)
      provider.set_chunk(cx, cz, static_cast<BlockStateId>(200 + (cx + 8) * 10 +
                                                           (cz + 8)));
  ProjectionConfig config;
  config.view_distance = 0;
  config.chunk_capacity = 8;
  config.chunk_height = 8;
  config.min_y = 0;
  ProjectionCache cache(provider, config);
  CHECK(cache.chunk_capacity() == 8);

  bool correct = true;
  bool bounded = true;
  for (int cx = -6; cx <= 6; ++cx) {
    for (int cz = -6; cz <= 6; ++cz) {
      const BlockPos pos{cx * 16 + 3, 2, cz * 16 + 7};
      const auto read = cache.get_block(9, pos);
      if (!read.loaded || read.state != expected_at(provider, pos))
        correct = false;
      if (cache.resident_chunks() > cache.chunk_capacity())
        bounded = false;
    }
  }
  CHECK(correct);
  CHECK(bounded);
  CHECK(cache.resident_chunks() <= 8);
  CHECK(provider.loads == 169);
  std::printf("eviction: %d chunks read through %zu slots, %d loads\n", 169,
              cache.chunk_capacity(), provider.loads);
}

void check_negative_coordinates() {
  FakeProvider provider(16);
  provider.set_chunk(-1, -1, 300, 1);
  ProjectionConfig config;
  config.view_distance = 2;
  config.chunk_height = 16;
  config.min_y = 0;
  ProjectionCache cache(provider, config);

  const ChunkPos chunk = ProjectionCache::chunk_of(BlockPos{-1, 0, -1});
  CHECK(chunk.x == -1);
  CHECK(chunk.z == -1);
  CHECK(ProjectionCache::chunk_of(BlockPos{-16, 0, -17}).x == -1);
  CHECK(ProjectionCache::chunk_of(BlockPos{-16, 0, -17}).z == -2);

  const BlockPos pos{-1, 2, -1};
  const auto first = cache.get_block(3, pos);
  const auto second = cache.get_block(3, pos);
  CHECK(first.loaded);
  CHECK(first.state == expected_at(provider, pos));
  CHECK(second.hit && second.state == first.state);
  CHECK(provider.last.x == -1 && provider.last.z == -1);
  std::printf("negative: block -1,-1 read from chunk -1,-1\n");
}

void check_unloaded_and_bounds() {
  FakeProvider provider(16);
  ProjectionConfig config;
  config.view_distance = 2;
  config.chunk_height = 16;
  config.min_y = 0;
  ProjectionCache cache(provider, config);

  const auto above = cache.get_block(1, BlockPos{0, 16, 0});
  CHECK(!above.loaded);
  CHECK(!above.hit);
  CHECK(above.state == kUnloadedBlockState);

  const auto below = cache.get_block(1, BlockPos{0, -1, 0});
  CHECK(!below.loaded);

  // The provider has no chunks at all here, so a in-range read also fails
  // closed and leaves no stale block behind.
  const auto missing = cache.get_block(1, BlockPos{0, 0, 0});
  CHECK(!missing.loaded);
  CHECK(missing.state == kUnloadedBlockState);
  CHECK(provider.missing == 1);
  std::printf("bounds: out-of-range and missing chunks fail closed\n");
}

}  // namespace

int main() {
  check_scan_hit_rate();
  check_read_speed();
  check_invalidate_reloads();
  check_stale_generation_fails_closed();
  check_eviction_bound();
  check_negative_coordinates();
  check_unloaded_and_bounds();
  if (failures != 0) {
    std::fprintf(stderr, "world_projection_cache: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("world_projection_cache: all checks passed\n");
  return 0;
}
