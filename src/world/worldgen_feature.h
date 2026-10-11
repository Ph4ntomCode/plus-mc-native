// SPDX-License-Identifier: GPL-3.0-or-later
//
// The overworld's **feature (decoration) stage**, milestone K's open piece.
//
// `worldgen_chunk.{h,cpp}` reproduces the noise, biome and surface stages;
// this is the stage vanilla runs after them: for each chunk, walk the eleven
// `GenerationStep.Decoration` steps, and for every placed feature the chunk's
// biomes list at that step, run its placement modifiers (`count`,
// `rarity_filter`, `in_square`, `height_range`, `heightmap`, `random_offset`,
// `biome`) to turn the chunk corner into candidate positions, then apply the
// configured feature at each.
//
// What is applied, exactly: the **ore** feature kind (`minecraft:ore`), ported
// from `OreFeature.doPlace` — the direction ellipse, the size-long spine with
// its radius shrink, the prune pass, and the cellwise ellipsoid with the target
// predicate and the air-exposure discard. That is the bulk of what a survival
// player digs up, and it is enough to prove the pipeline end to end. The other
// carried kinds (simple block, block pile, disk, spring, random selector) and
// every remaining placement modifier are **named by the registry but not yet
// applied**; `WgDecorationStats` counts them rather than dropping them, and
// `docs/PHASE4.md` says so.
//
// Two honest approximations, both named rather than hidden:
//
//   * **The random sequence is not vanilla's.** Vanilla seeds decoration from
//     the chunk's `WorldgenRandom` with a salt per step and feature. This port
//     derives a deterministic per-(feature, step, chunk) stream from the
//     generator's own `named_random`, so a chunk is reproducible but is not
//     the chunk a vanilla server would build. Decoration is therefore *not*
//     byte-comparable to a vanilla dump the way the noise/surface stages are.
//   * **A feature is confined to the chunk it is decorating.** A candidate
//     position that falls outside is dropped (counted), where vanilla would
//     place into the neighbour. With ores this only trims the edge.
#pragma once

#include <cstdint>

#include "world/chunk.h"

namespace mc::world {

class WgOverworldGenerator;

// What one chunk's decoration did, so a caller (or a test) can see that the
// carried-but-unapplied kinds are counted and not silently skipped.
struct WgDecorationStats {
  uint32_t steps = 0;            // decoration steps walked
  uint32_t considered = 0;       // placed-feature applications considered
  uint32_t applied = 0;          // of those, of an applied feature kind
  uint32_t skipped_kind = 0;     // of those, a kind not applied yet
  uint32_t skipped_modifier = 0; // of those, using a modifier not applied yet
  uint32_t positions = 0;        // candidate positions the placement produced
  uint32_t out_of_chunk = 0;     // candidate positions dropped outside the chunk
  uint32_t blocks_placed = 0;    // blocks the features wrote
};

// Applies the feature stage to an already noise- and biome-filled chunk (the
// output of `fill_generated_chunk`). Deterministic for a given generator and
// chunk. `stats` may be null.
void decorate_generated_chunk(const WgOverworldGenerator& generator, Chunk& chunk,
                              WgDecorationStats* stats = nullptr);

} // namespace mc::world
