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

// The distance between two feet positions.
double distance(double ax, double ay, double az, double bx, double by, double bz) {
  const double dx = ax - bx, dy = ay - by, dz = az - bz;
  return std::sqrt(dx * dx + dy * dy + dz * dz);
}

int floor_div16(int value) {
  return value >= 0 ? value / 16 : -((-value + 15) / 16);
}

int local16(int value) {
  return value - floor_div16(value) * 16;
}

// One property of a canonical property string ("facing=east,half=top,...").
std::string_view prop_value(std::string_view props, std::string_view key) {
  for (std::size_t pos = 0; pos < props.size();) {
    const std::size_t end = std::min(props.find(',', pos), props.size());
    const std::string_view pair = props.substr(pos, end - pos);
    if (pair.starts_with(key) && pair.size() > key.size() && pair[key.size()] == '=')
      return pair.substr(key.size() + 1);
    pos = end + 1;
  }
  return {};
}

// A horizontal direction as a quadrant: north, east, south, west are 0..3 and a
// clockwise turn is one step. -1 for anything else.
int quadrant_of(std::string_view name) {
  if (name == "east")
    return 1;
  if (name == "south")
    return 2;
  if (name == "west")
    return 3;
  if (name == "north")
    return 0;
  return -1;
}

// Move one axis and stop flush against the first blocking box, returning whether
// a box stopped it. Reverting to the last safe position and bisecting gives the
// contact point a vanilla axis sweep does, box by box. A zero velocity on
// contact is what lets the other axis keep sliding along a wall; a step's trial
// move keeps it.
bool move_axis(PlayerState* player, int axis, double delta, const ShapeQuery& shapes,
               bool stop = true) {
  if (delta == 0.0)
    return false;
  double* position = axis == 0 ? &player->x : axis == 1 ? &player->y : &player->z;
  double* velocity = axis == 0 ? &player->vx : axis == 1 ? &player->vy : &player->vz;
  const double start = *position;
  *position = start + delta;
  if (!player_box_collides(player->x, player->y, player->z, shapes))
    return false;

  double low = 0.0;
  double high = 1.0;
  for (int i = 0; i < 12; ++i) {
    const double middle = (low + high) * 0.5;
    *position = start + delta * middle;
    if (player_box_collides(player->x, player->y, player->z, shapes))
      high = middle;
    else
      low = middle;
  }
  *position = start + delta * low;
  if (stop)
    *velocity = 0.0;
  if (axis == 1 && delta < 0.0)
    player->on_ground = true;
  return true;
}

// Vanilla's auto-step: after a grounded horizontal move is blocked, lift the box
// by the step height, retry that move there, and settle back down. A taller
// obstacle blocks the lifted move too, and a settle that finds no surface above
// the old feet is refused, so only a real step is taken and a full cube still
// walls the walk. The settle lands the player on the shape's own top face.
bool step_up(PlayerState* player, const PlayerState& before, double dx, double dz,
             const ShapeQuery& shapes) {
  PlayerState lifted = before;
  lifted.y += kPlayerStepHeight;
  const bool blocked_x = move_axis(&lifted, 0, dx, shapes, false);
  const bool blocked_z = move_axis(&lifted, 2, dz, shapes, false);
  if (blocked_x || blocked_z)
    return false;
  move_axis(&lifted, 1, -kPlayerStepHeight, shapes, false);
  if (lifted.y <= before.y + kEpsilon)
    return false;
  *player = lifted;
  return true;
}

} // namespace

bool player_box_collides(double x, double y, double z, const ShapeQuery& shapes) {
  const int min_x = static_cast<int>(std::floor(x - kPlayerHalfWidth + kEpsilon));
  const int max_x = static_cast<int>(std::floor(x + kPlayerHalfWidth - kEpsilon));
  const int min_y = static_cast<int>(std::floor(y + kEpsilon));
  const int max_y = static_cast<int>(std::floor(y + kPlayerHeight - kEpsilon));
  const int min_z = static_cast<int>(std::floor(z - kPlayerHalfWidth + kEpsilon));
  const int max_z = static_cast<int>(std::floor(z + kPlayerHalfWidth - kEpsilon));
  for (int by = min_y; by <= max_y; ++by) {
    for (int bz = min_z; bz <= max_z; ++bz) {
      for (int bx = min_x; bx <= max_x; ++bx) {
        const BlockShape shape = shapes(bx, by, bz);
        for (int i = 0; i < shape.count; ++i) {
          const CollisionBox& box = shape.boxes[i];
          if (x + kPlayerHalfWidth > bx + box.lo[0] + kEpsilon &&
              x - kPlayerHalfWidth < bx + box.hi[0] - kEpsilon &&
              y + kPlayerHeight > by + box.lo[1] + kEpsilon &&
              y < by + box.hi[1] - kEpsilon &&
              z + kPlayerHalfWidth > bz + box.lo[2] + kEpsilon &&
              z - kPlayerHalfWidth < bz + box.hi[2] - kEpsilon)
            return true;
        }
      }
    }
  }
  return false;
}

