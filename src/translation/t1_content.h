// SPDX-License-Identifier: GPL-3.0-or-later
//
// Content adapters for the 1.21.11 translated play path.
//
// The canonical 26.3 column is re-encoded through this table: block states are
// matched by name/properties against 1.21.11's own built-in registry, and the
// client's configuration supplies the biome order.
#pragma once

#include "world/registry.h"

namespace mc::translation::t1 {

// Block-state table for a 1.21.11 client. Unknown canonical states resolve to
// air rather than failing the whole chunk.
const world::BlockStateTable& block_states();

} // namespace mc::translation::t1
