// SPDX-License-Identifier: GPL-3.0-or-later
//
// See world/world_light.h for what this is and where its boundary sits.
#include "world/world_light.h"

#include <algorithm>
#include <atomic>
#include <optional>
#include <utility>

namespace mc::world {
namespace {

int words_for(int bits) {
  return std::max(1, (bits + 63) / 64);
}

bool set_bit(std::vector<uint64_t>& words, int bit) {
  const int word = bit / 64;
  if (word < 0 || word >= static_cast<int>(words.size()))
    return false;
  const uint64_t mask = 1ULL << (bit % 64);
  if (words[static_cast<size_t>(word)] & mask)
    return false;
  words[static_cast<size_t>(word)] |= mask;
  return true;
}

bool get_bit(const std::vector<uint64_t>& words, int bit) {
  const int word = bit / 64;
  if (word < 0 || word >= static_cast<int>(words.size()))
    return false;
  return (words[static_cast<size_t>(word)] & (1ULL << (bit % 64))) != 0;
}

// The light a chunk holds now, per section: the diff's "before" side.
std::vector<std::optional<std::vector<uint8_t>>> snapshot_light(const Chunk& chunk,
                                                               LightLayer layer) {
  std::vector<std::optional<std::vector<uint8_t>>> out(chunk.sections.size());
  for (size_t i = 0; i < chunk.sections.size(); ++i)
    out[i] = layer == LightLayer::kSky ? chunk.sections[i].sky_light
                                       : chunk.sections[i].block_light;
  return out;
}

// What a recompute moved, in packet terms, against the snapshot taken before it.
//
// A section whose light is **absent** and one whose light is an all-zero array
// are the same thing to everyone downstream: the engine drops an all-zero array
// rather than storing it, the chunk encoder writes both as an empty section, and
// the client paints both as dark. So they compare equal here — a section that was
// absent and is absent again has not moved, which is what makes a relight of an
// unchanged column report nothing at all (and a `light_update` with nothing to
// say send no packet). Comparing them as different was this module's own first
// bug: it made every relight of a chunk that carries no light at all look like it
// had changed every section in the column.
LightChange diff_light(const Chunk& chunk,
                       const std::vector<std::optional<std::vector<uint8_t>>>& before_sky,
                       const std::vector<std::optional<std::vector<uint8_t>>>& before_block) {
  const LightSectionRange range = chunk_light_section_range(chunk);
  LightChange change;
  change.first_section_y = range.first_section_y;
  change.slot_count = std::min(range.count, 63); // the packet's masks are one uint64 here
  change.sky_changed.assign(static_cast<size_t>(words_for(change.slot_count)), 0);
  change.block_changed.assign(static_cast<size_t>(words_for(change.slot_count)), 0);
  const std::vector<uint8_t> zeros(kLightArrayBytes, 0);
  const auto differs = [&zeros](const std::optional<std::vector<uint8_t>>& was,
                                const std::optional<std::vector<uint8_t>>& now) {
    const std::vector<uint8_t>& a = was ? *was : zeros;
    const std::vector<uint8_t>& b = now ? *now : zeros;
    return a != b;
  };
  const int count = static_cast<int>(chunk.sections.size());
  for (int slot = 0; slot < change.slot_count; ++slot) {
    const int index = range.first_section_y + slot - chunk.min_section_y;
    if (index < 0 || index >= count)
      continue; // the range's two padding sections, which this engine never lights
    const Section& section = chunk.sections[static_cast<size_t>(index)];
    if (differs(before_sky[static_cast<size_t>(index)], section.sky_light))
      set_bit(change.sky_changed, slot);
    if (differs(before_block[static_cast<size_t>(index)], section.block_light))
      set_bit(change.block_changed, slot);
  }
  return change;
}

// The overworld day timeline's `SKY_LIGHT_LEVEL` multiply track
// (`Timelines.OVERWORLD_DAY`): keyframes at 133/11867 ticks of 1.0 and at
// 13670/22330 of 0.26666668, LINEAR easing, period 24000. Returned as the
// *factor* the attribute's base 15 is multiplied by.
float day_sky_light_factor(int64_t world_time) {
  const int64_t period = 24000;
  const int64_t s = ((world_time % period) + period) % period;
  const float night = 0.26666668f;
  const auto lerp = [](float a, float from, float to) { return from + a * (to - from); };
  // The baked segments, in sampler order: the wrap, then the four keyframes.
  if (s < 133) // [22330 - 24000, 133)
    return lerp(static_cast<float>(s + 1670) / 1803.0f, night, 1.0f);
  if (s < 11867)
    return 1.0f;
  if (s < 13670) // the dusk ramp
    return lerp(static_cast<float>(s - 11867) / 1803.0f, 1.0f, night);
  if (s < 22330)
    return night;
  // [22330, 24000): the dawn ramp, back up to the first keyframe.
  return lerp(static_cast<float>(s - 22330) / 1803.0f, night, 1.0f);
}

} // namespace

int sky_darken_for(int64_t world_time, float rain_level, float thunder_level) {
  float level = 15.0f * day_sky_light_factor(world_time);
  // `WeatherAttributes.addLayer`: the rain entry is applied with the *rain*
  // level net of the thunder level, the thunder entry with the thunder level,
  // and each is `FloatModifier.ALPHA_BLEND` (blend the attribute's own 4.0 in
  // by 0.3125 / 0.52734375) followed by a lerp of the result by the level.
  const float rain = rain_level - thunder_level;
  if (rain > 0.0f) {
    const float rain_value = level + 0.3125f * (4.0f - level);
    level = level + rain * (rain_value - level);
  }
  if (thunder_level > 0.0f) {
    const float thunder_value = level + 0.52734375f * (4.0f - level);
    level = level + thunder_level * (thunder_value - level);
  }
  return static_cast<int>(15.0f - level);
}

int WorldInterface::raw_brightness(int x, int y, int z, int sky_darken) const {
  const int cx = x >= 0 ? x / 16 : (x - 15) / 16;
  const int cz = z >= 0 ? z / 16 : (z - 15) / 16;
  const auto chunk = load_chunk(cx, cz);
  if (!chunk)
    return 0;
  return chunk_raw_brightness(*chunk, x - cx * 16, y, z - cz * 16, sky_darken);
}

int WorldInterface::light_level(LightLayer layer, int x, int y, int z) const {
  const int cx = x >= 0 ? x / 16 : (x - 15) / 16;
  const int cz = z >= 0 ? z / 16 : (z - 15) / 16;
  const auto chunk = load_chunk(cx, cz);
  if (!chunk)
    return 0;
  return chunk_light_level(*chunk, x - cx * 16, y, z - cz * 16, layer);
}

LightSectionRange chunk_light_section_range(const Chunk& chunk) {
  // `LevelLightEngine`: `getMinLightSection()` is the world's minimum section
  // minus one and `getLightSectionCount()` is the section count *plus two*, so
  // the light sections are `[min - 1, min + count]` inclusive and a light
  // packet's index `i` names the section at `min - 1 + i`
  // (`ChunkHolder.sectionLightChanged`, which accepts any index in that range).
  //
  // This is deliberately wider than the range a *chunk* packet carries. The
  // captured 26.2 body for the ow3 fixture proves the chunk packet's own light
  // data covers only the sections the level holds a data layer for — that chunk
  // names 12 of its 26 (sky slots 0..11, real from slot 8) — because a section
  // the light engine never touched has no data layer and is in no mask at all.
  // An *update* is not so constrained: it may name any section in the engine's
  // range, which is what relighting a chunk we lit ourselves has to do (every
  // section of it holds light, and the client was sent only the narrow range).
  // Only the index *base* has to agree between the two, and it does.
  LightSectionRange range;
  range.first_section_y = chunk.min_section_y - 1;
  range.count = static_cast<int>(chunk.sections.size()) + 2;
  return range;
}

bool LightChange::any() const {
  for (const uint64_t w : sky_changed)
    if (w != 0)
      return true;
  for (const uint64_t w : block_changed)
    if (w != 0)
      return true;
  return false;
}

bool LightChange::sky_at(int slot) const {
  return get_bit(sky_changed, slot);
}

bool LightChange::block_at(int slot) const {
  return get_bit(block_changed, slot);
}

void copy_chunk_light(const Chunk& from, Chunk& to) {
  const size_t count = std::min(from.sections.size(), to.sections.size());
  for (size_t i = 0; i < count; ++i) {
    to.sections[i].sky_light = from.sections[i].sky_light;
    to.sections[i].block_light = from.sections[i].block_light;
  }
}

// The 3x3 region a chunk is computed over, held as an object so a caller can
// build it *before* taking a live reference to the centre chunk: the world's
// own rule is that a `modify_chunk` reference lasts only until the next world
// operation, and loading the neighbours is one.
class LightRegionRing {
public:
  LightRegionRing(int cx, int cz, const WorldInterface& world) {
    region_.centre_x = cx;
    region_.centre_z = cz;
    neighbours_.reserve(8);
    for (int dz = -1; dz <= 1; ++dz) {
      for (int dx = -1; dx <= 1; ++dx) {
        if (dx == 0 && dz == 0)
          continue;
        auto neighbour = world.load_chunk(cx + dx, cz + dz);
        if (!neighbour)
          continue;
        neighbours_.push_back(std::move(*neighbour));
        region_.set(dx, dz, &neighbours_.back());
      }
    }
  }

