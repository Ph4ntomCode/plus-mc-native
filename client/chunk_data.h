// SPDX-License-Identifier: GPL-3.0-or-later
//
// The wire form of a chunk, as a client decodes it (Phase 14B, step 3:
// "section palette decode", `docs/PHASE14.md` §4).
//
// `src/world/chunk.cpp`'s encoder writes it; this reads exactly that layout:
//
//   u32 x, u32 z
//   varint heightmap count; per entry: varint type, varint longs, i64[longs]
//   varint section-bytes length, bytes
//   varint block-entity count, then that many NBT compounds
//   four light masks (varint byte length, bytes): sky set, block set,
//     sky absent, block absent
//   varint sky-array count; per array: varint length, bytes
//   varint block-array count; per array: varint length, bytes
//
// A section is `u16 block count`, `u16 fluid count`, then two paletted
// containers: `u8 bits`, and either a `varint` single value (bits == 0) or, for
// a local palette, `varint count` + ids then the packed cells (64/bits per long,
// low cell first, no straddling), or for the global container just the packed
// cells at 15 bits (the ids are registry ids).
//
// Sections are ordered bottom-up from the dimension's minimum section, which the
// packet does not carry: 26.3's overworld starts at -64 with 24 sections, and
// that is what this client assumes (the server it talks to serves that
// dimension).

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace mc::client {

struct DecodedSection {
  // Section y, bottom-up (min_section_y + index).
  int y = 0;
  // Registry ids, one per palette entry (an id the client resolves through
  // `mc::world::block_state_by_id`). Empty when the section has no blocks.
  std::vector<std::int32_t> palette;
  // 4096 palette indices, y-major then z then x, the encoder's own order.
  std::vector<std::uint16_t> cells;
  // 2048 nibbles each, or empty when the packet carried no array for the
  // section; the first nibble is the low nibble of byte 0.
  std::vector<std::uint8_t> sky_light;
  std::vector<std::uint8_t> block_light;
  // The section's own non-air and fluid counts, straight off the wire.
  int block_count = 0;
  int fluid_count = 0;
  // Canonical biome names ("minecraft:plains") and their palette indices for
  // this section's 4x4x4 biome cells, in the same (y*4+z)*4+x order as the raw
  // chunk model. Local generation fills these from the chunk's biome palette;
  // wire chunks carry numeric registry ids, so they stay empty unless a caller
  // resolves them against the connection's biome registry.
  std::vector<std::string> biome_palette;
  std::vector<std::uint16_t> biome_cells;
};

struct DecodedChunk {
  int x = 0;
  int z = 0;
  int min_section_y = -64;
  std::vector<DecodedSection> sections;
  // Total section bytes the packet carried, for the summary and the tests.
  std::size_t body_bytes = 0;

  // Light at a *world* cell of this column; 15/0 for a cell above or below the
  // column's sections (open sky, no block light). The section index is the world
  // y divided by 16, which is what makes these agree with the mesh.
  std::uint8_t sky_light_at(int wx, int wy, int wz) const;
  std::uint8_t block_light_at(int wx, int wy, int wz) const;
  // Canonical biome name at a world cell ("minecraft:plains"), or an empty
  // string when the column carries no named biome container.
  std::string biome_name_at(int wx, int wy, int wz) const;
  // The palette slot for a world cell, or null when the column carries no
  // named biome container. Lets the mesher read the name without copying it
  // for every face.
  const std::string* biome_ptr_at(int wx, int wy, int wz) const;
};

// Cell index the encoder writes: `(y * 16 + z) * 16 + x` (blocks are stored
// column-major within a section).
constexpr int kSectionSide = 16;
constexpr int kCellsPerSection = kSectionSide * kSectionSide * kSectionSide;
constexpr int kBiomeCellsPerSection = 4 * 4 * 4;

// Decodes one chunk-data packet body (everything after the packet id).
// Returns false with `error` on a truncated or malformed body; a section whose
// container is malformed is the whole body's failure, because a half-read chunk
// would draw the wrong blocks.
bool decode_chunk_data(const std::uint8_t* body, std::size_t size, DecodedChunk* out,
                       std::string* error);

} // namespace mc::client
