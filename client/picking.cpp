// SPDX-License-Identifier: GPL-3.0-or-later

#include "picking.h"

#include <cmath>

#include "player.h"
#include "world/voxel_clip.h"

namespace mc::client {
namespace {

constexpr double kPi = 3.14159265358979323846;

} // namespace

BlockPick pick_block(const ChunkStore& store, double eye_x, double eye_y, double eye_z,
                     float yaw_degrees, float pitch_degrees, double reach) {
  BlockPick pick;
  const double yaw = static_cast<double>(yaw_degrees) * kPi / 180.0;
  const double pitch = static_cast<double>(pitch_degrees) * kPi / 180.0;
  // The camera basis the rasteriser and `step_player` use: yaw 0 looks towards
  // +Z, increasing yaw turns right, positive pitch looks down.
  const double dx = -std::sin(yaw) * std::cos(pitch);
  const double dy = -std::sin(pitch);
  const double dz = std::cos(yaw) * std::cos(pitch);
  const auto solid = [&store](int x, int y, int z) { return block_solid_at(store, x, y, z); };
  const mc::world::SolidHit hit =
      mc::world::clip_solids(solid, eye_x, eye_y, eye_z, dx * reach, dy * reach, dz * reach);
  if (!hit.hit)
    return pick;
  pick.hit = true;
  pick.x = hit.block_x;
  pick.y = hit.block_y;
  pick.z = hit.block_z;
  pick.face = hit.face;
  pick.distance = std::sqrt((hit.x - eye_x) * (hit.x - eye_x) + (hit.y - eye_y) * (hit.y - eye_y) +
                            (hit.z - eye_z) * (hit.z - eye_z));
  pick.cursor[0] = hit.x - static_cast<double>(hit.block_x);
  pick.cursor[1] = hit.y - static_cast<double>(hit.block_y);
  pick.cursor[2] = hit.z - static_cast<double>(hit.block_z);
  return pick;
}

void face_normal(int face, int* dx, int* dy, int* dz) {
  int nx = 0, ny = 0, nz = 0;
  switch (face) {
  case 0:
    ny = -1;
    break; // down
  case 1:
    ny = 1;
    break; // up
  case 2:
    nz = -1;
    break; // north
  case 3:
    nz = 1;
    break; // south
  case 4:
    nx = -1;
    break; // west
  case 5:
    nx = 1;
    break; // east
  default:
    ny = 1;
    break;
  }
  *dx = nx;
  *dy = ny;
  *dz = nz;
}

bool placement_cell(const BlockPick& pick, int* x, int* y, int* z) {
  int dx = 0, dy = 0, dz = 0;
  face_normal(pick.face, &dx, &dy, &dz);
  const int px = pick.x + dx;
  const int py = pick.y + dy;
  const int pz = pick.z + dz;
  if (py < -64 || py > 319)
    return false; // outside every 26.x dimension's build range
  *x = px;
  *y = py;
  *z = pz;
  return true;
}

} // namespace mc::client
