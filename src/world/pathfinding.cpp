// SPDX-License-Identifier: GPL-3.0-or-later
//
// Ground pathfinding: see world/pathfinding.h for what is and is not modelled.
#include "world/pathfinding.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <queue>
#include <unordered_map>
#include <utility>

namespace mc::world {
namespace {

// The eight horizontal directions, orthogonals first so a tie between a straight
// step and a diagonal one prefers the straight one (which keeps a mob's path
// from zig-zagging when both cost the same).
constexpr int kDirs[8][2] = {{1, 0},  {-1, 0}, {0, 1},  {0, -1},
                             {1, 1},  {1, -1}, {-1, 1}, {-1, -1}};

struct CellHash {
  size_t operator()(const NavCell& c) const noexcept {
    // Three 21-bit coordinates packed into one 64-bit key; the world is far
    // smaller than +- 1 048 576 blocks in every axis.
    const uint64_t x = static_cast<uint64_t>(static_cast<uint32_t>(c.x) & 0x1FFFFF);
    const uint64_t y = static_cast<uint64_t>(static_cast<uint32_t>(c.y) & 0x1FFFFF);
    const uint64_t z = static_cast<uint64_t>(static_cast<uint32_t>(c.z) & 0x1FFFFF);
    return static_cast<size_t>((x << 42) ^ (y << 21) ^ z);
  }
};

bool is_solid(const NavEnvironment& env, int x, int y, int z) {
  return env.is_solid && env.is_solid(x, y, z);
}

double heuristic(const NavCell& a, const NavCell& b) {
  const double dx = static_cast<double>(a.x - b.x);
  const double dz = static_cast<double>(a.z - b.z);
  // Euclidean in the horizontal plane plus a penalty per vertical step, which is
  // admissible because no move is cheaper than its own vertical cost.
  return std::sqrt(dx * dx + dz * dz) + 0.5 * static_cast<double>(std::abs(a.y - b.y));
}

// The cheapest walkable cell one horizontal step away, or `out` untouched.
// Tries the same level first (WalkNodeEvaluator's ordering: straight ahead
// before climbing), then one step up, then the fall distances.
bool step_to(const NavCell& from, int dx, int dz, const NavEnvironment& env, NavCell* out,
             double* cost) {
  // Same level first.
  NavCell same{from.x + dx, from.y, from.z + dz};
  // Step up: the mob jumps. Vanilla allows a single block of step-up for a
  // ground mob (`maxUpStep` is 0.6, so a full block is a jump, not a step).
  NavCell up{from.x + dx, from.y + 1, from.z + dz};
  NavCell order[1 + kNavMaxFall + 1];
  int count = 0;
  order[count++] = same;
  order[count++] = up;
  for (int dy = 1; dy <= kNavMaxFall; ++dy)
    order[count++] = NavCell{from.x + dx, from.y - dy, from.z + dz};
  for (int i = 0; i < count; ++i) {
    const NavCell& candidate = order[i];
    if (!nav_cell_walkable(candidate, env))
      continue;
    // A diagonal may not squeeze through a corner: both cells it passes between
    // have to be clear at the mob's own level.
    if (dx != 0 && dz != 0) {
      if (is_solid(env, from.x, from.y, from.z + dz) || is_solid(env, from.x, from.y + 1, from.z + dz))
        continue;
      if (is_solid(env, from.x + dx, from.y, from.z) || is_solid(env, from.x + dx, from.y + 1, from.z))
        continue;
    }
    const int climb = candidate.y - from.y;
    double c = (dx != 0 && dz != 0) ? 1.41421356 : 1.0;
    if (climb > 0)
      c += 0.5 * climb; // a jump costs more than a step
    else if (climb < 0)
      c += 0.25 * static_cast<double>(-climb); // walking off a ledge
    *out = candidate;
    *cost = c;
    return true;
  }
  return false;
}

struct OpenEntry {
  double f = 0.0;
  double g = 0.0;
  NavCell cell{};
  bool operator>(const OpenEntry& other) const {
    return f > other.f;
  }
};

} // namespace

bool nav_cell_walkable(const NavCell& cell, const NavEnvironment& env) {
  if (!is_solid(env, cell.x, cell.y - 1, cell.z))
    return false; // nothing to stand on
  const int clear = std::max(1, static_cast<int>(std::ceil(env.height - 1.0e-6)));
  for (int i = 0; i < clear; ++i)
    if (is_solid(env, cell.x, cell.y + i, cell.z))
      return false;
  return true;
}

NavCell nav_nearest_walkable(const NavCell& cell, const NavEnvironment& env, int radius,
                             bool* blocked) {
  if (nav_cell_walkable(cell, env)) {
    if (blocked)
      *blocked = false;
    return cell;
  }
  // Nearest first: widen the cube one shell at a time and take the best cell on
  // the first shell that has one. The score prefers the same column (the space
  // directly above a buried target), then the least horizontal distance, then
  // the smaller vertical step.
  for (int r = 1; r <= radius; ++r) {
    NavCell best{};
    int best_score = std::numeric_limits<int>::max();
    bool found = false;
    for (int dx = -r; dx <= r; ++dx) {
      for (int dz = -r; dz <= r; ++dz) {
        for (int dy = -r; dy <= r; ++dy) {
          if (std::max(std::max(std::abs(dx), std::abs(dz)), std::abs(dy)) != r)
            continue; // only the new shell
          const NavCell candidate{cell.x + dx, cell.y + dy, cell.z + dz};
          if (!nav_cell_walkable(candidate, env))
            continue;
          const int score = (std::abs(dx) + std::abs(dz)) * 4 + std::abs(dy);
          if (score >= best_score)
            continue;
          best_score = score;
          best = candidate;
          found = true;
        }
      }
    }
    if (found) {
      if (blocked)
        *blocked = false;
      return best;
    }
  }
  if (blocked)
    *blocked = true;
  return cell;
}

NavPath find_path(const NavCell& from, const NavCell& to, const NavEnvironment& env,
                  bool* reached, int max_nodes) {
  if (reached)
    *reached = false;
  NavPath path;
  bool goal_blocked = false;
  const NavCell goal = nav_nearest_walkable(to, env, 3, &goal_blocked);
  if (goal_blocked)
    return path;
  if (goal == from) {
    if (reached)
      *reached = true; // already standing there: an empty path, not a failure
    return path;
  }

  std::unordered_map<NavCell, double, CellHash> g_score;
  std::unordered_map<NavCell, NavCell, CellHash> came_from;
  std::priority_queue<OpenEntry, std::vector<OpenEntry>, std::greater<OpenEntry>> open;

  const NavCell start = nav_cell_walkable(from, env) ? from : nav_nearest_walkable(from, env, 2, nullptr);
  g_score[start] = 0.0;
  open.push(OpenEntry{heuristic(start, goal), 0.0, start});

  NavCell best = start;
  double best_h = heuristic(start, goal);
  bool found = false;
  int visited = 0;

  while (!open.empty() && visited < max_nodes) {
    const OpenEntry top = open.top();
    open.pop();
    const auto known = g_score.find(top.cell);
    if (known != g_score.end() && top.g > known->second)
      continue; // a stale queue entry
    ++visited;
    if (top.cell == goal) {
      best = goal;
      found = true;
      break;
    }
    const double h = heuristic(top.cell, goal);
    if (h < best_h) {
      best_h = h;
      best = top.cell;
    }
    for (const auto& dir : kDirs) {
      NavCell next{};
      double cost = 0.0;
      if (!step_to(top.cell, dir[0], dir[1], env, &next, &cost))
        continue;
      const double tentative = top.g + cost;
      const auto existing = g_score.find(next);
      if (existing != g_score.end() && tentative >= existing->second)
        continue;
      g_score[next] = tentative;
      came_from[next] = top.cell;
      open.push(OpenEntry{tentative + heuristic(next, goal), tentative, next});
    }
  }

  // Reconstruct: walk the parents back to the start, then reverse.
  std::vector<NavCell> reversed;
  NavCell cursor = best;
  reversed.push_back(cursor);
  while (!(cursor == start)) {
    const auto parent = came_from.find(cursor);
    if (parent == came_from.end())
      break; // should not happen; treat what we have as the path
    cursor = parent->second;
    reversed.push_back(cursor);
    if (reversed.size() > static_cast<size_t>(kNavMaxPathLength) + 1)
      break;
  }
  // Drop the start cell: the waypoints are where to walk *to*.
  if (!reversed.empty() && reversed.back() == start)
    reversed.pop_back();
  if (reversed.size() > static_cast<size_t>(kNavMaxPathLength))
    reversed.resize(static_cast<size_t>(kNavMaxPathLength));
  path.points.assign(reversed.rbegin(), reversed.rend());
  if (reached)
    *reached = found;
  return path;
}

} // namespace mc::world
