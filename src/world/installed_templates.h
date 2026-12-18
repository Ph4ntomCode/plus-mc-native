// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "world/worldgen_fossil_table.h"
#include "world/worldgen_structure_piece_table.h"
#include <vector>

namespace mc::world {

// Immutable after first use. Never serialize these resources to a PlusMC cache.
struct PieceLayout {
  std::vector<WgPieceBlock> blocks;
  std::vector<WgPieceJigsaw> connectors;
  std::vector<std::vector<uint16_t>> palettes;
};

bool installed_templates_available();
const PieceLayout& installed_piece(const WgPieceTemplate& t);
const std::vector<WgFossilBlock>& installed_fossil(const WgFossilTemplate& t);

} // namespace mc::world
