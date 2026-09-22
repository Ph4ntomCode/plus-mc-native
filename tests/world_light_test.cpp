// SPDX-License-Identifier: GPL-3.0-or-later
//
// Unit tests for the light engine's bridge to a living world (Phase 4 milestone
// B): `world/world_light.h`.
//
// The engine's own arithmetic is light_test.cpp's business. What is tested here
// is everything between a *world* and that engine:
//
//   * `chunk_light_section_range` — the index base a `light_update` and a chunk
//     packet share, checked against the section index vanilla's own client-side
//     `LevelLightEngine` would give that slot;
//   * `LightWorld`'s write recording — which chunks a write marks, and which
//     writes mark nothing at all;
//   * `relight_world_chunk` over the fixture overworld column: the light it
//     writes into the world, the diff it reports against what the world held,
//     and its idempotence (a relight of an unchanged column reports nothing, so
//     a tick with no light-relevant write sends no packet);
//   * the production path's cost, measured on a real full-height overworld
//     column rather than a synthetic one, because that number is what the
//     server's per-tick budget in `src/server/session.cpp` is sized against;
//   * `sky_darken_for` — the clock-and-weather term of `Level.getRawBrightness`,
//     whose track and layer order come from the decompiled 26.2 timeline.
//
// Usage: world_light_test /path/to/tests/fixtures

#include "server/entity_packets.h"
#include "world/anvil.h"
#include "world/memory_world.h"
#include "world/world_light.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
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

mc::world::BlockStateKey key(const char* name, const char* props = "") {
  return mc::world::BlockStateKey{name, props};
}

// How many slots a change's mask names.
int named_slots(const std::vector<uint64_t>& words) {
  int n = 0;
  for (const uint64_t w : words)
    for (int bit = 0; bit < 64; ++bit)
      if ((w >> bit) & 1)
        ++n;
  return n;
}

// The section a world y falls in, by floor division — which is what
// `Chunk::cell_index_at` does, and what a plain `/` gets wrong for a negative y
// (half the overworld's height is below y = 0).
int section_of(int y) {
  return y >= 0 ? y / 16 : (y - 15) / 16;
}

// ---- the index base ---------------------------------------------------------

void test_section_range(const mc::world::Chunk& chunk) {
  std::printf("-- the light section range a packet indexes into\n");
  const mc::world::LightSectionRange range = mc::world::chunk_light_section_range(chunk);
  // `LevelLightEngine`: index 0 is the section *below* the world's minimum, and
  // the count is the section count plus two.
  CHECK(range.first_section_y == chunk.min_section_y - 1);
  CHECK(range.count == static_cast<int>(chunk.sections.size()) + 2);
  // The property a `light_update` depends on: a slot and the section its light
  // array came from have to be the same section. `light_test`'s own fixtures
  // read a slot's array through this arithmetic (`slot = section_y - first`),
  // and `make_light_update`'s is the inverse.
  for (int slot = 0; slot < range.count; ++slot) {
    const int section_y = range.first_section_y + slot;
    const int index = section_y - chunk.min_section_y;
    const bool inside = index >= 0 && index < static_cast<int>(chunk.sections.size());
    // Slot 0 and the last slot are the two sections outside the chunk's own
    // list — vanilla's padding, which this engine computes no light for.
    CHECK(inside == (slot > 0 && slot < range.count - 1));
  }
}

// ---- the recorder -----------------------------------------------------------

