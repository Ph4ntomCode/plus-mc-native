// SPDX-License-Identifier: GPL-3.0-or-later
//
// Phase 14B step 4: the client's movement model. No window, no server and no
// SDL -- a synthetic floor and wall are enough to pin the sign of yaw, the
// walk speed, the contact boundary and the jump/landing loop. The last checks
// build a one-cell decoded section from the real block-state table, so the
// solidity query is exercised through the same registry ids the wire carries.

#include <cmath>
#include <cstdio>
#include <vector>

#include "player.h"
#include "world/registry.h"

namespace {

int failures = 0;

void check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", message);
    ++failures;
  }
}

void check_near(double actual, double expected, double tolerance, const char* message) {
  if (std::fabs(actual - expected) > tolerance) {
    std::fprintf(stderr, "FAIL: %s (got %.6f, expected %.6f +/- %.6f)\n", message, actual,
                 expected, tolerance);
    ++failures;
  }
}

void settle(mc::client::PlayerState* player, const mc::client::SolidQuery& solid) {
  for (int i = 0; i < 120; ++i)
    mc::client::step_player(player, {}, 1.0 / 60.0, solid);
}

mc::client::PlayerState on_floor() {
  mc::client::PlayerState player;
  player.x = 0.5;
  player.y = 64.0;
  player.z = 0.5;
  return player;
}

bool find_state_id(const char* name, std::int32_t* out) {
  const auto id =
      mc::world::full_block_states().lookup(mc::world::BlockStateKey{name, ""});
  if (!id)
    return false;
  *out = *id;
  return true;
}

void check_decoded_chunks() {
  std::int32_t stone = 0;
  std::int32_t air = 0;
  if (!find_state_id("minecraft:stone", &stone) || !find_state_id("minecraft:air", &air)) {
    std::fprintf(stderr, "FAIL: the block-state table has no stone/air entry\n");
    ++failures;
    return;
  }

  mc::client::DecodedChunk stone_chunk;
  stone_chunk.x = 0;
  stone_chunk.z = 0;
  mc::client::DecodedSection stone_section;
  stone_section.y = 0;
  stone_section.palette = {stone};
  stone_section.cells.assign(mc::client::kCellsPerSection, 0);
  stone_chunk.sections.push_back(stone_section);

  check(mc::client::block_solid_at({stone_chunk}, 0, 0, 0), "a stone cell is solid");
  check(mc::client::block_solid_at({stone_chunk}, 15, 15, 15), "the section's far corner is solid");
  check(!mc::client::block_solid_at({stone_chunk}, 0, 16, 0),
        "a y outside the loaded section is air");
  check(!mc::client::block_solid_at({stone_chunk}, 16, 0, 0),
        "a chunk outside the batch is air");

  mc::client::DecodedChunk air_chunk = stone_chunk;
  air_chunk.sections[0].palette = {air};
  check(!mc::client::block_solid_at({air_chunk}, 0, 0, 0), "an air cell is not solid");
}

} // namespace

int main() {
  const mc::client::SolidQuery floor = [](int, int y, int) { return y <= 63; };

  mc::client::PlayerState standing = on_floor();
  check(!mc::client::player_box_collides(standing.x, standing.y, standing.z, floor),
        "feet resting on a block's top face do not collide with it");
  check(mc::client::player_box_collides(standing.x, standing.y - 0.01, standing.z, floor),
        "a box lowered into the floor collides");
  settle(&standing, floor);
  check_near(standing.y, 64.0, 1e-9, "standing keeps the feet exactly on the block");
  check(standing.on_ground, "standing is grounded");

  mc::client::PlayerInput forward;
  forward.forward = true;
  const double start_z = standing.z;
  for (int i = 0; i < 60; ++i)
    mc::client::step_player(&standing, forward, 1.0 / 60.0, floor);
  check_near(standing.z - start_z, mc::client::kPlayerWalkSpeed, 0.02,
             "one second forward at walk speed");
  check_near(standing.x, 0.5, 1e-9, "forward at yaw 0 does not drift sideways");

  mc::client::PlayerState sprinting = on_floor();
  mc::client::PlayerInput sprint;
  sprint.forward = true;
  sprint.sprint = true;
  for (int i = 0; i < 60; ++i)
    mc::client::step_player(&sprinting, sprint, 1.0 / 60.0, floor);
  check_near(sprinting.z - 0.5, mc::client::kPlayerSprintSpeed, 0.02,
             "one second forward at sprint speed");

  // Yaw 0 faces +Z, so right is -X and yaw 90 faces -X.
  mc::client::PlayerState strafing = on_floor();
  mc::client::PlayerInput right;
  right.right = true;
  for (int i = 0; i < 60; ++i)
    mc::client::step_player(&strafing, right, 1.0 / 60.0, floor);
  check(strafing.x < 0.5, "right of south is west (-X)");
  check_near(strafing.x, 0.5 - mc::client::kPlayerWalkSpeed, 0.02, "strafe speed");

  mc::client::PlayerState west = on_floor();
  west.yaw = 90.0f;
  for (int i = 0; i < 60; ++i)
    mc::client::step_player(&west, forward, 1.0 / 60.0, floor);
  check(west.x < 0.5, "yaw 90 looks west (-X)");

  // A wall at z=2: the 0.6-wide box stops with its leading face on the block,
  // i.e. the centre at 1.7. The floor stays solid underneath it.
  const mc::client::SolidQuery wall = [](int x, int y, int z) {
    if (y <= 63)
      return true;
    return z == 2 && y <= 65 && x >= -2 && x <= 2;
  };
  mc::client::PlayerState runner = on_floor();
  mc::client::PlayerInput push;
  push.forward = true;
  for (int i = 0; i < 120; ++i)
    mc::client::step_player(&runner, push, 1.0 / 60.0, wall);
  check_near(runner.z, 1.7, 1e-3, "the box stops at the wall face");
  check(runner.vz == 0.0, "a wall zeroes the blocked axis velocity");
  check(runner.on_ground, "the runner is still grounded while pushing the wall");

  mc::client::PlayerState jumper = on_floor();
  settle(&jumper, floor);
  mc::client::PlayerInput jump;
  jump.jump = true;
  double peak = jumper.y;
  for (int i = 0; i < 120; ++i) {
    mc::client::step_player(&jumper, i == 0 ? jump : mc::client::PlayerInput{}, 1.0 / 60.0,
                            floor);
    peak = std::max(peak, jumper.y);
  }
  check(peak > 64.6, "a jump leaves the floor");
  check_near(jumper.y, 64.0, 1e-4, "the jump lands back on the floor");
  check(jumper.on_ground, "the landing is grounded");

  check_decoded_chunks();

  if (failures == 0) {
    std::printf("player: all checks passed\n");
    return 0;
  }
  std::fprintf(stderr, "player: %d failure(s)\n", failures);
  return 1;
}
