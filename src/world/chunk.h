// SPDX-License-Identifier: GPL-3.0-or-later
//
// In-memory chunk model and the clientbound chunk-body encoder for 26.2
// (play 0x2d "level chunk with light").
//
// Disk NBT (see world/nbt.h) is parsed into a Chunk holding the raw sections,
// heightmaps and light arrays; encode_chunk_body() turns that into the exact
// wire bytes a vanilla 26.2 server would send for the same chunk. The encoder
// re-packs section containers from their expanded cells the same way vanilla
// does (first-appearance palette order, LSB-first packing, per-registry bit
// widths from the decompiled Strategy/Configuration), so a chunk loaded from
// a vanilla-generated region reproduces the captured wire bytes.
//
// Milestone E adds the reverse: serialize_chunk_nbt() packs an in-memory
// Chunk back to the Value tree that the region writer (AnvilWorld) compresses
// and stores. The codec is the exact inverse of parse_chunk_nbt() so a
// parse → serialize → parse round-trip is identity for every section layout
// (singleton, linear palettes at 1..8 bits, and direct/global where the
// encoder already handles >256 states — though the disk format linearizes
// before saving, so >8-bit palettes still map to a linear palette + data
// longs on disk).
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "world/nbt.h"

namespace mc::world {

// Heightmap types kept on disk. Only the CLIENT subset (WORLD_SURFACE,
// MOTION_BLOCKING, MOTION_BLOCKING_NO_LEAVES) goes on the wire.
enum class HeightmapType : uint8_t {
  WorldSurface = 1,
  OceanFloor = 3, // on disk (LIVE_WORLD), never sent
  MotionBlocking = 4,
  MotionBlockingNoLeaves = 5,
};

// A block state as stored in a section palette: name + flattened properties.
// The property string is the canonical sorted "k=v,k=v" form (disk order
// normalized to sorted keys at parse time); resolution to a network id is the
// registry's job (see world/block_states.h).
struct BlockStateKey {
  std::string name;       // "minecraft:grass_block"
  std::string properties; // "snowy=false" (empty when none)

  bool operator==(const BlockStateKey&) const = default;
};

// One 16x16x16 section of a chunk column. Cells are palette indices expanded
// from the disk container at parse time: 4096 for blocks (y-major: index =
// (y*16+z)*16+x), 64 for biomes (4^3, same indexing at half resolution).
struct Section {
  int y = 0; // section Y coordinate (e.g. -4..19 for the overworld)

  // Block-state container. `has_blocks` is false when the disk section
  // omitted block_states entirely (pure air column).
  bool has_blocks = false;
  std::vector<BlockStateKey> block_palette;
  std::vector<int32_t> block_cells; // 4096 palette indices

  // Biome container (4x4x4 = 64 cells).
  bool has_biomes = false;
  std::vector<std::string> biome_palette;
  std::vector<int32_t> biome_cells; // 64 palette indices

  // Light data: present when the disk section carried a 2048-byte array.
  std::optional<std::vector<uint8_t>> sky_light;
  std::optional<std::vector<uint8_t>> block_light;
};

// One cell per 16x16x16 block section.
constexpr int kBlockCellsPerSection = 4096;
// One cell per 4x4x4 biome section.
constexpr int kBiomeCellsPerSection = 64;

struct Chunk {
  int x = 0;
  int z = 0;
  // Sections in ascending Y order. The dimension's min section Y is stored so
  // section[i].y == min_y + i; gaps are filled with all-air sections.
  int min_section_y = 0;
  std::vector<Section> sections;

  // Heightmaps keyed by HeightmapType (disk raw long arrays; the wire takes
  // only the CLIENT subset).
  std::vector<std::pair<HeightmapType, std::vector<int64_t>>> heightmaps;

  // Block entities, kept as the *verbatim* NBT compound the region record
  // carried. Container contents ("Items") are the only part the server reads
  // and writes; every other field — sign text, spawner data, ... — survives a
  // load/save round-trip untouched. Milestone C owns the container subset
  // (see world/container.h); the chunk encoder deliberately sends an empty
  // block-entity list on the wire, because the client creates its own block
  // entity from the block state and gets contents from container_set_content.
  std::vector<nbt::Value> block_entities;

  // Mutate a single block in the chunk (in-memory only; Anvil write arrives
  // with milestone E). Returns false when (x,y,z) is out of column range.
  // The block is set to `key`; the palette is extended if needed.
  bool set_block_state(int x, int y, int z, const BlockStateKey& key);

  // Reads the block state at (x, y, z) with local x/z in 0..15. Returns a
  // synthetic air state for cells in an all-air section (which store no
  // block_states container) and for coordinates outside the column.
  BlockStateKey block_state_at(int x, int y, int z) const;
};

// Extracts a Chunk from parsed chunk NBT. `min_section_y`/`section_count` come
// from the dimension type (overworld: -4 and 24). Returns false when the NBT
// lacks the expected shape (xPos/zPos, sections). Gaps in the section list
// are filled with empty sections so the column always spans the full range.
bool parse_chunk_nbt(const nbt::Value& root, int min_section_y, int section_count, Chunk* out);

// Serializes `chunk` to the Value tree that the region writer stores (the
// root compound of a region record). Inverse of parse_chunk_nbt(): the
// returned tree, when compressed and read back, parses to an identical Chunk.
// Big-endian, same palette/data geometry as the disk format (SimpleBitStorage).
// `data_version` is written as the root int (4903 for 26.2); callers that
// load from fixture files should pass the fixture's DataVersion.
nbt::Value serialize_chunk_nbt(const Chunk& chunk, int32_t data_version = 4903);

// Registry lookups used at encode time.
class BlockStateTable {
public:
  virtual ~BlockStateTable() = default;
  // Network id for a block state; std::nullopt when unknown (with the full
  // 26.2 table wired in, every vanilla state resolves; an unknown one voids
  // the chunk rather than emitting a wrong id).
  virtual std::optional<int32_t> lookup(const BlockStateKey& key) const = 0;
};

class BiomeNameTable {
public:
  virtual ~BiomeNameTable() = default;
  virtual std::optional<int32_t> lookup(const std::string& name) const = 0;
  // Number of entries in the registry the ids index into. Direct/global
  // containers (more than 8 distinct biomes per section) store the raw
  // registry index at ceil(log2(registry_size())) bits, so the encoder must
  // know the size of the order advertised during configuration.
  virtual size_t registry_size() const = 0;
};

// Encodes the body of play 0x2d for `chunk` (everything after the packet id):
// x/z, heightmaps, section bytes, block entities (none), light data. Returns
// nullopt when a block/biome state has no network id or the container is
// malformed. The heightmap emission order is the committed fixture
// capture's (5,4,1) — clients route entries by type varint so any order is
// valid (vanilla's own order varies run to run); byte comparisons against
// captures must either match this order or normalize heightmap order.
std::optional<std::vector<uint8_t>>
encode_chunk_body(const Chunk& chunk, const BlockStateTable& blocks, const BiomeNameTable& biomes);

} // namespace mc::world
