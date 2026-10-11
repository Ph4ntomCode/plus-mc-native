// SPDX-License-Identifier: GPL-3.0-or-later
//
// The implementation behind `world/generated_chunk.h`. The only thing worth
// spelling out here is the code map: the ten states `WgNoiseBlock` can be, in
// the fixture's own order (`noise_meta.tsv`), as the palette entries the chunk
// model stores. Water and lava are the `level=0` states — the stage's fluids
// are sources, and every reader of a fluid reads its level from the property
// (world/fluid.cpp), so the source spelling is the one to write.
#include "world/generated_chunk.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "world/worldgen_chunk.h"

namespace mc::world {

namespace {

struct CodeState {
  std::string_view name;
  std::string_view properties;
};

// Indexed by `WgNoiseBlock`'s underlying value, in its declared order.
constexpr CodeState kCodeStates[] = {
    {"minecraft:air", ""},
    {"minecraft:stone", ""},
    {"minecraft:water", "level=0"},
    {"minecraft:lava", "level=0"},
    {"minecraft:granite", ""},
    {"minecraft:copper_ore", ""},
    {"minecraft:raw_copper_block", ""},
    {"minecraft:tuff", ""},
    {"minecraft:deepslate_iron_ore", ""},
    {"minecraft:raw_iron_block", ""},
};
constexpr size_t kCodeCount = sizeof(kCodeStates) / sizeof(kCodeStates[0]);
// One entry per `WgNoiseBlock` value, through the highest enumerator: a new
// enumerator that is not given a state here fails the build rather than
// indexing past the array.
static_assert(kCodeCount == static_cast<size_t>(WgNoiseBlock::kRawIronBlock) + 1,
              "every WgNoiseBlock value needs a block state");

// The grid `WgNoiseChunk::fill_chunk` writes: `[(x*16 + z)*kWgHeight + (y - kWgMinY)]`.
constexpr size_t kCellsPerColumn = static_cast<size_t>(16) * kWgHeight;
constexpr size_t kCellsPerChunk = static_cast<size_t>(16) * kCellsPerColumn;

} // namespace

void fill_generated_chunk(const WgOverworldGenerator& generator, int cx, int cz, Chunk& out) {
  // The whole noise stage first, in the fixture's own cell layout, so this
  // function and `test_noise_chunks` read the same array the same way.
  std::vector<uint8_t> codes(kCellsPerChunk);
  generator.fill_noise_chunk(cx, cz, codes.data());

  out = Chunk{};
  out.x = cx;
  out.z = cz;
  out.min_section_y = kWgMinY / 16;                           // -4
  const int section_count = static_cast<int>(kWgHeight) / 16; // 24
  out.sections.resize(static_cast<size_t>(section_count));
  for (int i = 0; i < section_count; ++i) {
    Section& section = out.sections[static_cast<size_t>(i)];
    section.y = out.min_section_y + i;
    // Every section carries an explicit container, like the air column
    // `MemoryWorld` fabricates: a single-entry palette never has to be
    // materialised by a reader, and the encoder emits a uniform section from
    // it either way.
    section.has_blocks = true;
    section.block_cells.assign(kBlockCellsPerSection, 0);
    section.has_biomes = true;
    section.biome_cells.assign(kBiomeCellsPerSection, 0);
  }

  // The biome stage's own answer, cell for cell: one bare graph answers all
  // 1536 cells of the chunk (`fill_biome_chunk`), written in the chunk model's
  // cell order, so each section's 64 names are a contiguous slice. The palette
  // per section is then the first-appearance order of the names it actually
  // holds, like the block palettes above.
  std::vector<const char*> biome_names(static_cast<size_t>(section_count) * kBiomeCellsPerSection);
  generator.fill_biome_chunk(cx, cz, biome_names.data());

  for (int sy = 0; sy < section_count; ++sy) {
    Section& section = out.sections[static_cast<size_t>(sy)];
    // The section's palette, in the order the section's cells first name each
    // state — one entry per code that actually occurs.
    std::array<int32_t, kCodeCount> palette_of{};
    palette_of.fill(-1);
    const int min_y = (out.min_section_y + sy) * 16;
    for (int ly = 0; ly < 16; ++ly) {
      const int y = min_y + ly;
      for (int z = 0; z < 16; ++z) {
        for (int x = 0; x < 16; ++x) {
          const uint8_t code = codes[(static_cast<size_t>(x) * 16 + z) * kWgHeight +
                                     static_cast<size_t>(y - kWgMinY)];
          int32_t& palette_index = palette_of[code];
          if (palette_index < 0) {
            palette_index = static_cast<int32_t>(section.block_palette.size());
            const CodeState& state = kCodeStates[code];
            section.block_palette.push_back(
                BlockStateKey{std::string(state.name), std::string(state.properties)});
          }
          // Section cells are y-major: `(y*16 + z)*16 + x` (world/chunk.h).
          section.block_cells[static_cast<size_t>((ly * 16 + z) * 16 + x)] = palette_index;
        }
      }
    }

    // The section's biome palette, the same first-appearance rule over the 64
    // cells `chunk_biome_at` indexes (`(y*4 + z)*4 + x`).
    const size_t biome_base = static_cast<size_t>(sy) * kBiomeCellsPerSection;
    for (size_t cell = 0; cell < static_cast<size_t>(kBiomeCellsPerSection); ++cell) {
      const char* name = biome_names[biome_base + cell];
      int32_t biome_index = -1;
      for (size_t p = 0; p < section.biome_palette.size(); ++p) {
        if (section.biome_palette[p] == name) {
          biome_index = static_cast<int32_t>(p);
          break;
        }
      }
      if (biome_index < 0) {
        biome_index = static_cast<int32_t>(section.biome_palette.size());
        section.biome_palette.emplace_back(name);
      }
      section.biome_cells[cell] = biome_index;
    }
  }

  // The two derived stores a write path maintains per write, in one pass (see
  // `Chunk::rebuild_after_bulk_write`): heightmaps current with the blocks and
  // each section's ticking count.
  out.rebuild_after_bulk_write();
}

} // namespace mc::world
