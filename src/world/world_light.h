// SPDX-License-Identifier: GPL-3.0-or-later
//
// The light engine's bridge to a living world (Phase 4 milestone B).
//
// `world/light.h` computes one chunk's light from a caller-supplied
// `LightEnvironment`; this is the caller. It answers the three questions the
// engine has and the server has to answer for it:
//
//   * **where does the world come from?** `compute_light_against` loads the 3x3
//     chunks the engine reads, hands the engine a `LightRegion` over them so it
//     never takes a lock per cell, and writes the result into the chunk's own
//     arrays — the same arrays the chunk packet and the region file carry.
//   * **what moved?** `LightChange` is the diff of those arrays against what
//     they were, in *packet* terms: slot `i` is the light section at
//     `chunk_light_section_range(chunk).first_section_y + i`, which is exactly
//     the index the chunk packet's light masks use. So a `light_update` is built
//     from a change with no translation, and a chunk nobody touched produces no
//     packet at all.
//   * **which chunks does a write touch?** `LightWorld` wraps a `WorldInterface`
//     and records every chunk a block write can move light in — the tight
//     version of "light reaches 15 cells", so a write in the middle of a chunk
//     marks five chunks and not nine.
//
// The strategy is the whole-chunk recompute `world/light.h` documents: vanilla
// keeps section queues and re-lights only what a change reaches; this recomputes
// the chunk (and its neighbours, which is why they are marked too) and sends the
// sections that differ. Same picture, more work per change — measured, in the
// milestone's own notes, at roughly a tenth of a second for a full-height
// overworld chunk, which is why the server drains the set once a tick rather
// than per write.
#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "world/chunk.h"
#include "world/light.h"
#include "world/world_interface.h"

namespace mc::world {

// `Level.skyDarken`, which is `(int)(15.0f - SKY_LIGHT_LEVEL)` where the
// attribute is the dimension's base 15 multiplied by the overworld day
// timeline's track and then blended toward 4.0 by the weather's own levels
// (world/timeline/Timelines.java's OVERWORLD_DAY track, FloatModifier.MULTIPLY;
// WeatherAttributes.RAIN/THUNDER's ALPHA_BLEND entries, applied last — the layer
// order is `EnvironmentAttributeSystem.addDefaultLayers`).
//
// This is the term `Level.getRawBrightness(pos, 0)` subtracts from a cell's sky
// light, so it is what makes a field under open sky stop growing at night: at
// noon the darken is 0 (the sky reads its full 15), at night it is 11 (the sky
// reads 4, below `CropBlock`'s growth gate of 9).
//
// The track is sampled exactly as `KeyframeTrackSampler` bakes it: linear
// between keyframes, cyclic at 24000 ticks, with the wrap segment running from
// the last keyframe (22330, 0.26666668) at its own ticks minus the period to the
// first one (133, 1.0).
int sky_darken_for(int64_t world_time, float rain_level, float thunder_level);

// (`chunk_has_light` — world/chunk.h — is the "does this chunk carry light yet"
// half of the same milestone, since it is a question about a chunk rather than
// about a world.)
//
// The light sections a chunk packet or a `light_update` indexes into: vanilla's
// `LevelLightEngine` range, `[minSectionY - 1, minSectionY + sectionsCount]`.
// The two packets agree on the base and nothing else — see the definition in
// world_light.cpp for why the *count* here is wider than what the chunk packet
// itself carries.
struct LightSectionRange {
  int first_section_y = 0;
  int count = 0;
};
LightSectionRange chunk_light_section_range(const Chunk& chunk);

// What a recompute moved, in the packet's own indexing (slot 0 is the light
// section at `chunk_light_section_range(chunk).first_section_y`).
struct LightChange {
  int first_section_y = 0;
  int slot_count = 0;
  std::vector<uint64_t> sky_changed;   // bit i: this slot's sky light moved
  std::vector<uint64_t> block_changed; // and its block light

