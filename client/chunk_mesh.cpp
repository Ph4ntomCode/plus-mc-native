// SPDX-License-Identifier: GPL-3.0-or-later

#include "chunk_mesh.h"

#include <algorithm>
#include <map>
#include <string_view>
#include <unordered_map>

#include "world/registry.h"

namespace mc::client {
namespace {

// Vanilla's per-face brightness: a top face is lit fully, a bottom face is in
// shade, and the two axes differ so the corners of a cube read as a cube.
constexpr float kFaceShade[6] = {1.0f, 0.5f, 0.8f, 0.8f, 0.6f, 0.6f};

// Cell offsets and corner orders, one entry per face (+Y, -Y, -Z, +Z, -X, +X).
constexpr int kFaceOffset[6][3] = {{0, 1, 0}, {0, -1, 0}, {0, 0, -1}, {0, 0, 1}, {-1, 0, 0}, {1, 0, 0}};
constexpr float kFaceCorners[6][4][3] = {
    {{0, 1, 0}, {1, 1, 0}, {1, 1, 1}, {0, 1, 1}},   // +Y
    {{0, 0, 0}, {0, 0, 1}, {1, 0, 1}, {1, 0, 0}},   // -Y
    {{1, 0, 0}, {0, 0, 0}, {0, 1, 0}, {1, 1, 0}},   // -Z
    {{0, 0, 1}, {1, 0, 1}, {1, 1, 1}, {0, 1, 1}},   // +Z
    {{0, 0, 1}, {0, 0, 0}, {0, 1, 0}, {0, 1, 1}},   // -X
    {{1, 0, 0}, {1, 0, 1}, {1, 1, 1}, {1, 1, 0}},   // +X
};
// Tile-space texture coordinates per corner, in the same order. Side faces put
// the texture's top at the block's top (v grows downwards in the image).
constexpr float kFaceUv[6][4][2] = {
    {{0, 0}, {1, 0}, {1, 1}, {0, 1}}, // +Y
    {{0, 0}, {0, 1}, {1, 1}, {1, 0}}, // -Y
    {{1, 0}, {0, 0}, {0, 1}, {1, 1}}, // -Z
    {{0, 0}, {1, 0}, {1, 1}, {0, 1}}, // +Z
    {{1, 0}, {0, 0}, {0, 1}, {1, 1}}, // -X
    {{0, 0}, {1, 0}, {1, 1}, {0, 1}}, // +X
};

std::string_view short_name(std::string_view name) {
  constexpr std::string_view kNamespace = "minecraft:";
  if (name.substr(0, kNamespace.size()) == kNamespace)
    return name.substr(kNamespace.size());
  return name;
}

bool ends_with(std::string_view value, std::string_view suffix) {
  return value.size() >= suffix.size() &&
         value.substr(value.size() - suffix.size()) == suffix;
}

int tile_or(const BlockAtlas& atlas, const std::string& name, int fallback) {
  const int index = atlas.index_of(name);
  return index >= 0 ? index : fallback;
}

// The block's own texture, if the cache has one under any of the model names.
int base_tile(const BlockAtlas& atlas, std::string_view name) {
  return atlas.index_of("block/" + std::string(name));
}

} // namespace

bool block_is_transparent(const std::string& block_name) {
  const std::string_view name = short_name(block_name);
  static constexpr std::string_view kTransparent[] = {
      "air",          "cave_air",      "void_air",       "water",        "lava",
      "short_grass",  "tall_grass",    "fern",           "large_fern",   "dead_bush",
      "dandelion",    "poppy",         "blue_orchid",    "allium",       "azure_bluet",
      "oxeye_daisy",  "cornflower",    "lily_of_the_valley", "torchflower", "wither_rose",
      "oak_sapling",  "spruce_sapling", "birch_sapling", "jungle_sapling", "acacia_sapling",
      "dark_oak_sapling", "glass",      "glass_pane",     "ice",          "snow",
      "sugar_cane",   "kelp",          "seagrass",       "vine",         "cobweb",
      "torch",        "wall_torch",    "lantern",        "rail",         "ladder",
      "fire",         "soul_fire",     "iron_bars",      "chest",        "oak_leaves",
  };
  for (const std::string_view candidate : kTransparent)
    if (name == candidate)
      return true;
  // Any leaves/plants naming pattern the list above does not spell out: a
  // window-less block still reads as see-through rather than as a solid cube.
  if (ends_with(name, "_leaves") || ends_with(name, "_sapling"))
    return true;
  return false;
}

BlockTiles block_tiles(const std::string& block_name, const BlockAtlas& atlas) {
  const std::string_view name = short_name(block_name);
  BlockTiles tiles;
  if (name == "grass_block") {
    tiles.top = tile_or(atlas, "block/grass_block_top", -1);
    tiles.side = tile_or(atlas, "block/grass_block_side", tiles.top);
    tiles.bottom = tile_or(atlas, "block/dirt", tiles.top);
    return tiles;
  }
  if (name == "mycelium" || name == "podzol" || name == "dirt_path" || name == "snow") {
    const int top = tile_or(atlas, "block/" + std::string(name) + "_top", base_tile(atlas, name));
    tiles.top = top;
    tiles.bottom = tile_or(atlas, "block/dirt", top);
    tiles.side = tile_or(atlas, "block/" + std::string(name) + "_side", top);
    return tiles;
  }
  if (name == "water" || name == "lava") {
    // Animated 16xN strips; the atlas holds frame 0.
    const int tile = tile_or(atlas, "block/" + std::string(name) + "_still", -1);
    tiles.top = tiles.side = tiles.bottom = tile;
    return tiles;
  }
  if (ends_with(name, "_log") || ends_with(name, "_wood") || ends_with(name, "_stem") ||
      ends_with(name, "_hyphae")) {
    tiles.side = base_tile(atlas, name);
    tiles.top = tiles.bottom = tile_or(atlas, "block/" + std::string(name) + "_top", tiles.side);
    return tiles;
  }
  // Renamed textures: the block kept its name but the file did not (magma_block
  // draws `block/magma`). A fence, wall or gate draws its wood's planks.
  if (name == "magma_block") {
    const int tile = tile_or(atlas, "block/magma", -1);
    tiles.top = tiles.side = tiles.bottom = tile;
    return tiles;
  }
  const std::string_view suffix = ends_with(name, "_fence_gate") ? std::string_view("_fence_gate")
                                       : ends_with(name, "_fence")    ? std::string_view("_fence")
                                       : ends_with(name, "_wall")     ? std::string_view("_wall")
                                                                      : std::string_view();
  if (!suffix.empty()) {
    const std::string wood(name.substr(0, name.size() - suffix.size()));
    const int planks = tile_or(atlas, "block/" + wood + "_planks", base_tile(atlas, name));
    tiles.top = tiles.side = tiles.bottom = planks;
    return tiles;
  }
  // The general model convention: a block's own texture, with `_top`/`_side`/
  // `_bottom` variants where the cache has them (furnace, pumpkin, sandstone...).
  const int base = base_tile(atlas, name);
  tiles.top = tile_or(atlas, "block/" + std::string(name) + "_top", base);
  tiles.side = tile_or(atlas, "block/" + std::string(name) + "_side", tiles.top);
  tiles.bottom = tile_or(atlas, "block/" + std::string(name) + "_bottom", tiles.top);
  return tiles;
}

std::string_view MeshCache::name_of(int id) {
  if (id < 0)
    return "minecraft:air";
  if (id < static_cast<int>(names_.size()) &&
      !names_[static_cast<std::size_t>(id)].empty())
    return names_[static_cast<std::size_t>(id)];
  const auto state = mc::world::block_state_by_id(id);
  const std::string resolved = state ? state->name : std::string("minecraft:air");
  if (id >= static_cast<int>(names_.size()))
    names_.resize(static_cast<std::size_t>(id) + 1);
  names_[static_cast<std::size_t>(id)] = resolved;
  return names_[static_cast<std::size_t>(id)];
}

void MeshCache::mesh(const DecodedChunk& chunk, const ChunkLookup& lookup, ColumnMesh* out) {
  out->quads.clear();
  out->sections = 0;
  out->solid_blocks = 0;
  out->untextured_faces = 0;

  for (const DecodedSection& section : chunk.sections) {
    if (section.cells.empty())
      continue;
    ++out->sections;
    if (section.palette.empty())
      continue;
    // Per-palette-entry cache for this section. `name_of` already caches the id
    // -> name resolution across columns; this is the per-section tile lookup.
    if (tiles_.size() < section.palette.size())
      tiles_.resize(section.palette.size());
    for (std::size_t p = 0; p < section.palette.size(); ++p) {
      const std::string_view view = name_of(section.palette[p]);
      const std::string name(view);
      const auto found = named_.find(name);
      if (found != named_.end()) {
        tiles_[p] = found->second;
        continue;
      }
      NamedTiles entry;
      entry.transparent = block_is_transparent(name);
      if (!entry.transparent)
        entry.tiles = block_tiles(name, atlas_);
      if (!entry.transparent && entry.tiles.side < 0 && entry.tiles.top < 0)
        ++missing_[std::string(short_name(name))];
      tiles_[p] = entry;
      named_.emplace(name, entry);
    }
    const int base_y = section.y * 16;
    for (int cy = 0; cy < 16; ++cy) {
      for (int cz = 0; cz < 16; ++cz) {
        for (int cx = 0; cx < 16; ++cx) {
          const std::size_t cell = static_cast<std::size_t>((cy * 16 + cz) * 16 + cx);
          const std::uint16_t slot = section.cells[cell];
          if (slot >= section.palette.size() || tiles_[slot].transparent)
            continue;
          const int wx = chunk.x * 16 + cx, wy = base_y + cy, wz = chunk.z * 16 + cz;
          ++out->solid_blocks;
          const BlockTiles& block = tiles_[slot].tiles;
          for (int face = 0; face < 6; ++face) {
            const int nx = wx + kFaceOffset[face][0];
            const int ny = wy + kFaceOffset[face][1];
            const int nz = wz + kFaceOffset[face][2];
            // Inside this section the neighbour is a cell read; only the six
            // boundary planes ask the chunk map, which is where the price of
            // cross-column faces belongs.
            int neighbour = -1;
            if ((nx & ~15) == (wx & ~15) && (ny & ~15) == (wy & ~15) &&
                (nz & ~15) == (wz & ~15)) {
              const std::uint16_t neighbour_slot = section.cells[static_cast<std::size_t>(
                  ((ny & 15) * 16 + (nz & 15)) * 16 + (nx & 15))];
              if (neighbour_slot < section.palette.size())
                neighbour = section.palette[neighbour_slot];
            } else {
              const DecodedChunk* other = lookup(nx >> 4, nz >> 4);
              if (other != nullptr) {
                const int index = (ny >> 4) - other->min_section_y;
                if (index >= 0 && index < static_cast<int>(other->sections.size())) {
                  const DecodedSection& neighbour_section =
                      other->sections[static_cast<std::size_t>(index)];
                  if (!neighbour_section.cells.empty()) {
                    const std::uint16_t slot_at =
                        neighbour_section.cells[static_cast<std::size_t>(
                            ((ny & 15) * 16 + (nz & 15)) * 16 + (nx & 15))];
                    if (slot_at < neighbour_section.palette.size())
                      neighbour = neighbour_section.palette[slot_at];
                  }
                }
              }
            }
            if (neighbour >= 0) {
              if (static_cast<std::size_t>(neighbour) >= transparent_.size())
                transparent_.resize(static_cast<std::size_t>(neighbour) + 1, 0);
              char& cached = transparent_[static_cast<std::size_t>(neighbour)];
              if (cached == 0)
                cached = block_is_transparent(std::string(name_of(neighbour))) ? 1 : 2;
              if (cached == 2)
                continue;
            }
            const int tile = face == 0 ? block.top : face == 1 ? block.bottom : block.side;
            if (tile < 0) {
              ++out->untextured_faces;
              continue;
            }
            // The light of the cell the face looks into: what a viewer of this
            // face actually sees behind it.
            int sky = 15, block_light = 0;
            if (neighbour >= 0) {
              const DecodedChunk* other = lookup(nx >> 4, nz >> 4);
              if (other != nullptr) {
                const int index = (ny >> 4) - other->min_section_y;
                if (index >= 0 && index < static_cast<int>(other->sections.size())) {
                  sky = other->sky_light_at(nx, ny, nz);
                  block_light = other->block_light_at(nx, ny, nz);
                } else {
                  sky = index < 0 ? 0 : 15;
                  block_light = 0;
                }
              }
            }
            const int light = std::max(sky, block_light);
            MeshQuad quad;
            for (int corner = 0; corner < 4; ++corner) {
              quad.corner[corner][0] =
                  static_cast<float>(wx) + kFaceCorners[face][corner][0];
              quad.corner[corner][1] =
                  static_cast<float>(wy) + kFaceCorners[face][corner][1];
              quad.corner[corner][2] =
                  static_cast<float>(wz) + kFaceCorners[face][corner][2];
              quad.uv[corner][0] = kFaceUv[face][corner][0];
              quad.uv[corner][1] = kFaceUv[face][corner][1];
            }
            quad.tile = tile;
            quad.light = light;
            // Vanilla's lightmap curve, approximated by a straight ramp: the
            // darkest cave face keeps 15% of the texture, full sky is 100%.
            const float brightness = 0.15f + 0.85f * (static_cast<float>(light) / 15.0f);
            const float shade = brightness * kFaceShade[face];
            quad.shade = static_cast<std::uint8_t>(std::clamp(shade * 255.0f, 0.0f, 255.0f));
            quad.face = face;
            quad.section_y = section.y;
            out->quads.push_back(quad);
          }
        }
      }
    }
  }
}

std::vector<std::string> MeshCache::missing_names(std::size_t limit) const {
  // The most common missing textures first (bounded: a cache without the block
  // folder would otherwise list hundreds of names).
  std::vector<std::pair<int, std::string>> ranked;
  ranked.reserve(missing_.size());
  for (const auto& [name, count] : missing_)
    ranked.emplace_back(count, name);
  std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) {
    return a.first != b.first ? a.first > b.first : a.second < b.second;
  });
  std::vector<std::string> names;
  for (std::size_t i = 0; i < ranked.size() && i < limit; ++i)
    names.push_back(ranked[i].second);
  return names;
}

