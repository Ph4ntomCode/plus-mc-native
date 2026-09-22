// SPDX-License-Identifier: GPL-3.0-or-later
#include "world/fluid.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>

#include "world/container.h"

namespace mc::world {
namespace {

int floor_div16(int v) { return v >= 0 ? v / 16 : (v - 15) / 16; }
int level_for_amount(int amount, bool falling) {
  if (amount >= 9 && !falling) return 0;
  if (falling) return 8;
  return std::clamp(8 - amount, 1, 7);
}
FluidKind kind_from_name(std::string_view name) {
  if (name == "minecraft:water" || name == "minecraft:bubble_column") return FluidKind::Water;
  if (name == "minecraft:lava") return FluidKind::Lava;
  return FluidKind::Empty;
}

bool can_replace(const FluidLevel& level, const BlockStateKey& state, FluidKind kind) {
  const FluidState f = fluid_state_of(state);
  if (!f.empty() && f.kind != kind) return false;
  return !level.can_hold_fluid || level.can_hold_fluid(state);
}

BlockStateKey placed_state(const FluidLevel& level, int x, int y, int z, FluidKind kind,
                           int amount, bool falling) {
  const BlockStateKey old = level.get_block(x, y, z);
  if (block_property(old.properties, "waterlogged") == "false" && kind == FluidKind::Water)
    return BlockStateKey{old.name, with_property(old.properties, "waterlogged", "true")};
  return fluid_block_state(kind, amount, falling);
}

void spread_to(FluidLevel& level, FluidKind kind, int x, int y, int z, int amount, bool falling) {
  const BlockStateKey old = level.get_block(x, y, z);
  if (!can_replace(level, old, kind)) return;
  const BlockStateKey next = placed_state(level, x, y, z, kind, amount, falling);
  if (next == old) return;
  level.set_block(x, y, z, next);
  if (level.schedule_tick) level.schedule_tick(x, y, z, fluid_tick_delay(kind));
}

} // namespace

FluidState fluid_state_of(const BlockStateKey& state) {
  if (state.name != "minecraft:water" && state.name != "minecraft:lava" &&
      state.name != "minecraft:bubble_column") {
    if (block_property(state.properties, "waterlogged") == "true")
      return FluidState{FluidKind::Water, 9, false};
    return {};
  }
  const FluidKind kind = kind_from_name(state.name);
  const std::string level_text = block_property(state.properties, "level");
  int level = 0;
  if (!level_text.empty()) {
    // State tables are trusted, but a malformed external world should not
    // terminate the server from a parser exception; vanilla treats unknown
    // fluid properties as the default source state while loading.
    try { level = std::stoi(level_text); } catch (...) { level = 0; }
  }
  if (level == 0) return FluidState{kind, 9, false};
  if (level >= 8) return FluidState{kind, 9, true};
  return FluidState{kind, std::clamp(8 - level, 1, 7), false};
}

BlockStateKey fluid_block_state(FluidKind kind, int amount, bool falling) {
  const char* name = kind == FluidKind::Lava ? "minecraft:lava" : "minecraft:water";
  return BlockStateKey{name, "level=" + std::to_string(level_for_amount(amount, falling))};
}

FluidShape fluid_shape(const FluidState& state, const FluidState& above) {
  if (state.empty()) return {};
  return FluidShape{0.0f, state.amount == 9 && above.kind == state.kind ? 1.0f
                                                                         : state.own_height()};
}

int fluid_drop_off(FluidKind kind) { return kind == FluidKind::Lava ? 2 : 1; }
int fluid_tick_delay(FluidKind kind) { return kind == FluidKind::Lava ? 30 : 5; }

void fluid_tick(FluidLevel& level, FluidKind kind, int x, int y, int z) {
  if (!level.get_block || !level.set_block) return;
  const BlockStateKey here_key = level.get_block(x, y, z);
  FluidState here = fluid_state_of(here_key);
  if (here.empty() || here.kind != kind) return;

  const BlockStateKey below_key = level.get_block(x, y - 1, z);
  const FluidState below = fluid_state_of(below_key);
  const bool below_open = can_replace(level, below_key, kind);
  // FlowingFluid.getNewLiquid: two source neighbours create a source when the
  // fluid supports source conversion (water; lava does not in the overworld).
  int highest = 0, sources = 0;
  constexpr int dx[] = {1, -1, 0, 0};
  constexpr int dz[] = {0, 0, 1, -1};
  for (int i = 0; i < 4; ++i) {
    const FluidState side = fluid_state_of(level.get_block(x + dx[i], y, z + dz[i]));
    if (side.kind != kind || side.empty()) continue;
    highest = std::max(highest, side.amount);
    if (side.source()) ++sources;
  }
  FluidState next = here;
  if (!here.source() && sources >= 2 && kind == FluidKind::Water &&
      (block_blocks_motion(below_key.name) || !below.empty()))
    next = FluidState{kind, 9, false};
  else if (highest > 0) {
    const int amount = highest - fluid_drop_off(kind);
    next = amount > 0 ? FluidState{kind, amount, false} : FluidState{};
  } else if (!here.source()) {
    next = {};
  }

  if (below_open && (below.empty() || below.kind == kind)) {
    // A downward flow is the full falling state. Do not replace a same-fluid
    // source: vanilla's source block is stable and cannot be downgraded.
    if (below.empty() || !below.source())
      spread_to(level, kind, x, y - 1, z, 9, true);
    if (here.source() && sources < 3) {
      // FlowingFluid.spread returns after the downward branch unless three
      // source neighbours allow a source to fan out horizontally.
      if (level.schedule_tick) level.schedule_tick(x, y, z, fluid_tick_delay(kind));
      return;
    }
    if (!here.source() && next.empty()) {
      level.set_block(x, y, z, BlockStateKey{"minecraft:air", ""});
      return;
    }
  } else if (!next.empty() && next != here) {
    level.set_block(x, y, z, fluid_block_state(kind, next.amount, next.falling));
  }

  const int side_amount = (here.falling ? 7 : here.amount) - fluid_drop_off(kind);
  if (side_amount <= 0) {
    if (!next.empty() && level.schedule_tick) level.schedule_tick(x, y, z, fluid_tick_delay(kind));
    return;
  }
  // Vanilla's slope search keeps only directions at the lowest distance. In a
  // shape-less world every open side has equal distance, so all equally open
  // sides are selected without recursive scans.
  for (int i = 0; i < 4; ++i) {
    const int nx = x + dx[i], nz = z + dz[i];
    const BlockStateKey side_key = level.get_block(nx, y, nz);
    if (!can_replace(level, side_key, kind)) continue;
    spread_to(level, kind, nx, y, nz, side_amount, false);
  }
  if (!next.empty() && level.schedule_tick) level.schedule_tick(x, y, z, fluid_tick_delay(kind));
}

int64_t FluidTickQueue::chunk_key(int x, int z) {
  const int64_t cx = floor_div16(x), cz = floor_div16(z);
  // Encode signed chunk coordinates through unsigned halves: shifting a
  // negative signed value left is undefined in C++, and this path is exercised
  // by every west/south chunk boundary.
  const uint64_t hi = static_cast<uint32_t>(cx);
  const uint64_t lo = static_cast<uint32_t>(cz);
  return static_cast<int64_t>((hi << 32) | lo);
}

void FluidTickQueue::schedule(int x, int y, int z, FluidKind kind, int delay) {
  if (kind == FluidKind::Empty) return;
  auto& bucket = buckets_[chunk_key(x, z)];
  const int64_t due = now_ + std::max(1, delay);
  for (Pending& p : bucket) {
    if (p.kind == kind && p.pos.x == x && p.pos.y == y && p.pos.z == z) {
      p.due = std::min(p.due, due); // vanilla retains the earliest tick
      return;
    }
  }
  bucket.push_back(Pending{due, kind, FluidTickPos{x, y, z}});
}

std::vector<std::pair<FluidKind, FluidTickPos>> FluidTickQueue::advance() {
  ++now_;
  std::vector<std::pair<FluidKind, FluidTickPos>> due;
  for (auto it = buckets_.begin(); it != buckets_.end();) {
    auto& bucket = it->second;
    size_t write = 0;
    for (size_t i = 0; i < bucket.size(); ++i) {
      if (bucket[i].due <= now_)
        due.emplace_back(bucket[i].kind, bucket[i].pos);
      else
        bucket[write++] = bucket[i];
    }
    bucket.resize(write);
    if (bucket.empty()) it = buckets_.erase(it); else ++it;
  }
  return due;
}

size_t FluidTickQueue::size() const {
  size_t n = 0;
  for (const auto& [_, bucket] : buckets_) n += bucket.size();
  return n;
}

} // namespace mc::world