  bool any() const;
  bool sky_at(int slot) const;
  bool block_at(int slot) const;
};

// Recomputes `chunk`'s light in place, reading `world` for the 3x3 region around
// it. `chunk` must be the chunk at (`chunk.x`, `chunk.z`); only its own arrays
// are written.
LightChange compute_light_against(Chunk& chunk, const WorldInterface& world);

// The same, for a chunk the world owns: the world's chunk is recomputed and left
// holding the new light, and the diff (against what it held) comes back.
LightChange relight_world_chunk(int cx, int cz, WorldInterface& world);

// Copies the light arrays of `from` into `to` (one entry per section), for a
// caller that computed on a copy and wants the world to hold the result.
void copy_chunk_light(const Chunk& from, Chunk& to);

// A `WorldInterface` that records the chunks a block write can move light in, so
// the server can relight exactly those. Everything else is forwarded verbatim.
class LightWorld : public WorldInterface {
public:
  explicit LightWorld(std::shared_ptr<WorldInterface> inner) : inner_(std::move(inner)) {}

  // The chunks written to (or reached by a write) since the last drain.
  std::vector<std::pair<int, int>> take_dirty_chunks();
  // The world underneath, which is what the relight itself must go through:
  // `relight_world_chunk` calls `modify_chunk`, and calling it on *this* would
  // mark the chunk it is about to relight as dirty again, once per tick,
  // forever.
  const std::shared_ptr<WorldInterface>& inner() const { return inner_; }

  std::optional<Chunk> load_chunk(int cx, int cz) const override {
    return inner_->load_chunk(cx, cz);
  }
  std::optional<std::reference_wrapper<Chunk>> modify_chunk(int cx, int cz) override {
    auto ref = inner_->modify_chunk(cx, cz);
    if (ref)
      note_write(cx, cz, 0, 0, /*whole_chunk=*/true);
    return ref;
  }
  bool set_block_state(int cx, int cz, int x, int y, int z, const BlockStateKey& key) override {
    // The engine reads exactly two things about a cell: what it costs and what
    // it emits. A write that leaves both where they were cannot move any light,
    // so it does not mark anything — which is what keeps a floor of dirt over a
    // floor of stone (both opaque, neither emitting) free.
    const BlockStateKey before = inner_->get_block_state(cx, cz, x, y, z);
    if (!inner_->set_block_state(cx, cz, x, y, z, key))
      return false;
    if (light_dampening(before) != light_dampening(key) ||
        light_emission(before) != light_emission(key))
      note_write(cx, cz, x, z, /*whole_chunk=*/false);
    return true;
  }

  int min_section_y() const override { return inner_->min_section_y(); }
  int section_count() const override { return inner_->section_count(); }
  BlockStateKey get_block_state(int cx, int cz, int x, int y, int z) const override {
    return inner_->get_block_state(cx, cz, x, y, z);
  }
  int motion_blocking_height(int x, int z) const override {
    return inner_->motion_blocking_height(x, z);
  }
  int world_surface_height(int x, int z) const override {
    return inner_->world_surface_height(x, z);
  }
  uint64_t random_tick_sections(int cx, int cz) const override {
    return inner_->random_tick_sections(cx, cz);
  }
  bool has_chunk_light(int cx, int cz) const override {
    return inner_->has_chunk_light(cx, cz);
  }
  int raw_brightness(int x, int y, int z, int sky_darken) const override {
    return inner_->raw_brightness(x, y, z, sky_darken);
  }
  int light_level(LightLayer layer, int x, int y, int z) const override {
    return inner_->light_level(layer, x, y, z);
  }
  std::string biome_name_at(int x, int y, int z) const override {
    return inner_->biome_name_at(x, y, z);
  }
  std::shared_ptr<BlockContainer> container_at(int x, int y, int z,
                                               const BlockStateKey& state) override {
    return inner_->container_at(x, y, z, state);
  }
  void mark_container_dirty(int x, int y, int z) override {
    inner_->mark_container_dirty(x, y, z);
  }
  std::vector<ItemStack> detach_container_part(int x, int y, int z,
                                               const BlockStateKey& state) override {
    return inner_->detach_container_part(x, y, z, state);
  }
  std::vector<std::shared_ptr<BlockContainer>> live_containers() const override {
    return inner_->live_containers();
  }
  bool save_chunk(int cx, int cz) override { return inner_->save_chunk(cx, cz); }
  bool save_all() override { return inner_->save_all(); }
  bool flush() override { return inner_->flush(); }

private:
  void note_write(int cx, int cz, int lx, int lz, bool whole_chunk);

  std::shared_ptr<WorldInterface> inner_;
  std::mutex mu_;
  std::set<std::pair<int, int>> dirty_;
};

} // namespace mc::world
