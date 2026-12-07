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

  // Auto-step (14C-7): a grounded walk climbs a shape up to vanilla's 0.6, so
  // the slab's half and a stair's second half are walked up, while a full cube
  // and a box taller than the step still stop the walk at their face. The floor
  // is the unit cube below y 64, and each path puts one block in the cell at
  // z = 1.
  const auto path = [](mc::client::BlockShape block) {
    return [block](int, int y, int z) {
      if (y <= 63) {
        mc::client::BlockShape floor;
        floor.count = 1;
        return floor;
      }
      return y == 64 && z == 1 ? block : mc::client::BlockShape{};
    };
  };
  mc::client::PlayerInput walk_into;
  walk_into.forward = true;
  const auto crossed = [&walk_into](mc::client::PlayerState* player, int ticks,
                                    const mc::client::ShapeQuery& shapes) {
    for (int i = 0; i < ticks; ++i)
      mc::client::step_player(player, walk_into, 1.0 / 60.0, shapes);
  };
  const auto standing = [] {
    mc::client::PlayerState player;
    player.x = 0.5;
    player.y = 64.0;
    player.z = 0.5;
    return player;
  };

  // The slab's own top is still what a fall lands on.
  const mc::client::ShapeQuery slab_path = path(
      mc::client::block_shape("minecraft:oak_slab", "type=bottom,waterlogged=false"));
  mc::client::PlayerState on_slab;
  on_slab.x = 0.5;
  on_slab.y = 66.0;
  on_slab.z = 1.5;
  for (int i = 0; i < 120; ++i)
    mc::client::step_player(&on_slab, {}, 1.0 / 60.0, slab_path);
  check_near(on_slab.y, 64.5, 1e-4, "a fall lands on the slab's own top, not the cube's");

  // The same slab from the floor is a 0.5 step up.
  mc::client::PlayerState onto_slab = standing();
  crossed(&onto_slab, 12, slab_path);
  check_near(onto_slab.y, 64.5, 1e-4, "a grounded walk steps up onto a slab");
  check(onto_slab.z > 1.0, "the walk crossed the slab's face instead of stopping at it");

  // The step is for a walk that started on the ground. The same face taken in
  // mid-air is not a step: the move stops at the face and the body keeps
  // falling, so a jump cannot climb a slab's side.
  mc::client::PlayerState airborne = standing();
  airborne.y = 64.2; // overlapping the slab's half vertically, off the floor
  airborne.on_ground = false;
  crossed(&airborne, 3, slab_path);
  check_near(airborne.z, 0.7, 1e-3, "an airborne walk stops at the slab's face");
  check(airborne.y < 64.5, "an airborne walk is not stepped onto the slab");

  // A straight stair is two of those steps: the base, then the step.
  const mc::client::ShapeQuery stair_path = path(mc::client::block_shape(
      "minecraft:oak_stairs", "facing=south,half=bottom,shape=straight"));
  mc::client::PlayerState up_stair = standing();
  for (int i = 0; i < 60 && up_stair.y < 64.9; ++i)
    mc::client::step_player(&up_stair, walk_into, 1.0 / 60.0, stair_path);
  check_near(up_stair.y, 65.0, 1e-4, "a stair's base and its step are two 0.5 climbs");
  check(up_stair.z > 1.1 && up_stair.z < 1.6, "the second climb happened at the step's face");

  // A full cube is taller than the step, so the lifted move is blocked too and
  // the walk stops where it always did: at the cell face.
  mc::client::BlockShape cube;
  cube.count = 1;
  mc::client::PlayerState at_cube = standing();
  crossed(&at_cube, 12, path(cube));
  check_near(at_cube.z, 0.7, 1e-3, "a full cube still stops the walk at its face");
  check_near(at_cube.y, 64.0, 1e-4, "a full cube is not stepped onto");

  // And so is anything above the 0.6 step, even by a hair.
  mc::client::BlockShape taller;
  taller.count = 1;
  taller.boxes[0].hi[1] = 0.65;
  mc::client::PlayerState at_taller = standing();
  crossed(&at_taller, 12, path(taller));
  check_near(at_taller.z, 0.7, 1e-3, "a box above the step height stops the walk");
  check_near(at_taller.y, 64.0, 1e-4, "a box above the step height is not climbed");

  // Fences and walls (14C-8): vanilla's *collision* boxes, which are taller
  // than the models (1.5 — the invisible half above the rail) and, for a
  // fence, wider (a 4-px arm where the model draws a 2-px rail). Each state is
  // compared with the game's own collision data on a 1/16 grid of sample
  // points: a sample must be covered exactly when one of vanilla's boxes covers
  // it, so the client's decomposition may differ but not what it occupies. The
  // samples include 1.6, above both shapes, which pins the 1.5 height.
  struct Rect {
    double lo[3];
    double hi[3];
  };
  const auto inside = [](const double lo[3], const double hi[3], const double point[3]) {
    return point[0] > lo[0] && point[0] < hi[0] && point[1] > lo[1] && point[1] < hi[1] &&
           point[2] > lo[2] && point[2] < hi[2];
  };
  const auto covered = [&inside](const mc::client::BlockShape& shape, const double point[3]) {
    for (int i = 0; i < shape.count; ++i)
      if (inside(shape.boxes[i].lo, shape.boxes[i].hi, point))
        return true;
    return false;
  };
  const auto union_covered = [&inside](const std::vector<Rect>& rects, const double point[3]) {
    for (const Rect& rect : rects)
      if (inside(rect.lo, rect.hi, point))
        return true;
    return false;
  };
  const auto matches_collision = [&](const char* name, const char* props,
                                     const std::vector<Rect>& rects, const char* label) {
    const mc::client::BlockShape shape = shape_of(name, props);
    const double heights[] = {0.25, 0.75, 1.25, 1.4, 1.6};
    for (const double y : heights) {
      for (int zi = 0; zi < 16; ++zi) {
        for (int xi = 0; xi < 16; ++xi) {
          const double point[3] = {(xi + 0.5) / 16.0, y, (zi + 0.5) / 16.0};
          if (covered(shape, point) == union_covered(rects, point))
            continue;
          std::fprintf(stderr, "FAIL: %s: (%.4f, %.2f, %.4f) is %s vanilla's collision shape\n",
                       label, point[0], point[1], point[2],
                       covered(shape, point) ? "outside" : "inside");
          ++failures;
          return;
        }
      }
    }
  };
  const Rect fence_post{{6 / 16.0, 0.0, 6 / 16.0}, {10 / 16.0, 1.5, 10 / 16.0}};
  const Rect fence_north{{6 / 16.0, 0.0, 0.0}, {10 / 16.0, 1.5, 10 / 16.0}};
  const Rect fence_south{{6 / 16.0, 0.0, 6 / 16.0}, {10 / 16.0, 1.5, 1.0}};
  const Rect fence_east{{10 / 16.0, 0.0, 6 / 16.0}, {1.0, 1.5, 10 / 16.0}};
  const Rect fence_west{{0.0, 0.0, 6 / 16.0}, {6 / 16.0, 1.5, 10 / 16.0}};
  matches_collision("minecraft:oak_fence",
                    "east=false,north=false,south=false,waterlogged=false,west=false",
                    {fence_post}, "a fence with no connections is its post");
  matches_collision("minecraft:oak_fence",
                    "east=false,north=true,south=false,waterlogged=false,west=false",
                    {fence_post, fence_north}, "a fence's north arm");
  matches_collision("minecraft:oak_fence",
                    "east=false,north=true,south=true,waterlogged=false,west=false",
                    {fence_post, fence_north, fence_south}, "a fence's opposite arms");
  matches_collision("minecraft:oak_fence",
                    "east=true,north=true,south=true,waterlogged=false,west=true",
                    {fence_post, fence_north, fence_south, fence_east, fence_west},
                    "a fence's four arms");

  const Rect wall_post{{4 / 16.0, 0.0, 4 / 16.0}, {12 / 16.0, 1.5, 12 / 16.0}};
  const Rect wall_north{{5 / 16.0, 0.0, 0.0}, {11 / 16.0, 1.5, 4 / 16.0}};
  const Rect wall_south{{5 / 16.0, 0.0, 12 / 16.0}, {11 / 16.0, 1.5, 1.0}};
  const Rect wall_east{{12 / 16.0, 0.0, 5 / 16.0}, {1.0, 1.5, 11 / 16.0}};
  const Rect wall_west{{0.0, 0.0, 5 / 16.0}, {4 / 16.0, 1.5, 11 / 16.0}};
  const Rect wall_north_freestanding{{5 / 16.0, 0.0, 0.0}, {11 / 16.0, 1.5, 11 / 16.0}};
  const Rect wall_south_freestanding{{5 / 16.0, 0.0, 5 / 16.0}, {11 / 16.0, 1.5, 1.0}};
  matches_collision("minecraft:cobblestone_wall",
                    "east=none,north=none,south=none,up=true,waterlogged=false,west=none",
                    {wall_post}, "a wall with no connections is its post");
  matches_collision("minecraft:cobblestone_wall",
                    "east=none,north=low,south=none,up=true,waterlogged=false,west=none",
                    {wall_post, wall_north}, "a low wall arm");
  matches_collision("minecraft:cobblestone_wall",
                    "east=none,north=tall,south=none,up=true,waterlogged=false,west=none",
                    {wall_post, wall_north}, "a tall wall arm collides like a low one");
  matches_collision("minecraft:cobblestone_wall",
                    "east=none,north=low,south=low,up=true,waterlogged=false,west=none",
                    {wall_post, wall_north, wall_south}, "a wall's opposite arms");
  matches_collision("minecraft:cobblestone_wall",
                    "east=tall,north=tall,south=tall,up=true,waterlogged=false,west=tall",
                    {wall_post, wall_north, wall_south, wall_east, wall_west},
                    "a wall's four tall arms");
  matches_collision("minecraft:cobblestone_wall",
                    "east=none,north=none,south=none,up=false,waterlogged=false,west=none",
                    {}, "a wall without its post and arms occupies nothing");
  matches_collision("minecraft:cobblestone_wall",
                    "east=none,north=low,south=none,up=false,waterlogged=false,west=none",
                    {wall_north_freestanding}, "a post-less wall arm reaches in further");
  matches_collision("minecraft:cobblestone_wall",
                    "east=none,north=low,south=low,up=false,waterlogged=false,west=none",
                    {wall_north_freestanding, wall_south_freestanding},
                    "a post-less pair of arms meets in the middle");

  // A fence post and a wall post are both thinner than the cell, so a walk
  // stops *inside* the block's cell rather than at its face, and both are 1.5
  // tall: the 0.6 step does not lift the walk over them.
  mc::client::PlayerState at_fence = standing();
  crossed(&at_fence, 12,
          path(shape_of("minecraft:oak_fence",
                        "east=false,north=false,south=false,waterlogged=false,west=false")));
  check_near(at_fence.z, 1.075, 1e-3, "a walk stops at a fence post's own face");
  check_near(at_fence.y, 64.0, 1e-4, "a fence is too tall to step");
  mc::client::PlayerState at_wall = standing();
  crossed(&at_wall, 12,
          path(shape_of("minecraft:cobblestone_wall",
                        "east=none,north=none,south=none,up=true,waterlogged=false,west=none")));
  check_near(at_wall.z, 0.95, 1e-3, "a walk stops at a wall post's own face");
  check_near(at_wall.y, 64.0, 1e-4, "a wall is too tall to step");

  // Panes (14C-9): the same idea from `CrossCollisionBlock`, but the model *is*
  // the collision — a 7..9 px post and arm, one block tall, with no invisible
  // half. A bar is the same cross with a different texture.
  const Rect pane_post{{7 / 16.0, 0.0, 7 / 16.0}, {9 / 16.0, 1.0, 9 / 16.0}};
  const Rect pane_north{{7 / 16.0, 0.0, 0.0}, {9 / 16.0, 1.0, 7 / 16.0}};
  const Rect pane_south{{7 / 16.0, 0.0, 9 / 16.0}, {9 / 16.0, 1.0, 1.0}};
  const Rect pane_east{{9 / 16.0, 0.0, 7 / 16.0}, {1.0, 1.0, 9 / 16.0}};
  const Rect pane_west{{0.0, 0.0, 7 / 16.0}, {7 / 16.0, 1.0, 9 / 16.0}};
  matches_collision("minecraft:glass_pane",
                    "east=false,north=false,south=false,waterlogged=false,west=false",
                    {pane_post}, "a pane with no connections is its post");
  matches_collision("minecraft:glass_pane",
                    "east=false,north=true,south=false,waterlogged=false,west=false",
                    {pane_post, pane_north}, "a pane's north arm");
  matches_collision("minecraft:glass_pane",
                    "east=false,north=true,south=true,waterlogged=false,west=false",
                    {pane_post, pane_north, pane_south}, "a pane's opposite arms");
  matches_collision("minecraft:glass_pane",
                    "east=true,north=true,south=true,waterlogged=false,west=true",
                    {pane_post, pane_north, pane_south, pane_east, pane_west},
                    "a pane's four arms");
  matches_collision("minecraft:iron_bars",
                    "east=false,north=false,south=false,waterlogged=false,west=false",
                    {pane_post}, "iron bars are the same cross as a pane");

  // Fence gates (14C-9): closed, a 4-px plane across the whole cell and 1.5
  // tall; open, nothing at all. The plane is thin in the axis the gate faces.
  const Rect gate_north{{0.0, 0.0, 6 / 16.0}, {1.0, 1.5, 10 / 16.0}};
  const Rect gate_east{{6 / 16.0, 0.0, 0.0}, {10 / 16.0, 1.5, 1.0}};
  matches_collision("minecraft:oak_fence_gate",
                    "facing=north,in_wall=false,open=false,powered=false", {gate_north},
                    "a closed north gate is a 4-px plane running east-west");
  matches_collision("minecraft:oak_fence_gate",
                    "facing=east,in_wall=false,open=false,powered=false", {gate_east},
                    "a closed east gate is a 4-px plane running north-south");
  matches_collision("minecraft:oak_fence_gate",
                    "facing=north,in_wall=true,open=false,powered=true", {gate_north},
                    "`in_wall` changes the model, not the collision");
  matches_collision("minecraft:oak_fence_gate",
                    "facing=north,in_wall=false,open=true,powered=false", {},
                    "an open north gate has no collision");
  matches_collision("minecraft:oak_fence_gate",
                    "facing=east,in_wall=true,open=true,powered=true", {},
                    "an open gate has no collision, in wall or not");

  // A pane post is a whole block tall, so the walk stops inside its cell and is
  // not stepped over; a closed gate stops at its 4-px plane, and an open one
  // lets the walk straight through.
  mc::client::PlayerState at_pane = standing();
  crossed(&at_pane, 12,
          path(shape_of("minecraft:glass_pane",
                        "east=false,north=false,south=false,waterlogged=false,west=false")));
  check_near(at_pane.z, 1.1375, 1e-3, "a walk stops at a pane post's own face");
  check_near(at_pane.y, 64.0, 1e-4, "a pane is a whole block tall");
  mc::client::PlayerState at_gate = standing();
  crossed(&at_gate, 12,
          path(shape_of("minecraft:oak_fence_gate",
                        "facing=north,in_wall=false,open=false,powered=false")));
  check_near(at_gate.z, 1.075, 1e-3, "a closed gate stops the walk at its plane");
  check_near(at_gate.y, 64.0, 1e-4, "a closed gate is too tall to step");
  mc::client::PlayerState through_gate = standing();
  crossed(&through_gate, 40,
          path(shape_of("minecraft:oak_fence_gate",
                        "facing=north,in_wall=false,open=true,powered=false")));
  check(through_gate.z > 2.5, "an open gate has no collision to stop the walk");

  // Doors (14C-10): one 3-px plane, full height in both halves (`half` and
  // `powered` change nothing). Shut, it is flush against the edge opposite
  // `facing`; open, it has swung a quarter turn — clockwise for a left hinge —
  // and still collides, unlike a gate.
  const Rect door_north{{0.0, 0.0, 13 / 16.0}, {1.0, 1.0, 1.0}};
  const Rect door_south{{0.0, 0.0, 0.0}, {1.0, 1.0, 3 / 16.0}};
  const Rect door_east{{0.0, 0.0, 0.0}, {3 / 16.0, 1.0, 1.0}};
  const Rect door_west{{13 / 16.0, 0.0, 0.0}, {1.0, 1.0, 1.0}};
  matches_collision("minecraft:oak_door",
                    "facing=north,half=lower,hinge=left,open=false,powered=false",
                    {door_north}, "a shut north door is a 3-px plane on the south face");
  matches_collision("minecraft:oak_door",
                    "facing=south,half=lower,hinge=left,open=false,powered=false",
                    {door_south}, "a shut south door stands against the north face");
  matches_collision("minecraft:oak_door",
                    "facing=east,half=lower,hinge=right,open=false,powered=true",
                    {door_east}, "a shut east door stands against the west face");
  matches_collision("minecraft:oak_door",
                    "facing=west,half=lower,hinge=left,open=false,powered=false",
                    {door_west}, "a shut west door stands against the east face");
  matches_collision("minecraft:oak_door",
                    "facing=north,half=upper,hinge=left,open=false,powered=true",
                    {door_north}, "the upper half carries the lower half's plane");
  matches_collision("minecraft:iron_door",
                    "facing=north,half=lower,hinge=left,open=true,powered=false",
                    {door_east}, "an open left-hinged door swings clockwise");
  matches_collision("minecraft:iron_door",
                    "facing=north,half=lower,hinge=right,open=true,powered=false",
                    {door_west}, "an open right-hinged door swings the other way");
  matches_collision("minecraft:oak_door",
                    "facing=east,half=upper,hinge=left,open=true,powered=true",
                    {door_south}, "an open east door's plane lands on the south edge");

  // A shut door's panel is 3 px against the far face, so a walk from the other
  // side passes the cell's face and stops 1.5125 in — where a cube stopped it
  // at 0.7 — and is not stepped, the plane being a whole block in its cell. An
  // open door's swung plane is turned out of the walk's way.
  mc::client::PlayerState at_door = standing();
  crossed(&at_door, 20,
          path(shape_of("minecraft:oak_door",
                        "facing=north,half=lower,hinge=left,open=false,powered=false")));
  check_near(at_door.z, 1.5125, 1e-3, "a walk stops at a shut door's 3-px panel");
  check_near(at_door.y, 64.0, 1e-4, "a door is a whole block in both halves");
  mc::client::PlayerState through_door = standing();
  crossed(&through_door, 40,
          path(shape_of("minecraft:oak_door",
                        "facing=north,half=lower,hinge=left,open=true,powered=false")));
  check(through_door.z > 2.5, "an open door's swung plane is out of the walk's way");

  // Chests (14C-11): `ChestBlock.SHAPE` is 1..15 px on both horizontal axes and
  // 0..14 px high, so the box is inset from every side but the floor. `facing`,
  // `type` and `waterlogged` are model only, and the trapped and ender chests
  // use the same box.
  const Rect chest_box{{1 / 16.0, 0.0, 1 / 16.0}, {15 / 16.0, 14 / 16.0, 15 / 16.0}};
  matches_collision("minecraft:chest", "facing=north,type=single,waterlogged=false",
                    {chest_box}, "a chest is the 14-px box vanilla gives it");
  matches_collision("minecraft:trapped_chest", "facing=east,type=left,waterlogged=true",
                    {chest_box}, "a trapped chest shares the chest's box");
  matches_collision("minecraft:ender_chest", "facing=north,waterlogged=false", {chest_box},
                    "an ender chest shares the chest's box");

  // The near face is 1 px in, so the walk gets 1 px further than it would into
  // a cube (0.7625 against 0.7); 14 px is above the 0.6 step, so the feet stay
  // on the floor.
  mc::client::PlayerState at_chest = standing();
  crossed(&at_chest, 20,
          path(shape_of("minecraft:chest",
                        "facing=north,type=single,waterlogged=false")));
  check_near(at_chest.z, 0.7625, 1e-3, "a walk stops at a chest's inset face");
  check_near(at_chest.y, 64.0, 1e-4, "a chest is too tall to step");

  std::printf("  shapes: slabs are their half, stairs base+step+corner, fences, walls,"
              " panes, gates, doors and chests their own boxes, and a grounded"
              " auto-step climbs a half but not a cube\n");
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
