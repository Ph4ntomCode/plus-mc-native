// SPDX-License-Identifier: GPL-3.0-or-later
//
// Client-side movement for the world view (Phase 14B step 4).
//
// This is deliberately a small, local movement model, not vanilla's player
// physics: `docs/PHASE14.md` puts the server-authoritative player physics and
// reconciliation in 14C. What this file owns is the input slice the roadmap
// asks for -- walk/sprint on the ground, a jump under gravity, and an AABB that
// stops the camera at walls, floors and the shapes slabs, stairs, fences,
// walls, panes, fence gates, doors and chests actually have (`block_shape`).
// The rest are still a full cube.
//
// Everything here is pure: no SDL, no window and no file access, so the test
// can step a player over a synthetic floor without a server.

#pragma once

#include <cstdint>
#include <functional>
#include <string_view>
#include <vector>

#include "chunk_data.h"
#include "chunk_store.h"

namespace mc::client {

struct PlayerInput {
  bool forward = false;
  bool back = false;
  bool left = false;
  bool right = false;
  bool jump = false;
  bool sprint = false;
};

// Feet position in block space. Vanilla yaw 0 looks towards +Z (south),
// increasing yaw turns right; positive pitch looks down. The camera's eye is
// at `y + kPlayerEyeHeight`.
struct PlayerState {
  double x = 0.0;
  double y = 0.0;
  double z = 0.0;
  double vx = 0.0;
  double vy = 0.0;
  double vz = 0.0;
  float yaw = 0.0f;
  float pitch = 0.0f;
  bool on_ground = false;
};

// A cell's collision boxes, relative to the cell's own corner in blocks (0..1).
struct CollisionBox {
  double lo[3] = {0.0, 0.0, 0.0};
  double hi[3] = {1.0, 1.0, 1.0};
};

// A stair can be three boxes: the full half, the quarter on its facing side,
// and the eighth an inner corner adds. A wall, a fence or a pane can be five:
// its post and one arm per connected side. A gate, a door or a chest is one.
constexpr int kMaxBlockBoxes = 5;

// A cell's shape. `count` 0 means the cell does not stop the player at all.
struct BlockShape {
  int count = 0;
  CollisionBox boxes[kMaxBlockBoxes];
};

// The collision boxes of a block state, from its name and canonical property
// string (`BlockStateKey::properties`, e.g. "facing=east,half=bottom,...").
// Empty for a block that does not block motion. A slab is the half its `type`
// names; a stair is vanilla `BlockStairs.getCollisionBoxList`'s composition —
// the full half, the quarter on the facing side (every shape but an outer
// corner) plus the eighth an inner corner adds, at the half the stair hangs
// from. A fence is its post plus an arm per connected side, and a wall is its
// post (when `up`) plus an arm per non-`none` side; both use vanilla's
// *collision* height of 1.5 — the invisible half block above the model that
// keeps them from being hopped. A pane (glass, stained glass, iron or copper
// bars) is its 7..9 px cross, one block tall. A closed fence gate is a 4-px
// plane across the cell, 1.5 tall; open it has no boxes. A door is a 3-px
// plane, full height in both halves: shut it stands against the edge opposite
// its `facing`, open it has swung a quarter turn (clockwise for a left hinge)
// and still collides. A chest (trapped and ender alike) is vanilla's 14-px box,
// inset 1 px on every side but the floor and 14 px tall. Every other block is
// the unit cube (docs/PHASE14.md §2m–§2r).
BlockShape block_shape(std::string_view name, std::string_view props);

// A world-cell shape query. The window binds this to the decoded chunks; the
// unit test binds it to a flat floor.
using ShapeQuery = std::function<BlockShape(int x, int y, int z)>;

// Vanilla's player box and the walk/sprint/jump constants. The speeds are the
// game's metres per second; gravity and the jump impulse are the values that
// give a vanilla-like 1.1-1.2 block jump at a 20 Hz tick expressed per second.
constexpr double kPlayerHalfWidth = 0.3;
constexpr double kPlayerHeight = 1.8;
constexpr double kPlayerEyeHeight = 1.62;
constexpr double kPlayerWalkSpeed = 4.317;
constexpr double kPlayerSprintSpeed = 5.612;
constexpr double kPlayerGravity = 32.0;
constexpr double kPlayerJumpVelocity = 8.4;
constexpr double kPlayerTerminalVelocity = 78.4;
// Vanilla's `maxUpStep`: a grounded horizontal move climbs a surface up to this
// much higher — a slab's half, a stair's step, or a full block from a slab top.
constexpr double kPlayerStepHeight = 0.6;

// True when the player's 0.6 x 1.8 x 0.6 box at (x, feet y, z) overlaps any
// box of any cell the query describes. A box resting exactly on a shape's top
// face does not collide with it, and neither does one flush against its side.
bool player_box_collides(double x, double y, double z, const ShapeQuery& shapes);

// One input step. `dt` is in seconds; long frames are subdivided so a fast
// fall cannot tunnel through a floor, and a blocked walk while grounded tries
// vanilla's auto-step before the vertical sweep.
void step_player(PlayerState* player, const PlayerInput& input, double dt,
                 const ShapeQuery& shapes);

// The server's authoritative position for one tick (`player_position`, the
// synchronise-position packet): where the server has the feet, the look it accepts
// and whether it thinks the player is on the ground. The caller folds the
// packet's relative flags in first — a relative field has already been added to
// the client's own value.
struct ServerPosition {
  int tick = 0;
  double x = 0.0;
  double y = 0.0;
  double z = 0.0;
  float yaw = 0.0f;
  float pitch = 0.0f;
  bool on_ground = false;
};

// The relative-field bitfield `player_position` carries (777's
// PositionUpdateRelatives): a set bit means that field is a delta from the
// client's own value rather than an absolute one. The wire's remaining bits
// describe the velocity delta, which this client does not keep.
constexpr uint32_t kRelativeX = 1u << 0;
constexpr uint32_t kRelativeY = 1u << 1;
constexpr uint32_t kRelativeZ = 1u << 2;
constexpr uint32_t kRelativeYaw = 1u << 3;
constexpr uint32_t kRelativePitch = 1u << 4;

// Folds a packet's relative fields into the client's own state: an absolute
// field replaces the local one and a relative one is added to it. `on_ground`
// is not on the wire, so the packet's flag is kept as the caller filled it in.
ServerPosition fold_relative_position(const ServerPosition& packet, uint32_t relatives,
                                      const PlayerState& local);

// How far the client's prediction may sit from the server's before the client
// gives up its own state. Both sides run the same step, so anything past this is
// a desync rather than a frame of latency; a sixteenth of a block is small
// enough that a 0.6-wide box never ends up standing inside a wall unseen.
constexpr double kPositionTolerance = 0.0625;

// The ticks the client keeps so it can re-run its own input from the server's
// tick: 64 is 3.2 seconds at 20 Hz, longer than a round trip to any server it
// is worth reconciling with, and small enough to live in one fixed array.
constexpr int kPositionHistoryTicks = 64;

// The inputs the client applied, one per tick, each with the state it started
// from — a replay needs the state *before* the tick's input, not after it.
struct PositionHistory {
  struct Frame {
    int tick = 0;
    PlayerState state;
    PlayerInput input;
    double dt = 0.0;
  };
  Frame frames[kPositionHistoryTicks];
  int first = 0;   // the oldest tick still held
  int newest = -1; // the last recorded tick, -1 when nothing is held