void build_world_mesh(const std::vector<DecodedChunk>& chunks, const BlockAtlas& atlas,
                      WorldMesh* out) {
  out->quads.clear();
  out->sections = 0;
  out->solid_blocks = 0;
  out->untextured.clear();
  out->untextured_faces = 0;

  std::unordered_map<std::uint64_t, const DecodedChunk*> columns;
  columns.reserve(chunks.size() * 2);
  for (const DecodedChunk& chunk : chunks)
    columns[ChunkStore::key(chunk.x, chunk.z)] = &chunk;
  // Chunks arrive in whatever order the server sent them, and two quads can meet
  // exactly on a pixel (adjacent faces share an edge, so a boundary pixel can be
  // covered by either). Meshing in column order makes the quad list — and the
  // frame — identical every run, which is the determinism the client has had
  // since its first frame.
  std::vector<const DecodedChunk*> ordered;
  ordered.reserve(chunks.size());
  for (const DecodedChunk& chunk : chunks)
    ordered.push_back(&chunk);
  std::sort(ordered.begin(), ordered.end(), [](const DecodedChunk* a, const DecodedChunk* b) {
    return a->x != b->x ? a->x < b->x : a->z < b->z;
  });

  const ChunkLookup lookup = [&columns](int cx, int cz) -> const DecodedChunk* {
    const auto it = columns.find(ChunkStore::key(cx, cz));
    return it == columns.end() ? nullptr : it->second;
  };
  MeshCache cache(atlas);
  ColumnMesh column;
  for (const DecodedChunk* chunk : ordered) {
    cache.mesh(*chunk, lookup, &column);
    out->sections += column.sections;
    out->solid_blocks += column.solid_blocks;
    out->untextured_faces += column.untextured_faces;
    out->quads.insert(out->quads.end(), column.quads.begin(), column.quads.end());
  }
  out->untextured = cache.missing_names(8);
}