void step_player(PlayerState* player, const PlayerInput& input, double dt,
                 const ShapeQuery& shapes) {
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
  // extra state to clear. The step has to remember whether the frame started on
  // the ground, because that flag is cleared here before the sweeps run.
  const bool grounded = player->on_ground;
  player->on_ground = false;
  player->vy -= kPlayerGravity * dt;
  player->vy = std::max(player->vy, -kPlayerTerminalVelocity);

  const double dx = player->vx * dt;
  const double dy = player->vy * dt;
  const double dz = player->vz * dt;
  const double distance = std::max({std::abs(dx), std::abs(dy), std::abs(dz)});
  const int steps = std::max(1, static_cast<int>(std::ceil(distance / kMaxSubstep)));
  for (int step = 0; step < steps; ++step) {
    const PlayerState before = *player;
    bool blocked = move_axis(player, 0, dx / steps, shapes);
    if (move_axis(player, 2, dz / steps, shapes))
      blocked = true;
    if (blocked && grounded)
      step_up(player, before, dx / steps, dz / steps, shapes);
    move_axis(player, 1, dy / steps, shapes);
  }
}

bool PositionHistory::holds(int tick) const {
  return newest >= 0 && tick >= first && tick <= newest;
}

const PositionHistory::Frame* PositionHistory::find(int tick) const {
  if (!holds(tick))
    return nullptr;
  const Frame& frame = frames[tick % kPositionHistoryTicks];
  return frame.tick == tick ? &frame : nullptr;
}

void PositionHistory::clear() {
  first = 0;
  newest = -1;
}

void record_tick(PositionHistory* history, int tick, const PlayerState& state,
                 const PlayerInput& input, double dt) {
  if (history == nullptr || tick <= history->newest)
    return;
  if (history->newest < 0 || tick != history->newest + 1)
    history->first = tick;
  else
    history->first = std::max(history->first, tick - kPositionHistoryTicks + 1);
  PositionHistory::Frame& frame = history->frames[tick % kPositionHistoryTicks];
  frame.tick = tick;
  frame.state = state;
  frame.input = input;
  frame.dt = dt;
  history->newest = tick;
}

ServerPosition fold_relative_position(const ServerPosition& packet, uint32_t relatives,
                                      const PlayerState& local) {
  ServerPosition absolute = packet;
  absolute.x = (relatives & kRelativeX) != 0 ? local.x + packet.x : packet.x;
  absolute.y = (relatives & kRelativeY) != 0 ? local.y + packet.y : packet.y;
  absolute.z = (relatives & kRelativeZ) != 0 ? local.z + packet.z : packet.z;
  absolute.yaw = (relatives & kRelativeYaw) != 0 ? local.yaw + packet.yaw : packet.yaw;
  absolute.pitch = (relatives & kRelativePitch) != 0 ? local.pitch + packet.pitch : packet.pitch;
  return absolute;
}

