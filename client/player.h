// SPDX-License-Identifier: GPL-3.0-or-later
//
// Client-side movement for the world view (Phase 14B step 4).
//
// This is deliberately a small, local movement model, not vanilla's player
// physics: `docs/PHASE14.md` puts the server-authoritative player physics and
// reconciliation in 14C. What this file owns is the input slice the roadmap
// asks for -- walk/sprint on the ground, a jump under gravity, and a
// block-granular AABB that stops the camera at walls and floors. A block is
// either solid or not (`block_blocks_motion`); slabs, stairs and the rest of
// the per-shape collision boxes wait for 14C.
//
// Everything here is pure: no SDL, no window and no file access, so the test
// can step a player over a synthetic floor without a server.

#pragma once

#include <cstdint>
#include <functional>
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

// A world-cell solidity query. The window binds this to the decoded spawn
// chunks; the unit test binds it to a flat floor.
using SolidQuery = std::function<bool(int x, int y, int z)>;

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

// True when the player's 0.6 x 1.8 x 0.6 box at (x, feet y, z) overlaps any
// cell the query calls solid. A box resting exactly on a block's top face does
// not collide with that block.
bool player_box_collides(double x, double y, double z, const SolidQuery& solid);

// One input step. `dt` is in seconds; long frames are subdivided so a fast
// fall cannot tunnel through a floor.
void step_player(PlayerState* player, const PlayerInput& input, double dt,
                 const SolidQuery& solid);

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
                           const SolidQuery& solid, PositionHistory* history,
                           ReconcileStats* stats);

// Solidity of a world cell in the client's chunk store: the section's palette id
// is resolved through the shared block-state table and asked for
// `blocksMotion()`. A cell outside the held columns (or outside a section) is
// air. This is the streaming world's query — the same store the mesher reads.
bool block_solid_at(const ChunkStore& store, int x, int y, int z);

// The one-shot form, for a batch that is not in a store (the unit test).
bool block_solid_at(const std::vector<DecodedChunk>& chunks, int x, int y, int z);

} // namespace mc::client
