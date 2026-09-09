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

bool unpack_cells(const std::vector<int64_t>& longs, int bits, int count,
                  std::vector<int32_t>* out) {
  if (bits < 1 || bits > 31) return false;
  const int per_long = 64 / bits;
  const size_t needed = static_cast<size_t>((count + per_long - 1) / per_long);
  if (longs.size() < needed) return false;
  out->resize(static_cast<size_t>(count));
  const uint64_t mask = (1ULL << bits) - 1;
  for (size_t i = 0; i < needed; ++i) {
    const uint64_t w = static_cast<uint64_t>(longs[i]);
    for (int k = 0; k < per_long; ++k) {
      const size_t cell = i * static_cast<size_t>(per_long) + static_cast<size_t>(k);
      if (cell >= static_cast<size_t>(count)) break;
      (*out)[cell] = static_cast<int32_t>((w >> (k * bits)) & mask);
    }
  }
  return true;
}

// ---------------------------------------------------------------------------
// Wire container encoding (vanilla Strategy/Configuration bit widths).
// ---------------------------------------------------------------------------

int bits_needed(size_t size) {
  int bits = 0;
  while ((size_t{1} << bits) < size) ++bits;
  return bits;
}

int block_bits_for_palette_size(size_t size) {
  if (size <= 1) return 0;
  if (size <= 16) return 4;
  const int b = bits_needed(size);
  return b <= 15 ? b : -1;
}

int biome_bits_for_palette_size(size_t size) {
  if (size <= 1) return 0;
  if (size == 2) return 1;
  if (size <= 4) return 2;
  if (size <= 8) return 3;
  const int b = bits_needed(size);
  return b <= 15 ? b : -1;
}

size_t long_count_for(int cells, int bits) {
  if (bits == 0) return 0;
  const size_t per_long = static_cast<size_t>(64 / bits);
  return (static_cast<size_t>(cells) + per_long - 1) / per_long;
}

constexpr int kBlockGlobalBits = 15;

bool pack_cells(const std::vector<int32_t>& values, int bits,
                std::vector<int64_t>* out) {
  const int per_long = 64 / bits;
  const size_t nlongs =
      (values.size() + static_cast<size_t>(per_long) - 1) / per_long;
  std::vector<uint64_t> words(nlongs, 0);
  for (size_t i = 0; i < values.size(); ++i) {
    const int32_t v = values[i];
    if (v < 0 || v >= (1LL << bits)) return false;
    words[i / static_cast<size_t>(per_long)] |=
        static_cast<uint64_t>(v) << ((i % static_cast<size_t>(per_long)) * bits);
  }
  out->resize(nlongs);
  for (size_t i = 0; i < nlongs; ++i)
    (*out)[i] = static_cast<int64_t>(words[i]);
  return true;
}

