// SPDX-License-Identifier: GPL-3.0-or-later

#include "chunk_mesh.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "world/registry.h"

namespace mc::client {
namespace {

// Vanilla's per-face brightness: a top face is lit fully, a bottom face is in
// shade, and the two axes differ so the corners of a cube read as a cube.
constexpr float kFaceShade[6] = {1.0f, 0.5f, 0.8f, 0.8f, 0.6f, 0.6f};

// Cell offsets and corner orders, one entry per face (+Y, -Y, -Z, +Z, -X, +X).
constexpr int kFaceOffset[6][3] = {{0, 1, 0}, {0, -1, 0}, {0, 0, -1},
                                   {0, 0, 1}, {-1, 0, 0}, {1, 0, 0}};
constexpr float kFaceCorners[6][4][3] = {
    {{0, 1, 0}, {1, 1, 0}, {1, 1, 1}, {0, 1, 1}},   // +Y
    {{0, 0, 0}, {0, 0, 1}, {1, 0, 1}, {1, 0, 0}},   // -Y
    {{1, 0, 0}, {0, 0, 0}, {0, 1, 0}, {1, 1, 0}},   // -Z
    {{0, 0, 1}, {1, 0, 1}, {1, 1, 1}, {0, 1, 1}},   // +Z
    {{0, 0, 1}, {0, 0, 0}, {0, 1, 0}, {0, 1, 1}},   // -X
    {{1, 0, 0}, {1, 0, 1}, {1, 1, 1}, {1, 1, 0}},   // +X
};
// Tile-space texture coordinates per corner, in the same order. This is
// vanilla's model-face mapping: u/v grow in the face's own plane, and v=0 is
// the image top (so a side face's top is at the block's top).
constexpr float kFaceUv[6][4][2] = {
    {{0, 1}, {1, 1}, {1, 0}, {0, 0}}, // +Y
    {{0, 0}, {0, 1}, {1, 1}, {1, 0}}, // -Y
    {{1, 1}, {0, 1}, {0, 0}, {1, 0}}, // -Z
    {{1, 1}, {0, 1}, {0, 0}, {1, 0}}, // +Z
    {{1, 1}, {0, 1}, {0, 0}, {1, 0}}, // -X
    {{1, 1}, {0, 1}, {0, 0}, {1, 0}}, // +X
};

// Per-face axis and the two tangent axes used by the smooth-lighting corner
// samples. Face order matches kFaceOffset above.
constexpr int kFaceAxis[6] = {1, 1, 2, 2, 0, 0};
constexpr int kFaceTangent0[6] = {0, 0, 0, 0, 2, 2};
constexpr int kFaceTangent1[6] = {2, 2, 1, 1, 1, 1};

// Standard vertex ambient-occlusion levels: 0, 1, 2 or 3 occluders.
constexpr float kAoShade[4] = {1.0f, 0.78f, 0.62f, 0.45f};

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

// One face's RGB multiplier: real biome colour for grass/foliage/water tiles,
// the tile's own static tint for everything else (and for a chunk without a
// named biome container, whose lookup falls back to the plains/default colour).
std::uint32_t biome_or_static_tint(const BlockAtlas& atlas, int tile,
                                   const std::string* biome, int wx, int wz) {
  if (tile < 0 || static_cast<std::size_t>(tile) >= atlas.tiles.size())
    return 0xFFFFFFu;
  const AtlasTile& info = atlas.tiles[static_cast<std::size_t>(tile)];
  if (info.biome_tint == BiomeTint::None)
    return info.tint;
  static const std::string kNoBiome;
  return atlas.tint_for(info, biome != nullptr ? *biome : kNoBiome, wx, wz);
}

bool translucent_name(std::string_view name) {
  return name == "water" || name == "ice" || name == "frosted_ice" || name == "glass" ||
         name == "glass_pane" || name == "tinted_glass" || name == "slime_block" ||
         name == "honey_block" || name == "nether_portal" ||
         ends_with(name, "_stained_glass") || ends_with(name, "_stained_glass_pane");
}

bool chest_name(std::string_view name) {
  return name == "chest" || name == "trapped_chest" || name == "ender_chest" ||
         ends_with(name, "_chest");
}

int chest_tile_for(const BlockAtlas& atlas, std::string_view name) {
  if (name == "ender_chest") {
    const int obsidian = atlas.index_of("block/obsidian");
    if (obsidian >= 0)
      return obsidian;
  }
  constexpr std::string_view kSuffix = "_chest";
  if (ends_with(name, kSuffix) && name.size() > kSuffix.size()) {
    const std::string_view wood = name.substr(0, name.size() - kSuffix.size());
    const int planks = atlas.index_of("block/" + std::string(wood) + "_planks");
    if (planks >= 0)
      return planks;
  }
  const int planks = atlas.index_of("block/oak_planks");
  if (planks >= 0)
    return planks;
  return base_tile(atlas, name);
}

std::string property_value(std::string_view properties, std::string_view key) {
  std::size_t start = 0;
  while (start <= properties.size()) {
    const std::size_t comma = properties.find(',', start);
    const std::size_t end = comma == std::string_view::npos ? properties.size() : comma;
    const std::string_view entry = properties.substr(start, end - start);
    const std::size_t eq = entry.find('=');
    if (eq != std::string_view::npos && entry.substr(0, eq) == key)
      return std::string(entry.substr(eq + 1));
    if (comma == std::string_view::npos)
      break;
    start = comma + 1;
  }
  return {};
}

int fluid_level_of(std::string_view properties) {
  const std::string value = property_value(properties, "level");
  if (value.empty())
    return 0;
  int level = 0;
  for (const char c : value) {
    if (c < '0' || c > '9')
      return 0;
    level = level * 10 + (c - '0');
    if (level > 15)
      return 15;
  }
  return std::clamp(level, 0, 15);
}

// Vanilla's fluid surface height for a flowing level: a source block fills
// 8/9 of a cell, lower levels taper to 1/9.
float fluid_height(int level) {
  const float value = (8.0f - static_cast<float>(std::clamp(level, 0, 15))) / 9.0f;
  return std::max(1.0f / 9.0f, value);
}

bool model_is_full_cube(const ResolvedBlockModel& model) {
  bool have[6] = {};
  for (const ModelFace& face : model.faces) {
    if (face.face < 0 || face.face > 5 || face.force_translucent)
      continue;
    const int axis = kFaceAxis[face.face];
    const float target = kFaceOffset[face.face][axis] > 0 ? 1.0f : 0.0f;
    bool plane = true;
    for (int c = 0; c < 4; ++c)
      if (std::fabs(face.corner[c][axis] - target) > 1e-3f)
        plane = false;
    if (!plane)
      continue;
    const int t0 = kFaceTangent0[face.face];
    const int t1 = kFaceTangent1[face.face];
    float min0 = face.corner[0][t0], max0 = face.corner[0][t0];
    float min1 = face.corner[0][t1], max1 = face.corner[0][t1];
    for (int c = 1; c < 4; ++c) {
      min0 = std::min(min0, face.corner[c][t0]);
      max0 = std::max(max0, face.corner[c][t0]);
      min1 = std::min(min1, face.corner[c][t1]);
      max1 = std::max(max1, face.corner[c][t1]);
    }
    if (min0 <= 0.001f && max0 >= 0.999f && min1 <= 0.001f && max1 >= 0.999f)
      have[face.face] = true;
  }
  for (bool covered : have)
    if (!covered)
      return false;
  return true;
}

std::uint8_t shade_byte(float value) {
  return static_cast<std::uint8_t>(
      std::lround(std::clamp(value * 255.0f, 0.0f, 255.0f)));
}

} // namespace

bool block_is_transparent(const std::string& block_name) {
  const std::string_view name = short_name(block_name);
  if (name == "air" || name == "cave_air" || name == "void_air")
    return true;
  // Tinted glass is opaque to the eye even though it does not occlude light.
  if (name == "tinted_glass")
    return false;
  // Vanilla's own generated predicates: a block that does not block motion or
  // cannot occlude is not a full opaque cube, so it must not hide the face of
  // the solid block behind it. This covers every leaf, glass, ice, plant,
  // flower, crop, sapling, torch, door and trapdoor in the 26.3 registry.
  const std::string full = "minecraft:" + std::string(name);
  if (!mc::world::block_blocks_motion(full) || mc::world::block_no_occlusion(full))
    return true;
  // Fallback for names a synthetic test cache may invent outside the registry.
  static constexpr std::string_view kTransparent[] = {
      "water",        "lava",          "short_grass",  "tall_grass",    "fern",
      "large_fern",   "dead_bush",     "dandelion",    "poppy",         "blue_orchid",
      "allium",       "azure_bluet",   "oxeye_daisy",  "cornflower",    "lily_of_the_valley",
      "torchflower",  "wither_rose",   "glass",        "glass_pane",    "ice",
      "snow",         "sugar_cane",    "kelp",         "seagrass",      "vine",
      "cobweb",       "torch",         "wall_torch",   "lantern",       "rail",
      "ladder",       "fire",          "soul_fire",    "iron_bars",     "chest",
  };
  for (const std::string_view candidate : kTransparent)
    if (name == candidate)
      return true;
  return ends_with(name, "_leaves") || ends_with(name, "_sapling") ||
         ends_with(name, "_stained_glass") || ends_with(name, "_stained_glass_pane");
}

static bool skip_block(const std::string& name, bool terrain) {
  (void)terrain;
  const auto key = short_name(name);
  // Full-cube see-through blocks are drawn in every world, not only the local
  // singleplayer terrain; their alpha/tint comes from the atlas tile.
  if (key == "water" || key == "lava" || key == "ice" || key == "glass" ||
      key == "snow" || key.ends_with("_leaves") || key.ends_with("_stained_glass"))
    return false;
  return block_is_transparent(name);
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

void MeshCache::fill_info(int id, NamedTiles* entry) {
  const auto state = mc::world::block_state_by_id(id);
  entry->name = state ? state->name : std::string("minecraft:air");
  entry->properties = state ? state->properties : std::string();
  const std::string_view key = short_name(entry->name);
  entry->transparent = block_is_transparent(entry->name);
  entry->is_water = key == "water";
  entry->is_lava = key == "lava";
  entry->is_fluid = entry->is_water || entry->is_lava;
  entry->is_chest = chest_name(key);
  if (entry->is_fluid)
    entry->fluid_level = fluid_level_of(entry->properties);

  // The library's resolve() fills its cache, so the mesher's const pointer is
  // cast back to the non-const library it was handed by the client.
  BlockModelLibrary* library = const_cast<BlockModelLibrary*>(models_);
  const bool models_available = library != nullptr && library->available();
  if (models_available) {
    ResolvedBlockModel resolved;
    if (library->resolve(entry->name, entry->properties, &resolved) &&
        resolved.resolved && !resolved.faces.empty()) {
      entry->use_model = true;
      entry->model = std::move(resolved);
      entry->ambient_occlusion = entry->model.ambient_occlusion;
      bool translucent = translucent_name(key);
      bool missing_texture = false;
      entry->model_tiles.reserve(entry->model.faces.size());
      for (const ModelFace& face : entry->model.faces) {
        if (face.force_translucent)
          translucent = true;
        const int tile = atlas_.index_of(face.texture);
        entry->model_tiles.push_back(tile);
        if (tile < 0)
          missing_texture = true;
      }
      if (missing_texture)
        ++missing_[std::string(key)];
      entry->full_opaque = !entry->transparent && !translucent &&
                           model_is_full_cube(entry->model);
      entry->layer = translucent ? RenderLayer::Translucent : RenderLayer::Cutout;
      entry->skip = false;
      return;
    }

    // Real 26.3 fluids and chests are dynamic block-entity/fluid renderers
    // with no JSON elements; draw their procedural fallback instead of treating
    // them as missing cubes.
    if (entry->is_fluid) {
      entry->skip = false;
      entry->full_opaque = false;
      entry->layer = entry->is_water ? RenderLayer::Translucent : RenderLayer::Opaque;
      if (entry->is_water) {
        entry->fluid_still_tile = atlas_.index_of("block/water_still");
        entry->fluid_flow_tile = atlas_.index_of("block/water_flow");
      } else {
        entry->fluid_still_tile = atlas_.index_of("block/lava_still");
        entry->fluid_flow_tile = atlas_.index_of("block/lava_flow");
      }
      return;
    }
    if (entry->is_chest) {
      entry->skip = false;
      entry->full_opaque = false;
      entry->layer = RenderLayer::Opaque;
      entry->chest_tile = chest_tile_for(atlas_, key);
      if (entry->chest_tile < 0)
        ++missing_[std::string(key)];
      return;
    }
    // Bubble columns use the water model, which has no elements; draw them
    // through the translucent fluid fallback so underwater views keep water.
    if (key == "bubble_column") {
      entry->is_water = true;
      entry->is_fluid = true;
      entry->fluid_level = 0;
      entry->skip = false;
      entry->full_opaque = false;
      entry->layer = RenderLayer::Translucent;
      entry->fluid_still_tile = atlas_.index_of("block/water_still");
      entry->fluid_flow_tile = atlas_.index_of("block/water_flow");
      if (entry->fluid_still_tile < 0)
        ++missing_[std::string(key)];
      return;
    }
    // Moving pistons are rendered dynamically by vanilla; keep a piston cube
    // instead of leaving a hole while the piston moves.
    if (key == "moving_piston") {
      entry->skip = false;
      entry->full_opaque = false;
      entry->layer = RenderLayer::Opaque;
      entry->tiles = block_tiles("piston", atlas_);
      if (entry->tiles.side < 0 && entry->tiles.top < 0)
        ++missing_[std::string(key)];
      return;
    }
  }

  // Legacy cube path: synthetic caches (and any block whose model is absent).
  entry->skip = skip_block(entry->name, terrain_);
  if (!entry->skip)
    entry->tiles = block_tiles(entry->name, atlas_);
  if (!entry->skip && entry->tiles.side < 0 && entry->tiles.top < 0)
    ++missing_[std::string(key)];
  // A model-mode transparent block that still has no geometry is a visible
  // hole (end portal/gateway, etc.); report it instead of dropping it silently.
  // Air is expected to be skipped and is not a missing texture.
  if (models_available && entry->skip && entry->transparent &&
      key != "air" && key != "cave_air" && key != "void_air")
    ++missing_[std::string(key)];
  if (models_available) {
    entry->layer = translucent_name(key)
                       ? RenderLayer::Translucent
                       : (entry->transparent ? RenderLayer::Cutout : RenderLayer::Opaque);
    entry->full_opaque = !entry->skip && !entry->transparent && !entry->is_fluid &&
                         !entry->is_chest;
  } else {
    entry->layer = RenderLayer::Opaque;
    entry->full_opaque = false;
  }
}

const MeshCache::NamedTiles* MeshCache::info_for(int id) {
  if (id < 0) {
    if (!air_info_) {
      air_info_ = std::make_shared<NamedTiles>();
      fill_info(-1, air_info_.get());
    }
    return air_info_.get();
  }
  const auto found = state_cache_.find(static_cast<std::int32_t>(id));
  if (found != state_cache_.end())
    return found->second.get();
  auto fresh = std::make_shared<NamedTiles>();
  fill_info(id, fresh.get());
  const auto inserted = state_cache_.emplace(static_cast<std::int32_t>(id), std::move(fresh));
  return inserted.first->second.get();
}

void MeshCache::mesh(const DecodedChunk& chunk, const ChunkLookup& lookup, ColumnMesh* out) {
  out->quads.clear();
  out->sections = 0;
  out->solid_blocks = 0;
  out->untextured_faces = 0;
  const bool model_mode = models_ != nullptr && models_->available();

  // The cell's registry id, or -1 for an absent column/empty section (the same
  // "no block here" the legacy mesher used). Current-chunk reads bypass the
  // column lookup so neighbour samples stay cheap.
  const auto cell_id = [&](int x, int y, int z) -> int {
    if ((x >> 4) == chunk.x && (z >> 4) == chunk.z) {
      const int index = (y >> 4) - chunk.min_section_y;
      if (index < 0 || index >= static_cast<int>(chunk.sections.size()))
        return -1;
      const DecodedSection& section = chunk.sections[static_cast<std::size_t>(index)];
      if (section.cells.empty())
        return -1;
      const std::uint16_t slot = section.cells[static_cast<std::size_t>(
          ((y & 15) * 16 + (z & 15)) * 16 + (x & 15))];
      if (slot >= section.palette.size())
        return -1;
      return section.palette[slot];
    }
    const DecodedChunk* other = lookup(x >> 4, z >> 4);
    if (other == nullptr)
      return -1;
    const int index = (y >> 4) - other->min_section_y;
    if (index < 0 || index >= static_cast<int>(other->sections.size()))
      return -1;
    const DecodedSection& section = other->sections[static_cast<std::size_t>(index)];
    if (section.cells.empty())
      return -1;
    const std::uint16_t slot = section.cells[static_cast<std::size_t>(
        ((y & 15) * 16 + (z & 15)) * 16 + (x & 15))];
    if (slot >= section.palette.size())
      return -1;
    return section.palette[slot];
  };

  // Sky/block light matching DecodedChunk's own out-of-range defaults above and
  // below the column. Unloaded columns (and their absence in the old mesher)
  // default to open sky.
  const auto sample_sky_block = [&](int x, int y, int z, int* sky_out, int* block_out) {
    *sky_out = 15;
    *block_out = 0;
    if ((x >> 4) == chunk.x && (z >> 4) == chunk.z) {
      const int index = (y >> 4) - chunk.min_section_y;
      if (index >= 0 && index < static_cast<int>(chunk.sections.size())) {
        *sky_out = chunk.sky_light_at(x, y, z);
        *block_out = chunk.block_light_at(x, y, z);
      } else {
        *sky_out = index < 0 ? 0 : 15;
      }
      return;
    }
    const DecodedChunk* other = lookup(x >> 4, z >> 4);
    if (other == nullptr)
      return;
    const int index = (y >> 4) - other->min_section_y;
    if (index >= 0 && index < static_cast<int>(other->sections.size())) {
      *sky_out = other->sky_light_at(x, y, z);
      *block_out = other->block_light_at(x, y, z);
    } else {
      *sky_out = index < 0 ? 0 : 15;
    }
  };
  const auto light_at = [&](int x, int y, int z) -> int {
    int sky = 15, block = 0;
    sample_sky_block(x, y, z, &sky, &block);
    return std::max(sky, block);
  };
  const auto is_full_opaque = [&](int id) -> bool {
    return id >= 0 && info_for(id)->full_opaque;
  };

  for (const DecodedSection& section : chunk.sections) {
    if (section.cells.empty())
      continue;
    ++out->sections;
    if (section.palette.empty())
      continue;
    palette_.resize(section.palette.size());
    for (std::size_t p = 0; p < section.palette.size(); ++p)
      palette_[p] = info_for(section.palette[p]);
    const int base_y = section.y * 16;
    for (int cy = 0; cy < 16; ++cy) {
      for (int cz = 0; cz < 16; ++cz) {
        for (int cx = 0; cx < 16; ++cx) {
          const std::size_t cell = static_cast<std::size_t>((cy * 16 + cz) * 16 + cx);
          const std::uint16_t slot = section.cells[cell];
          if (slot >= palette_.size())
            continue;
          const NamedTiles& info = *palette_[slot];
          if (info.skip)
            continue;
          const int wx = chunk.x * 16 + cx, wy = base_y + cy, wz = chunk.z * 16 + cz;
          ++out->solid_blocks;
          // Resolve the biome name only for blocks/faces that actually carry
          // a biome tint, and only once per cell across all six faces.
          const std::string* cell_biome = nullptr;
          bool biome_loaded = false;
          const auto biome_for_cell = [&]() -> const std::string* {
            if (!biome_loaded) {
              cell_biome = chunk.biome_ptr_at(wx, wy, wz);
              biome_loaded = true;
            }
            return cell_biome;
          };

          // --- Model-driven faces: vanilla geometry, cullfaces, smooth light/AO.
          if (info.use_model) {
            const std::size_t face_count = info.model.faces.size();
            for (std::size_t fi = 0; fi < face_count; ++fi) {
              const ModelFace& face = info.model.faces[fi];
              const int f = face.face;
              if (face.cullface >= 0 && face.cullface < 6) {
                const int nx = wx + kFaceOffset[face.cullface][0];
                const int ny = wy + kFaceOffset[face.cullface][1];
                const int nz = wz + kFaceOffset[face.cullface][2];
                if (is_full_opaque(cell_id(nx, ny, nz)))
                  continue;
              }
              const int tile = fi < info.model_tiles.size() ? info.model_tiles[fi] : -1;
              if (tile < 0) {
                ++out->untextured_faces;
                continue;
              }
              MeshQuad quad;
              for (int corner = 0; corner < 4; ++corner) {
                quad.corner[corner][0] = static_cast<float>(wx) + face.corner[corner][0];
                quad.corner[corner][1] = static_cast<float>(wy) + face.corner[corner][1];
                quad.corner[corner][2] = static_cast<float>(wz) + face.corner[corner][2];
                quad.uv[corner][0] = face.uv[corner][0];
                quad.uv[corner][1] = face.uv[corner][1];
              }
              quad.tile = tile;
              if (face.tint_index >= 0) {
                quad.tint = biome_or_static_tint(atlas_, tile, biome_for_cell(), wx, wz);
              } else {
                quad.tint = 0xFFFFFFu;
              }
              quad.face = (f >= 0 && f < 6) ? f : 0;
              quad.section_y = section.y;
              quad.layer = info.layer;
              quad.double_sided =
                  !info.ambient_occlusion || info.layer == RenderLayer::Translucent;

              if (f >= 0 && f < 6) {
                const int front_x = wx + kFaceOffset[f][0];
                const int front_y = wy + kFaceOffset[f][1];
                const int front_z = wz + kFaceOffset[f][2];
                const int front_light = light_at(front_x, front_y, front_z);
                const float face_shade = face.shade_up ? 1.0f
                                                  : face.shade_down ? 0.5f
                                                                    : kFaceShade[f];
                if (!info.ambient_occlusion) {
                  // Cross plants, rails and other flat models: no AO and one
                  // flat light value from the cell in front of the face.
                  const float brightness =
                      0.15f + 0.85f * (static_cast<float>(front_light) / 15.0f);
                  const std::uint8_t shade = shade_byte(brightness * face_shade);
                  for (int corner = 0; corner < 4; ++corner)
                    quad.corner_shade[corner] = shade;
                  quad.shade = shade;
                  quad.light = front_light;
                } else {
                  const int axis0 = kFaceTangent0[f];
                  const int axis1 = kFaceTangent1[f];
                  int light_sum = 0;
                  int shade_sum = 0;
                  for (int corner = 0; corner < 4; ++corner) {
                    const float local[3] = {face.corner[corner][0], face.corner[corner][1],
                                            face.corner[corner][2]};
                    const int s0 = local[axis0] < 0.5f ? -1 : 1;
                    const int s1 = local[axis1] < 0.5f ? -1 : 1;
                    int side0[3] = {0, 0, 0};
                    int side1[3] = {0, 0, 0};
                    side0[axis0] = s0;
                    side1[axis1] = s1;
                    const int ax = front_x + side0[0];
                    const int ay = front_y + side0[1];
                    const int az = front_z + side0[2];
                    const int bx = front_x + side1[0];
                    const int by = front_y + side1[1];
                    const int bz = front_z + side1[2];
                    const int cx = ax + side1[0];
                    const int cyc = ay + side1[1];
                    const int czc = az + side1[2];
                    const int l0 = front_light;
                    const int l1 = light_at(ax, ay, az);
                    const int l2 = light_at(bx, by, bz);
                    const int l3 = light_at(cx, cyc, czc);
                    const float avg_light =
                        static_cast<float>(l0 + l1 + l2 + l3) * 0.25f;
                    const float brightness = 0.15f + 0.85f * (avg_light / 15.0f);
                    const bool o0 = is_full_opaque(cell_id(ax, ay, az));
                    const bool o1 = is_full_opaque(cell_id(bx, by, bz));
                    const bool o2 = is_full_opaque(cell_id(cx, cyc, czc));
                    const int level = (o0 && o1)
                                          ? 3
                                          : (o0 ? 1 : 0) + (o1 ? 1 : 0) + (o2 ? 1 : 0);
                    const float ao = kAoShade[std::clamp(level, 0, 3)];
                    const int shade =
                        static_cast<int>(shade_byte(brightness * face_shade * ao));
                    quad.corner_shade[corner] = static_cast<std::uint8_t>(
                        std::clamp(shade, 0, 255));
                    shade_sum += shade;
                    light_sum += (l0 + l1 + l2 + l3 + 2) / 4;
                  }
                  quad.shade = static_cast<std::uint8_t>(
                      std::clamp((shade_sum + 2) / 4, 0, 255));
                  quad.light = (light_sum + 2) / 4;
                }
              } else {
                quad.shade = shade_byte(0.15f + 0.85f * (15.0f / 15.0f));
              }
              out->quads.push_back(quad);
            }
            continue;
          }

          // --- Fluid fallback (26.3 water/lava have no model elements).
          if (model_mode && info.is_fluid) {
            const float height = fluid_height(info.fluid_level);
            const int selected_tile = info.fluid_level == 0 ? info.fluid_still_tile
                                                            : info.fluid_flow_tile;
            // The atlas only accepts 16-wide textures; 26.3's animated flow
            // strips are wider, so fall back to the still tile rather than
            // leaving every flowing cell untextured.
            const int tile = selected_tile >= 0 ? selected_tile : info.fluid_still_tile;
            for (int face = 0; face < 6; ++face) {
              const int nx = wx + kFaceOffset[face][0];
              const int ny = wy + kFaceOffset[face][1];
              const int nz = wz + kFaceOffset[face][2];
              const int nid = cell_id(nx, ny, nz);
              if (is_full_opaque(nid))
                continue;
              if (nid >= 0) {
                const NamedTiles* neighbour = info_for(nid);
                if (neighbour->is_fluid && neighbour->is_water == info.is_water) {
                  if (face < 2)
                    continue; // top/bottom hidden against the same fluid
                  const float other_height = fluid_height(neighbour->fluid_level);
                  if (other_height >= height - 0.001f)
                    continue; // side hidden while the neighbour is at least as tall
                }
              }
              if (tile < 0) {
                ++out->untextured_faces;
                continue;
              }
              MeshQuad quad;
              for (int corner = 0; corner < 4; ++corner) {
                float lx = kFaceCorners[face][corner][0];
                float ly = kFaceCorners[face][corner][1];
                const float lz = kFaceCorners[face][corner][2];
                if (face == 0)
                  ly = height;
                else if (face >= 2 && kFaceCorners[face][corner][1] > 0.5f)
                  ly = height;
                quad.corner[corner][0] = static_cast<float>(wx) + lx;
                quad.corner[corner][1] = static_cast<float>(wy) + ly;
                quad.corner[corner][2] = static_cast<float>(wz) + lz;
                quad.uv[corner][0] = kFaceUv[face][corner][0];
                quad.uv[corner][1] = kFaceUv[face][corner][1];
              }
              quad.tile = tile;
              quad.tint = biome_or_static_tint(atlas_, tile, biome_for_cell(), wx, wz);
              quad.face = face;
              quad.section_y = section.y;
              quad.layer = info.layer;
              // Fluids stay visible from below when the eye is underwater.
              quad.double_sided = true;
              const int light = light_at(nx, ny, nz);
              quad.light = light;
              const float brightness = 0.15f + 0.85f * (static_cast<float>(light) / 15.0f);
              quad.shade = static_cast<std::uint8_t>(
                  std::clamp(brightness * kFaceShade[face] * 255.0f, 0.0f, 255.0f));
              out->quads.push_back(quad);
            }
            continue;
          }

          // --- Chest fallback: vanilla's 14-px inset box (no JSON model).
          if (model_mode && info.is_chest) {
            if (info.chest_tile < 0) {
              out->untextured_faces += 6;
              continue;
            }
            constexpr float kInset = 1.0f / 16.0f;
            constexpr float kTop = 14.0f / 16.0f;
            for (int face = 0; face < 6; ++face) {
              const int nx = wx + kFaceOffset[face][0];
              const int ny = wy + kFaceOffset[face][1];
              const int nz = wz + kFaceOffset[face][2];
              // Only the bottom is flush with the cell boundary; the sides and
              // top are inset, so an adjacent opaque block does not hide them.
              if (face == 1 && is_full_opaque(cell_id(nx, ny, nz)))
                continue;
              MeshQuad quad;
              for (int corner = 0; corner < 4; ++corner) {
                const float lx = kFaceCorners[face][corner][0];
                const float ly = kFaceCorners[face][corner][1];
                const float lz = kFaceCorners[face][corner][2];
                quad.corner[corner][0] =
                    static_cast<float>(wx) + (lx > 0.5f ? 1.0f - kInset : kInset);
                quad.corner[corner][1] =
                    static_cast<float>(wy) + (ly > 0.5f ? kTop : 0.0f);
                quad.corner[corner][2] =
                    static_cast<float>(wz) + (lz > 0.5f ? 1.0f - kInset : kInset);
                quad.uv[corner][0] = kFaceUv[face][corner][0];
                quad.uv[corner][1] = kFaceUv[face][corner][1];
              }
              quad.tile = info.chest_tile;
              quad.tint = static_cast<std::size_t>(info.chest_tile) < atlas_.tiles.size()
                              ? atlas_.tiles[static_cast<std::size_t>(info.chest_tile)].tint
                              : 0xFFFFFFu;
              quad.face = face;
              quad.section_y = section.y;
              quad.layer = info.layer;
              const int light = light_at(nx, ny, nz);
              quad.light = light;
              const float brightness = 0.15f + 0.85f * (static_cast<float>(light) / 15.0f);
              quad.shade = static_cast<std::uint8_t>(
                  std::clamp(brightness * kFaceShade[face] * 255.0f, 0.0f, 255.0f));
              out->quads.push_back(quad);
            }
            continue;
          }

          // --- Legacy cube faces (synthetic fixtures and unresolved blocks).
          const BlockTiles& block = info.tiles;
          const std::string& block_name = info.name;
          const int block_id = section.palette[slot];
          for (int face = 0; face < 6; ++face) {
            const int nx = wx + kFaceOffset[face][0];
            const int ny = wy + kFaceOffset[face][1];
            const int nz = wz + kFaceOffset[face][2];
            const int neighbour = cell_id(nx, ny, nz);
            if (neighbour >= 0) {
              // Two cells of the same block (water levels, leaf states, glass)
              // share no visible face; culling it avoids internal overdraw.
              if (neighbour == block_id)
                continue;
              const NamedTiles* neighbour_info = info_for(neighbour);
              if (info.transparent && neighbour_info->name == block_name)
                continue;
              // Only a fully opaque neighbour hides this face.
              if (!neighbour_info->transparent)
                continue;
            }
            const int tile = face == 0 ? block.top : face == 1 ? block.bottom : block.side;
            if (tile < 0) {
              ++out->untextured_faces;
              continue;
            }
            int sky = 15, block_light = 0;
            if (neighbour >= 0)
              sample_sky_block(nx, ny, nz, &sky, &block_light);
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
            quad.tint = biome_or_static_tint(atlas_, tile, biome_for_cell(), wx, wz);
            quad.light = light;
            // Vanilla's lightmap curve, approximated by a straight ramp: the
            // darkest cave face keeps 15% of the texture, full sky is 100%.
            const float brightness = 0.15f + 0.85f * (static_cast<float>(light) / 15.0f);
            const float shade = brightness * kFaceShade[face];
            quad.shade = static_cast<std::uint8_t>(std::clamp(shade * 255.0f, 0.0f, 255.0f));
            quad.face = face;
            quad.section_y = section.y;
            quad.layer = model_mode ? info.layer : RenderLayer::Opaque;
            quad.double_sided = !model_mode || info.is_water ||
                                info.layer == RenderLayer::Translucent;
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
                      WorldMesh* out, const BlockModelLibrary* models) {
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
  MeshCache cache(atlas, false, models);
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
  MeshCache fresh(atlas_, terrain_, models_);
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
