// SPDX-License-Identifier: GPL-3.0-or-later
//
// Abstract world interface for chunk loading and mutation.  Both AnvilWorld
// (disk-backed) and MemoryWorld (in-memory for the void/flat mode) implement
// this so SessionSettings can hold either.
#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "world/chunk.h"
#include "world/container.h"

namespace mc::world {

// `world/light.h`'s LightLayer, forward-declared because that header includes
// this one (through world/anvil.h). The underlying type is spelled the same in
// both places, so the two declarations are the same type.
enum class LightLayer : uint8_t;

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

  // `LevelReader.getHeight(Heightmap.Types.MOTION_BLOCKING, x, z)`: the y one
  // past the highest motion-blocking block of the column (the dimension's min
  // build height for an all-air column, which is what `Heightmap` answers with
  // no entry). This is `Level.canSeeSky`'s and therefore
  // `Level.precipitationAt`'s second question: rain reaches a cell only at or
  // above the column's height. The weather tick asks it per sampled column and
  // fire's `isRainingAt` per neighbour, so worlds that can answer from a loaded
  // column override the default, which copies the whole column.
  virtual int motion_blocking_height(int x, int z) const {
    const int cx = x >= 0 ? x / 16 : (x - 15) / 16;
    const int cz = z >= 0 ? z / 16 : (z - 15) / 16;
    const auto chunk = load_chunk(cx, cz);
    if (!chunk)
      return min_section_y() * 16;
    return chunk_motion_blocking_height(*chunk, x - cx * 16, z - cz * 16);
  }

  // `LevelReader.getHeight(Heightmap.Types.WORLD_SURFACE, x, z)`: the y one past
  // the highest non-air block of the column. Natural spawning's random position
  // is drawn up to it (`NaturalSpawner.getRandomPosWithin`), which is the only
  // caller — a plant therefore raises the ceiling where the motion-blocking map
  // does not. The default goes through load_chunk like the other fallbacks.
  virtual int world_surface_height(int x, int z) const {
    const int cx = x >= 0 ? x / 16 : (x - 15) / 16;
    const int cz = z >= 0 ? z / 16 : (z - 15) / 16;
    const auto chunk = load_chunk(cx, cz);
    if (!chunk)
      return min_section_y() * 16;
    return chunk_world_surface_height(*chunk, x - cx * 16, z - cz * 16);
  }

  // `Level.getRawBrightness(pos, skyDarken)` = `max(blockLight, skyLight -
  // skyDarken)`, from the chunk's own light arrays. This is the crop's growth
  // gate (`CropBlock.randomTick` asks it per sampled cell), and it is the one
  // question the random-tick pass asks about light, so a world that owns a
  // column cache should override the default, which copies the whole column.
  //
  // A cell outside a loaded column reads 0 on both layers, which is what an
  // unlit, ungenerated world answers: nothing grows there either way.
  //
  // Defined out of line (world/world_light.cpp) because the read it needs is the
  // light engine's, and `world/light.h` cannot be included here: it includes
  // `world/anvil.h`, which includes this header.
  virtual int raw_brightness(int x, int y, int z, int sky_darken) const;

  // `Level.getBrightness(LightLayer, pos)`: one layer's own value at a cell, 0
  // on both layers outside a loaded column. This is the read the natural
  // spawner's light gate asks (world/mob_spawn.h): a monster wants the *sky*
  // layer's own value (not the darkened blend) and the block layer under the
  // dimension's limit, and an animal wants the raw brightness with no darkening
  // at all. Same default and same "override me" note as `raw_brightness`, and
  // also defined out of line for the same reason.
  virtual int light_level(LightLayer layer, int x, int y, int z) const;

  // Does chunk (cx, cz) carry light of its own — a light array in any of its
  // sections? A column read from disk answers with whatever the file stored; a
  // column this server created answers false until the light engine computes it
  // (world/world_light.h). The chunk-send path asks this so a chunk is lit once
  // rather than on every send, so a world that owns a column cache should answer
  // from it: the default copies the whole column.
  virtual bool has_chunk_light(int cx, int cz) const {
    const auto chunk = load_chunk(cx, cz);
    return chunk && chunk_has_light(*chunk);
  }

  // `LevelChunkSection.isRandomlyTicking()` for every section of chunk
  // (cx, cz), as a bitmask over that chunk's section *indices* (bit i = the
  // section at `min_section_y() + i`; the overworld's 24 sections fit in the
  // low 64 bits, and nothing above is ever set). The random-tick pass
  // (world/random_tick.h) asks this for every chunk in every player's view on
  // every tick, so an implementation that owns a column cache should answer
  // from it: the default copies the whole column.
  virtual uint64_t random_tick_sections(int cx, int cz) const {
    const int sections = section_count();
    if (sections <= 0)
      return 0;
    const auto chunk = load_chunk(cx, cz);
    if (!chunk)
      return 0;
    uint64_t mask = 0;
    const int count = std::min(sections, 64);
    for (int i = 0; i < count; ++i) {
      if (static_cast<size_t>(i) < chunk->sections.size() &&
          chunk->sections[static_cast<size_t>(i)].random_tick_blocks > 0)
        mask |= (1ull << i);
    }
    return mask;
  }

  // `Level.getBiome(pos).value()`: the biome name at a position, i.e. what the
  // chunk's biome container carries there. Precipitation is a property of that
  // biome (world/biome_table.h), which is what makes rain fall in one place and
  // not another — and what makes a world of `minecraft:the_void` (the default
  // in-memory world) weather-proof by definition.
  virtual std::string biome_name_at(int x, int y, int z) const {
    const int cx = x >= 0 ? x / 16 : (x - 15) / 16;
    const int cz = z >= 0 ? z / 16 : (z - 15) / 16;
    const auto chunk = load_chunk(cx, cz);
    if (!chunk)
      return "minecraft:the_void";
    return chunk_biome_at(*chunk, x - cx * 16, y, z - cz * 16);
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