void test_write_recording() {
  std::printf("-- which writes mark which chunks\n");
  auto inner = std::make_shared<mc::world::MemoryWorld>();
  mc::world::LightWorld light(inner);

  // A write in the middle of a chunk reaches `kMaxLightLevel - 1` cells, so it
  // marks the chunk and all four face neighbours, not the four diagonals.
  CHECK(light.set_block_state(0, 0, 8, 64, 8, key("minecraft:glowstone")));
  std::vector<std::pair<int, int>> marked = light.take_dirty_chunks();
  CHECK(marked.size() == 5);
  const auto has = [&marked](int cx, int cz) {
    for (const auto& p : marked)
      if (p.first == cx && p.second == cz)
        return true;
    return false;
  };
  CHECK(has(0, 0) && has(1, 0) && has(-1, 0) && has(0, 1) && has(0, -1));
  CHECK(!has(1, 1) && !has(-1, -1));
  // Draining empties the set: the tick that drained it owes the relight, and a
  // second drain with no writes in between has nothing.
  CHECK(light.take_dirty_chunks().empty());

  // A write at a corner is near only *two* of its four neighbours: the cell at
  // local x = 0 is a full 16 cells from the chunk on its +x side, which is more
  // than light can carry (15 levels minus 1), so that neighbour is not marked —
  // and neither is the diagonal beyond it. The two it is near are.
  CHECK(light.set_block_state(0, 0, 0, 64, 0, key("minecraft:glowstone")));
  marked = light.take_dirty_chunks();
  CHECK(marked.size() == 4);
  const auto marked_has = [&marked](int cx, int cz) {
    for (const auto& p : marked)
      if (p.first == cx && p.second == cz)
        return true;
    return false;
  };
  CHECK(marked_has(0, 0) && marked_has(-1, 0) && marked_has(0, -1) && marked_has(-1, -1));
  CHECK(!marked_has(1, 0) && !marked_has(0, 1) && !marked_has(1, 1));
  light.take_dirty_chunks();
  // The mirror: at the far corner the +x and +z neighbours are the near ones.
  CHECK(light.set_block_state(0, 0, 15, 64, 15, key("minecraft:glowstone")));
  marked = light.take_dirty_chunks();
  CHECK(marked.size() == 4);
  CHECK(marked_has(0, 0) && marked_has(1, 0) && marked_has(0, 1) && marked_has(1, 1));
  light.take_dirty_chunks();

  // A write that cannot move any light marks nothing: an opaque block replaced
  // by another opaque block changes neither the dampening nor the emission of
  // its cell, so a floor of dirt over a floor of stone is free.
  CHECK(light.set_block_state(0, 0, 4, 64, 4, key("minecraft:stone")));
  light.take_dirty_chunks();
  CHECK(light.set_block_state(0, 0, 4, 64, 4, key("minecraft:dirt")));
  CHECK(light.take_dirty_chunks().empty());

  // But trading the same stone for something translucent, or for a source,
  // does mark: both halves of the engine's per-cell read moved.
  CHECK(light.set_block_state(0, 0, 4, 64, 4, key("minecraft:glass")));
  CHECK(!light.take_dirty_chunks().empty());
  CHECK(light.set_block_state(0, 0, 4, 64, 4, key("minecraft:torch", "torch_type=standing")));
  CHECK(!light.take_dirty_chunks().empty());

  // An unmodified world has no light of its own, and the in-memory world's
  // generated column is air: false until something computes it.
  CHECK(!light.has_chunk_light(0, 0));
}

// ---- relighting a real column ----------------------------------------------

