// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace mc::server {

using ViewChunks = std::vector<std::pair<int, int>>;

// One player's contribution to the ticked view square, in the form that
// decides the set: position chunk plus view distance (not identity/name).
struct ViewChunkKey {
  int cx = 0;
  int cz = 0;
  int distance = 0;

  bool operator==(const ViewChunkKey& other) const {
    return cx == other.cx && cz == other.cz && distance == other.distance;
  }
  bool operator<(const ViewChunkKey& other) const {
    if (cx != other.cx)
      return cx < other.cx;
    if (cz != other.cz)
      return cz < other.cz;
    return distance < other.distance;
  }
};

// A single-entry memo for the sorted, deduplicated set of chunks covered by all
// players' view squares. The cached set is immutable and handed out by shared
// pointer, so a tick can walk it without copying and a concurrent rebuild can
// swap in a new set while an older tick still holds the previous one. Memory is
// bounded by the current key list plus one view set (largest covered square).
class ViewChunkCache {
public:
  std::shared_ptr<const ViewChunks> chunks_for(std::vector<ViewChunkKey> keys) {
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    std::lock_guard<std::mutex> lock(mu_);
    if (chunks_ && keys == keys_) {
      ++hits_;
      return chunks_;
    }
    ++misses_;
    auto chunks = std::make_shared<ViewChunks>();
    std::size_t count = 0;
    for (const ViewChunkKey& key : keys) {
      if (key.distance < 0)
        continue;
      const std::size_t side = static_cast<std::size_t>(2 * key.distance + 1);
      count += side * side;
    }
    chunks->reserve(count);
    for (const ViewChunkKey& key : keys) {
      if (key.distance < 0)
        continue;
      for (int dx = -key.distance; dx <= key.distance; ++dx)
        for (int dz = -key.distance; dz <= key.distance; ++dz)
          chunks->emplace_back(key.cx + dx, key.cz + dz);
    }
    std::sort(chunks->begin(), chunks->end());
    chunks->erase(std::unique(chunks->begin(), chunks->end()), chunks->end());
    keys_ = std::move(keys);
    chunks_ = std::move(chunks);
    return chunks_;
  }

  void clear() {
    std::lock_guard<std::mutex> lock(mu_);
    keys_.clear();
    chunks_.reset();
  }

  std::uint64_t hits() const {
    std::lock_guard<std::mutex> lock(mu_);
    return hits_;
  }
  std::uint64_t misses() const {
    std::lock_guard<std::mutex> lock(mu_);
    return misses_;
  }

private:
  mutable std::mutex mu_;
  std::vector<ViewChunkKey> keys_;
  std::shared_ptr<const ViewChunks> chunks_;
  std::uint64_t hits_ = 0;
  std::uint64_t misses_ = 0;
};

} // namespace mc::server
