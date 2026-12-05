// SPDX-License-Identifier: GPL-3.0-or-later

#include "chunk_store.h"

#include <algorithm>

namespace mc::client {

std::uint64_t ChunkStore::key(int cx, int cz) {
  return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(cx)) << 32) |
         static_cast<std::uint32_t>(cz);
}

const DecodedChunk* ChunkStore::find(int cx, int cz) const {
  const auto it = chunks_.find(key(cx, cz));
  return it == chunks_.end() ? nullptr : &it->second;
}

bool ChunkStore::insert(DecodedChunk chunk) {
  const std::uint64_t at = key(chunk.x, chunk.z);
  const auto [it, inserted] = chunks_.insert_or_assign(at, std::move(chunk));
  (void)it;
  if (inserted)
    keys_dirty_ = true;
  return inserted;
}

bool ChunkStore::erase(int cx, int cz) {
  const bool removed = chunks_.erase(key(cx, cz)) > 0;
  if (removed)
    keys_dirty_ = true;
  return removed;
}

std::vector<std::pair<int, int>> ChunkStore::prune(int cx, int cz, int radius) {
  std::vector<std::pair<int, int>> dropped;
  if (radius < 0)
    radius = 0;
  for (auto it = chunks_.begin(); it != chunks_.end();) {
    const DecodedChunk& chunk = it->second;
    if (std::abs(chunk.x - cx) > radius || std::abs(chunk.z - cz) > radius) {
      dropped.emplace_back(chunk.x, chunk.z);
      it = chunks_.erase(it);
    } else {
      ++it;
    }
  }
  if (!dropped.empty()) {
    // Deterministic order: the caller invalidates neighbours in the same order,
    // so the dirty list (and therefore the mesh) does not depend on hash order.
    std::sort(dropped.begin(), dropped.end());
    keys_dirty_ = true;
  }
  return dropped;
}

const std::vector<std::pair<int, int>>& ChunkStore::keys() const {
  if (keys_dirty_) {
    keys_.clear();
    keys_.reserve(chunks_.size());
    for (const auto& [at, chunk] : chunks_) {
      (void)at;
      keys_.emplace_back(chunk.x, chunk.z);
    }
    std::sort(keys_.begin(), keys_.end());
    keys_dirty_ = false;
  }
  return keys_;
}

int ChunkStore::sections() const {
  int total = 0;
  for (const auto& [at, chunk] : chunks_) {
    (void)at;
    total += static_cast<int>(chunk.sections.size());
  }
  return total;
}

int ChunkStore::id_at(int wx, int wy, int wz) const {
  const DecodedChunk* chunk = find(wx >> 4, wz >> 4);
  if (chunk == nullptr)
    return -1;
  const int index = (wy >> 4) - chunk->min_section_y;
  if (index < 0 || index >= static_cast<int>(chunk->sections.size()))
    return -1;
  const DecodedSection& section = chunk->sections[static_cast<std::size_t>(index)];
  // A section sent as one palette entry has no cell buffer: every cell in it is
  // that entry (air, usually).
  if (section.cells.empty())
    return section.palette.empty() ? -1 : section.palette[0];
  const std::uint16_t slot =
      section.cells[static_cast<std::size_t>((wy & 15) * 256 + (wz & 15) * 16 + (wx & 15))];
  if (slot >= section.palette.size())
    return -1;
  return section.palette[slot];
}

bool ChunkStore::set_state(int wx, int wy, int wz, int32_t state_id) {
  const auto it = chunks_.find(key(wx >> 4, wz >> 4));
  if (it == chunks_.end())
    return false;
  DecodedChunk& chunk = it->second;
  const int index = (wy >> 4) - chunk.min_section_y;
  if (index < 0 || index >= static_cast<int>(chunk.sections.size()))
    return false;
  DecodedSection& section = chunk.sections[static_cast<std::size_t>(index)];
  if (section.cells.empty()) {
    // A section the server sent as one palette entry carries no cell buffer.
    // The first block update into it is what needs one, so materialise it at
    // the id the section already holds (air, usually) instead of dropping the
    // update: a block placed in open air is as real as one in a cave, and the
    // mesher and the collision query have to see it.
    if (section.palette.empty())
      section.palette.push_back(0);
    if (section.palette.size() != 1)
      return false;
    section.cells.assign(kCellsPerSection, 0);
  }
  const std::size_t cell =
      static_cast<std::size_t>((wy & 15) * 256 + (wz & 15) * 16 + (wx & 15));
  const std::uint16_t slot = section.cells[cell];
  if (slot < section.palette.size() && section.palette[slot] == state_id)
    return false;
  std::uint16_t next = slot;
  if (slot >= section.palette.size() || section.palette[slot] != state_id) {
    next = 0;
    while (next < section.palette.size() && section.palette[next] != state_id)
      ++next;
    if (next == section.palette.size()) {
      if (next >= 0xFFFFu)
        return false; // a u16 index cannot name another palette entry
      section.palette.push_back(state_id);
    }
  }
  section.cells[cell] = next;
  return true;
}

void ChunkStore::clear() {
  chunks_.clear();
  keys_.clear();
  keys_dirty_ = true;
}

} // namespace mc::client
