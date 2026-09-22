// SPDX-License-Identifier: GPL-3.0-or-later
#include "world/leaves.h"

#include <algorithm>
#include <array>

#include "world/block_tags.h"

namespace mc::world {
namespace {

// `LeavesBlock.TICK_DELAY`: `updateShape` schedules the distance update one
// tick out, so a chop walks the canopy one layer per tick.
constexpr int kLeavesTickDelay = 1;

// The block a removed leaf leaves behind: `FluidState.createLegacyBlock()` with
// no fluid modelled.
const BlockStateKey& air_state() {
  static const BlockStateKey air{"minecraft:air", ""};
  return air;
}

const GeneratedRandomTickBlock* find_block(std::string_view name) {
  const GeneratedRandomTickBlock* begin = kRandomTickBlocks;
  const GeneratedRandomTickBlock* end = kRandomTickBlocks + kRandomTickBlockCount;
  const GeneratedRandomTickBlock* it =
      std::lower_bound(begin, end, name, [](const GeneratedRandomTickBlock& entry,
                                            std::string_view key) {
        return std::string_view(entry.name) < key;
      });
  if (it == end || std::string_view(it->name) != name)
    return nullptr;
  return it;
}

// `Direction.values()`: DOWN, UP, NORTH, SOUTH, WEST, EAST.
constexpr std::array<std::array<int, 3>, 6> kNeighbours = {{
    {0, -1, 0},
    {0, 1, 0},
    {0, 0, -1},
    {0, 0, 1},
    {-1, 0, 0},
    {1, 0, 0},
}};

// The write half of `setBlock(pos, state, 3)`: the block, then the neighbour
// update. Vanilla calls `updateShape` on all six neighbours for any change;
// with no general neighbour-update pass, only the leaves react here.
void write_and_notify(const RandomTickLevel& level, int x, int y, int z,
                      const BlockStateKey& state) {
  level.set_block(x, y, z, state, /*notify=*/true);
  leaves_notify_neighbours_of_change(level, x, y, z, state);
}

} // namespace

bool leaves_is_leaves(std::string_view block_name) {
  const GeneratedRandomTickBlock* entry = find_block(block_name);
  return entry != nullptr && entry->kind == kRandomTickLeaves;
}

int leaves_distance(const BlockStateKey& state) {
  return state_prop_int(state.properties, "distance").value_or(kLeavesDecayDistance);
}

bool leaves_persistent(const BlockStateKey& state) {
  return state_prop_bool(state.properties, "persistent").value_or(false);
}

int leaves_distance_at(const BlockStateKey& state) {
  if (block_has_tag(kBlockTagPreventsNearbyLeafDecay, state.name))
    return 0;
  if (leaves_is_leaves(state.name))
    return leaves_distance(state);
  return kLeavesDecayDistance;
}

bool leaves_is_randomly_ticking(const BlockStateKey& state) {
  return leaves_decaying(state);
}

bool leaves_decaying(const BlockStateKey& state) {
  return !leaves_persistent(state) && leaves_distance(state) == kLeavesDecayDistance;
}

BlockStateKey leaves_update_distance(const RandomTickLevel& level, const BlockStateKey& state,
                                     int x, int y, int z) {
  int new_distance = kLeavesDecayDistance;
  for (const std::array<int, 3>& offset : kNeighbours) {
    new_distance = std::min(new_distance,
                            leaves_distance_at(level.get_block(x + offset[0], y + offset[1],
                                                               z + offset[2])) +
                                1);
    if (new_distance == 1)
      break;
  }
  return state_with_prop_int(state, "distance", new_distance);
}

void leaves_update_shape(const RandomTickLevel& level, const BlockStateKey& leaf,
                         const BlockStateKey& neighbour_state, int x, int y, int z) {
  // `updateShape`'s own condition: schedule unless the changed neighbour is
  // already the anchor this leaf sits at.
  const int distance_from_neighbour = leaves_distance_at(neighbour_state) + 1;
  if (distance_from_neighbour != 1 || leaves_distance(leaf) != distance_from_neighbour) {
    if (level.schedule_tick)
      level.schedule_tick(x, y, z, kLeavesTickDelay);
  }
}

void leaves_notify_neighbours_of_change(const RandomTickLevel& level, int x, int y, int z,
                                        const BlockStateKey& changed_state) {
  for (const std::array<int, 3>& offset : kNeighbours) {
    const int nx = x + offset[0], ny = y + offset[1], nz = z + offset[2];
    const BlockStateKey neighbour = level.get_block(nx, ny, nz);
    if (!leaves_is_leaves(neighbour.name))
      continue;
    leaves_update_shape(level, neighbour, changed_state, nx, ny, nz);
  }
}

bool leaves_scheduled_tick(const RandomTickLevel& level, const BlockStateKey& state, int x, int y,
                           int z) {
  if (!leaves_is_leaves(state.name))
    return false;
  write_and_notify(level, x, y, z, leaves_update_distance(level, state, x, y, z));
  return true;
}

bool leaves_random_tick(const RandomTickLevel& level, const RandomTickRandom& /*rng*/,
                        const BlockStateKey& state, int x, int y, int z) {
  if (!leaves_decaying(state))
    return false;
  // `LeavesBlock.dropResources(state, level, pos)` with no tool: the caller
  // resolves the loot (its own rolled pools) and spawns the item entities.
  if (level.drop_resources)
    level.drop_resources(x, y, z, state);
  // `level.removeBlock(pos, false)`: flag 3, so the neighbours are notified and
  // a leaf that was only alive thanks to this one starts its own countdown.
  write_and_notify(level, x, y, z, air_state());
  return true;
}

BlockStateKey leaves_placement_state(const RandomTickLevel& level, std::string_view block_name,
                                     int x, int y, int z) {
  // `getStateForPlacement`: the default state with PERSISTENT=true (and the
  // fluid at the position, which is always air here), then the distance from
  // what is around it. A placed leaf never decays.
  BlockStateKey state{std::string(block_name), "distance=7,persistent=true,waterlogged=false"};
  return leaves_update_distance(level, state, x, y, z);
}

} // namespace mc::world
