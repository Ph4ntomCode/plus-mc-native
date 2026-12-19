// SPDX-License-Identifier: GPL-3.0-or-later

#include "chunk_data.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

namespace mc::client {
namespace {

// Little-endian, bounds-checked reader over one packet body.
class Cursor {
public:
  Cursor(const std::uint8_t* data, std::size_t size) : data_(data), size_(size) {}

  bool u8(std::uint8_t* out) {
    if (pos_ + 1 > size_)
      return false;
    *out = data_[pos_++];
    return true;
  }
  bool u16be(std::uint16_t* out) {
    if (pos_ + 2 > size_)
      return false;
    *out = static_cast<std::uint16_t>((data_[pos_] << 8) | data_[pos_ + 1]);
    pos_ += 2;
    return true;
  }
  // `Writer::u32` is big-endian; the chunk header and every array length in a
  // body's NBT use it.
  bool u32be(std::uint32_t* out) {
    if (pos_ + 4 > size_)
      return false;
    *out = (static_cast<std::uint32_t>(data_[pos_]) << 24) |
           (static_cast<std::uint32_t>(data_[pos_ + 1]) << 16) |
           (static_cast<std::uint32_t>(data_[pos_ + 2]) << 8) |
           static_cast<std::uint32_t>(data_[pos_ + 3]);
    pos_ += 4;
    return true;
  }
  bool varint(std::uint32_t* out) {
    std::uint32_t value = 0;
    int shift = 0;
    while (true) {
      if (pos_ + 1 > size_ || shift > 35)
        return false;
      const std::uint8_t byte = data_[pos_++];
      value |= static_cast<std::uint32_t>(byte & 0x7F) << shift;
      if ((byte & 0x80) == 0)
        break;
      shift += 7;
    }
    *out = value;
    return true;
  }
  // Big-endian, like `Writer::i64s` (a section's packed cells and the
  // heightmaps are the arrays this reads).
  bool i64(std::int64_t* out) {
    if (pos_ + 8 > size_)
      return false;
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i)
      value = (value << 8) | static_cast<std::uint64_t>(data_[pos_ + static_cast<std::size_t>(i)]);
    pos_ += 8;
    *out = static_cast<std::int64_t>(value);
    return true;
  }
  bool skip(std::size_t count) {
    if (pos_ + count > size_)
      return false;
    pos_ += count;
    return true;
  }
  bool take(std::size_t count, const std::uint8_t** out) {
    if (pos_ + count > size_)
      return false;
    *out = data_ + pos_;
    pos_ += count;
    return true;
  }
  std::size_t remaining() const {
    return size_ - pos_;
  }

private:
  const std::uint8_t* data_;
  std::size_t size_;
  std::size_t pos_ = 0;
};

// NBT payload lengths and shapes, enough to walk anything the server emits: the
// chunk body's block entities and any field this client does not read.
bool skip_payload(Cursor& c, std::uint8_t tag, int depth);

bool skip_compound(Cursor& c, int depth) {
  if (depth > 32)
    return false;
  for (;;) {
    std::uint8_t tag = 0;
    if (!c.u8(&tag))
      return false;
    if (tag == 0)
      return true;
    std::uint16_t name_length = 0;
    if (!c.u16be(&name_length) || !c.skip(name_length))
      return false;
    if (!skip_payload(c, tag, depth + 1))
      return false;
  }
}

bool skip_payload(Cursor& c, std::uint8_t tag, int depth) {
  std::uint32_t count = 0;
  switch (tag) {
    case 1: // byte
      return c.skip(1);
    case 2: // short
      return c.skip(2);
    case 3: // int
      return c.skip(4);
    case 4: // long
      return c.skip(8);
    case 5: // float
      return c.skip(4);
    case 6: // double
      return c.skip(8);
    case 7: // byte array
      return c.varint(&count) && c.skip(count);
    case 8: { // string
      std::uint16_t length = 0;
      return c.u16be(&length) && c.skip(length);
    }
    case 9: { // list: element type, then a big-endian i32 count and payloads
      std::uint8_t element = 0;
      std::uint32_t item_count = 0;
      if (!c.u8(&element) || !c.u32be(&item_count))
        return false;
      for (std::uint32_t i = 0; i < item_count; ++i)
        if (!skip_payload(c, element, depth + 1))
          return false;
      return true;
    }
    case 10: // compound
      return skip_compound(c, depth);
    case 11: // int array
      return c.varint(&count) && c.skip(static_cast<std::size_t>(count) * 4);
    case 12: // long array
      return c.varint(&count) && c.skip(static_cast<std::size_t>(count) * 8);
    default:
      return false;
  }
}

// One paletted container: the cell values as palette indices.
//
// `direct_min_bits` is the width at which the encoder stops writing a palette
// and stores registry ids instead (vanilla's "global" container): 15 for blocks
// (more than 256 distinct states) and 4 for biomes (more than 8), the same two
// thresholds `encode_chunk_body` uses.
bool read_container(Cursor& c, int cells, int direct_min_bits,
                    std::vector<std::int32_t>* palette, std::vector<std::uint16_t>* out,
                    std::string* error) {
  std::uint8_t bits = 0;
  if (!c.u8(&bits)) {
    *error = "container header is truncated";
    return false;
  }
  if (bits == 0) {
    std::uint32_t value = 0;
    if (!c.varint(&value)) {
      *error = "single-value container is truncated";
      return false;
    }
    palette->assign(1, static_cast<std::int32_t>(value));
    out->assign(static_cast<std::size_t>(cells), 0);
    return true;
  }
  if (bits > 32) {
    *error = "container bit width out of range";
    return false;
  }
  const bool direct = bits >= direct_min_bits;
  if (!direct) {
    std::uint32_t size = 0;
    if (!c.varint(&size) || size == 0 || size > 4096) {
      *error = "container palette size is invalid";
      return false;
    }
    palette->resize(size);
    for (std::uint32_t i = 0; i < size; ++i) {
      std::uint32_t id = 0;
      if (!c.varint(&id)) {
        *error = "container palette is truncated";
        return false;
      }
      (*palette)[i] = static_cast<std::int32_t>(id);
    }
  }
  const int per_long = 64 / bits;
  const std::size_t longs = (static_cast<std::size_t>(cells) + per_long - 1) / per_long;
  std::vector<std::int64_t> packed(longs);
  for (std::size_t i = 0; i < longs; ++i) {
    if (!c.i64(&packed[i])) {
      *error = "container cells are truncated";
      return false;
    }
  }
  out->resize(static_cast<std::size_t>(cells));
  const std::uint64_t mask = (bits == 32) ? 0xFFFFFFFFull : ((1ull << bits) - 1);
  if (direct) {
    // The cells hold registry ids. The mesher wants palette indices, so the
    // distinct ids found become the palette (at most one entry per cell) and a
    // hash answers "which one is this" once per cell instead of a linear scan.
    palette->clear();
    std::unordered_map<std::uint32_t, std::uint16_t> index_of;
    index_of.reserve(static_cast<std::size_t>(cells));
    for (int i = 0; i < cells; ++i) {
      const int word = i / per_long;
      const int slot = i % per_long;
      const std::uint32_t value = static_cast<std::uint32_t>(
          (static_cast<std::uint64_t>(packed[static_cast<std::size_t>(word)]) >> (slot * bits)) &
          mask);
      const auto [entry, inserted] = index_of.emplace(value, static_cast<std::uint16_t>(palette->size()));
      if (inserted)
        palette->push_back(static_cast<std::int32_t>(value));
      if (palette->size() > 4096) {
        *error = "direct container has more states than cells";
        return false;
      }
      (*out)[static_cast<std::size_t>(i)] = entry->second;
    }
    return true;
  }
  for (int i = 0; i < cells; ++i) {
    const int word = i / per_long;
    const int slot = i % per_long;
    const std::uint64_t value =
        (static_cast<std::uint64_t>(packed[static_cast<std::size_t>(word)]) >> (slot * bits)) & mask;
    if (value >= palette->size()) {
      *error = "container cell names a palette entry that does not exist";
      return false;
    }
    (*out)[static_cast<std::size_t>(i)] = static_cast<std::uint16_t>(value);
  }
  return true;
}

std::uint8_t nibble(const std::vector<std::uint8_t>& array, int cell) {
  if (array.empty())
    return 0;
  const std::uint8_t byte = array[static_cast<std::size_t>(cell / 2)];
  return (cell % 2 == 0) ? static_cast<std::uint8_t>(byte & 0x0F)
                         : static_cast<std::uint8_t>(byte >> 4);
}

} // namespace