void test_relight_against_a_real_chunk(const std::string& fixtures_dir) {
  std::printf("-- relighting the fixture overworld column\n");
  if (fixtures_dir.empty()) {
    std::printf("  SKIP no fixtures directory given on the command line\n");
    return;
  }
  const std::string region = fixtures_dir + "/ow3region";
  auto world = mc::world::AnvilWorld::open_region_dir(region);
  if (!world) {
    std::printf("  SKIP ow3region fixture missing (%s)\n", region.c_str());
    return;
  }
  auto light = std::make_shared<mc::world::LightWorld>(
      std::static_pointer_cast<mc::world::WorldInterface>(world));

  // The column came from disk with light, so the send path's "does it need
  // light" question answers yes and never computes anything for it.
  CHECK(light->has_chunk_light(-2, -1));

  // A relight of the column as it stands must move nothing: the engine is
  // deterministic, its answer for a chunk is a function of the world, so the
  // diff against the light already in the world is empty. This is the property
  // the server's tick relies on — a tick that touched no light marks nothing, and
  // a chunk that is marked but whose light does not move sends no packet.
  const auto started = std::chrono::steady_clock::now();
  const mc::world::LightChange first = mc::world::relight_world_chunk(-2, -1, *light->inner());
  const double ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
  std::printf("  (relight of chunk (-2,-1): %.1f ms, %d of %d sky slots moved, %d block)\n", ms,
              named_slots(first.sky_changed), first.slot_count, named_slots(first.block_changed));
  // Not an empty diff, and it should not be: this is the engine's answer for the
  // column against the light *vanilla* wrote to disk, and the fixture's
  // neighbours are missing (the region holds this one chunk), so the boundary
  // columns come out wrong and every section that contains one is named —
  // light_test.cpp prices that same boundary effect at 253 of 16,384 sky cells.
  // A section is named when any of its 4,096 cells moved, and a chunk's border
  // columns run the full height, so one bad column names its whole section.
  // What must hold is that the world's *own* light is a fixed point, which is
  // what the second relight below establishes: whatever the answer is, relighting
  // the same world twice reports nothing the second time, so a tick that changed
  // nothing sends no packet.
  const mc::world::LightChange second = mc::world::relight_world_chunk(-2, -1, *light->inner());
  CHECK(!second.any()); // the world now holds the engine's own answer: a relight is idempotent

  // The range the diff reports in is the packet's own: the fixture column's light
  // sections start one below the world's minimum, and the padding slots at either
  // end of that range are never named — this engine computes no light outside the
  // chunk's own sections, and it must not pretend otherwise.
  CHECK(first.sky_at(0) == false);
  CHECK(first.sky_at(first.slot_count - 1) == false);
  CHECK(first.block_at(0) == false);
  CHECK(first.block_at(first.slot_count - 1) == false);
}

