// SPDX-License-Identifier: GPL-3.0-or-later
//
// Water and lava as vanilla's block-backed fluid states. The server stores
// fluids in the existing level=N block states, but keeps the fluid rules here
// so flow distance, falling height, shapes and scheduled ticks are explicit.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <map>
#include <unordered_map>
#include <utility>
#include <vector>

#include "world/chunk.h"

namespace mc::world {

enum class FluidKind : uint8_t { Empty, Water, Lava };

struct FluidState {
  FluidKind kind = FluidKind::Empty;
  int amount = 0;       // 0..9; source and falling water/lava are 9
  bool falling = false;
  bool operator==(const FluidState&) const = default;

  bool empty() const { return kind == FluidKind::Empty || amount <= 0; }
  bool source() const { return !empty() && amount == 9 && !falling; }
  float own_height() const { return static_cast<float>(amount) / 9.0f; }
  // FlowingFluid.getHeight: a full cell with the same fluid above is full.
  float height(const FluidState& above) const {
    return !empty() && above.kind == kind ? 1.0f : own_height();
  }
};

FluidState fluid_state_of(const BlockStateKey& state);
BlockStateKey fluid_block_state(FluidKind kind, int amount, bool falling = false);

// The cached voxel height used by Fluid.getShape. A full source with the same
// fluid above occupies a full cube; other states are a box from y=0 to height.
struct FluidShape { float min_y = 0.0f; float max_y = 0.0f; };
FluidShape fluid_shape(const FluidState& state, const FluidState& above);

// Vanilla's horizontal loss: water drops one level, lava two in the overworld.
int fluid_drop_off(FluidKind kind);
int fluid_tick_delay(FluidKind kind);

struct FluidLevel {
  std::function<BlockStateKey(int, int, int)> get_block;
  std::function<void(int, int, int, const BlockStateKey&)> set_block;
  std::function<void(int, int, int, int)> schedule_tick;
  std::function<bool(const BlockStateKey&)> can_hold_fluid;
};

// Performs one FlowingFluid.tick. It updates this cell and schedules/spreads
// neighbors; writes are supplied by the session so block updates and lighting
// remain centralized.
void fluid_tick(FluidLevel& level, FluidKind kind, int x, int y, int z);

struct FluidTickPos { int x = 0, y = 0, z = 0; bool operator==(const FluidTickPos&) const = default; };

class FluidTickQueue {
public:
  void schedule(int x, int y, int z, FluidKind kind, int delay);
  std::vector<std::pair<FluidKind, FluidTickPos>> advance();
  size_t size() const;
  int64_t now() const { return now_; }
private:
  struct Pending { int64_t due; FluidKind kind; FluidTickPos pos; };
  int64_t now_ = 0;
  // Ordered buckets make same-tick delivery deterministic across platforms;
  // vanilla's scheduled tick queue is priority ordered too, and an unordered
  // chunk map made replayed fluid updates vary with the process hash seed.
  std::map<int64_t, std::vector<Pending>> buckets_;
  static int64_t chunk_key(int x, int z);
};

} // namespace mc::world