std::uint8_t DecodedChunk::sky_light_at(int wx, int wy, int wz) const {
  const int index = (wy >> 4) - min_section_y;
  if (index < 0 || index >= static_cast<int>(sections.size()))
    return 15; // above the column: open sky
  const DecodedSection& section = sections[static_cast<std::size_t>(index)];
  if (section.sky_light.empty())
    return 15; // the section carried no sky-light mask: treat it as open sky
  const int cell = ((wy & 15) * 16 + (wz & 15)) * 16 + (wx & 15);
  return nibble(section.sky_light, cell);
}

std::uint8_t DecodedChunk::block_light_at(int wx, int wy, int wz) const {
  const int index = (wy >> 4) - min_section_y;
  if (index < 0 || index >= static_cast<int>(sections.size()))
    return 0;
  const DecodedSection& section = sections[static_cast<std::size_t>(index)];
  if (section.block_light.empty())
    return 0;
  const int cell = ((wy & 15) * 16 + (wz & 15)) * 16 + (wx & 15);
  return nibble(section.block_light, cell);
}

const std::string* DecodedChunk::biome_ptr_at(int wx, int wy, int wz) const {
  const int index = (wy >> 4) - min_section_y;
  if (index < 0 || index >= static_cast<int>(sections.size()))
    return nullptr;
  const DecodedSection& section = sections[static_cast<std::size_t>(index)];
  if (section.biome_palette.empty() || section.biome_cells.size() < kBiomeCellsPerSection)
    return nullptr;
  const int qx = (wx & 15) >> 2;
  const int qy = (wy & 15) >> 2;
  const int qz = (wz & 15) >> 2;
  const std::size_t cell = static_cast<std::size_t>((qy * 4 + qz) * 4 + qx);
  if (cell >= section.biome_cells.size())
    return nullptr;
  const std::uint16_t slot = section.biome_cells[cell];
  if (slot >= section.biome_palette.size())
    return nullptr;
  return &section.biome_palette[slot];
}

