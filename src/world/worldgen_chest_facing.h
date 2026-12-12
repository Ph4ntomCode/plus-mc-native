// SPDX-License-Identifier: GPL-3.0-or-later
//
// `StructurePiece.reorient`'s chest rule, in a header small enough for the
// feature stage to include. The definition lives beside the structure writers
// (worldgen_structure_piece.cpp); pulling that header in for this one function
// would also pull the generated piece table.
#pragma once

#include <cstdint>

#include "world/chunk.h"

namespace mc::world {

// The chest faces away from its one full-cube horizontal neighbour; when every
// cell is solid the fallback probes north, south, east and west. `local_x` and
// `local_z` are chunk-local (0..15); an out-of-column neighbour is skipped.
const char* wg_reoriented_chest_facing(const Chunk& chunk, int32_t local_x, int32_t y,
                                       int32_t local_z);

} // namespace mc::world
