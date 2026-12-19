// SPDX-License-Identifier: GPL-3.0-or-later
//
// The columns the client holds (Phase 14B step 5, the streaming world).
//
// A server streams a square of chunk columns around the player and keeps that
// square centred with a Set Chunk Cache Center packet as the player crosses a
// boundary. The client's half of that contract is this store: insert a column
// when its chunk data arrives, replace it when the server resends the same
// column, and **drop** every column outside the new centre + radius, because
// the server does not send a forget packet for them.
//
// Everything that reads the world goes through this one store — the mesher, its
// per-column neighbour lookups, and the player's collision query — so a block's
// drawn faces and its solidity can never disagree about what the client holds.
//
// Pure: no socket, no SDL, no atlas. `tests/client_stream_test.cpp` builds one
// by hand.

#pragma once

#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

#include "chunk_data.h"

namespace mc::client {

class ChunkStore {
public:
  // Chunk coordinates to a 64-bit key. Both halves are unsigned, so a negative
  // coordinate maps to its own key and (-1, 0) differs from (0, -1).
  static std::uint64_t key(int cx, int cz);

  // The column at (cx, cz), or null when the client holds none. The pointer is
  // invalidated by the next insert/erase, as with any container.
  const DecodedChunk* find(int cx, int cz) const;

  // Inserts the column, replacing one already held at the same coordinates (the
  // server resends a column whose blocks changed). Returns true when the column
  // was not held before.
  bool insert(DecodedChunk chunk);

  bool erase(int cx, int cz);

  // Drops every column farther than `radius` chunks (Chebyshev distance) from
  // (cx, cz) and returns the dropped coordinates in column order (x, then z), so
  // a caller can invalidate the neighbours of each in that same order.
  std::vector<std::pair<int, int>> prune(int cx, int cz, int radius);

  std::size_t size() const {
    return chunks_.size();
  }
  bool empty() const {
    return chunks_.empty();
  }

  // Held columns in meshing order: x, then z. Rebuilt lazily when the set
  // changes, so a frame that streams nothing pays one size compare.
  const std::vector<std::pair<int, int>>& keys() const;

  // Total sections across the held columns (a summary figure).
  int sections() const;

  // Palette id at a world cell, or -1 when no held column covers it. This is the
  // mesher's own cell lookup, so a face and a collision test see one world.
  int id_at(int wx, int wy, int wz) const;

  // Writes one cell of a held column — a server block update (14C). Returns true
  // when the cell actually changed and false when no held column covers it or it
  // already holds `state_id`. A state the section's palette does not carry is
  // appended to it: the client keeps cells as unpacked indices, so that costs one
  // push and no repacking. Only the column's own data changes; the caller is what
  // marks it (and its neighbours) dirty for the mesher.
  bool set_state(int wx, int wy, int wz, int state_id);

  void clear();

private:
  std::unordered_map<std::uint64_t, DecodedChunk> chunks_;
  mutable std::vector<std::pair<int, int>> keys_;
  mutable bool keys_dirty_ = true;
};

} // namespace mc::client
