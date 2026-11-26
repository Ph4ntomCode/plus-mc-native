// SPDX-License-Identifier: GPL-3.0-or-later
//
// What the crosshair points at (Phase 14C, block interaction).
//
// The geometry is `mc::world::clip_solids` — the same Amanatides & Woo walk the
// server's own arrows and thrown potions use — so the client and the server
// agree about which block a look vector reaches, down to the face ordinal the
// wire carries (0 down, 1 up, 2 north, 3 south, 4 west, 5 east). What this file
// adds is the client's half: the look vector from the packet's yaw/pitch, the
// store as the solidity predicate, and the block-local hit point a placement
// packet needs as its cursor position.
//
// Pure: no SDL, no socket. `tests/client_picking_test.cpp` builds a store by
// hand and pins the faces, the cursor and the reach.

#pragma once

#include "chunk_store.h"

namespace mc::client {

struct BlockPick {
  bool hit = false;
  // The block the ray entered.
  int x = 0, y = 0, z = 0;
  // The face it entered through, as the wire's Direction ordinal.
  int face = 1;
  // Eye to hit point, in blocks.
  double distance = 0.0;
  // The hit point inside the block, 0..1 on each axis: the cursor position a
  // `use_item_on` packet carries (the server checks it is on the block it
  // names).
  double cursor[3] = {0.5, 0.5, 0.5};
};

// Casts a ray from the eye along the camera's look direction. `yaw` 0 looks
// towards +Z, positive pitch looks down, matching `client/player.h` and the
// rasteriser. A block counts as a target when it blocks motion — the same
// predicate the player's own collision uses, so a block the camera cannot walk
// through is a block it can break. `reach` is the eye-to-hit distance in
// blocks; vanilla's is 4.5 plus the server's 1.0 buffer.
BlockPick pick_block(const ChunkStore& store, double eye_x, double eye_y, double eye_z,
                     float yaw, float pitch, double reach = 5.5);

// The outward normal of a wire face ordinal.
void face_normal(int face, int* dx, int* dy, int* dz);

// The cell a placement against `pick`'s face lands in (the clicked block plus the
// face's normal), or false when that cell is outside the world's block range.
bool placement_cell(const BlockPick& pick, int* x, int* y, int* z);

} // namespace mc::client