// A real source in a column, and the light it must leave: a floor to stand on, a
// glowstone in the air above it, and the diff the relight reports.
void test_relight_after_a_write() {
  std::printf("-- a source placed in the world's own column\n");
  auto inner = std::make_shared<mc::world::MemoryWorld>();
  auto light = std::make_shared<mc::world::LightWorld>(inner);

  // A floor at the bottom of the world. 256 writes in one tick is the case the
  // recorder exists for: the set collapses them to the five chunks they reach,
  // and the relight below is the single one they owe.
  for (int x = 0; x < 16; ++x)
    for (int z = 0; z < 16; ++z)
      CHECK(light->set_block_state(0, 0, x, -64, z, key("minecraft:stone")));
  CHECK(light->take_dirty_chunks().size() == 9); // a whole chunk: every neighbour
  const mc::world::LightChange floor_change = mc::world::relight_world_chunk(0, 0, *inner);
  CHECK(floor_change.any());
  // The air above the floor is full sky (the column is unbroken), and the floor
  // itself is opaque: `chunk_light_level` answers 0 there because an opaque cell's
  // own light is written as 0, which is what the flood's cost of 15 means.
  const auto lit = *inner->load_chunk(0, 0);
  CHECK(mc::world::chunk_light_level(lit, 8, -60, 8, mc::world::LightLayer::kSky) == 15);
  CHECK(mc::world::chunk_light_level(lit, 8, -64, 8, mc::world::LightLayer::kBlock) == 0);
  CHECK(mc::world::chunk_raw_brightness(lit, 8, -60, 8, 0) == 15);

  CHECK(light->set_block_state(0, 0, 8, -60, 8, key("minecraft:glowstone")));
  CHECK(!light->take_dirty_chunks().empty());
  const auto started = std::chrono::steady_clock::now();
  const mc::world::LightChange change = mc::world::relight_world_chunk(0, 0, *inner);
  const double ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
  std::printf("  (relight of a void column after a write: %.2f ms)\n", ms);
  CHECK(change.any());
  // The diff names the section the source is in — and the sky in that section
  // moved too, which is not a bug: a glowstone is a full block, so
  // `light_dampening` is 15 and it takes the sky out of its own cell and the
  // cells below it (vanilla casts the same shadow from the same block). Only the
  // light *unrelated* to the change may never be named, which is what the
  // fixture's idempotence check above establishes.
  const int section_y = section_of(-60);
  const int slot = section_y - change.first_section_y;
  CHECK(change.block_at(slot));
  CHECK(change.sky_at(slot));

  const auto after = *inner->load_chunk(0, 0);
  const int index = section_y - after.min_section_y;
  CHECK(index >= 0 && index < static_cast<int>(after.sections.size()));
  const auto& layer = after.sections[static_cast<size_t>(index)].block_light;
  CHECK(layer.has_value());
  if (layer) {
    const int local_y = -60 & 15;
    // `light_emission(minecraft:glowstone)` is 15, and a step costs one level in
    // air, so the cells beside it read 14 and 13.
    CHECK(mc::world::light_nibble(*layer, 8, local_y, 8) == 15);
    CHECK(mc::world::light_nibble(*layer, 9, local_y, 8) == 14);
    CHECK(mc::world::light_nibble(*layer, 10, local_y, 8) == 13);
    // Its own cell's sky is gone, one block down as well (the shadow the block
    // casts on the air under it), while the sky beside it at the same height is
    // untouched.
    CHECK(mc::world::chunk_light_level(after, 8, -60, 8, mc::world::LightLayer::kSky) == 0);
    CHECK(mc::world::chunk_light_level(after, 9, -60, 8, mc::world::LightLayer::kSky) == 15);
    // And the section is the one the packet's slot names. The two formulas are
    // the relation the whole update path rests on — `LightChange` reports a slot
    // and `make_light_update` looks the array up by section — so they are written
    // out here rather than assumed:
    //   slot      = section_y - first_section_y          (world_light.cpp)
    //   section_y = min_section_y - 1 + slot             (LevelLightEngine)
    CHECK(section_y - change.first_section_y == section_y - after.min_section_y + 1);
  }
  // Breaking it again takes the light back: the diff is bidirectional.
  CHECK(light->set_block_state(0, 0, 8, -60, 8, key("minecraft:air")));
  const mc::world::LightChange gone = mc::world::relight_world_chunk(0, 0, *inner);
  CHECK(gone.any());
  CHECK(gone.block_at(slot));
  const auto empty = *inner->load_chunk(0, 0);
  CHECK(!empty.sections[static_cast<size_t>(index)].block_light.has_value());
}

// ---- the level's sky darken -------------------------------------------------

