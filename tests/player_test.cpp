// SPDX-License-Identifier: GPL-3.0-or-later
//
// Phase 14B step 4: the client's movement model. No window, no server and no
// SDL -- a synthetic floor and wall are enough to pin the sign of yaw, the
// walk speed, the contact boundary and the jump/landing loop. The last checks
// build a one-cell decoded section from the real block-state table, so the
// solidity query is exercised through the same registry ids the wire carries.

#include <cmath>
#include <cstdio>
#include <string>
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

void settle(mc::client::PlayerState* player, const mc::client::ShapeQuery& solid) {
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

mc::client::ShapeQuery cube_query() {
  return [](int, int y, int) {
    mc::client::BlockShape shape;
    shape.count = y <= 63 ? 1 : 0;
    return shape;
  };
}

// The boxes each block state really has: a slab is a half, a stair is the full
// half plus its step (and the corner an inner one adds).
void check_shapes() {
  const auto shape_of = [](const char* name, const char* props) {
    return mc::client::block_shape(name, props);
  };
  const auto stone = shape_of("minecraft:stone", "");
  check(stone.count == 1 && stone.boxes[0].lo[1] == 0.0 && stone.boxes[0].hi[1] == 1.0,
        "stone is the unit cube");
  const auto torch = shape_of("minecraft:torch", "");
  check(torch.count == 0, "a block that does not block motion has no boxes");

  const auto bottom = shape_of("minecraft:oak_slab", "type=bottom,waterlogged=false");
  check(bottom.count == 1 && bottom.boxes[0].lo[1] == 0.0 && bottom.boxes[0].hi[1] == 0.5,
        "a bottom slab is the lower half");
  const auto top = shape_of("minecraft:oak_slab", "type=top,waterlogged=false");
  check(top.count == 1 && top.boxes[0].lo[1] == 0.5 && top.boxes[0].hi[1] == 1.0,
        "a top slab is the upper half");
  const auto doubled = shape_of("minecraft:oak_slab", "type=double,waterlogged=false");
  check(doubled.count == 1 && doubled.boxes[0].hi[1] == 1.0, "a double slab is the cube");

  // Every stair variant's footprint, from 26.3's own model data
  // (`assets/minecraft/blockstates/oak_stairs.json` and the models it names):
  // the models are unions of half-cells and the blockstate's `x: 180`/`y`
  // rotations only move them among the eight, so one 8-bit mask per variant
  // says the footprint exactly. Bit (y * 4 + z * 2 + x) is the half-cell at
  // (x, y, z) / 2; the client's boxes are rasterised the same way and compared,
  // corners and hanging halves included.
  struct StairsRow {
    const char* shape;
    unsigned mask[2][4]; // [bottom, top][north, east, south, west]
  };
  const StairsRow rows[] = {
      {"straight", {{0x3f, 0xaf, 0xcf, 0x5f}, {0xf3, 0xfa, 0xfc, 0xf5}}},
      {"inner_left", {{0x7f, 0xbf, 0xef, 0xdf}, {0xf7, 0xfb, 0xfe, 0xfd}}},
      {"inner_right", {{0xbf, 0xef, 0xdf, 0x7f}, {0xfb, 0xfe, 0xfd, 0xf7}}},
      {"outer_left", {{0x1f, 0x2f, 0x8f, 0x4f}, {0xf1, 0xf2, 0xf8, 0xf4}}},
      {"outer_right", {{0x2f, 0x8f, 0x4f, 0x1f}, {0xf2, 0xf8, 0xf4, 0xf1}}},
  };
  const char* facings[] = {"north", "east", "south", "west"};
  for (const StairsRow& row : rows) {
    for (int half = 0; half < 2; ++half) {
      for (int facing = 0; facing < 4; ++facing) {
        const std::string props = std::string("facing=") + facings[facing] +
                                  ",half=" + (half ? "top" : "bottom") +
                                  ",shape=" + row.shape;
        const auto stair = shape_of("minecraft:oak_stairs", props.c_str());
        unsigned mask = 0;
        for (int y = 0; y < 2; ++y) {
          for (int z = 0; z < 2; ++z) {
            for (int x = 0; x < 2; ++x) {
              const double lo[3] = {x * 0.5, y * 0.5, z * 0.5};
              bool inside = false;
              for (int i = 0; i < stair.count && !inside; ++i) {
                const auto& box = stair.boxes[i];
                inside = box.lo[0] <= lo[0] && box.hi[0] >= lo[0] + 0.5 &&
                         box.lo[1] <= lo[1] && box.hi[1] >= lo[1] + 0.5 &&
                         box.lo[2] <= lo[2] && box.hi[2] >= lo[2] + 0.5;
              }
              if (inside)
                mask |= 1u << (y * 4 + z * 2 + x);
            }
          }
        }
        const std::string message = "stair footprint matches 26.3's models: " + props;
        check(mask == row.mask[half][facing], message.c_str());
      }
    }
  }

  // Walking off a slab and into a straight stair's step. The slab puts the feet
  // half a block up; the step then stops the box in the middle of its cell
  // (2.5 - 0.3), where a cube would have stopped it at the cell face long
  // before, on the slab's top.
  const mc::client::ShapeQuery shapes = [](int, int y, int z) {
    if (y <= 63) {
      mc::client::BlockShape floor;
      floor.count = 1;
      return floor;
    }
    if (y == 64 && z == 1)
      return mc::client::block_shape("minecraft:oak_slab", "type=bottom,waterlogged=false");
    if (y == 64 && z == 2)
      return mc::client::block_shape("minecraft:oak_stairs",
                                     "facing=south,half=bottom,shape=straight");
    return mc::client::BlockShape{};
  };
  // The control: the same slab to stand on, but a full cube where the stair is.
  const mc::client::ShapeQuery cube_wall = [](int, int y, int z) {
    if (y == 64 && z == 1)
      return mc::client::block_shape("minecraft:oak_slab", "type=bottom,waterlogged=false");
    mc::client::BlockShape shape;
    shape.count = (y <= 63 || (y == 64 && z == 2)) ? 1 : 0;
    return shape;
  };
  mc::client::PlayerState on_slab;
  on_slab.x = 0.5;
  on_slab.y = 66.0;
  on_slab.z = 1.5;
  for (int i = 0; i < 120; ++i)
    mc::client::step_player(&on_slab, {}, 1.0 / 60.0, shapes);
  check_near(on_slab.y, 64.5, 1e-4, "a fall lands on the slab's own top, not the cube's");
  mc::client::PlayerInput walk_into;
  walk_into.forward = true;
  for (int i = 0; i < 120; ++i)
    mc::client::step_player(&on_slab, walk_into, 1.0 / 60.0, shapes);
  check_near(on_slab.z, 2.2, 1e-3, "the step stops the walk in the middle of its cell");
  check_near(on_slab.y, 64.5, 1e-4, "the walk stays on the slab and step tops");

  mc::client::PlayerState at_cube;
  at_cube.x = 0.5;
  at_cube.y = 66.0;
  at_cube.z = 1.5;
  for (int i = 0; i < 120; ++i)
    mc::client::step_player(&at_cube, {}, 1.0 / 60.0, cube_wall);
  check_near(at_cube.y, 64.5, 1e-4, "the control lands on the same slab");
  for (int i = 0; i < 120; ++i)
    mc::client::step_player(&at_cube, walk_into, 1.0 / 60.0, cube_wall);
  check_near(at_cube.z, 1.7, 1e-3, "a cube stops the same walk at the cell face");

  std::printf("  shapes: slabs are their half, stairs base+step+corner, and a walk into a step stops at its face\n");
}

void check_reconciliation() {
  const mc::client::ShapeQuery floor = cube_query();
  mc::client::PlayerInput forward;
  forward.forward = true;

  // Twenty ticks of walking from tick 100, recording each tick's state before
  // its input — the state a replay has to start from.
  struct Walked {
    mc::client::PositionHistory history;
    std::vector<mc::client::PlayerState> before;
    mc::client::PlayerState end;
  };
  const auto walk = [&floor, &forward]() {
    Walked walked;
    mc::client::PlayerState local = on_floor();
    for (int tick = 100; tick < 120; ++tick) {
      walked.before.push_back(local);
      mc::client::record_tick(&walked.history, tick, local, forward, 1.0 / 20.0);
      mc::client::step_player(&local, forward, 1.0 / 20.0, floor);
    }
    walked.end = local;
    return walked;
  };

  // A packet carrying the position the client predicted at its tick agrees:
  // the replay reproduces the local state, so it is kept rather than snapped.
  Walked agreeing = walk();
  mc::client::PlayerState local = agreeing.end;
  mc::client::ServerPosition server;
  server.tick = 110;
  server.x = agreeing.before[10].x;
  server.y = agreeing.before[10].y;
  server.z = agreeing.before[10].z;
  server.yaw = local.yaw;
  server.pitch = local.pitch;
  server.on_ground = true;
  mc::client::ReconcileStats stats;
  mc::client::apply_server_position(&local, server, floor, &agreeing.history, &stats);
  check(stats.applied == 1 && stats.replayed == 0 && stats.snapped == 0,
        "an agreeing packet is applied, not replayed");
  check_near(local.z, agreeing.end.z, 1e-9,
             "an agreeing packet leaves the local position alone");
  check(!agreeing.history.holds(110) && agreeing.history.holds(119),
        "the applied tick is trimmed, the ones after it kept");

  // The same tick a block further along: the client rewinds to the server's
  // state and replays its own ten ticks from there, so the prediction keeps
  // the server's correction and its own input after it.
  Walked walked = walk();
  local = walked.end;
  mc::client::PlayerState expected = walked.before[10];
  expected.z += 1.0;
  for (int tick = 110; tick < 120; ++tick)
    mc::client::step_player(&expected, forward, 1.0 / 20.0, floor);
  server.z = walked.before[10].z + 1.0;
  stats = {};
  mc::client::apply_server_position(&local, server, floor, &walked.history, &stats);
  check(stats.replayed == 1 && stats.applied == 0,
        "a disagreeing packet is replayed over");
  check_near(local.z, expected.z, 1e-6,
             "the replay lands where the server's state plus the input does");
  check(local.z > walked.end.z, "the replay took the server's correction");
  check(stats.worst_error > mc::client::kPositionTolerance,
        "the disagreement is past the tolerance");

  // A tick the history does not hold (a long frame, or a resync) snaps to the
  // server's state, forgets the inputs it could no longer replay, and drops the
  // velocity the client carried into the correction.
  Walked stale = walk();
  local = stale.end;
  local.vx = 3.0;
  local.vy = -8.0;
  local.vz = 1.5;
  server.tick = 60;
  server.z = 12.5;
  stats = {};
  mc::client::apply_server_position(&local, server, floor, &stale.history, &stats);
  check(stats.snapped == 1, "a tick older than the history snaps instead of replaying");
  check_near(local.z, 12.5, 1e-9, "the snap takes the server's position");
  check(local.vx == 0.0 && local.vy == 0.0 && local.vz == 0.0,
        "a snap drops the velocity carried into it");
  check(stale.history.newest < 0, "a snap forgets the history");

  // A relative packet carries deltas: the fold adds those fields to the local
  // state and keeps the absolute ones as they arrived.
  mc::client::PlayerState local_fold = on_floor();
  local_fold.yaw = 20.0f;
  mc::client::ServerPosition packet;
  packet.x = 0.25;
  packet.y = 0.5;
  packet.z = -1.5;
  packet.yaw = 5.0f;
  packet.pitch = -4.0f;
  packet.on_ground = true;
  const mc::client::ServerPosition folded = mc::client::fold_relative_position(
      packet,
      mc::client::kRelativeX | mc::client::kRelativeZ | mc::client::kRelativeYaw,
      local_fold);
  check_near(folded.x, local_fold.x + 0.25, 1e-9, "a relative x is added to the local x");
  check_near(folded.y, 0.5, 1e-9, "an absolute y replaces the local y");
  check_near(folded.z, local_fold.z - 1.5, 1e-9, "a relative z is added to the local z");
  check_near(folded.yaw, 25.0, 1e-6, "a relative yaw is added to the local yaw");
  check_near(folded.pitch, -4.0, 1e-6, "an absolute pitch replaces the local pitch");
  check(folded.on_ground, "the fold keeps the ground flag the caller set");

  std::printf("  reconcile: an agreeing packet kept the local state, a disagreeing"
              " one replayed over it, an old one snapped its velocity away, the"
              " relatives folded\n");
}

} // namespace

int main() {
  const mc::client::ShapeQuery floor = cube_query();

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
  const mc::client::ShapeQuery wall = [](int x, int y, int z) {
    mc::client::BlockShape shape;
    shape.count = (y <= 63 || (z == 2 && y <= 65 && x >= -2 && x <= 2)) ? 1 : 0;
    return shape;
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

  check_shapes();
  check_reconciliation();
  check_decoded_chunks();

  if (failures == 0) {
    std::printf("player: all checks passed\n");
    return 0;
  }
  std::fprintf(stderr, "player: %d failure(s)\n", failures);
  return 1;
}
