// SPDX-License-Identifier: GPL-3.0-or-later
#include "world/redstone.h"

#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <tuple>

namespace mc::world {

int clamp_redstone_power(int value) { return std::clamp(value, 0, 15); }

int redstone_wire_power(int source, const std::array<int, 6>& adjacent_wire_power) {
  int power = clamp_redstone_power(source);
  for (int value : adjacent_wire_power)
    power = std::max(power, clamp_redstone_power(value) - 1);
  return std::clamp(power, 0, 15);
}

int redstone_received_signal(const RedstoneRules& rules, int x, int y, int z,
                             const RedstoneNeighbours& neighbours) {
  int result = 0;
  for (int face = 0; face < 6; ++face) {
    result = std::max(result, clamp_redstone_power(neighbours.direct[face]));
    int side = clamp_redstone_power(neighbours.wire[face]);
    if (rules.side_signal)
      side = std::max(side, clamp_redstone_power(rules.side_signal(x, y, z, face)));
    result = std::max(result, side);
  }
  return result;
}

namespace {
using Pos = std::tuple<int, int, int>;
constexpr int kDx[6] = {0, 0, 0, 0, -1, 1};
constexpr int kDy[6] = {-1, 1, 0, 0, 0, 0};
constexpr int kDz[6] = {0, 0, -1, 1, 0, 0};
}

std::vector<RedstoneUpdate> recompute_redstone_component(
    int origin_x, int origin_y, int origin_z,
    const std::function<bool(int, int, int)>& is_wire,
    const std::function<int(int, int, int)>& source_signal,
    const std::function<int(int, int, int)>& current_power,
    int max_nodes) {
  std::vector<RedstoneUpdate> updates;
  if (!is_wire || !source_signal || !current_power || max_nodes <= 0 ||
      !is_wire(origin_x, origin_y, origin_z))
    return updates;

  // Values are relaxed until no wire can improve or lose power. A one-shot BFS
  // is insufficient when a source is removed: downstream wires must first fall,
  // then feed that lower value back toward the source.
  std::deque<Pos> queue;
  std::set<Pos> queued;
  std::set<Pos> discovered;
  std::map<Pos, int> values;
  const Pos origin{origin_x, origin_y, origin_z};
  queue.push_back(origin);
  queued.insert(origin);
  discovered.insert(origin);
  values[origin] = clamp_redstone_power(current_power(origin_x, origin_y, origin_z));

  while (!queue.empty()) {
    const Pos pos = queue.front();
    queue.pop_front();
    queued.erase(pos);
    const auto [x, y, z] = pos;
    std::array<int, 6> adjacent{};
    std::array<Pos, 6> neighbours{};
    int neighbour_count = 0;
    for (int face = 0; face < 6; ++face) {
      const int nx = x + kDx[face], ny = y + kDy[face], nz = z + kDz[face];
      if (!is_wire(nx, ny, nz))
        continue;
      const Pos neighbour{nx, ny, nz};
      if (!discovered.count(neighbour)) {
        if (static_cast<int>(discovered.size()) >= max_nodes)
          continue;
        discovered.insert(neighbour);
        values[neighbour] = clamp_redstone_power(current_power(nx, ny, nz));
        queue.push_back(neighbour);
        queued.insert(neighbour);
      }
      neighbours[neighbour_count++] = neighbour;
      adjacent[face] = values[neighbour];
    }
    const int next = redstone_wire_power(source_signal(x, y, z), adjacent);
    if (next == values[pos])
      continue;
    values[pos] = next;
    for (int i = 0; i < neighbour_count; ++i) {
      const Pos neighbour = neighbours[i];
      if (!queued.count(neighbour)) {
        queue.push_back(neighbour);
        queued.insert(neighbour);
      }
    }
  }

  for (const auto& [pos, power] : values) {
    const auto [x, y, z] = pos;
    const int old = clamp_redstone_power(current_power(x, y, z));
    if (power != old)
      updates.push_back({x, y, z, power});
  }
  return updates;
}

} // namespace mc::world