void test_sky_darken() {
  std::printf("-- sky darken: the clock and the weather\n");
  // Noon: the timeline multiplies the dimension's 15 by its day value of 1.0, so
  // there is nothing to subtract and a crop under open sky sees its full 15.
  CHECK(mc::world::sky_darken_for(6000, 0.0f, 0.0f) == 0);
  CHECK(mc::world::sky_darken_for(6000, 0.0f, 0.0f) == 0);
  // Night: 15 * 0.26666668 = 4.0, so the darken is 11 and an open field reads 4
  // — below `CropBlock`'s gate of 9, which is what stops a field growing at
  // night.
  CHECK(mc::world::sky_darken_for(18000, 0.0f, 0.0f) == 11);
  const int night_sky = 15 - mc::world::sky_darken_for(18000, 0.0f, 0.0f);
  CHECK(night_sky == 4);
  // The clock is cyclic and equal at the same time on any day.
  CHECK(mc::world::sky_darken_for(18000 + 24000, 0.0f, 0.0f) == 11);
  CHECK(mc::world::sky_darken_for(18000 - 24000, 0.0f, 0.0f) == 11);
  // The dusk ramp is between the two, and monotone across it (the timeline is
  // linear from tick 11867 to 13670).
  CHECK(mc::world::sky_darken_for(11867, 0.0f, 0.0f) == 0);
  int previous = 0;
  for (int i = 1; i <= 30; ++i) {
    const int t = 11867 + i * 1803 / 30; // lands on the ramp's last tick at i = 30
    const int darken = mc::world::sky_darken_for(t, 0.0f, 0.0f);
    CHECK(darken >= previous);
    previous = darken;
  }
  CHECK(previous == 11);
  // The dusk ramp ends where the night plateau begins, exactly: the timeline's
  // 13670 and 22330 keyframes hold the same 0.26666668 as every tick between.
  CHECK(mc::world::sky_darken_for(13670, 0.0f, 0.0f) == mc::world::sky_darken_for(22329, 0.0f, 0.0f));
  CHECK(mc::world::sky_darken_for(13670, 0.0f, 0.0f) == 11);
  // Rain and thunder dim the sky further at their own levels: the weather layer
  // is applied last (`EnvironmentAttributeSystem.addDefaultLayers`), so a rainy
  // noon reads darker than a clear one, and a full thunderstorm darker still.
  const int clear = mc::world::sky_darken_for(6000, 0.0f, 0.0f);
  const int rain = mc::world::sky_darken_for(6000, 1.0f, 0.0f);
  const int thunder = mc::world::sky_darken_for(6000, 1.0f, 1.0f);
  CHECK(clear < rain);
  CHECK(rain < thunder);
  // At a full level: the rain entry blends 4.0 in by 0.3125 (15 -> 11.5625), then
  // the level lerp lands on it, so the darken is (int)(15 - 11.5625) = 3.
  CHECK(rain == 3);
  // The level is a level, not a flag: half rain is between none and all of it.
  CHECK(mc::world::sky_darken_for(6000, 0.5f, 0.0f) >= clear);
  CHECK(mc::world::sky_darken_for(6000, 0.5f, 0.0f) <= rain);
  // Rain's fraction is its level *net of* the thunder level
  // (`WeatherAttributes.addLayer`), so a level that is all thunder is not
  // double-counted as rain.
  CHECK(mc::world::sky_darken_for(6000, 1.0f, 1.0f) == mc::world::sky_darken_for(6000, 0.0f, 1.0f));
}

// ---- the packet -------------------------------------------------------------

// A reader for `make_light_update`'s payload, walking it the way a client does:
// `ok` goes false the moment a read would leave the buffer, so a framing slip
// cannot hide behind a length that happens to work.
struct PayloadReader {
  const std::vector<uint8_t>& body;
  size_t pos = 0;
  bool ok = true;

  int varint() {
    int value = 0, shift = 0;
    while (pos < body.size()) {
      const uint8_t byte = body[pos++];
      value |= static_cast<int>(byte & 0x7F) << shift;
      if ((byte & 0x80) == 0)
        return value;
      shift += 7;
      if (shift > 28)
        break;
    }
    ok = false;
    return 0;
  }

  // The bitsets and the arrays' lengths are all big-endian on the wire.
  int64_t i64() {
    if (pos + 8 > body.size()) {
      ok = false;
      return 0;
    }
    uint64_t value = 0;
    for (int i = 0; i < 8; ++i)
      value = (value << 8) | body[pos + static_cast<size_t>(i)];
    pos += 8;
    return static_cast<int64_t>(value);
  }

  std::vector<uint8_t> bytes(int n) {
    if (n < 0 || pos + static_cast<size_t>(n) > body.size()) {
      ok = false;
      return {};
    }
    std::vector<uint8_t> out(body.begin() + static_cast<long>(pos),
                             body.begin() + static_cast<long>(pos) + n);
    pos += static_cast<size_t>(n);
    return out;
  }

  int64_t bitset() {
    int64_t bits = 0;
    const int64_t count = varint();
    for (int i = 0; i < count; ++i)
      bits |= static_cast<int64_t>(static_cast<uint64_t>(i64()) << (64 * i));
    return bits;
  }

  std::vector<std::vector<uint8_t>> arrays() {
    std::vector<std::vector<uint8_t>> out;
    const int count = varint();
    for (int i = 0; i < count; ++i)
      out.push_back(bytes(varint()));
    return out;
  }
};