void apply_server_position(PlayerState* player, const ServerPosition& server,
                           const ShapeQuery& shapes, PositionHistory* history,
                           ReconcileStats* stats) {
  if (player == nullptr)
    return;

  const PositionHistory::Frame* start =
      history != nullptr ? history->find(server.tick) : nullptr;
  if (start == nullptr) {
    // Nothing to rewind to. When the client has not stepped past the server's
    // tick yet (the packet answers the report just sent), its own state *is*
    // the state after that tick, so the two can be compared directly and no
    // input is lost. A tick the history no longer holds is a desync: the
    // client gives up its own state.
    const bool caught_up = history != nullptr && history->newest < server.tick;
    const double error = distance(player->x, player->y, player->z, server.x, server.y,
                                  server.z);
    if (stats != nullptr)
      stats->worst_error = std::max(stats->worst_error, error);
    if (caught_up && error <= kPositionTolerance) {
      player->yaw = server.yaw;
      player->pitch = server.pitch;
      if (stats != nullptr)
        ++stats->applied;
      return;
    }
    // A snap is a correction, not motion: the velocity carried into it would
    // otherwise fling the player out of the place the server put them.
    player->x = server.x;
    player->y = server.y;
    player->z = server.z;
    player->vx = 0.0;
    player->vy = 0.0;
    player->vz = 0.0;
    player->yaw = server.yaw;
    player->pitch = server.pitch;
    player->on_ground = server.on_ground;
    if (history != nullptr)
      history->clear();
    if (stats != nullptr)
      ++stats->snapped;
    return;
  }

  // The server's tick starts from the server's own position, then the client's
  // recorded input after it runs through the same step the frame loop used.
  PlayerState replayed = start->state;
  replayed.x = server.x;
  replayed.y = server.y;
  replayed.z = server.z;
  replayed.yaw = server.yaw;
  replayed.pitch = server.pitch;
  replayed.on_ground = server.on_ground;
  for (int tick = server.tick; tick <= history->newest; ++tick) {
    const PositionHistory::Frame* frame = history->find(tick);
    if (frame == nullptr)
      break;
    step_player(&replayed, frame->input, frame->dt, shapes);
  }

  const double error =
      distance(player->x, player->y, player->z, replayed.x, replayed.y, replayed.z);
  if (stats != nullptr)
    stats->worst_error = std::max(stats->worst_error, error);
  if (error > kPositionTolerance) {
    *player = replayed;
    if (stats != nullptr)
      ++stats->replayed;
  } else {
    player->yaw = server.yaw;
    player->pitch = server.pitch;
    if (stats != nullptr)
      ++stats->applied;
  }
  // The ticks the server has consumed are the ones a later packet cannot need:
  // it is at or after this one, so only the frames after the trim are replayed.
  history->first = server.tick + 1;
}

namespace {

// The four sides a fence or a wall can connect to, in the order their state
// properties name them. `axis` is the one the arm runs along; `positive` is
// whether its side is the cell's high end.
struct Side {
  const char* key;
  int axis;
  bool positive;
};

constexpr Side kSides[] = {{"north", 2, false}, {"east", 0, true},
                           {"south", 2, true}, {"west", 0, false}};

// One `height`-tall arm on `side`, `across_lo`..`across_hi` wide in the other
// horizontal axis and stopping `inset` in from the cell's edge on its own.
void add_arm(BlockShape& shape, const Side& side, double across_lo, double across_hi,
             double inset, double height) {
  CollisionBox& arm = shape.boxes[shape.count++];
  arm.lo[1] = 0.0;
  arm.hi[1] = height;
  const int across = side.axis == 0 ? 2 : 0;
  arm.lo[across] = across_lo;
  arm.hi[across] = across_hi;
  arm.lo[side.axis] = side.positive ? 1.0 - inset : 0.0;
  arm.hi[side.axis] = side.positive ? 1.0 : inset;
}

} // namespace