  void bind_centre(Chunk& centre) { region_.set(0, 0, &centre); }
  LightRegion& region() { return region_; }

private:
  std::vector<Chunk> neighbours_;
  LightRegion region_;
};

LightChange compute_light_against(Chunk& chunk, const WorldInterface& world) {
  LightChange change;
  if (chunk.sections.empty())
    return change;

  LightRegionRing ring(chunk.x, chunk.z, world);
  ring.bind_centre(chunk);

  LightEnvironment env;
  env.min_y = chunk.min_section_y * 16;
  env.max_y = (chunk.min_section_y + static_cast<int>(chunk.sections.size())) * 16;
  env.region = &ring.region();

  // What the client has for this chunk is what the world holds now, so the diff
  // is against the arrays as they are, before the recompute.
  const std::vector<std::optional<std::vector<uint8_t>>> before_sky =
      snapshot_light(chunk, LightLayer::kSky);
  const std::vector<std::optional<std::vector<uint8_t>>> before_block =
      snapshot_light(chunk, LightLayer::kBlock);

  compute_chunk_light(chunk, env);
  return diff_light(chunk, before_sky, before_block);
}

LightChange relight_world_chunk(int cx, int cz, WorldInterface& world) {
  // The ring is loaded first and the live reference taken second: the reference
  // may not survive another world operation, and loading eight neighbours is
  // eight of them.
  LightRegionRing ring(cx, cz, world);
  auto ref = world.modify_chunk(cx, cz);
  if (!ref)
    return {};
  Chunk& chunk = ref->get();
  if (chunk.sections.empty())
    return {};
  chunk.x = cx;
  chunk.z = cz;
  ring.bind_centre(chunk);

  LightEnvironment env;
  env.min_y = chunk.min_section_y * 16;
  env.max_y = (chunk.min_section_y + static_cast<int>(chunk.sections.size())) * 16;
  env.region = &ring.region();

  const std::vector<std::optional<std::vector<uint8_t>>> before_sky =
      snapshot_light(chunk, LightLayer::kSky);
  const std::vector<std::optional<std::vector<uint8_t>>> before_block =
      snapshot_light(chunk, LightLayer::kBlock);

  compute_chunk_light(chunk, env);
  return diff_light(chunk, before_sky, before_block);
}

void LightWorld::note_write(int cx, int cz, int lx, int lz, bool whole_chunk) {
  // Vanilla re-lights a 3x3 *light section* region around a change; the same
  // reach in chunks is this one. A neighbour is only marked when the change is
  // within `kMaxLightLevel - 1` cells of it — a cell 15 steps away can only hold
  // 0, so it cannot move — which is what keeps a mid-chunk write at five chunks
  // (itself and the four face neighbours) instead of nine.
  const int reach = kMaxLightLevel - 1;
  std::lock_guard<std::mutex> lock(mu_);
  for (int dz = -1; dz <= 1; ++dz) {
    for (int dx = -1; dx <= 1; ++dx) {
      if (whole_chunk || (dx == 0 && dz == 0)) {
        dirty_.emplace(cx + dx, cz + dz);
        continue;
      }
      const int x_gap = dx > 0 ? 16 - lx : (dx < 0 ? lx + 1 : 0);
      const int z_gap = dz > 0 ? 16 - lz : (dz < 0 ? lz + 1 : 0);
      if (x_gap + z_gap <= reach)
        dirty_.emplace(cx + dx, cz + dz);
    }
  }
}

std::vector<std::pair<int, int>> LightWorld::take_dirty_chunks() {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<std::pair<int, int>> out(dirty_.begin(), dirty_.end());
  dirty_.clear();
  return out;
}

} // namespace mc::world
