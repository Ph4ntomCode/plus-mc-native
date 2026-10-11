// SPDX-License-Identifier: GPL-3.0-or-later
//
// Keep the `assert`s live in every configuration: a Release build defines
// NDEBUG, and without this the whole file compiles to a no-op in the gate that
// runs it (the checks were only ever firing in Debug/ASan — which no longer
// even compiled, because the container helper the asserts name was included
// through this guard's absence rather than directly).
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <map>
#include <tuple>

#include "world/container.h" // block_property
#include "world/piston.h"

using namespace mc::world;
using P = std::tuple<int, int, int>;

int main() {
  std::map<P, BlockStateKey> blocks;
  auto get = [&](int x, int y, int z) {
    auto it = blocks.find({x, y, z});
    return it == blocks.end() ? BlockStateKey{"minecraft:air", ""} : it->second;
  };
  auto write = [&](int x, int y, int z, const BlockStateKey& s) { blocks[{x, y, z}] = s; };

  blocks[{0, 0, 0}] = {"minecraft:piston", "extended=false,facing=east"};
  blocks[{ -1, 0, 0}] = {"minecraft:redstone_block", ""};
  blocks[{1, 0, 0}] = {"minecraft:stone", ""};
  blocks[{2, 0, 0}] = {"minecraft:air", ""};
  auto move = plan_piston_move(get, 0, 0, 0);
  assert(move.valid && move.extending && move.blocks.size() == 1);
  assert(apply_piston(move, get, write));
  assert(get(2, 0, 0).name == "minecraft:stone");
  assert(block_property(get(0, 0, 0).properties, "extended") == "true");

  blocks[{0, 0, 0}] = {"minecraft:sticky_piston", "extended=true,facing=east"};
  blocks[{1, 0, 0}] = {"minecraft:air", ""};
  blocks[{2, 0, 0}] = {"minecraft:stone", ""};
  blocks.erase({-1, 0, 0});
  move = plan_piston_move(get, 0, 0, 0);
  assert(move.valid && !move.extending);
  assert(apply_piston(move, get, write));
  assert(get(1, 0, 0).name == "minecraft:stone");
  assert(block_property(get(0, 0, 0).properties, "extended") == "false");

  blocks[{0, 0, 0}] = {"minecraft:piston", "extended=false,facing=east"};
  blocks[{1, 0, 0}] = {"minecraft:obsidian", ""};
  blocks[{2, 0, 0}] = {"minecraft:air", ""};
  blocks.erase({-1, 0, 0});
  assert(!plan_piston_move(get, 0, 0, 0).valid);
  return 0;
}
