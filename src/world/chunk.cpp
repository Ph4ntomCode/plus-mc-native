// SPDX-License-Identifier: GPL-3.0-or-later
#include "world/chunk.h"

#include <algorithm>
#include <string>

#include "net/byte_buffer.h"

namespace mc::world {

namespace {

// ---------------------------------------------------------------------------
// Disk container expansion (LSB-first packed longs, y-major cell order).
// ---------------------------------------------------------------------------

// Unpacks `count` values of `bits` bits each from big-endian longs with LSB
// first bit order inside the long array (vanilla SimpleBitStorage layout).
bool unpack_cells(const std::vector<int64_t>& longs, int bits, int count,
                  std::vector<int32_t>* out) {
  if (bits < 1 || bits > 31) return false;
  const size_t needed = static_cast<size_t>((count * bits + 63) / 64);
  if (longs.size() < needed) return false;
  out->resize(static_cast<size_t>(count));
  // Convert the big-endian longs into a little-endian bit pool (long[i] bits
  // [i*64, (i+1)*64)), then slice values out of it. Each wire long is the
  // byte-reversed little-endian bit stream (SimpleBitStorage layout).
  for (size_t i = 0; i < needed; ++i) {
    const uint64_t v = static_cast<uint64_t>(longs[i]);
    const uint64_t le = __builtin_bswap64(v);
    int cell_base = static_cast<int>(i * 64 / bits);
    int bit_base = static_cast<int>(i * 64 % bits);
    // Place this long's 64 pool bits into the values they intersect.
    for (int b = 0; b < 64; ++b) {
      const int cell = cell_base + (bit_base + b) / bits;
      if (cell >= count) break;
      const int bit_in_cell = (bit_base + b) % bits;
      if (bit_in_cell >= bits) continue;
      const bool one = (le >> b) & 1ULL;
      if (one) (*out)[static_cast<size_t>(cell)] |= 1 << bit_in_cell;
    }
  }
  return true;
}

// ---------------------------------------------------------------------------
// Wire container encoding (vanilla Strategy/Configuration bit widths).
// ---------------------------------------------------------------------------

// Bits per entry for a block container with `size` distinct states, mirroring
// the decompiled Strategy.createForBlockStates(): 1 state -> 0 (singleton),
// 2..16 -> 4, then powers of two up to 8; more than 256 uses the global
// palette (not supported yet; milestone B).
int block_bits_for_palette_size(size_t size) {
  if (size <= 1) return 0;
  if (size <= 16) return 4;
  if (size <= 32) return 5;
  if (size <= 64) return 6;
  if (size <= 128) return 7;
  if (size <= 256) return 8;
  return -1;  // global palette
}

// Bits for a biome container (64 cells): 1 -> 0, 2 -> 1, 3..4 -> 2, 5..8 -> 3.
int biome_bits_for_palette_size(size_t size) {
  if (size <= 1) return 0;
  if (size <= 2) return 1;
  if (size <= 4) return 2;
  if (size <= 8) return 3;
  return -1;  // global palette
}

// Packs `values` (each < 2^bits) into big-endian longs, LSB-first layout.
// Returns false when a value overflows the bit width.
bool pack_cells(const std::vector<int32_t>& values, int bits,
                std::vector<int64_t>* out) {
  const size_t nlongs = (values.size() * static_cast<size_t>(bits) + 63) / 64;
  std::vector<uint64_t> le(nlongs, 0);
  size_t bit = 0;
  for (const int32_t v : values) {
    if (v < 0 || v >= (1LL << bits)) return false;
    for (int b = 0; b < bits; ++b) {
      if ((v >> b) & 1) {
        const size_t idx = (bit + static_cast<size_t>(b)) >> 6;
        const unsigned bit_in = (bit + static_cast<size_t>(b)) & 63;
        le[idx] |= 1ULL << bit_in;
      }
    }
    bit += static_cast<size_t>(bits);
  }
  out->resize(nlongs);
  for (size_t i = 0; i < nlongs; ++i)
    (*out)[i] = static_cast<int64_t>(__builtin_bswap64(le[i]));
  return true;
}

// Appends one paletted container to `w`: [bits byte][palette][packed longs].
// `cells` holds per-cell palette indices (disk palette index == index into
// `ids`, because both are first-appearance order over the same cell scan), and
// `ids` holds the deduplicated global network ids in palette order.
bool append_container(mc::net::Writer& w, const std::vector<int32_t>& cells,
                      const std::vector<int32_t>& ids, int bits) {
  if (bits == 0) {
    // Singleton: [0x00][value varint].
    if (ids.size() != 1) return false;
    w.u8(0);
    w.varint(static_cast<uint32_t>(ids[0]));
    return true;
  }
  for (const int32_t c : cells) {
    if (c < 0 || static_cast<size_t>(c) >= ids.size()) return false;
    if (c >= (1 << bits)) return false;
  }
  std::vector<int64_t> packed;
  if (!pack_cells(cells, bits, &packed)) return false;
  w.u8(static_cast<uint8_t>(bits));
  w.varint(static_cast<uint32_t>(ids.size()));
  for (const int32_t id : ids)
    w.varint(static_cast<uint32_t>(id));
  for (const int64_t v : packed)
    w.i64(v);
  return true;
}

// Heightmap long-array length for a 384-block column. Vanilla stores each
// 256-column map with ceil(256 * 9 / 64) = 36 bits-worth ... empirically 37
// longs on both disk and wire (validated against live 26.2 captures and the
// Phase-1 void chunk); keep the observed constant.
constexpr int kHeightmapLongs = 37;

// Client heightmaps in emission order. Vanilla's own order is a HashMap
// iteration (nondeterministic run-to-run: (4,5,1), (4,1,5), (1,4,5) and
// (5,4,1) all captured); clients route entries by type varint. We emit the
// order of the committed fixture capture (5,4,1) so byte-fidelity tests can
// compare strictly; see chunk.h.
const HeightmapType kClientHeightmaps[] = {
    HeightmapType::MotionBlockingNoLeaves, HeightmapType::MotionBlocking,
    HeightmapType::WorldSurface};

bool all_zero(const std::vector<uint8_t>& v) {
  for (const uint8_t b : v)
    if (b != 0) return false;
  return true;
}

// Finds a heightmap's raw data, or synthesizes an all-zero array when the
// chunk lacks it (a partial/old chunk).
const std::vector<int64_t>* find_heightmap(const Chunk& chunk, HeightmapType t) {
  for (const auto& [type, data] : chunk.heightmaps) {
    if (type == t) return &data;
  }
  return nullptr;
}

}  // namespace

bool parse_chunk_nbt(const nbt::Value& root, int min_section_y, int section_count,
                     Chunk* out) {
  const nbt::Value* xc = nbt::child(root, "xPos");
  const nbt::Value* zc = nbt::child(root, "zPos");
  auto xs = xc ? nbt::as_int(*xc) : std::nullopt;
  auto zs = zc ? nbt::as_int(*zc) : std::nullopt;
  if (!xs || !zs) return false;
  out->x = static_cast<int>(*xs);
  out->z = static_cast<int>(*zs);
  out->min_section_y = min_section_y;
  out->sections.assign(static_cast<size_t>(section_count), Section{});
  for (int i = 0; i < section_count; ++i)
    out->sections[static_cast<size_t>(i)].y = min_section_y + i;

  // Heightmaps: keep every disk map; the encoder filters to the client set.
  if (const auto* hm = nbt::child(root, "Heightmaps"); hm != nullptr) {
    for (const auto& [name, map] : hm->fields) {
      const auto* longs = nbt::as_longs(map);
      if (!longs) continue;
      HeightmapType t;
      if (name == "WORLD_SURFACE") {
        t = HeightmapType::WorldSurface;
      } else if (name == "OCEAN_FLOOR") {
        t = HeightmapType::OceanFloor;
      } else if (name == "MOTION_BLOCKING") {
        t = HeightmapType::MotionBlocking;
      } else if (name == "MOTION_BLOCKING_NO_LEAVES") {
        t = HeightmapType::MotionBlockingNoLeaves;
      } else {
        continue;
      }
      out->heightmaps.emplace_back(t, *longs);
    }
  }

  const auto* sections = nbt::child(root, "sections");
  if (sections == nullptr || sections->type != nbt::Tag::List) return false;
  for (const auto& sec : sections->items) {
    if (sec.type != nbt::Tag::Compound) continue;
    const nbt::Value* yc = nbt::child(sec, "Y");
    auto yv = yc ? nbt::as_int(*yc) : std::nullopt;
    if (!yv) continue;
    const int idx = static_cast<int>(*yv) - min_section_y;
    if (idx < 0 || idx >= section_count) continue;  // outside our height
    Section& s = out->sections[static_cast<size_t>(idx)];

    if (const auto* bs = nbt::child(sec, "block_states"); bs != nullptr) {
      s.has_blocks = true;
      const auto* palette = nbt::child(*bs, "palette");
      if (palette != nullptr && palette->type == nbt::Tag::List) {
        for (const auto& entry : palette->items) {
          BlockStateKey key;
          const nbt::Value* nc = nbt::child(entry, "Name");
          if (auto n = nc ? nbt::as_string(*nc) : std::nullopt)
            key.name.assign(*n);
          std::vector<std::pair<std::string, std::string>> props;
          if (const auto* p = nbt::child(entry, "Properties");
              p != nullptr && p->type == nbt::Tag::Compound) {
            for (const auto& [k, v] : p->fields) {
              auto vs = nbt::as_string(v);
              props.emplace_back(k, vs ? std::string(*vs) : std::string());
            }
          }
          std::sort(props.begin(), props.end());
          for (size_t i = 0; i < props.size(); ++i) {
            if (i) key.properties.push_back(',');
            key.properties += props[i].first;
            key.properties.push_back('=');
            key.properties += props[i].second;
          }
          s.block_palette.push_back(std::move(key));
        }
      }
      // Single-entry palettes store no `data` long array at all; multi-entry
      // containers always carry one. Guard both shapes (a section can also
      // legitimately be a single all-air entry with no data).
      const auto* data_child = nbt::child(*bs, "data");
      const auto* data = data_child ? nbt::as_longs(*data_child) : nullptr;
      if (data != nullptr && !data->empty()) {
        const int bits = static_cast<int>(data->size() * 64 / kBlockCellsPerSection);
        if (bits < 1 || bits > 15 || !unpack_cells(*data, bits, kBlockCellsPerSection,
                                                   &s.block_cells))
          return false;
      } else if (s.block_palette.size() == 1) {
        s.block_cells.assign(kBlockCellsPerSection, 0);
      } else {
        return false;  // multi-state palette without data is corrupt
      }
    }

    if (const auto* bio = nbt::child(sec, "biomes"); bio != nullptr) {
      s.has_biomes = true;
      if (const auto* palette = nbt::child(*bio, "palette");
          palette != nullptr && palette->type == nbt::Tag::List) {
        for (const auto& entry : palette->items) {
          if (auto n = nbt::as_string(entry))
            s.biome_palette.emplace_back(*n);
        }
      }
      const auto* data_child = nbt::child(*bio, "data");
      const auto* data = data_child ? nbt::as_longs(*data_child) : nullptr;
      if (data != nullptr && !data->empty()) {
        const int bits = static_cast<int>(data->size() * 64 / kBiomeCellsPerSection);
        if (bits < 1 || bits > 8 || !unpack_cells(*data, bits, kBiomeCellsPerSection,
                                                  &s.biome_cells))
          return false;
      } else if (s.biome_palette.size() == 1) {
        s.biome_cells.assign(kBiomeCellsPerSection, 0);
      } else {
        return false;  // multi-state palette without data is corrupt
      }
    }

    const auto* sky_child = nbt::child(sec, "SkyLight");
    if (const auto* sky = sky_child ? nbt::as_bytes(*sky_child) : nullptr)
      s.sky_light = std::vector<uint8_t>(sky->begin(), sky->end());
    const auto* bl_child = nbt::child(sec, "BlockLight");
    if (const auto* bl = bl_child ? nbt::as_bytes(*bl_child) : nullptr)
      s.block_light = std::vector<uint8_t>(bl->begin(), bl->end());
  }
  return true;
}

std::optional<std::vector<uint8_t>> encode_chunk_body(
    const Chunk& chunk, const BlockStateTable& blocks, const BiomeNameTable& biomes) {
  mc::net::Writer w;
  w.u32(static_cast<uint32_t>(chunk.x));
  w.u32(static_cast<uint32_t>(chunk.z));

  // Heightmaps: the three client types in canonical order (any order is valid
  // on the wire; see chunk.h).
  w.varint(3);
  for (const HeightmapType t : kClientHeightmaps) {
    const std::vector<int64_t>* data = find_heightmap(chunk, t);
    w.varint(static_cast<uint32_t>(t));
    if (data != nullptr) {
      w.varint(static_cast<uint32_t>(data->size()));
      for (const int64_t v : *data) w.i64(v);
    } else {
      w.varint(kHeightmapLongs);
      for (int i = 0; i < kHeightmapLongs; ++i) w.i64(0);
    }
  }

  // Sections: u16 non-air count, u16 fluid count (0 until milestone C knows
  // which states are fluids), block container, biome container.
  std::vector<uint8_t> section_bytes;
  for (const Section& s : chunk.sections) {
    mc::net::Writer sec;

    std::vector<int32_t> block_ids;
    int32_t non_air = 0;
    if (s.has_blocks) {
      // Resolve palette entries in first-appearance cell order.
      std::vector<int32_t> cell_ids(s.block_cells.size());
      std::vector<int32_t> order;
      order.reserve(s.block_palette.size());
      for (size_t i = 0; i < s.block_cells.size(); ++i) {
        const size_t pal = static_cast<size_t>(s.block_cells[i]);
        if (pal >= s.block_palette.size()) return std::nullopt;
        const auto id = blocks.lookup(s.block_palette[pal]);
        if (!id) return std::nullopt;
        cell_ids[i] = *id;
        if (*id != 0) ++non_air;
        if (std::find(order.begin(), order.end(), *id) == order.end())
          order.push_back(*id);
      }
      block_ids = std::move(order);
      const int bits = block_bits_for_palette_size(block_ids.size());
      if (bits < 0) return std::nullopt;  // global palette: milestone B
      if (!append_container(sec, s.block_cells, block_ids, bits))
        return std::nullopt;
    } else {
      // All-air section: [bits 0][air id 0].
      sec.u8(0);
      sec.varint(0);
    }

    std::vector<int32_t> biome_ids;
    if (s.has_biomes) {
      std::vector<int32_t> order;
      order.reserve(s.biome_palette.size());
      for (const auto& name : s.biome_palette) {
        const auto id = biomes.lookup(name);
        if (!id) return std::nullopt;
        if (std::find(order.begin(), order.end(), *id) == order.end())
          order.push_back(*id);
      }
      biome_ids = std::move(order);
      const int bits = biome_bits_for_palette_size(biome_ids.size());
      if (bits < 0) return std::nullopt;  // global palette: milestone B
      if (!append_container(sec, s.biome_cells, biome_ids, bits))
        return std::nullopt;
    } else {
      // Section without biomes on disk: emit the empty-air fallback handled
      // by the caller? Vanilla always writes biomes for every section; treat
      // a missing one as all-plains via id 0 (the first registry entry).
      sec.u8(0);
      sec.varint(0);
    }

    const std::vector<uint8_t> bytes = std::move(sec).take();
    const uint16_t fluid_count = 0;  // milestone C
    const uint16_t block_count = static_cast<uint16_t>(
        non_air > 0xFFFF ? 0xFFFF : non_air);
    section_bytes.push_back(static_cast<uint8_t>(block_count >> 8));
    section_bytes.push_back(static_cast<uint8_t>(block_count));
    section_bytes.push_back(static_cast<uint8_t>(fluid_count >> 8));
    section_bytes.push_back(static_cast<uint8_t>(fluid_count));
    section_bytes.insert(section_bytes.end(), bytes.begin(), bytes.end());
  }
  w.varint(static_cast<uint32_t>(section_bytes.size()));
  w.bytes(section_bytes);

  w.varint(0);  // block entities (milestone E/F)

  // Light (ClientboundLightUpdatePacketData, 26.2 ground truth): four masks
  // follow as varint-counted i64 arrays (BitSet toLongArray, big-endian),
  // then sky-light and block-light arrays. Mask bit i = light section
  // Y = min_section_y - 1 + i (the below-world slot 0 up through section
  // count + 1). Per section a layer is absent (no bit), all-zero (bit in the
  // empty mask), or data (real mask bit + a 2048-byte array).
  //
  // The engine's light storage for a column spans [min_section_y - 1,
  // highestBlockSection + 1] when the column has any block (decompiled
  // LayerLightSectionStorage: topSkyY = topmost non-air section + 1). Within
  // that range every layer slot exists: non-zero data is retained (saved to
  // disk and sent as a real bit + array), all-zero slots are the engine's
  // "empty" retained layers (sent as empty bits, and NOT saved to disk — so
  // an absent disk array inside the lit range means empty, e.g. all block
  // light in a daytime surface chunk). A fully air column has no light
  // storage at all and emits empty masks — matching our byte-validated void
  // emitter. This reproduces the committed fixture capture exactly: real sky
  // {1,2}, empty sky {0}, empty block {0,1,2}.
  //
  // Caveat: air-like states here are only "minecraft:air" (the fixture's only
  // air state); cave_air/void_air and the fluid count join milestone C.
  int highest_block_section = chunk.min_section_y - 2;  // sentinel: no blocks
  bool any_disk_light = false;
  for (const Section& s : chunk.sections) {
    if (s.sky_light || s.block_light)
      any_disk_light = true;
    if (!s.has_blocks)
      continue;
    const bool air_only = std::all_of(s.block_palette.begin(), s.block_palette.end(),
                                      [](const BlockStateKey& k) {
                                        return k.name == "minecraft:air";
                                      });
    if (!air_only && s.y > highest_block_section)
      highest_block_section = s.y;
  }
  const bool lit = highest_block_section >= chunk.min_section_y || any_disk_light;
  int64_t sky_real = 0, block_real = 0, sky_empty = 0, block_empty = 0;
  std::vector<const std::vector<uint8_t>*> sky_arrays, block_arrays;
  if (lit) {
    const int min_light_y = chunk.min_section_y - 1;
    int top_light_y = highest_block_section + 1;
    // The storage range never exceeds the column's max light section
    // (topmost stored section + 1), even if blocks reach the top section.
    const int max_light_y =
        chunk.min_section_y + static_cast<int>(chunk.sections.size());
    if (top_light_y > max_light_y) top_light_y = max_light_y;
    const Section absent;  // no light data (e.g. the below-world slot)
    for (int y = min_light_y; y <= top_light_y; ++y) {
      const int idx = y - chunk.min_section_y;
      const int slot = y - min_light_y;
      if (slot < 0 || slot > 63) continue;
      const uint64_t bit = 1ULL << slot;
      const Section& s =
          (idx >= 0 && idx < static_cast<int>(chunk.sections.size()))
              ? chunk.sections[static_cast<size_t>(idx)]
              : absent;
      if (s.sky_light && !all_zero(*s.sky_light)) {
        sky_real |= static_cast<int64_t>(bit);
        sky_arrays.push_back(&*s.sky_light);
      } else {
        sky_empty |= static_cast<int64_t>(bit);
      }
      if (s.block_light && !all_zero(*s.block_light)) {
        block_real |= static_cast<int64_t>(bit);
        block_arrays.push_back(&*s.block_light);
      } else {
        block_empty |= static_cast<int64_t>(bit);
      }
    }
  }
  auto emit_mask = [&](int64_t m) {
    if (m == 0) {
      w.varint(0);  // empty BitSet: zero longs
    } else {
      w.varint(1);
      w.i64(m);
    }
  };
  emit_mask(sky_real);
  emit_mask(block_real);
  emit_mask(sky_empty);
  emit_mask(block_empty);
  auto emit_arrays = [&](const std::vector<const std::vector<uint8_t>*>& arrs) {
    w.varint(static_cast<uint32_t>(arrs.size()));
    for (const auto* a : arrs) {
      w.varint(static_cast<uint32_t>(a->size()));
      w.bytes(*a);
    }
  };
  emit_arrays(sky_arrays);
  emit_arrays(block_arrays);

  return std::move(w).take();
}

} // namespace mc::world
