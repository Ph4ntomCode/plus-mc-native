// SPDX-License-Identifier: GPL-3.0-or-later
#include "server/view_chunk_cache.h"

#include <atomic>
#include <cstdio>
#include <thread>
#include <vector>

namespace {
int failures = 0;
#define CHECK(cond)                                                                                \
  do {                                                                                             \
    if (!(cond)) {                                                                                 \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                         \
      ++failures;                                                                                  \
    }                                                                                              \
  } while (0)
} // namespace

int main() {
  using mc::server::ViewChunkCache;
  using mc::server::ViewChunkKey;
  ViewChunkCache cache;
  const auto first = cache.chunks_for({ViewChunkKey{0, 0, 1}, ViewChunkKey{0, 0, 1}});
  CHECK(first != nullptr);
  CHECK(first->size() == 9);
  CHECK(cache.hits() == 0 && cache.misses() == 1);
  // Sorted key order makes the memo independent of the player iteration order.
  const auto second = cache.chunks_for({ViewChunkKey{0, 0, 1}});
  CHECK(second == first);
  CHECK(cache.hits() == 1 && cache.misses() == 1);
  // A new view set swaps the memo; a holder of the previous set keeps a stable
  // immutable snapshot.
  const auto wider = cache.chunks_for({ViewChunkKey{0, 0, 2}, ViewChunkKey{5, 7, 0}});
  CHECK(wider != first);
  CHECK(wider->size() == 25 + 1);
  CHECK(first->size() == 9);
  CHECK(cache.hits() == 1 && cache.misses() == 2);
  // Deduplication across overlapping squares and negative distance treated as
  // no view.
  const auto overlap = cache.chunks_for(
      {ViewChunkKey{0, 0, 1}, ViewChunkKey{1, 0, 0}, ViewChunkKey{-1, -1, 0}});
  CHECK(overlap->size() == 9);
  const auto negative = cache.chunks_for({ViewChunkKey{-1, -1, 0}, ViewChunkKey{0, 0, -1}});
  CHECK(negative->size() == 1);

  cache.clear();
  const auto again = cache.chunks_for({ViewChunkKey{0, 0, 1}});
  CHECK(again != nullptr && again->size() == 9);
  CHECK(again != first); // clear drops the memo; old snapshot remains valid

  // Concurrent readers of the same key set share one immutable snapshot.
  ViewChunkCache concurrent;
  std::vector<std::shared_ptr<const mc::server::ViewChunks>> results(8);
  std::vector<std::thread> threads;
  for (size_t i = 0; i < results.size(); ++i)
    threads.emplace_back([&, i]() {
      results[i] = concurrent.chunks_for({ViewChunkKey{10, -5, 2}, ViewChunkKey{8, 1, 1}});
    });
  for (auto& t : threads)
    t.join();
  for (const auto& result : results) {
    CHECK(result != nullptr);
    CHECK(result == results[0]);
    CHECK(result->size() == results[0]->size());
  }
  CHECK(concurrent.misses() == 1);
  CHECK(concurrent.hits() == results.size() - 1);

  if (failures != 0) {
    std::fprintf(stderr, "view_chunk_cache_test: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("view_chunk_cache_test: all checks passed\n");
  return 0;
}