BlockShape block_shape(std::string_view name, std::string_view props) {
  BlockShape shape;
  if (!mc::world::block_blocks_motion(name))
    return shape;
  // `SlabBlock`: one half of the cell, or the whole cell when doubled.
  if (name.ends_with("_slab")) {
    const std::string_view type = prop_value(props, "type");
    shape.count = 1;
    if (type == "top")
      shape.boxes[0].lo[1] = 0.5;
    else if (type != "double")
      shape.boxes[0].hi[1] = 0.5;
    return shape;
  }
  // `BlockStairs.getCollisionBoxList`: the full half, a quarter on the facing
  // side unless the stair is an outer corner, and the eighth an inner corner
  // adds. The quarter and the eighth sit in the other half of the cell, which
  // is what gives a top stair its hanging step.
  if (name.ends_with("_stairs")) {
    const int facing = quadrant_of(prop_value(props, "facing"));
    if (facing < 0) {
      shape.count = 1;
      return shape;
    }
    const bool top = prop_value(props, "half") == "top";
    const std::string_view kind = prop_value(props, "shape");
    const bool inner = kind == "inner_left" || kind == "inner_right";
    const bool outer = kind == "outer_left" || kind == "outer_right";
    const double step_lo = top ? 0.0 : 0.5;
    const double step_hi = top ? 0.5 : 1.0;
    CollisionBox& base = shape.boxes[shape.count++];
    base.lo[1] = top ? 0.5 : 0.0;
    base.hi[1] = top ? 1.0 : 0.5;
    if (!outer) {
      // The quarter on the facing side, in the other half of the cell; an outer
      // corner has only the eighth.
      CollisionBox& quarter = shape.boxes[shape.count++];
      quarter.lo[1] = step_lo;
      quarter.hi[1] = step_hi;
      const bool along_x = facing == 1 || facing == 3; // east or west
      const int low = along_x ? 0 : 2;
      quarter.lo[low] = (facing == 1 || facing == 2) ? 0.5 : 0.0;
      quarter.hi[low] = quarter.lo[low] + 0.5;
    }
    if (inner || outer) {
      // The eighth a corner adds, on the quadrant vanilla's switch names:
      // OUTER_LEFT is the facing itself, OUTER_RIGHT one clockwise turn,
      // INNER_RIGHT the opposite and INNER_LEFT one counter-clockwise. A
      // quadrant is a half-cell: east and south are its +x half, south and
      // west its +z half.
      const int corner = kind == "outer_right"   ? (facing + 1) % 4
                         : kind == "inner_right" ? (facing + 2) % 4
                         : kind == "inner_left"  ? (facing + 3) % 4
                                                 : facing;
      CollisionBox& eighth = shape.boxes[shape.count++];
      eighth.lo[1] = step_lo;
      eighth.hi[1] = step_hi;
      eighth.lo[0] = (corner == 1 || corner == 2) ? 0.5 : 0.0;
      eighth.hi[0] = eighth.lo[0] + 0.5;
      eighth.lo[2] = (corner == 2 || corner == 3) ? 0.5 : 0.0;
      eighth.hi[2] = eighth.lo[2] + 0.5;
    }
    return shape;
  }
  // `FenceBlock`/`CrossCollisionBlock`'s collision shapes: a 4-px post and a
  // 4-px arm per connected side, all 1.5 blocks tall. The arms are wider than
  // the 2-px rails the model draws — vanilla's collision does not follow the
  // rail — and the 1.5 is the invisible half above the model that keeps a fence
  // from being hopped. A lone fence is its post: 6..10 px in both axes, and an
  // arm stops at the post's own face, which is the same 6 px on every side.
  if (name.ends_with("_fence")) {
    constexpr double kLo = 6.0 / 16.0;
    constexpr double kHi = 10.0 / 16.0;
    CollisionBox& post = shape.boxes[shape.count++];
    post.lo[0] = post.lo[2] = kLo;
    post.hi[0] = post.hi[2] = kHi;
    post.hi[1] = 1.5;
    for (const Side& side : kSides)
      if (prop_value(props, side.key) == "true")
        add_arm(shape, side, kLo, kHi, kLo, 1.5);
    return shape;
  }
  // `WallBlock`: the post is 4..12 px and only exists while `up`; every side
  // that is not `none` adds a 5..11 px arm, also 1.5 tall. With the post the
  // arm stops at its face, 4 px in from the edge; without it the arm reaches
  // 11 px in from its edge, which is what keeps a post-less run of wall
  // continuous. Both leave the arm `inset` in from the edge — 4 px or 11 px.
  if (name.ends_with("_wall")) {
    constexpr double kArmLo = 5.0 / 16.0;
    constexpr double kArmHi = 11.0 / 16.0;
    constexpr double kPostLo = 4.0 / 16.0;
    constexpr double kPostHi = 12.0 / 16.0;
    const bool up = prop_value(props, "up") != "false";
    if (up) {
      CollisionBox& post = shape.boxes[shape.count++];
      post.lo[0] = post.lo[2] = kPostLo;
      post.hi[0] = post.hi[2] = kPostHi;
      post.hi[1] = 1.5;
    }
    const double inset = up ? kPostLo : kArmHi;
    for (const Side& side : kSides) {
      const std::string_view value = prop_value(props, side.key);
      if (value.empty() || value == "none")
        continue;
      add_arm(shape, side, kArmLo, kArmHi, inset, 1.5);
    }
    return shape;
  }
  // Panes and bars (`CrossCollisionBlock`): a 7..9 px post in both axes and a
  // 7..9 px arm per connected side, one block tall. Unlike a fence, the
  // collision here is the model's own cross: there is no invisible half above
  // it, so a pane is a full block for the step and cannot be climbed.
  if (name.ends_with("_pane") || name.ends_with("_bars")) {
    constexpr double kLo = 7.0 / 16.0;
    constexpr double kHi = 9.0 / 16.0;
    CollisionBox& post = shape.boxes[shape.count++];
    post.lo[0] = post.lo[2] = kLo;
    post.hi[0] = post.hi[2] = kHi;
    for (const Side& side : kSides)
      if (prop_value(props, side.key) == "true")
        add_arm(shape, side, kLo, kHi, 0.5, 1.0);
    return shape;
  }
  // `FenceGateBlock`: closed it is a 4-px-thick plane across the whole cell and
  // 1.5 tall — the same invisible half above the model that a fence has. The
  // plane runs along the facing's axis: a north or south gate is thin in z, an
  // east or west one thin in x. Open it has no collision at all (`getCollisionShape`
  // returns empty), which is what lets a walk through. `in_wall` and `powered`
  // only change the model.
  if (name.ends_with("_fence_gate")) {
    if (prop_value(props, "open") == "true")
      return shape;
    const int facing = quadrant_of(prop_value(props, "facing"));
    if (facing < 0) {
      shape.count = 1;
      return shape;
    }
    CollisionBox& gate = shape.boxes[shape.count++];
    gate.hi[1] = 1.5;
    const int thin = facing == 1 || facing == 3 ? 0 : 2; // east/west thin in x
    gate.lo[thin] = 6.0 / 16.0;
    gate.hi[thin] = 10.0 / 16.0;
    return shape;
  }
  // `DoorBlock`: one 3-px plane, full height in both halves — the state never
  // reads `half` or `powered`, so both halves carry the same box. Shut, the
  // panel stands flush against the edge *opposite* `facing` (a door facing east
  // occupies the west part of its cell), thin in the facing's axis; open, the
  // leaf has swung a quarter turn — clockwise for a `hinge=left`, the other way
  // for `right` — and still collides, unlike an open gate.
  if (name.ends_with("_door")) {
    int facing = quadrant_of(prop_value(props, "facing"));
    if (facing < 0) {
      shape.count = 1;
      return shape;
    }
    if (prop_value(props, "open") == "true")
      facing = prop_value(props, "hinge") == "right" ? (facing + 3) % 4 : (facing + 1) % 4;
    const int thin = facing == 0 || facing == 2 ? 2 : 0;
    CollisionBox& panel = shape.boxes[shape.count++];
    // North and west put their panel on the high-coordinate face.
    panel.lo[thin] = (facing == 0 || facing == 3) ? 13.0 / 16.0 : 0.0;
    panel.hi[thin] = panel.lo[thin] + 3.0 / 16.0;
    return shape;
  }
  // `ChestBlock`/`EnderChestBlock`: vanilla insets the box one pixel on all four
  // sides and stops it at 14 px high (`ChestBlock.SHAPE`), so a chest is
  // neither a cube's width nor low enough for the 0.6 step. `facing`, `type` and
  // `waterlogged` change only the model.
  if (name == "minecraft:chest" || name.ends_with("_chest")) {
    shape.count = 1;
    CollisionBox& chest = shape.boxes[0];
    chest.lo[0] = chest.lo[2] = 1.0 / 16.0;
    chest.hi[0] = chest.hi[2] = 15.0 / 16.0;
    chest.hi[1] = 14.0 / 16.0;
    return shape;
  }
  shape.count = 1;
  return shape;
}