bool append_container(mc::net::Writer& w, const std::vector<int32_t>& cells,
                      const std::vector<int32_t>& ids, int bits) {
  if (bits == 0) {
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

constexpr int kHeightmapLongs = 37;

const HeightmapType kClientHeightmaps[] = {
    HeightmapType::MotionBlockingNoLeaves, HeightmapType::MotionBlocking,
    HeightmapType::WorldSurface};

bool all_zero(const std::vector<uint8_t>& v) {
  for (const uint8_t b : v)
    if (b != 0) return false;
  return true;
}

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
    if (idx < 0 || idx >= section_count) continue;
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
      const int dbits = block_bits_for_palette_size(s.block_palette.size());
      const auto* data_child = nbt::child(*bs, "data");
      const auto* data = data_child ? nbt::as_longs(*data_child) : nullptr;
      if (dbits == 0) {
        if (data != nullptr && !data->empty()) return false;
        s.block_cells.assign(kBlockCellsPerSection, 0);
      } else {
        if (data == nullptr ||
            data->size() != long_count_for(kBlockCellsPerSection, dbits) ||
            !unpack_cells(*data, dbits, kBlockCellsPerSection, &s.block_cells))
          return false;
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
      const int dbits = biome_bits_for_palette_size(s.biome_palette.size());
      const auto* data_child = nbt::child(*bio, "data");
      const auto* data = data_child ? nbt::as_longs(*data_child) : nullptr;
      if (dbits == 0) {
        if (data != nullptr && !data->empty()) return false;
        s.biome_cells.assign(kBiomeCellsPerSection, 0);
      } else {
        if (data == nullptr ||
            data->size() != long_count_for(kBiomeCellsPerSection, dbits) ||
            !unpack_cells(*data, dbits, kBiomeCellsPerSection, &s.biome_cells))
          return false;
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

// ---------------------------------------------------------------------------
// Milestone E: Chunk -> NBT serialization
// ---------------------------------------------------------------------------

nbt::Value serialize_chunk_nbt(const Chunk& chunk, int32_t data_version) {
  using namespace nbt;

  // Heightmaps compound: each entry is a LongArray.
  std::vector<std::pair<std::string, Value>> hm_fields;
  for (const auto& [t, longs] : chunk.heightmaps) {
    std::string name;
    switch (t) {
      case HeightmapType::WorldSurface: name = "WORLD_SURFACE"; break;
      case HeightmapType::OceanFloor: name = "OCEAN_FLOOR"; break;
      case HeightmapType::MotionBlocking: name = "MOTION_BLOCKING"; break;
      case HeightmapType::MotionBlockingNoLeaves: name = "MOTION_BLOCKING_NO_LEAVES"; break;
    }
    hm_fields.emplace_back(name, make_long_array(longs));
  }

  // Sections list: one compound per section Y, each with block_states + biomes if present.
  std::vector<Value> sec_list;
  sec_list.reserve(chunk.sections.size());
  for (const Section& s : chunk.sections) {
    std::vector<std::pair<std::string, Value>> sec_fields;
    sec_fields.emplace_back("Y", make_byte(static_cast<int8_t>(s.y)));

    if (s.has_blocks) {
      // Palette: list of compounds {Name, Properties?}
      std::vector<Value> pal_items;
      pal_items.reserve(s.block_palette.size());
      for (const auto& key : s.block_palette) {
        std::vector<std::pair<std::string, Value>> entry;
        entry.emplace_back("Name", make_string(key.name));
        if (!key.properties.empty()) {
          // Parse "k=v,k=v" back into a compound.
          std::vector<std::pair<std::string, Value>> props;
          std::string rem = key.properties;
          size_t pos = 0;
          while (pos < rem.size()) {
            size_t comma = rem.find(',', pos);
            std::string kv = (comma == std::string::npos) ? rem.substr(pos) : rem.substr(pos, comma - pos);
            size_t eq = kv.find('=');
            if (eq != std::string::npos) {
              props.emplace_back(kv.substr(0, eq), make_string(kv.substr(eq + 1)));
            }
            if (comma == std::string::npos) break;
            pos = comma + 1;
          }
          entry.emplace_back("Properties", make_compound(std::move(props)));
        }
        pal_items.push_back(make_compound(std::move(entry)));
      }
      std::vector<std::pair<std::string, Value>> bs_fields;
      bs_fields.emplace_back("palette", make_list(Tag::Compound, std::move(pal_items)));
      const int bits = block_bits_for_palette_size(s.block_palette.size());
      if (bits > 0) {
        std::vector<int64_t> packed;
        // Block cells are palette indices (0..palSize-1), safe at `bits` by construction.
        std::vector<int32_t> cells = s.block_cells;
        // If the caller mutated via set_block_state the cells are already normalized.
        pack_cells(cells, bits, &packed);
        bs_fields.emplace_back("data", make_long_array(std::move(packed)));
      }
      sec_fields.emplace_back("block_states", make_compound(std::move(bs_fields)));
    }

    if (s.has_biomes) {
      std::vector<Value> pal_items;
      pal_items.reserve(s.biome_palette.size());
      for (const auto& name : s.biome_palette) {
        pal_items.push_back(make_string(name));
      }
      std::vector<std::pair<std::string, Value>> bio_fields;
      bio_fields.emplace_back("palette", make_list(Tag::String, std::move(pal_items)));
      const int bits = biome_bits_for_palette_size(s.biome_palette.size());
      if (bits > 0) {
        std::vector<int64_t> packed;
        pack_cells(s.biome_cells, bits, &packed);
        bio_fields.emplace_back("data", make_long_array(std::move(packed)));
      }
      sec_fields.emplace_back("biomes", make_compound(std::move(bio_fields)));
    }

    if (s.sky_light) {
      sec_fields.emplace_back("SkyLight", make_byte_array_u8(*s.sky_light));
    }
    if (s.block_light) {
      sec_fields.emplace_back("BlockLight", make_byte_array_u8(*s.block_light));
    }
    sec_list.push_back(make_compound(std::move(sec_fields)));
  }

  std::vector<std::pair<std::string, Value>> root;
  root.emplace_back("DataVersion", make_int(data_version));
  root.emplace_back("xPos", make_int(chunk.x));
  root.emplace_back("yPos", make_int(chunk.min_section_y));
  root.emplace_back("zPos", make_int(chunk.z));
  root.emplace_back("Status", make_string("minecraft:full"));
  root.emplace_back("LastUpdate", make_long(0));
  root.emplace_back("InhabitedTime", make_long(0));
  root.emplace_back("isLightOn", make_byte(1));
  root.emplace_back("Heightmaps", make_compound(std::move(hm_fields)));
  root.emplace_back("sections", make_list(Tag::Compound, std::move(sec_list)));
  // Minimal lists so vanilla accepts the column.
  root.emplace_back("block_entities", make_list(Tag::Compound, {}));
  root.emplace_back("block_ticks", make_list(Tag::Compound, {}));
  root.emplace_back("fluid_ticks", make_list(Tag::Compound, {}));
  root.emplace_back("PostProcessing", make_list(Tag::List, {}));
  root.emplace_back("structures", make_compound({
      {"starts", make_compound({})},
      {"References", make_compound({})},
  }));
  return make_compound(std::move(root));
}

std::optional<std::vector<uint8_t>> encode_chunk_body(
    const Chunk& chunk, const BlockStateTable& blocks, const BiomeNameTable& biomes) {
  mc::net::Writer w;
  w.u32(static_cast<uint32_t>(chunk.x));
  w.u32(static_cast<uint32_t>(chunk.z));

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

  std::vector<uint8_t> section_bytes;
  for (const Section& s : chunk.sections) {
    mc::net::Writer sec;

    std::vector<int32_t> block_ids;
    std::vector<int32_t> id_of_entry;
    std::vector<int32_t> cell_rank;
    std::vector<int32_t> per_entry_nonair;
    std::vector<int32_t> per_entry_fluid;
    int32_t non_air = 0;
    int32_t fluid = 0;
    if (s.has_blocks) {
      block_ids.reserve(s.block_palette.size());
      id_of_entry.assign(s.block_palette.size(), -1);
      cell_rank.assign(s.block_palette.size(), -1);
      per_entry_nonair.assign(s.block_palette.size(), 0);
      per_entry_fluid.assign(s.block_palette.size(), 0);
      for (size_t p = 0; p < s.block_palette.size(); ++p) {
        const auto id = blocks.lookup(s.block_palette[p]);
        if (!id) return std::nullopt;
        id_of_entry[p] = *id;
        int rank = -1;
        for (size_t q = 0; q < block_ids.size(); ++q) {
          if (block_ids[q] == *id) {
            rank = static_cast<int>(q);
            break;
          }
        }
        if (rank < 0) {
          rank = static_cast<int>(block_ids.size());
          block_ids.push_back(*id);
        }
        cell_rank[p] = rank;
        const BlockStateKey& key = s.block_palette[p];
        const bool air_like = key.name == "minecraft:air" ||
                              key.name == "minecraft:cave_air" ||
                              key.name == "minecraft:void_air";
        per_entry_nonair[p] = air_like ? 0 : 1;
        if (key.name == "minecraft:water" || key.name == "minecraft:lava" ||
            key.properties.find("waterlogged=true") != std::string::npos)
          per_entry_fluid[p] = 1;
      }
      std::vector<int32_t> cells(s.block_cells.size());
      for (size_t i = 0; i < s.block_cells.size(); ++i) {
        const size_t p = static_cast<size_t>(s.block_cells[i]);
        if (p >= cell_rank.size() || cell_rank[p] < 0) return std::nullopt;
        cells[i] = cell_rank[p];
        non_air += per_entry_nonair[p];
        fluid += per_entry_fluid[p];
      }
      if (block_ids.size() > 256) {
        for (size_t i = 0; i < s.block_cells.size(); ++i) {
          const size_t p = static_cast<size_t>(s.block_cells[i]);
          cells[i] = id_of_entry[p];
        }
        std::vector<int64_t> packed;
        if (!pack_cells(cells, kBlockGlobalBits, &packed)) return std::nullopt;
        sec.u8(static_cast<uint8_t>(kBlockGlobalBits));
        for (const int64_t v : packed) sec.i64(v);
      } else {
        const int bits = block_bits_for_palette_size(block_ids.size());
        if (!append_container(sec, cells, block_ids, bits))
          return std::nullopt;
      }
    } else {
      sec.u8(0);
      sec.varint(0);
    }

    std::vector<int32_t> biome_ids;
    if (s.has_biomes) {
      std::vector<int32_t> id_of_entry2(s.biome_palette.size(), -1);
      std::vector<int32_t> rank(s.biome_palette.size(), -1);
      for (size_t p = 0; p < s.biome_palette.size(); ++p) {
        const auto id = biomes.lookup(s.biome_palette[p]);
        if (!id) return std::nullopt;
        id_of_entry2[p] = *id;
        int r = -1;
        for (size_t q = 0; q < biome_ids.size(); ++q)
          if (biome_ids[q] == *id) {
            r = static_cast<int>(q);
            break;
          }
        if (r < 0) {
          r = static_cast<int>(biome_ids.size());
          biome_ids.push_back(*id);
        }
        rank[p] = r;
      }
      std::vector<int32_t> cells(s.biome_cells.size());
      for (size_t i = 0; i < s.biome_cells.size(); ++i) {
        const size_t p = static_cast<size_t>(s.biome_cells[i]);
        if (p >= rank.size() || rank[p] < 0) return std::nullopt;
        cells[i] = rank[p];
      }
      if (biome_ids.size() > 8) {
        const int bits = bits_needed(biomes.registry_size());
        if (bits < 1 || bits > 8) return std::nullopt;
        for (size_t i = 0; i < s.biome_cells.size(); ++i) {
          const size_t p = static_cast<size_t>(s.biome_cells[i]);
          cells[i] = id_of_entry2[p];
        }
        std::vector<int64_t> packed;
        if (!pack_cells(cells, bits, &packed)) return std::nullopt;
        sec.u8(static_cast<uint8_t>(bits));
        for (const int64_t v : packed) sec.i64(v);
      } else {
        const int bits = biome_bits_for_palette_size(biome_ids.size());
        if (!append_container(sec, cells, biome_ids, bits))
          return std::nullopt;
      }
    } else {
      sec.u8(0);
      sec.varint(0);
    }

    const std::vector<uint8_t> bytes = std::move(sec).take();
    const uint16_t fluid_count = static_cast<uint16_t>(
        fluid > 0xFFFF ? 0xFFFF : fluid);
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
  w.varint(0);

  int highest_block_section = chunk.min_section_y - 2;
  bool any_disk_light = false;
  for (const Section& s : chunk.sections) {
    if (s.sky_light || s.block_light)
      any_disk_light = true;
    if (!s.has_blocks)
      continue;
    const bool air_only = std::all_of(s.block_palette.begin(), s.block_palette.end(),
                                      [](const BlockStateKey& k) {
                                        return k.name == "minecraft:air" ||
                                               k.name == "minecraft:cave_air" ||
                                               k.name == "minecraft:void_air";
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
    const int max_light_y =
        chunk.min_section_y + static_cast<int>(chunk.sections.size());
    if (top_light_y > max_light_y) top_light_y = max_light_y;
    const Section absent;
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
      w.varint(0);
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

bool Chunk::set_block_state(int x, int y, int z, const BlockStateKey& key) {
  if (x < 0 || x >= 16 || z < 0 || z >= 16) return false;
  auto floor_div4 = [](int v) -> int {
    int q = v / 16;
    if ((v % 16 != 0) && (v < 0)) --q;
    return q;
  };
  const int sec_y = floor_div4(y);
  const int sec_idx = sec_y - min_section_y;
  if (sec_idx < 0 || sec_idx >= static_cast<int>(sections.size()))
    return false;
  Section& s = sections[static_cast<size_t>(sec_idx)];
  if (!s.has_blocks) {
    s.has_blocks = true;
    s.block_palette = {{"minecraft:air", ""}};
    s.block_cells.assign(kBlockCellsPerSection, 0);
  }
  const int local_y = static_cast<int>(static_cast<unsigned>(y) & 0xFU);
  const int cell = ((local_y * 16) + z) * 16 + x;
  if (cell < 0 || cell >= kBlockCellsPerSection)
    return false;
  int palette_idx = -1;
  for (size_t i = 0; i < s.block_palette.size(); ++i) {
    if (s.block_palette[i] == key) {
      palette_idx = static_cast<int>(i);
      break;
    }
  }
  if (palette_idx < 0) {
    palette_idx = static_cast<int>(s.block_palette.size());
    s.block_palette.push_back(key);
  }
  s.block_cells[static_cast<size_t>(cell)] = palette_idx;
  return true;
}

} // namespace mc::world