// The client-visible half of the milestone: the diff of a real relight, framed
// as the packet a vanilla client applies.
void test_light_update_packet() {
  std::printf("-- the light_update payload\n");
  // Two sections, so a change can name one and leave the other out entirely.
  auto world = std::make_shared<mc::world::MemoryWorld>(/*min_section_y=*/0, /*section_count=*/2);
  auto light = std::make_shared<mc::world::LightWorld>(world);
  // A floor in section 0 and a glowstone standing on it in section 1, which is
  // the write whose light the client has to be told about.
  for (int x = 0; x < 16; ++x)
    for (int z = 0; z < 16; ++z)
      CHECK(light->set_block_state(0, 0, x, 0, z, key("minecraft:stone")));
  CHECK(light->set_block_state(0, 0, 8, 1, 8, key("minecraft:glowstone")));
  light->take_dirty_chunks();
  const mc::world::LightChange change = mc::world::relight_world_chunk(0, 0, *world);
  CHECK(change.any());
  const auto chunk = world->load_chunk(0, 0);
  CHECK(chunk.has_value());
  if (!chunk)
    return;
  const std::vector<uint8_t> payload = mc::server::make_light_update(0, 0, *chunk, change);
  const auto named_slots_of = [](int64_t bits) {
    int n = 0;
    for (int bit = 0; bit < 64; ++bit)
      n += static_cast<int>((bits >> bit) & 1);
    return n;
  };

  PayloadReader r{payload};
  CHECK(r.varint() == mc::protocol::kPlayLightUpdateId);
  CHECK(r.varint() == 0); // chunk x, as a varint
  CHECK(r.varint() == 0); // chunk z
  const int64_t sky_real = r.bitset();
  const int64_t block_real = r.bitset();
  const int64_t sky_empty = r.bitset();
  const int64_t block_empty = r.bitset();
  const std::vector<std::vector<uint8_t>> sky_arrays = r.arrays();
  const std::vector<std::vector<uint8_t>> block_arrays = r.arrays();
  CHECK(r.ok);
  // The framing is exact: nothing left over, nothing short.
  CHECK(r.pos == payload.size());
  // The floor and the glowstone are both in section 0 (y 0..15), and slot `i` is
  // the light section at `first_section_y + i` — so this world's section 0 is
  // slot 1, section 1 is slot 2, and slot 0 is the padding section below the
  // world. Nothing named slot 0: it has no section, so no light of its own moved.
  CHECK(change.first_section_y == -1);
  CHECK(sky_real == 0b110);   // both sections gained sky (neither had any before)
  CHECK(block_real == 0b010); // only the glowstone's own section
  CHECK(sky_empty == 0);      // no named section's sky is dark
  CHECK(block_empty == 0);    // and section 1 was not named at all, on either layer
  // One array per named slot, in slot order, and each is the array the world
  // holds — the packet copies the light rather than computing it a second time.
  const auto& section = chunk->sections[0];
  CHECK(block_arrays.size() == static_cast<size_t>(named_slots_of(block_real)));
  CHECK(sky_arrays.size() == static_cast<size_t>(named_slots_of(sky_real)));
  CHECK(block_arrays.size() == 1);
  if (block_arrays.size() == 1) {
    CHECK(section.block_light.has_value());
    CHECK(block_arrays[0] == *section.block_light);
    // And it carries the light itself: the glowstone's own cell emits 15 and air
    // costs one level per step, so the cells beside it are 14.
    CHECK(mc::world::light_nibble(block_arrays[0], 8, 1, 8) == 15);
    CHECK(mc::world::light_nibble(block_arrays[0], 9, 1, 8) == 14);
  }
  CHECK(sky_arrays.size() == 2);
  if (sky_arrays.size() == 2) {
    const auto& sky_section = chunk->sections[0];
    CHECK(sky_section.sky_light.has_value());
    CHECK(sky_arrays[0] == *sky_section.sky_light);
    // The sky moved with the block: an opaque block takes the sky out of its own
    // cell while the cells beside it stay at 15.
    CHECK(mc::world::light_nibble(sky_arrays[0], 8, 1, 8) == 0);
    CHECK(mc::world::light_nibble(sky_arrays[0], 9, 1, 8) == 15);
  }

  // Breaking the same block again names the *same* slot, but as an empty one: the
  // client is told to paint that section dark, and no array rides along with it.
  CHECK(light->set_block_state(0, 0, 8, 1, 8, key("minecraft:air")));
  light->take_dirty_chunks();
  const mc::world::LightChange gone = mc::world::relight_world_chunk(0, 0, *world);
  CHECK(gone.any());
  const auto after = world->load_chunk(0, 0);
  CHECK(after.has_value());
  if (!after)
    return;
  const std::vector<uint8_t> gone_payload = mc::server::make_light_update(0, 0, *after, gone);
  PayloadReader g{gone_payload};
  CHECK(g.varint() == mc::protocol::kPlayLightUpdateId);
  CHECK(g.varint() == 0 && g.varint() == 0);
  const int64_t gone_sky_real = g.bitset();
  const int64_t gone_block_real = g.bitset();
  const int64_t gone_sky_empty = g.bitset();
  const int64_t gone_block_empty = g.bitset();
  const std::vector<std::vector<uint8_t>> gone_sky = g.arrays();
  const std::vector<std::vector<uint8_t>> gone_block = g.arrays();
  CHECK(g.ok && g.pos == gone_payload.size());
  CHECK(gone_block_real == 0);
  CHECK(gone_block_empty == 0b010);
  CHECK(gone_block.empty());
  // The sky in that same section moved back up (the cell the glowstone was
  // shadowing now sees full sky), so it is named on the *real* layer at once.
  CHECK(gone_sky_real == 0b010);
  CHECK(gone_sky_empty == 0);
  CHECK(gone_sky.size() == 1);
  if (gone_sky.size() == 1) {
    CHECK(mc::world::light_nibble(gone_sky[0], 8, 1, 8) == 15);
  }
}

