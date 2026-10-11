// SPDX-License-Identifier: GPL-3.0-or-later
#include "world/piston.h"

#include <algorithm>
#include "world/container.h"

namespace mc::world {
namespace {

bool air(const BlockStateKey& s) {
  return s.name == "minecraft:air" || s.name == "minecraft:cave_air" || s.name == "minecraft:void_air";
}
bool immovable(const BlockStateKey& s) {
  return air(s) ? false : s.name == "minecraft:obsidian" || s.name == "minecraft:crying_obsidian" ||
      s.name == "minecraft:bedrock" || s.name == "minecraft:reinforced_deepslate" ||
      s.name == "minecraft:extended_piston" || s.name == "minecraft:moving_piston" ||
      s.name == "minecraft:piston_head";
}
PistonBlockPos add(PistonBlockPos a, PistonBlockPos b, int n = 1) {
  return {a.x + b.x * n, a.y + b.y * n, a.z + b.z * n};
}

} // namespace

bool piston_block(std::string_view name) {
  return name == "minecraft:piston" || name == "minecraft:sticky_piston";
}

PistonBlockPos piston_direction(std::string_view facing) {
  if (facing == "north") return {0, 0, -1};
  if (facing == "south") return {0, 0, 1};
  if (facing == "west") return {-1, 0, 0};
  if (facing == "east") return {1, 0, 0};
  if (facing == "up") return {0, 1, 0};
  if (facing == "down") return {0, -1, 0};
  return {0, 0, 0};
}

bool piston_powered(const PistonGet& get, int x, int y, int z) {
  const BlockStateKey piston = get(x, y, z);
  if (!piston_block(piston.name)) return false;
  const PistonBlockPos d = piston_direction(block_property(piston.properties, "facing"));
  constexpr int dx[6] = {0, 0, 0, 0, -1, 1};
  constexpr int dy[6] = {-1, 1, 0, 0, 0, 0};
  constexpr int dz[6] = {0, 0, -1, 1, 0, 0};
  for (int i = 0; i < 6; ++i) {
    const BlockStateKey n = get(x + dx[i], y + dy[i], z + dz[i]);
    if (n.name == "minecraft:redstone_block" ||
        (n.name == "minecraft:redstone_wire" && block_property(n.properties, "power") != "0") ||
        ((n.name == "minecraft:lever" || n.name.find("_button") != std::string_view::npos ||
          n.name.find("_pressure_plate") != std::string_view::npos || n.name == "minecraft:repeater") &&
         block_property(n.properties, "powered") == "true")) return true;
  }
  (void)d;
  return false;
}

PistonMove plan_piston_move(const PistonGet& get, int x, int y, int z) {
  PistonMove out;
  out.piston = {x, y, z};
  const BlockStateKey p = get(x, y, z);
  if (!piston_block(p.name)) return out;
  out.direction = piston_direction(block_property(p.properties, "facing"));
  out.sticky = p.name == "minecraft:sticky_piston";
  out.extending = piston_powered(get, x, y, z);
  const bool extended = block_property(p.properties, "extended") == "true";
  if (out.direction == PistonBlockPos{} || extended == out.extending) return out;
  if (!out.extending && out.sticky) {
    // Retraction itself is always possible; the pulled block is optional.
    out.valid = true;
    return out;
  }
  if (!out.extending) { out.valid = true; return out; }

  PistonBlockPos cursor = add(out.piston, out.direction);
  for (int i = 0; i < 12; ++i) {
    const BlockStateKey s = get(cursor.x, cursor.y, cursor.z);
    if (air(s)) { out.valid = true; return out; }
    if (immovable(s)) return out;
    out.blocks.push_back(cursor);
    cursor = add(cursor, out.direction);
  }
  return out; // twelve blocks with no empty destination cannot move
}

bool apply_piston(PistonMove move, const PistonGet& get, const PistonWrite& write) {
  if (!move.valid || !get || !write) return false;
  const BlockStateKey piston = get(move.piston.x, move.piston.y, move.piston.z);
  if (!piston_block(piston.name)) return false;
  const PistonBlockPos d = move.direction;
  if (move.extending) {
    // Move from the far end toward the piston, preserving block states.
    for (auto it = move.blocks.rbegin(); it != move.blocks.rend(); ++it) {
      const PistonBlockPos dst = add(*it, d);
      write(dst.x, dst.y, dst.z, get(it->x, it->y, it->z));
      write(it->x, it->y, it->z, {"minecraft:air", ""});
    }
    write(move.piston.x, move.piston.y, move.piston.z,
          {piston.name, with_property(piston.properties, "extended", "true")});
    return true;
  }
  if (move.sticky) {
    const PistonBlockPos pulled = add(move.piston, d, 2);
    const BlockStateKey s = get(pulled.x, pulled.y, pulled.z);
    const PistonBlockPos dst = add(move.piston, d);
    if (!air(s) && !immovable(s)) {
      write(dst.x, dst.y, dst.z, s);
      write(pulled.x, pulled.y, pulled.z, {"minecraft:air", ""});
    }
  }
  write(move.piston.x, move.piston.y, move.piston.z,
        {piston.name, with_property(piston.properties, "extended", "false")});
  return true;
}

} // namespace mc::world
