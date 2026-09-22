// SPDX-License-Identifier: GPL-3.0-or-later
#include <array>
#include <cassert>
#include <map>
#include <tuple>
#include <vector>
#include "world/redstone.h"

using namespace mc::world;
int main() {
  assert(recompute_redstone_component(0, 0, 0, {}, {}, {}, 10).empty());
  assert(clamp_redstone_power(-2) == 0);
  assert(clamp_redstone_power(19) == 15);
  std::array<int, 6> wires{0, 15, 0, 0, 0, 0};
  assert(redstone_wire_power(0, wires) == 14);
  assert(redstone_wire_power(15, wires) == 15);

  RedstoneRules rules;
  rules.side_signal = [](int, int, int, int face) { return face == 2 ? 7 : 0; };
  RedstoneNeighbours n;
  n.direct[0] = 15;
  n.wire[1] = 4;
  assert(redstone_received_signal(rules, 0, 0, 0, n) == 15);
  n.direct[0] = 0;
  assert(redstone_received_signal(rules, 0, 0, 0, n) == 7);

  using P = std::tuple<int, int, int>;
  std::map<P, int> powers{{P{0, 0, 0}, 0}, {P{1, 0, 0}, 0}, {P{2, 0, 0}, 0}};
  auto is_wire = [&](int x, int y, int z) { return powers.count({x, y, z}) != 0; };
  auto source = [&](int x, int, int) { return x == 0 ? 15 : 0; };
  auto current = [&](int x, int y, int z) { return powers[{x, y, z}]; };
  const auto changes = recompute_redstone_component(0, 0, 0, is_wire, source, current, 3);
  assert(changes.size() == 3);
  assert(changes[0].power == 15);
  assert(changes[1].power == 14);
  assert(changes[2].power == 13);

  // Source removal must relax all the way back through a chain; a one-pass
  // traversal leaves stale downstream power when it reads old neighbour values.
  powers[{0, 0, 0}] = 15;
  powers[{1, 0, 0}] = 14;
  powers[{2, 0, 0}] = 13;
  const auto removed = recompute_redstone_component(
      0, 0, 0, is_wire, [](int, int, int) { return 0; }, current, 3);
  assert(removed.size() == 3);
  assert(removed[0].power == 0);
  assert(removed[1].power == 0);
  assert(removed[2].power == 0);
  return 0;
}