// ---- the world's answer -----------------------------------------------------

void test_world_raw_brightness() {
  std::printf("-- the random-tick pass's light gate\n");
  auto world = std::make_shared<mc::world::MemoryWorld>();
  // An unmodified in-memory world is generated air with no light computed: the
  // gate reads the absent arrays as 0 on both layers, so nothing grows in it
  // until the light engine has run (which the chunk-send path does for a chunk a
  // client is about to be sent).
  CHECK(world->raw_brightness(0, 64, 0, 0) == 0);
  CHECK(world->has_chunk_light(0, 0) == false);
  // Compute the column's light, then the air above the floor is full sky: the
  // gate answers 15 — and 4 at night, which is the same cell read through the
  // sky darken the level supplies.
  mc::world::relight_world_chunk(0, 0, *world);
  CHECK(world->has_chunk_light(0, 0));
  CHECK(world->raw_brightness(0, 64, 0, 0) == 15);
  CHECK(world->raw_brightness(0, 64, 0, 11) == 4);
  // A cell below the build height has no section at all: 0.
  CHECK(world->raw_brightness(0, -4096, 0, 0) == 0);
}

} // namespace

int main(int argc, char** argv) {
  const std::string fixtures = argc > 1 ? argv[1] : "";
  std::printf("world_light_test\n");

  {
    // A small in-memory column for the range arithmetic, so the check does not
    // depend on the fixture being present.
    auto world = std::make_shared<mc::world::MemoryWorld>();
    auto chunk = world->load_chunk(0, 0);
    CHECK(chunk.has_value());
    if (chunk)
      test_section_range(*chunk);
  }
  test_write_recording();
  test_sky_darken();
  test_light_update_packet();
  test_world_raw_brightness();
  test_relight_after_a_write();
  test_relight_against_a_real_chunk(fixtures);

  if (failures == 0)
    std::printf("world_light_test: all checks passed\n");
  return failures == 0 ? 0 : 1;
}