int StreamingMesh::update(const ChunkStore& store, std::vector<std::pair<int, int>>* dirty,
                          int max_columns) {
  int meshed = 0;
  std::vector<std::pair<int, int>> work;
  // Columns the server dropped are dropped here too, and every column that drew
  // a border face against one of them has to be remeshed: an unload opens a
  // seam exactly as an arrival closes one. Doing that here means a caller
  // cannot forget it (the streaming smoke and the unit test both rely on it).
  for (auto it = columns_.begin(); it != columns_.end();) {
    if (store.find(it->first.first, it->first.second) == nullptr) {
      const int x = it->first.first, z = it->first.second;
      work.emplace_back(x - 1, z);
      work.emplace_back(x + 1, z);
      work.emplace_back(x, z - 1);
      work.emplace_back(x, z + 1);
      it = columns_.erase(it);
    } else {
      ++it;
    }
  }
  if (dirty != nullptr) {
    work.insert(work.end(), dirty->begin(), dirty->end());
    dirty->clear();
  }
  // One order for every run: sorting also makes the dedupe a single pass.
  std::sort(work.begin(), work.end());
  work.erase(std::unique(work.begin(), work.end()), work.end());

  const ChunkLookup lookup = [&store](int cx, int cz) { return store.find(cx, cz); };
  std::vector<std::pair<int, int>> remaining;
  for (const auto& key : work) {
    if (meshed >= max_columns) {
      remaining.push_back(key);
      continue;
    }
    const DecodedChunk* chunk = store.find(key.first, key.second);
    if (chunk == nullptr)
      continue; // unloaded before it was meshed: nothing to draw
    cache_.mesh(*chunk, lookup, &columns_[key]);
    ++meshed;
  }
  // A column the store holds but the cache does not is meshed too, so a missed
  // dirty mark can never leave a hole in the world.
  for (const auto& key : store.keys()) {
    if (columns_.find(key) != columns_.end())
      continue;
    if (meshed >= max_columns) {
      remaining.emplace_back(key);
      continue;
    }
    const DecodedChunk* chunk = store.find(key.first, key.second);
    if (chunk == nullptr)
      continue;
    cache_.mesh(*chunk, lookup, &columns_[key]);
    ++meshed;
  }
  if (dirty != nullptr) {
    std::sort(remaining.begin(), remaining.end());
    remaining.erase(std::unique(remaining.begin(), remaining.end()), remaining.end());
    *dirty = std::move(remaining);
  }
  refresh();
  return meshed;
}

void StreamingMesh::refresh() {
  batches_.clear();
  batches_.reserve(columns_.size());
  sections_ = 0;
  quads_ = 0;
  solid_blocks_ = 0;
  untextured_faces_ = 0;
  for (const auto& [key, column] : columns_) {
    (void)key;
    batches_.push_back(&column.quads);
    sections_ += column.sections;
    quads_ += static_cast<long long>(column.quads.size());
    solid_blocks_ += column.solid_blocks;
    untextured_faces_ += column.untextured_faces;
  }
  untextured_ = cache_.missing_names(8);
}

bool StreamingMesh::matches_rebuild(const ChunkStore& store) const {
  if (columns_.size() != store.size())
    return false;
  const ChunkLookup lookup = [&store](int cx, int cz) { return store.find(cx, cz); };
  MeshCache fresh(atlas_);
  ColumnMesh expected;
  for (const auto& key : store.keys()) {
    const auto it = columns_.find(key);
    if (it == columns_.end())
      return false;
    const DecodedChunk* chunk = store.find(key.first, key.second);
    if (chunk == nullptr)
      return false;
    fresh.mesh(*chunk, lookup, &expected);
    if (expected.quads != it->second.quads)
      return false;
  }
  return true;
}

} // namespace mc::client