namespace {

// A palette id through the registry to its boxes; a negative id is outside the
// store and resolves to nothing.
BlockShape shape_of_id(int id) {
  const auto state = mc::world::block_state_by_id(id);
  return state ? block_shape(state->name, state->properties) : BlockShape{};
}

} // namespace

BlockShape block_shape_at(const ChunkStore& store, int x, int y, int z) {
  return shape_of_id(store.id_at(x, y, z));
}

BlockShape block_shape_at(const std::vector<DecodedChunk>& chunks, int x, int y, int z) {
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
    return {};

  const int section_y = floor_div16(y);
  const DecodedSection* section = nullptr;
  for (const DecodedSection& candidate : chunk->sections) {
    if (candidate.y == section_y) {
      section = &candidate;
      break;
    }
  }
  if (section == nullptr || section->cells.empty())
    return {};

  const int local_x = local16(x);
  const int local_y = y - section_y * 16;
  const int local_z = local16(z);
  const std::size_t cell = static_cast<std::size_t>((local_y * 16 + local_z) * 16 + local_x);
  if (cell >= section->cells.size())
    return {};
  const std::uint16_t slot = section->cells[cell];
  if (slot >= section->palette.size())
    return {};
  return shape_of_id(section->palette[slot]);
}

bool block_solid_at(const ChunkStore& store, int x, int y, int z) {
  return block_shape_at(store, x, y, z).count != 0;
}

bool block_solid_at(const std::vector<DecodedChunk>& chunks, int x, int y, int z) {
  return block_shape_at(chunks, x, y, z).count != 0;
}

} // namespace mc::client