std::string DecodedChunk::biome_name_at(int wx, int wy, int wz) const {
  const std::string* name = biome_ptr_at(wx, wy, wz);
  return name != nullptr ? *name : std::string();
}

bool decode_chunk_data(const std::uint8_t* body, std::size_t size, DecodedChunk* out,
                       std::string* error) {
  Cursor c(body, size);
  DecodedChunk chunk;
  chunk.body_bytes = size;

  std::uint32_t x = 0, z = 0;
  if (!c.u32be(&x) || !c.u32be(&z)) {
    *error = "chunk header is truncated";
    return false;
  }
  chunk.x = static_cast<std::int32_t>(x);
  chunk.z = static_cast<std::int32_t>(z);

  std::uint32_t heightmaps = 0;
  if (!c.varint(&heightmaps) || heightmaps > 8) {
    *error = "chunk heightmap count is invalid";
    return false;
  }
  for (std::uint32_t i = 0; i < heightmaps; ++i) {
    std::uint32_t type = 0, longs = 0;
    if (!c.varint(&type) || !c.varint(&longs) || !c.skip(static_cast<std::size_t>(longs) * 8)) {
      *error = "chunk heightmaps are truncated";
      return false;
    }
  }

  std::uint32_t section_bytes = 0;
  const std::uint8_t* sections = nullptr;
  if (!c.varint(&section_bytes) || !c.take(section_bytes, &sections)) {
    *error = "chunk section bytes are truncated";
    return false;
  }

  std::uint32_t entities = 0;
  if (!c.varint(&entities)) {
    *error = "chunk block-entity count is truncated";
    return false;
  }
  for (std::uint32_t i = 0; i < entities; ++i) {
    if (!skip_compound(c, 0)) {
      *error = "chunk block entity is truncated";
      return false;
    }
  }

  // Light: which sections carry an array, then the arrays in that order.
  std::uint64_t masks[4] = {0, 0, 0, 0};
  for (std::uint64_t& mask : masks) {
    std::uint32_t length = 0;
    if (!c.varint(&length) || length > 8) {
      *error = "chunk light mask is invalid";
      return false;
    }
    for (std::uint32_t i = 0; i < length; ++i) {
      std::uint8_t byte = 0;
      if (!c.u8(&byte)) {
        *error = "chunk light mask is truncated";
        return false;
      }
      mask |= static_cast<std::uint64_t>(byte) << (8 * i);
    }
  }
  std::vector<std::vector<std::uint8_t>> sky_arrays, block_arrays;
  for (auto* arrays : {&sky_arrays, &block_arrays}) {
    std::uint32_t count = 0;
    if (!c.varint(&count) || count > 64) {
      *error = "chunk light array count is invalid";
      return false;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
      std::uint32_t length = 0;
      const std::uint8_t* data = nullptr;
      if (!c.varint(&length) || !c.take(length, &data)) {
        *error = "chunk light array is truncated";
        return false;
      }
      arrays->emplace_back(data, data + length);
    }
  }

  // Sections, bottom-up. The count comes from the byte blob.
  Cursor s(sections, section_bytes);
  while (s.remaining() > 0) {
    DecodedSection section;
    std::uint16_t block_count = 0, fluid_count = 0;
    if (!s.u16be(&block_count) || !s.u16be(&fluid_count)) {
      *error = "section header is truncated";
      return false;
    }
    section.block_count = block_count;
    section.fluid_count = fluid_count;
    std::vector<std::int32_t> blocks;
    if (!read_container(s, kCellsPerSection, 15, &blocks, &section.cells, error)) {
      *error = "block container: " + *error;
      return false;
    }
    section.palette = std::move(blocks);
    // The wire container carries numeric biome registry ids. Without the
    // connection's biome registry here there is no canonical name to store,
    // so validate the container (it must still parse to keep the section
    // alignment) and leave `biome_palette`/`biome_cells` empty. Callers that
    // do have the registry can fill the same named-container fields used by
    // local generation.
    std::vector<std::int32_t> biomes;
    std::vector<std::uint16_t> biome_cells;
    if (!read_container(s, 64, 4, &biomes, &biome_cells, error)) {
      *error = "biome container: " + *error;
      return false;
    }
    chunk.sections.push_back(std::move(section));
  }
  if (chunk.sections.empty()) {
    *error = "chunk carried no sections";
    return false;
  }
  // Section indices, not block coordinates: 26.3's overworld is sections -4..19
  // (blocks -64..319), the nether and the end are 0..15. `Section::y`'s own
  // convention in src/world/chunk.h is the same.
  chunk.min_section_y = chunk.sections.size() == 24 ? -4 : 0;
  for (std::size_t i = 0; i < chunk.sections.size(); ++i)
    chunk.sections[i].y = chunk.min_section_y + static_cast<int>(i);

  // The masks index y as `y - (min_section_y - 1)`; the low bit is the section
  // below the column, which vanilla sends as "all zero" and never as an array.
  const int min_light_y = chunk.min_section_y - 1;
  for (std::size_t slot = 0; slot < 64; ++slot) {
    const int y = min_light_y + static_cast<int>(slot);
    const int index = y - chunk.min_section_y;
    if (index < 0 || index >= static_cast<int>(chunk.sections.size()))
      continue;
    DecodedSection& section = chunk.sections[static_cast<std::size_t>(index)];
    if ((masks[0] >> slot) & 1ull) {
      const std::size_t which =
          static_cast<std::size_t>(std::popcount(masks[0] & ((1ull << slot) - 1)));
      if (which < sky_arrays.size())
        section.sky_light = sky_arrays[which];
    }
    if ((masks[1] >> slot) & 1ull) {
      const std::size_t which =
          static_cast<std::size_t>(std::popcount(masks[1] & ((1ull << slot) - 1)));
      if (which < block_arrays.size())
        section.block_light = block_arrays[which];
    }
  }

  *out = std::move(chunk);
  return true;
}

} // namespace mc::client
