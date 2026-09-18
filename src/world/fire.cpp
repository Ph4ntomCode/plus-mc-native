// SPDX-License-Identifier: GPL-3.0-or-later
//
// Fire: the placement and survival rules of `minecraft:fire`, the burning state
// of a living entity, and the positions a water bottle douses. See
// world/fire.h for what is modelled and what is not.
#include "world/fire.h"

#include <algorithm>
#include <cmath>

#include "world/container.h"
#include "world/fire_table.h"

namespace mc::world {
namespace {

constexpr double kCellEpsilon = 1.0E-7; // `BlockPos.containing(box.max - 1.0E-7)`

// `FireBlock.getIgniteOdds(state)`: a waterlogged block contributes nothing, so
// a waterlogged plank cannot feed fire.
bool ignite_odds_of(const BlockStateKey& state) {
  return fire_ignite_odds(state.name) > 0 && block_property(state.properties, "waterlogged") != "true";
}

std::string prop(const BlockStateKey& state, std::string_view key) {
  return block_property(state.properties, key);
}

bool is_lit(const BlockStateKey& state) {
  return prop(state, "lit") == "true";
}

// `#minecraft:campfires` and `#minecraft:candles` / `#minecraft:candle_cakes`,
// whose 26.2 membership these name rules reproduce exactly.
bool is_campfire(std::string_view name) {
  return name == "minecraft:campfire" || name == "minecraft:soul_campfire";
}

// 17 each: the bare block plus the sixteen dyed ones. The bare name has no
// prefix before it (`minecraft:candle` does not end with `_candle`), so it needs
// naming on its own.
bool is_candle(std::string_view name) {
  return name == "minecraft:candle" || name.ends_with("_candle");
}

bool is_candle_cake(std::string_view name) {
  return name == "minecraft:candle_cake" || name.ends_with("_candle_cake");
}

bool can_burn_cell(const FireWorld& world, int x, int y, int z) {
  if (!world.get_block)
    return false;
  return fire_block_can_burn(world.get_block(x, y, z));
}

bool is_sturdy(const FireWorld& world, int x, int y, int z) {
  return world.is_sturdy && world.is_sturdy(x, y, z);
}

// `FireBlock.isValidFireLocation`: any of the six neighbours burns.
bool is_valid_fire_location(const FireWorld& world, int x, int y, int z) {
  static const int kStep[6][3] = {{0, -1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}, {-1, 0, 0}, {1, 0, 0}};
  for (const auto& step : kStep)
    if (can_burn_cell(world, x + step[0], y + step[1], z + step[2]))
      return true;
  return false;
}

} // namespace

// ---- names ------------------------------------------------------------------

bool fire_is_soul_base(const BlockStateKey& state) {
  // `#minecraft:soul_fire_base_blocks`.
  return state.name == "minecraft:soul_sand" || state.name == "minecraft:soul_soil";
}

bool fire_is_fire(const BlockStateKey& state) {
  // `#minecraft:fire`.
  return state.name == kFireBlock || state.name == kSoulFireBlock;
}

bool fire_is_air(const BlockStateKey& state) {
  // `Level.isEmptyBlock`.
  return state.name == "minecraft:air" || state.name == "minecraft:cave_air" ||
         state.name == "minecraft:void_air";
}

int fire_ignite_odds(std::string_view block_name) {
  // kFireFlammability is sorted by name.
  const auto begin = std::begin(kFireFlammability);
  const auto end = std::end(kFireFlammability);
  const auto it = std::lower_bound(begin, end, block_name,
                                   [](const FireFlammability& row, std::string_view name) {
                                     return std::string_view(row.name) < name;
                                   });
  if (it == end || std::string_view(it->name) != block_name)
    return 0;
  return it->ignite_odds;
}

bool fire_block_can_burn(const BlockStateKey& state) {
  // `FireBlock.canBurn` is `getIgniteOdds(state) > 0`.
  return ignite_odds_of(state);
}

// ---- placement and survival --------------------------------------------------

BlockStateKey fire_placement_state(const FireWorld& world, int x, int y, int z) {
  // `BaseFireBlock.getState`: a soul-fire base block below makes the fire soul.
  if (world.get_block && fire_is_soul_base(world.get_block(x, y - 1, z)))
    return BlockStateKey{std::string(kSoulFireBlock), ""};
  // `FireBlock.getStateForPlacement`: with something burnable or sturdy below,
  // the default state (age 0, no face connected) is what is placed.
  if (can_burn_cell(world, x, y - 1, z) || is_sturdy(world, x, y - 1, z))
    return BlockStateKey{std::string(kFireBlock), "age=0,east=false,north=false,south=false,up=false,west=false"};
  // Otherwise each connection property answers whether that neighbour burns.
  std::string props = "age=0";
  props = with_property(props, "up", can_burn_cell(world, x, y + 1, z) ? "true" : "false");
  props = with_property(props, "north", can_burn_cell(world, x, y, z - 1) ? "true" : "false");
  props = with_property(props, "south", can_burn_cell(world, x, y, z + 1) ? "true" : "false");
  props = with_property(props, "west", can_burn_cell(world, x - 1, y, z) ? "true" : "false");
  props = with_property(props, "east", can_burn_cell(world, x + 1, y, z) ? "true" : "false");
  return BlockStateKey{std::string(kFireBlock), std::move(props)};
}

bool fire_can_survive(const FireWorld& world, int x, int y, int z) {
  // The state fire would take here decides which `canSurvive` applies:
  // `SoulFireBlock` needs its base block below, `FireBlock` a sturdy one or a
  // burning neighbour.
  if (!world.get_block)
    return false;
  if (fire_is_soul_base(world.get_block(x, y - 1, z)))
    return true;
  return is_sturdy(world, x, y - 1, z) || is_valid_fire_location(world, x, y, z);
}

bool fire_can_be_placed_at(const FireWorld& world, int x, int y, int z) {
  // `BaseFireBlock.canBePlacedAt`.
  if (!world.get_block || !fire_is_air(world.get_block(x, y, z)))
    return false;
  return fire_can_survive(world, x, y, z);
}

// ---- the douse ---------------------------------------------------------------

void block_face_step(int face, int* dx, int* dy, int* dz) {
  // Direction ordinals as the wire numbers them.
  static const int kStep[6][3] = {{0, -1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}, {-1, 0, 0}, {1, 0, 0}};
  const int index = (face >= 0 && face < 6) ? face : 0;
  *dx = kStep[index][0];
  *dy = kStep[index][1];
  *dz = kStep[index][2];
}

std::vector<FireBlockPos> fire_douse_positions(int hit_x, int hit_y, int hit_z, int face) {
  int dx = 0, dy = 0, dz = 0;
  block_face_step(face, &dx, &dy, &dz);
  // `blockEffectPos = blockHitPos.relative(hitDirection)`: the cell the bottle
  // was in when it hit the face.
  const FireBlockPos effect{hit_x + dx, hit_y + dy, hit_z + dz};
  std::vector<FireBlockPos> out;
  out.push_back(effect);
  out.push_back(FireBlockPos{hit_x, hit_y, hit_z}); // effect.relative(opposite)
  // ...then `Direction.Plane.HORIZONTAL` around that cell.
  static const int kHorizontal[4][3] = {{0, 0, -1}, {1, 0, 0}, {0, 0, 1}, {-1, 0, 0}};
  for (const auto& step : kHorizontal)
    out.push_back(FireBlockPos{effect.x + step[0], effect.y + step[1], effect.z + step[2]});
  return out;
}

DouseKind fire_douse_kind(const BlockStateKey& state) {
  // `dowseFire`'s own order of tests.
  if (fire_is_fire(state))
    return DouseKind::kFire;
  if (is_campfire(state.name) && is_lit(state))
    return DouseKind::kCampfire;
  if ((is_candle(state.name) || is_candle_cake(state.name)) && is_lit(state))
    return DouseKind::kCandle;
  return DouseKind::kNone;
}

BlockStateKey fire_doused_state(const BlockStateKey& state) {
  return BlockStateKey{state.name, with_property(state.properties, "lit", "false")};
}

bool fire_can_light(const BlockStateKey& state) {
  // `CampfireBlock.canLight` needs waterlogged=false as well as lit=false;
  // `CandleBlock.canLight` the same; a candle cake has no waterlogged.
  if (is_lit(state))
    return false;
  if (is_campfire(state.name) || is_candle(state.name))
    return prop(state, "waterlogged") != "true";
  return is_candle_cake(state.name);
}

BlockStateKey fire_lit_state(const BlockStateKey& state) {
  return BlockStateKey{state.name, with_property(state.properties, "lit", "true")};
}

// ---- the burning entity ------------------------------------------------------

bool fire_ignite(Burning& burning, bool fire_immune, bool is_player, int added_ticks) {
  if (fire_immune)
    return false;
  const int before = burning.remaining_ticks;
  // `BaseFireBlock.fireIgnite`: a negative countdown (the state a player is in
  // for a second before catching) is nudged up by one; a player already at or
  // above zero has `nextInt(1, 3)` added instead.
  if (burning.remaining_ticks < 0)
    ++burning.remaining_ticks;
  else if (is_player)
    burning.remaining_ticks += added_ticks;
  // ...and anything at or above zero then ignites for the full eight seconds.
  if (burning.remaining_ticks >= 0)
    burning.ignite_seconds(kFireSecondsOnFire);
  return burning.remaining_ticks > before;
}

bool fire_entity_inside(const FireWorld& world, double min_x, double min_y, double min_z,
                        double max_x, double max_y, double max_z, float* out_damage) {
  if (!world.get_block)
    return false;
  // `Entity.checkInsideBlocks` walks the cells the box covers, its bounds
  // pulled in by 1e-7 so a box that rests exactly on a boundary does not reach
  // into the cell above.
  const int min_cx = static_cast<int>(std::floor(min_x + kCellEpsilon));
  const int min_cy = static_cast<int>(std::floor(min_y + kCellEpsilon));
  const int min_cz = static_cast<int>(std::floor(min_z + kCellEpsilon));
  const int max_cx = static_cast<int>(std::floor(max_x - kCellEpsilon));
  const int max_cy = static_cast<int>(std::floor(max_y - kCellEpsilon));
  const int max_cz = static_cast<int>(std::floor(max_z - kCellEpsilon));
  bool inside = false;
  for (int x = min_cx; x <= max_cx; ++x) {
    for (int y = min_cy; y <= max_cy; ++y) {
      for (int z = min_cz; z <= max_cz; ++z) {
        const BlockStateKey state = world.get_block(x, y, z);
        if (!fire_is_fire(state))
          continue;
        // `BaseFireBlock.SHAPE` is the full block column, so an overlapping
        // cell is an intersecting shape.
        inside = true;
        if (out_damage)
          *out_damage = state.name == kSoulFireBlock ? kSoulFireBlockDamage : kFireBlockDamage;
      }
    }
  }
  return inside;
}

} // namespace mc::world
