// SPDX-License-Identifier: GPL-3.0-or-later
//
// The bridge from the generator's stages (world/worldgen_chunk.h) to the chunk
// model (world/chunk.h): one generated column, ready for the world stores, the
// light engine and the chunk encoder.
//
// The noise stage's output is a 16 x 16 x 384 grid of ten block codes and the
// biome stage's is 24 sections of 4 x 4 x 4 biome names; this is where both
// become a `Chunk` — a palette per section from the codes and names the section
// actually holds, heightmaps current with the blocks, ticking counts recounted.
// Everything semantic (which code is which state, what a column's height
// derives from) is fixed here; the world store above it adds no decisions of
// its own.
#pragma once

#include "world/chunk.h"

namespace mc::world {

class WgOverworldGenerator;

// Fills `out` with chunk (cx, cz) of `generator`'s overworld stage: the section
// stack (min_y -64, 24 sections), each section's block container expanded into
// cells from the ten-state code map, the biome source's per-cell biomes, and
// the two derives (heightmaps current, `random_tick_blocks` recounted). `out`
// is replaced wholesale. Deterministic: the same generator and chunk always
// produce byte-identical columns.
void fill_generated_chunk(const WgOverworldGenerator& generator, int cx, int cz, Chunk& out);

} // namespace mc::world