  bool holds(int tick) const;
  const Frame* find(int tick) const;
  // Forgets every frame. The checkpoints carried on `PlayerState` are unaffected.
  void clear();
};

struct ReconcileStats {
  int applied = 0;          // packets that agreed with the local prediction
  int replayed = 0;         // packets the client rewound to and replayed over
  int snapped = 0;          // packets the history could not replay
  double worst_error = 0.0; // the largest distance a replay corrected
};

// Records one tick's state and input. A tick that does not follow the last one
// (a long frame, or a second resync) drops what came before, because a replay
// cannot step over input the client never ran.
void record_tick(PositionHistory* history, int tick, const PlayerState& state,
                 const PlayerInput& input, double dt);

// Applies the server's authoritative position: rewinds to the state the history
// recorded for `server.tick` (the first tick the report had not seen), replays
// every input after it through `step_player`, and then keeps the local state
// when the replay agrees with it (within `kPositionTolerance`) or adopts the
// replay when it does not. A tick the history does not hold snaps to the
// server's state instead, and drops the velocity the client carried into the
// correction. Yaw, pitch and the ground flag are never predicted; they always
// come from the server.
void apply_server_position(PlayerState* player, const ServerPosition& server,
                           const ShapeQuery& shapes, PositionHistory* history,
                           ReconcileStats* stats);

// The shape of a world cell in the client's chunk store: the section's palette
// id is resolved through the shared block-state table and asked for its boxes
// (`block_shape`). A cell outside the held columns (or outside a section) has
// none. This is the streaming world's query — the same store the mesher reads.
BlockShape block_shape_at(const ChunkStore& store, int x, int y, int z);

// The one-shot form, for a batch that is not in a store (the unit test).
BlockShape block_shape_at(const std::vector<DecodedChunk>& chunks, int x, int y, int z);

// Whether a cell's shape has any box at all (`block_shape_at(...).count != 0`).
// Picking and the streaming walk ask this; the step asks for the boxes.
bool block_solid_at(const ChunkStore& store, int x, int y, int z);
bool block_solid_at(const std::vector<DecodedChunk>& chunks, int x, int y, int z);

} // namespace mc::client
