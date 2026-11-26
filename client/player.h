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

// Solidity of a world cell in the client's chunk store: the section's palette id
// is resolved through the shared block-state table and asked for
// `blocksMotion()`. A cell outside the held columns (or outside a section) is
// air. This is the streaming world's query — the same store the mesher reads.
bool block_solid_at(const ChunkStore& store, int x, int y, int z);

// The one-shot form, for a batch that is not in a store (the unit test).
bool block_solid_at(const std::vector<DecodedChunk>& chunks, int x, int y, int z);

} // namespace mc::client
