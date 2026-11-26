// SPDX-License-Identifier: GPL-3.0-or-later

#include "player.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

#include "world/chunk.h"
#include "world/registry.h"

namespace mc::client {
namespace {

constexpr double kEpsilon = 1e-6;
constexpr double kPi = 3.14159265358979323846;
// A substep is at most a fifth of a block. The jump impulse moves ~0.14 blocks
// in a 60 Hz frame and a terminal fall ~1.3, so this keeps every axis sweep
// below one cell even on a slow frame.
constexpr double kMaxSubstep = 0.2;

int floor_div16(int value) {
  return value >= 0 ? value / 16 : -((-value + 15) / 16);
}

int local16(int value) {
  return value - floor_div16(value) * 16;
}

// Move one axis and stop flush against the first blocking cell. Reverting to
// the last safe position and bisecting gives the same contact point a vanilla
// axis sweep does, without needing per-shape boxes. A zero velocity on contact
// is what lets the other axis keep sliding along a wall.
void move_axis(PlayerState* player, int axis, double delta, const SolidQuery& solid) {
  if (delta == 0.0)
    return;
  double* position = axis == 0 ? &player->x : axis == 1 ? &player->y : &player->z;
  double* velocity = axis == 0 ? &player->vx : axis == 1 ? &player->vy : &player->vz;
  const double start = *position;
  *position = start + delta;
  if (!player_box_collides(player->x, player->y, player->z, solid))
    return;

  double low = 0.0;
  double high = 1.0;
  for (int i = 0; i < 12; ++i) {
    const double middle = (low + high) * 0.5;
    *position = start + delta * middle;
    if (player_box_collides(player->x, player->y, player->z, solid))
      high = middle;
    else
      low = middle;
  }
  *position = start + delta * low;
  *velocity = 0.0;
  if (axis == 1 && delta < 0.0)
    player->on_ground = true;
}

} // namespace

bool player_box_collides(double x, double y, double z, const SolidQuery& solid) {
  const int min_x = static_cast<int>(std::floor(x - kPlayerHalfWidth + kEpsilon));
  const int max_x = static_cast<int>(std::floor(x + kPlayerHalfWidth - kEpsilon));
  const int min_y = static_cast<int>(std::floor(y + kEpsilon));
  const int max_y = static_cast<int>(std::floor(y + kPlayerHeight - kEpsilon));
  const int min_z = static_cast<int>(std::floor(z - kPlayerHalfWidth + kEpsilon));
  const int max_z = static_cast<int>(std::floor(z + kPlayerHalfWidth - kEpsilon));
  for (int by = min_y; by <= max_y; ++by) {
    for (int bz = min_z; bz <= max_z; ++bz) {
      for (int bx = min_x; bx <= max_x; ++bx) {
        if (solid(bx, by, bz))
          return true;
      }
    }
  }
  return false;
}

void step_player(PlayerState* player, const PlayerInput& input, double dt,
                 const SolidQuery& solid) {
  if (player == nullptr || dt <= 0.0)
    return;

  // Yaw 0 looks towards +Z; right of +Z is -X, which is the game's own sign.
  const double yaw = static_cast<double>(player->yaw) * kPi / 180.0;
  const double forward_x = -std::sin(yaw);
  const double forward_z = std::cos(yaw);
  const double right_x = -std::cos(yaw);
  const double right_z = -std::sin(yaw);
  double wish_x = 0.0;
  double wish_z = 0.0;
  if (input.forward) {
    wish_x += forward_x;
    wish_z += forward_z;
  }
  if (input.back) {
    wish_x -= forward_x;
    wish_z -= forward_z;
  }
  if (input.right) {
    wish_x += right_x;
    wish_z += right_z;
  }
  if (input.left) {
    wish_x -= right_x;
    wish_z -= right_z;
  }
  const double wish_length = std::hypot(wish_x, wish_z);
  if (wish_length > 1.0) {
    wish_x /= wish_length;
    wish_z /= wish_length;
  }
  const double speed = input.sprint ? kPlayerSprintSpeed : kPlayerWalkSpeed;
  // Direct velocity, not the game's acceleration/friction: this slice is the
  // input and the contact test; 14C's player physics replaces this step.
  player->vx = wish_x * speed;
  player->vz = wish_z * speed;

  if (input.jump && player->on_ground) {
    player->vy = kPlayerJumpVelocity;
    player->on_ground = false;
  }
  // Gravity is applied every frame, so a standing player makes a tiny downward
  // move and the floor contact re-grounds them. Walking off a ledge then has no
  // extra state to clear.
  player->on_ground = false;
  player->vy -= kPlayerGravity * dt;
  player->vy = std::max(player->vy, -kPlayerTerminalVelocity);

  const double dx = player->vx * dt;
  const double dy = player->vy * dt;
  const double dz = player->vz * dt;
  const double distance = std::max({std::abs(dx), std::abs(dy), std::abs(dz)});
  const int steps = std::max(1, static_cast<int>(std::ceil(distance / kMaxSubstep)));
  for (int step = 0; step < steps; ++step) {
    move_axis(player, 0, dx / steps, solid);
    move_axis(player, 2, dz / steps, solid);
    move_axis(player, 1, dy / steps, solid);
  }
}

bool block_solid_at(const ChunkStore& store, int x, int y, int z) {
  const int id = store.id_at(x, y, z);
  if (id < 0)
    return false;
  const auto state = mc::world::block_state_by_id(id);
  return state && mc::world::block_blocks_motion(state->name);
}

bool block_solid_at(const std::vector<DecodedChunk>& chunks, int x, int y, int z) {
  const int chunk_x = floor_div16(x);
  const int chunk_z = floor_div16(z);
  const DecodedChunk* chunk = nullptr;
  for (const DecodedChunk& candidate : chunks) {
    if (candidate.x == chunk_x && candidate.z == chunk_z) {
      chunk = &candidate;
      break;
    }
  }
  if (chunk == nullptr)
    return false;

  const int section_y = floor_div16(y);
  const DecodedSection* section = nullptr;
  for (const DecodedSection& candidate : chunk->sections) {
    if (candidate.y == section_y) {
      section = &candidate;
      break;
    }
  }
  if (section == nullptr || section->cells.empty())
    return false;

  const int local_x = local16(x);
  const int local_y = y - section_y * 16;
  const int local_z = local16(z);
  const std::size_t cell = static_cast<std::size_t>((local_y * 16 + local_z) * 16 + local_x);
  if (cell >= section->cells.size())
    return false;
  const std::uint16_t slot = section->cells[cell];
  if (slot >= section->palette.size())
    return false;
  const auto state = mc::world::block_state_by_id(section->palette[slot]);
  return state && mc::world::block_blocks_motion(state->name);
}

} // namespace mc::client
