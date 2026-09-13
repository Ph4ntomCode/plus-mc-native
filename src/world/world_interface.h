// SPDX-License-Identifier: GPL-3.0-or-later
//
// Abstract world interface for chunk loading and mutation.  Both AnvilWorld
// (disk-backed) and MemoryWorld (in-memory for the void/flat mode) implement
// this so SessionSettings can hold either.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "world/chunk.h"
#include "world/container.h"

namespace mc::world {

class WorldInterface {
public:
  virtual ~WorldInterface() = default;

  // Load chunk at (cx, cz).  Returns nullopt when the chunk does not exist.
  virtual std::optional<Chunk> load_chunk(int cx, int cz) const = 0;

  // Mutable access to a chunk at (cx, cz).  If absent, generates/stores one.
  // The returned reference remains valid only until the next world operation;
  // callers must not hold it across yields.  New code should prefer the
  // atomic set_block_state below.
  virtual std::optional<std::reference_wrapper<Chunk>> modify_chunk(int cx, int cz) = 0;

  // Atomically sets a single block state in the named chunk.  Returns false
  // when the chunk or section does not exist / is out of range, or the state
  // could not be resolved.  Thread-safe — the world holds its own lock.
  virtual bool set_block_state(int cx, int cz, int x, int y, int z, const BlockStateKey& key) {
    // Default: load-modify under the world's modify_chunk lock.
    // Subclasses that can do better should override to avoid exposing refs.
    auto chunk_opt = modify_chunk(cx, cz);
    if (!chunk_opt)
      return false;
    return chunk_opt->get().set_block_state(x, y, z, key);
  }

  virtual int min_section_y() const = 0;
  virtual int section_count() const = 0;

  // Reads a single block state at world coordinates. `x`/`z` are the local
  // 0..15 coordinates inside chunk (cx, cz), `y` is absolute. Returns a
  // synthetic air state when the chunk/section/cell does not exist, so
  // callers never have to special-case ungenerated terrain (drops, redstone,
  // ...).
  //
  // The default implementation goes through load_chunk (which copies the
  // column); worlds that own a cache should override it with a direct read.
  virtual BlockStateKey get_block_state(int cx, int cz, int x, int y, int z) const {
    auto chunk = load_chunk(cx, cz);
    if (!chunk)
      return BlockStateKey{"minecraft:air", ""};
    return chunk->block_state_at(x, y, z);
  }

  // ---- block-backed containers (Phase 3 milestone C) ----------------------
  //
  // The live contents of a container, shared by every viewer of the position.
  // Created on first access and seeded from the chunk's persisted block-entity
  // record. Returns nullptr when the block does not host a container.
  virtual std::shared_ptr<BlockContainer> container_at(int /*x*/, int /*y*/, int /*z*/,
                                                       std::string_view /*block*/) {
    return nullptr;
  }
  // Marks the container at this position as changed so the next flush writes
  // its items back into the chunk's block-entity list. Cheap (no chunk copy on
  // the click path).
  virtual void mark_container_dirty(int /*x*/, int /*y*/, int /*z*/) {}

  // Persistence (Milestone E). Default no-ops for worlds that have no backing
  // store (e.g. MemoryWorld). AnvilWorld overrides to flush dirty chunks to
  // region files and level.dat atomically.
  virtual bool save_chunk(int /*cx*/, int /*cz*/) {
    return false;
  }
  virtual bool save_all() {
    return true;
  }
  virtual bool flush() {
    return save_all();
  }
};

} // namespace mc::world
