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
  // records. `state` is the block currently at the position: a chest whose
  // properties say `type=left|right` and whose other half is really there
  // resolves to the *combined* 54-slot container, like vanilla's
  // CompoundContainer. Returns nullptr when the block does not host a
  // container.
  virtual std::shared_ptr<BlockContainer> container_at(int /*x*/, int /*y*/, int /*z*/,
                                                       const BlockStateKey& /*state*/) {
    return nullptr;
  }
  // Marks the container at this position as changed so the next flush writes
  // its items back into the chunk's block-entity list. Cheap (no chunk copy on
  // the click path). A double chest marks both halves' chunks.
  virtual void mark_container_dirty(int /*x*/, int /*y*/, int /*z*/) {}

  // Detaches the part of the container at (x, y, z) that is about to be
  // destroyed, returning the stacks that lived in it so the caller can drop
  // them. A single container yields all of its slots. A double chest yields
  // only the broken half: the surviving half keeps its own items, in a fresh
  // container registered at the surviving position (vanilla drops the removed
  // block entity's contents and re-singles the neighbour). A container that
  // was never opened is read straight from its block entity. Returns empty
  // when `state` does not host a container.
  virtual std::vector<ItemStack> detach_container_part(int /*x*/, int /*y*/, int /*z*/,
                                                       const BlockStateKey& /*state*/) {
    return {};
  }

  // Every live container, as a snapshot the caller owns (the shared_ptrs keep
  // each one alive across the call, so the world lock is not held while a
  // caller walks them). The server's tick loop uses this to advance the
  // furnace family (milestone E); a world with no live containers returns none.
  virtual std::vector<std::shared_ptr<BlockContainer>> live_containers() const {
    return {};
  }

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
