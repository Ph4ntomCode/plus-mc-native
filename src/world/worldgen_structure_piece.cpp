// SPDX-License-Identifier: GPL-3.0-or-later
//
// `ShipwreckStructure.findGenerationPoint` and the `TemplateStructurePiece`
// writer over `worldgen_structure_piece_table.h`. See the header for the
// slice's boundary and docs/PHASE4.md for what is pinned against the 26.2
// server.
#include "world/worldgen_structure_piece.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>

#include "world/chunk.h"
#include "world/container.h"
#include "world/generated_chunk.h"
#include "world/worldgen_chunk.h"
#include "world/worldgen_loot.h"
#include "world/worldgen_random.h"
#include "world/worldgen_structure.h"

namespace mc::world {

namespace {

constexpr int32_t kInitialY = 90; // `ShipwreckStructure.generatePieces`' offset y

// `IglooPieces.OFFSETS` and `PIVOTS`, keyed by template name. The pivots also
// live in the generated table; these are the offsets the piece constructor
// applies before the template box is built.
struct IglooOffset {
  int32_t x;
  int32_t y;
  int32_t z;
};

IglooOffset igloo_offset(const WgPieceTemplate& templ) {
  if (std::strstr(templ.name, "/middle") != nullptr)
    return IglooOffset{2, -3, 4};
  if (std::strstr(templ.name, "/bottom") != nullptr)
    return IglooOffset{0, -3, -2};
  return IglooOffset{0, 0, 0};
}

constexpr int32_t kMinY = kWgMinY;
constexpr int32_t kHeight = kWgHeight;

// `SwampHutPiece`: `super(..., west, 64, north, 7, 7, 9, direction)`.
constexpr int32_t kSwampHutWidth = 7;
constexpr int32_t kSwampHutDepth = 9;
constexpr int32_t kSwampHutHeight = 7;
constexpr int32_t kSwampHutY = 64;

// `ShipwreckPieces.MARKERS_TO_LOOT`. The generated marker strings are the NBT
// `metadata` values; the chest is the block below the marker, exactly as
// `handleDataMarker` writes it.
const char* marker_loot_table(std::string_view template_name, std::string_view marker) {
  if (std::strncmp(template_name.data(), "minecraft:shipwreck/", 20) == 0) {
    if (marker == "map_chest")
      return "minecraft:chests/shipwreck_map";
    if (marker == "treasure_chest")
      return "minecraft:chests/shipwreck_treasure";
    if (marker == "supply_chest")
      return "minecraft:chests/shipwreck_supply";
    return nullptr;
  }
  // `IglooPieces.IglooPiece.handleDataMarker`: the bottom template's marker is
  // named `chest` and the chest cell itself is already part of the template.
  if (std::strncmp(template_name.data(), "minecraft:igloo/", 16) == 0 && marker == "chest")
    return "minecraft:chests/igloo_chest";
  return nullptr;
}

// Java's `long` arithmetic wraps; the products below are formed in `uint64_t`
// and narrowed once, like worldgen_structure.cpp's helpers.
int64_t wrap_mul(int64_t a, int64_t b) {
  return static_cast<int64_t>(static_cast<uint64_t>(a) * static_cast<uint64_t>(b));
}

// `WorldgenRandom.setLargeFeatureSeed(seed, chunkX, chunkZ)`.
void seed_large_feature(WgLegacyRandom& random, int64_t seed, int32_t x, int32_t z) {
  random.set_seed(seed);
  const int64_t first = random.next_long();
  const int64_t second = random.next_long();
  random.set_seed(wrap_mul(x, first) ^ wrap_mul(z, second) ^ seed);
}

int32_t floor_div16(int32_t value) {
  return value >= 0 ? value / 16 : -((15 - value) / 16);
}

struct XZ {
  int32_t x;
  int32_t z;
};

// `StructureTemplate.transform(pos, Mirror.NONE, rotation, pivot)` for the
// shipwreck pivot: the quarter turns are the decompiled formulas, not a
// re-derived rotation about the origin.
XZ rotate_pivot(int32_t x, int32_t z, uint32_t rotation, int32_t pivot_x, int32_t pivot_z) {
  switch (rotation & 3u) {
  case 1: // CLOCKWISE_90
    return XZ{pivot_x + pivot_z - z, pivot_z - pivot_x + x};
  case 2: // CLOCKWISE_180
    return XZ{pivot_x + pivot_x - x, pivot_z + pivot_z - z};
  case 3: // COUNTERCLOCKWISE_90
    return XZ{pivot_x - pivot_z + z, pivot_x + pivot_z - x};
  default:
    return XZ{x, z};
  }
}

const char* rotate_direction(const char* direction, uint32_t rotation) {
  const bool north = std::strcmp(direction, "north") == 0;
  const bool east = std::strcmp(direction, "east") == 0;
  const bool south = std::strcmp(direction, "south") == 0;
  const bool west = std::strcmp(direction, "west") == 0;
  if (!north && !east && !south && !west)
    return direction; // up/down are rotation-invariant
  switch (rotation & 3u) {
  case 1: // clockwise: north -> east, east -> south, ...
    if (north)
      return "east";
    if (east)
      return "south";
    if (south)
      return "west";
    return "north";
  case 2:
    if (north)
      return "south";
    if (east)
      return "west";
    if (south)
      return "north";
    return "east";
  case 3: // counterclockwise
    if (north)
      return "west";
    if (east)
      return "north";
    if (south)
      return "east";
    return "south";
  default:
    return direction;
  }
}

bool is_horizontal_connection(const std::string& key) {
  return key == "north" || key == "east" || key == "south" || key == "west";
}

std::map<std::string, std::string> parse_properties(std::string_view properties) {
  std::map<std::string, std::string> out;
  size_t start = 0;
  while (start < properties.size()) {
    const size_t comma = properties.find(',', start);
    const std::string_view entry = properties.substr(
        start, comma == std::string_view::npos ? std::string_view::npos : comma - start);
    const size_t equals = entry.find('=');
    if (equals != std::string_view::npos)
      out.emplace(std::string(entry.substr(0, equals)), std::string(entry.substr(equals + 1)));
    if (comma == std::string_view::npos)
      break;
    start = comma + 1;
  }
  return out;
}

std::string join_properties(const std::map<std::string, std::string>& properties) {
  std::string out;
  for (const auto& [key, value] : properties) {
    if (!out.empty())
      out.push_back(',');
    out += key;
    out.push_back('=');
    out += value;
  }
  return out;
}

bool has_property(const std::string& properties, std::string_view key) {
  if (properties.empty())
    return false;
  size_t start = 0;
  while (start <= properties.size()) {
    const size_t comma = properties.find(',', start);
    const std::string_view entry =
        std::string_view(properties)
            .substr(start, comma == std::string::npos ? std::string::npos : comma - start);
    if (entry.size() > key.size() && entry.compare(0, key.size(), key) == 0 &&
        entry[key.size()] == '=')
      return true;
    if (comma == std::string::npos)
      break;
    start = comma + 1;
  }
  return false;
}

std::string set_property(const std::string& properties, std::string_view key,
                         std::string_view value) {
  std::map<std::string, std::string> parsed = parse_properties(properties);
  parsed[std::string(key)] = std::string(value);
  return join_properties(parsed);
}

bool box_hits_chunk(const WgShipwreckStart& start, int32_t chunk_x, int32_t chunk_z) {
  const int32_t min_x = chunk_x * 16;
  const int32_t min_z = chunk_z * 16;
  return start.max_x >= min_x && start.min_x < min_x + 16 && start.max_z >= min_z &&
         start.min_z < min_z + 16 && start.max_y >= kMinY && start.min_y < kMinY + kHeight;
}

bool is_beached(const WgShipwreckStart& start) {
  return std::strcmp(start.structure->name, "minecraft:shipwreck_beached") == 0;
}

const char* mirror_direction(const std::string& direction) {
  // `Mirror.LEFT_RIGHT` reflects the Z axis: north <-> south; east and west are
  // unchanged.
  if (direction == "north")
    return "south";
  if (direction == "south")
    return "north";
  return direction.c_str();
}

// `BlockState.mirror(Mirror.LEFT_RIGHT)` for the states these pieces carry.
// Facing and a cross-shape's four connections reflect across Z; a stair whose
// facing is on the Z axis also swaps its left/right shape (`StairBlock.mirror`).
// `axis` is invariant under a reflection.
std::string mirror_left_right(std::string_view properties) {
  if (properties.empty())
    return std::string(properties);
  const std::map<std::string, std::string> parsed = parse_properties(properties);
  const auto facing = parsed.find("facing");
  const bool stair_on_z =
      facing != parsed.end() && (facing->second == "north" || facing->second == "south");

  std::map<std::string, std::string> out;
  for (const auto& [key, value] : parsed) {
    if (key == "facing")
      out[key] = mirror_direction(value);
    else if (key == "north")
      out["south"] = value;
    else if (key == "south")
      out["north"] = value;
    else
      out[key] = value;
  }
  if (stair_on_z) {
    const auto shape = out.find("shape");
    if (shape != out.end()) {
      if (shape->second == "inner_left")
        shape->second = "inner_right";
      else if (shape->second == "inner_right")
        shape->second = "inner_left";
      else if (shape->second == "outer_left")
        shape->second = "outer_right";
      else if (shape->second == "outer_right")
        shape->second = "outer_left";
    }
  }
  return join_properties(out);
}

// `StructurePiece.setOrientation`: SOUTH and WEST get `Mirror.LEFT_RIGHT`;
// WEST and EAST get `Rotation.CLOCKWISE_90`; NORTH gets neither.
uint32_t orientation_rotation(uint8_t direction) {
  return direction == 1 || direction == 3 ? 1u : 0u;
}

bool orientation_mirrors(uint8_t direction) {
  return direction == 2 || direction == 3;
}

// `StructurePiece.getWorldX`/`getWorldZ` for a `ScatteredFeaturePiece` with
// the swamp hut's 7 x 9 footprint (the box is 9 x 7 for east/west).
struct SwampHutWorldXZ {
  int32_t x;
  int32_t z;
};

SwampHutWorldXZ swamp_hut_world_xz(const WgSwampHutStart& start, int32_t local_x, int32_t local_z) {
  switch (start.direction) {
  case 0: // north
    return SwampHutWorldXZ{start.min_x + local_x, start.max_z - local_z};
  case 1: // east
    return SwampHutWorldXZ{start.min_x + local_z, start.min_z + local_x};
  case 2: // south
    return SwampHutWorldXZ{start.min_x + local_x, start.min_z + local_z};
  default: // west
    return SwampHutWorldXZ{start.max_x - local_z, start.min_z + local_x};
  }
}

constexpr const char* kSwampHutFenceProperties =
    "east=false,north=false,south=false,waterlogged=false,west=false";

std::string stair_properties(const char* facing, const char* shape) {
  return std::string("facing=") + facing + ",half=bottom,shape=" + shape + ",waterlogged=false";
}

bool is_replaceable_by_structures(const BlockStateKey& state) {
  // `StructurePiece.isReplaceableByStructures`: air, liquid, glow lichen, and
  // the two seagrasses. The two extra air blocks are `isAir()` too.
  return state.name == "minecraft:air" || state.name == "minecraft:cave_air" ||
         state.name == "minecraft:void_air" || state.name == "minecraft:water" ||
         state.name == "minecraft:lava" || state.name == "minecraft:glow_lichen" ||
         state.name == "minecraft:seagrass" || state.name == "minecraft:tall_seagrass";
}

// `SwampHutPiece.postProcess`'s block writes. The writer owns the orientation
// transform (world coordinates) and the mirror-then-rotation transform (block
// states), because those are the two halves that are easy to get backwards.
class SwampHutWriter {
public:
  SwampHutWriter(Chunk& chunk_in, const WgSwampHutStart& start_in)
      : chunk(chunk_in), start(start_in) {}

  uint32_t run() {
    generate_box(1, 1, 1, 5, 1, 7, kPlanks, kPlanks);
    generate_box(1, 4, 2, 5, 4, 7, kPlanks, kPlanks);
    generate_box(2, 1, 0, 4, 1, 0, kPlanks, kPlanks);
    generate_box(2, 2, 2, 3, 3, 2, kPlanks, kPlanks);
    generate_box(1, 2, 3, 1, 3, 6, kPlanks, kPlanks);
    generate_box(5, 2, 3, 5, 3, 6, kPlanks, kPlanks);
    generate_box(2, 2, 7, 4, 3, 7, kPlanks, kPlanks);
    generate_box(1, 0, 2, 1, 3, 2, kLog, kLog);
    generate_box(5, 0, 2, 5, 3, 2, kLog, kLog);
    generate_box(1, 0, 7, 1, 3, 7, kLog, kLog);
    generate_box(5, 0, 7, 5, 3, 7, kLog, kLog);

    place(kFence, 2, 3, 2);
    place(kFence, 3, 3, 7);
    place(kAir, 1, 3, 4);
    place(kAir, 5, 3, 4);
    place(kAir, 5, 3, 5);
    place(kPottedRedMushroom, 1, 3, 5);
    place(kCraftingTable, 3, 2, 6);
    place(kCauldron, 4, 2, 6);
    place(kFence, 1, 2, 1);
    place(kFence, 5, 2, 1);

    const BlockStateKey north_stairs{"minecraft:spruce_stairs",
                                     stair_properties("north", "straight")};
    const BlockStateKey east_stairs{"minecraft:spruce_stairs",
                                    stair_properties("east", "straight")};
    const BlockStateKey west_stairs{"minecraft:spruce_stairs",
                                    stair_properties("west", "straight")};
    const BlockStateKey south_stairs{"minecraft:spruce_stairs",
                                     stair_properties("south", "straight")};
    generate_box(0, 4, 1, 6, 4, 1, north_stairs, north_stairs);
    generate_box(0, 4, 2, 0, 4, 7, east_stairs, east_stairs);
    generate_box(6, 4, 2, 6, 4, 7, west_stairs, west_stairs);
    generate_box(0, 4, 8, 6, 4, 8, south_stairs, south_stairs);
    place(BlockStateKey{"minecraft:spruce_stairs", stair_properties("north", "outer_right")}, 0, 4,
          1);
    place(BlockStateKey{"minecraft:spruce_stairs", stair_properties("north", "outer_left")}, 6, 4,
          1);
    place(BlockStateKey{"minecraft:spruce_stairs", stair_properties("south", "outer_left")}, 0, 4,
          8);
    place(BlockStateKey{"minecraft:spruce_stairs", stair_properties("south", "outer_right")}, 6, 4,
          8);

    for (int32_t z = 2; z <= 7; z += 5)
      for (int32_t x = 1; x <= 5; x += 4)
        fill_column_down(kLog, x, -1, z);

    // The caller's count is "cells whose state changed", not "writes": a
    // corner is written by the stair run and again by its outer-shape override,
    // and a column can be filled after a floor block was placed. Compare each
    // touched cell's final state with what it held before the piece ran.
    uint32_t changed = 0;
    const int32_t base_x = chunk.x * 16;
    const int32_t base_z = chunk.z * 16;
    for (const auto& [position, before] : original) {
      const auto [world_x, world_y, world_z] = position;
      if (!(chunk.block_state_at(world_x - base_x, world_y, world_z - base_z) == before))
        ++changed;
    }
    return changed;
  }

private:
  inline static const BlockStateKey kAir{"minecraft:air", ""};
  inline static const BlockStateKey kPlanks{"minecraft:spruce_planks", ""};
  inline static const BlockStateKey kLog{"minecraft:oak_log", "axis=y"};
  inline static const BlockStateKey kFence{"minecraft:oak_fence", kSwampHutFenceProperties};
  inline static const BlockStateKey kPottedRedMushroom{"minecraft:potted_red_mushroom", ""};
  inline static const BlockStateKey kCraftingTable{"minecraft:crafting_table", ""};
  inline static const BlockStateKey kCauldron{"minecraft:cauldron", ""};

  BlockStateKey transform(const BlockStateKey& state) const {
    std::string properties = state.properties;
    if (orientation_mirrors(start.direction))
      properties = mirror_left_right(properties);
    properties = wg_piece_rotate_properties(properties, orientation_rotation(start.direction));
    return BlockStateKey{state.name, std::move(properties)};
  }

  bool inside_chunk(int32_t world_x, int32_t world_z) const {
    const int32_t base_x = chunk.x * 16;
    const int32_t base_z = chunk.z * 16;
    return world_x >= base_x && world_x < base_x + 16 && world_z >= base_z && world_z < base_z + 16;
  }

  void place(const BlockStateKey& state, int32_t local_x, int32_t local_y, int32_t local_z) {
    const SwampHutWorldXZ world = swamp_hut_world_xz(start, local_x, local_z);
    const int32_t world_y = start.ground_y + local_y;
    if (!inside_chunk(world.x, world.z) || world_y < kMinY || world_y >= kMinY + kHeight)
      return;
    const int32_t chunk_local_x = world.x - chunk.x * 16;
    const int32_t chunk_local_z = world.z - chunk.z * 16;
    const BlockStateKey transformed = transform(state);
    const BlockStateKey before = chunk.block_state_at(chunk_local_x, world_y, chunk_local_z);
    if (before == transformed)
      return;
    if (chunk.set_block_state(chunk_local_x, world_y, chunk_local_z, transformed))
      original.try_emplace({world.x, world_y, world.z}, before);
  }

  void generate_box(int32_t x0, int32_t y0, int32_t z0, int32_t x1, int32_t y1, int32_t z1,
                    const BlockStateKey& edge, const BlockStateKey& fill) {
    for (int32_t y = y0; y <= y1; ++y)
      for (int32_t x = x0; x <= x1; ++x)
        for (int32_t z = z0; z <= z1; ++z) {
          const bool is_edge = y == y0 || y == y1 || x == x0 || x == x1 || z == z0 || z == z1;
          place(is_edge ? edge : fill, x, y, z);
        }
  }

  void fill_column_down(const BlockStateKey& state, int32_t local_x, int32_t local_y,
                        int32_t local_z) {
    const SwampHutWorldXZ world = swamp_hut_world_xz(start, local_x, local_z);
    if (!inside_chunk(world.x, world.z))
      return;
    const int32_t base_x = chunk.x * 16;
    const int32_t base_z = chunk.z * 16;
    int32_t world_y = start.ground_y + local_y;
    BlockStateKey transformed = transform(state);
    while (world_y > kMinY + 1 && is_replaceable_by_structures(chunk.block_state_at(
                                      world.x - base_x, world_y, world.z - base_z))) {
      const BlockStateKey before =
          chunk.block_state_at(world.x - base_x, world_y, world.z - base_z);
      if (!(before == transformed) &&
          chunk.set_block_state(world.x - base_x, world_y, world.z - base_z, transformed))
        original.try_emplace({world.x, world_y, world.z}, before);
      --world_y;
    }
  }

  Chunk& chunk;
  const WgSwampHutStart& start;
  std::map<std::tuple<int32_t, int32_t, int32_t>, BlockStateKey> original;
};

// The two height adjustments `ShipwreckPiece.postProcess` makes. The ocean arm
// is the mean of the unrotated footprint's `OCEAN_FLOOR_WG` heights (no random);
// the beached arm is the footprint's lowest `WORLD_SURFACE_WG` height minus half
// the template height and a 0..2 draw. Vanilla's draw comes from the decorating
// chunk's random; this port derives it from the start's own position so the
// piece lands at the same height from every target chunk (the header's
// ordering note).
int32_t adjusted_y(const WgShipwreckStart& start, WgStructureHeights& heights) {
  const WgPieceTemplate& templ = *start.templ;
  if (is_beached(start)) {
    int32_t lowest = kMinY + kHeight;
    for (int32_t x = 0; x < templ.size_x; ++x)
      for (int32_t z = 0; z < templ.size_z; ++z)
        lowest = std::min(
            lowest, heights.height(start.x + x, start.z + z, WgStructureHeightmap::kWorldSurface));
    WgLegacyRandom random(wg_mth_get_seed(start.x, start.y, start.z));
    return lowest - templ.size_y / 2 - random.next_int(3);
  }
  if (templ.size_x <= 0 || templ.size_z <= 0)
    return heights.height(start.x, start.z, WgStructureHeightmap::kOceanFloor);
  int64_t sum = 0;
  for (int32_t x = 0; x < templ.size_x; ++x)
    for (int32_t z = 0; z < templ.size_z; ++z)
      sum += heights.height(start.x + x, start.z + z, WgStructureHeightmap::kOceanFloor);
  return static_cast<int32_t>(sum / (static_cast<int64_t>(templ.size_x) * templ.size_z));
}

bool is_air_state(const BlockStateKey& state) {
  return state.name == "minecraft:air" || state.name == "minecraft:cave_air" ||
         state.name == "minecraft:void_air";
}

bool is_liquid_state(const BlockStateKey& state) {
  return state.name == "minecraft:water" || state.name == "minecraft:lava";
}

// `BlockState.isSolidRender` without block models: the blocks a buried chest
// can be packed against are the full-cube terrain blocks, and `block_blocks_motion`
// is the predicate the heightmaps already use for that set.
bool is_solid_render(const Chunk& chunk, int32_t local_x, int32_t y, int32_t local_z) {
  return block_blocks_motion(chunk.block_state_at(local_x, y, local_z).name);
}

void add_chest_loot(Chunk& chunk, int32_t world_x, int32_t world_y, int32_t world_z,
                    const char* table, int64_t world_seed) {
  for (const nbt::Value& be : chunk.block_entities)
    if (block_entity_matches(be, world_x, world_y, world_z))
      return;
  const int64_t seed = wg_structure_loot_seed(world_seed, world_x, world_y, world_z, table);
  chunk.block_entities.push_back(make_container_block_entity("minecraft:chest",
                                                             BlockPosKey{world_x, world_y, world_z},
                                                             wg_structure_loot_items(table, seed)));
}

// `StructurePiece.reorient`: the chest faces away from its only solid
// horizontal neighbour; when every horizontal cell is solid the fallback
// probes north, south, east and west in turn.
const char* reoriented_chest_facing(Chunk& chunk, int32_t local_x, int32_t y, int32_t local_z) {
  constexpr const char* kDirections[4] = {"north", "east", "south", "west"};
  constexpr int32_t kDx[4] = {0, 1, 0, -1};
  constexpr int32_t kDz[4] = {-1, 0, 1, 0};
  const char* solid = nullptr;
  for (int32_t i = 0; i < 4; ++i) {
    const int32_t x = local_x + kDx[i];
    const int32_t z = local_z + kDz[i];
    if (x < 0 || x >= 16 || z < 0 || z >= 16)
      continue;
    const std::string& name = chunk.block_state_at(x, y, z).name;
    if (name == "minecraft:chest")
      return "north";
    if (!is_solid_render(chunk, x, y, z))
      continue;
    if (solid == nullptr) {
      solid = kDirections[i];
      continue;
    }
    solid = nullptr;
    break;
  }
  if (solid != nullptr) {
    if (std::strcmp(solid, "north") == 0)
      return "south";
    if (std::strcmp(solid, "east") == 0)
      return "west";
    if (std::strcmp(solid, "south") == 0)
      return "north";
    return "east";
  }
  // The default chest faces north. Each probe flips or turns once.
  auto solid_at = [&](const char* facing) {
    int32_t dx = 0;
    int32_t dz = 0;
    if (std::strcmp(facing, "north") == 0)
      dz = -1;
    else if (std::strcmp(facing, "south") == 0)
      dz = 1;
    else if (std::strcmp(facing, "east") == 0)
      dx = 1;
    else
      dx = -1;
    const int32_t x = local_x + dx;
    const int32_t z = local_z + dz;
    return x >= 0 && x < 16 && z >= 0 && z < 16 && is_solid_render(chunk, x, y, z);
  };
  const char* facing = "north";
  if (solid_at(facing))
    facing = "south";
  if (solid_at(facing))
    facing = "west";
  if (solid_at(facing))
    facing = "east";
  return facing;
}

// `StructureTemplate.placeInWorld` for one template, clipped to `chunk`. The
// palette choice is vanilla's own position-seeded draw
// (`StructurePlaceSettings.getRandomPalette` -> `RandomSource.create(
// Mth.getSeed(position))`). `ignore_air` selects `STRUCTURE_AND_AIR`
// (shipwrecks) versus `STRUCTURE_BLOCK` (igloos); `apply_waterlogging` selects
// the default `APPLY_WATERLOGGING` versus `IGNORE_WATERLOGGING`.
uint32_t place_template(Chunk& chunk, const WgPieceTemplate& templ, uint32_t rotation, int32_t x,
                        int32_t y, int32_t z, int64_t world_seed, bool ignore_air,
                        bool apply_waterlogging) {
  if (templ.palette_count == 0)
    return 0;
  WgLegacyRandom palette_random(wg_mth_get_seed(x, y, z));
  const uint32_t palette_index =
      static_cast<uint32_t>(palette_random.next_int(static_cast<int32_t>(templ.palette_count)));
  const WgPiecePalette& palette = kWgPiecePalettes[templ.palette_offset + palette_index];

  const int32_t base_x = chunk.x * 16;
  const int32_t base_z = chunk.z * 16;
  uint32_t placed = 0;
  // `handleDataMarker` runs after the template's blocks are placed, so a
  // marker that happens to precede its chest in the NBT still finds the block.
  std::vector<std::tuple<int32_t, int32_t, int32_t, const char*>> chest_markers;
  std::vector<std::tuple<int32_t, int32_t, int32_t>> air_markers;
  for (uint32_t i = 0; i < templ.block_count; ++i) {
    const WgPieceBlock& block = kWgPieceBlocks[templ.block_offset + i];
    const WgState& state =
        kWgPieceStates[kWgPiecePaletteStates[palette.state_offset + block.state]];
    const XZ offset = rotate_pivot(block.x, block.z, rotation, templ.pivot_x, templ.pivot_z);
    const int32_t world_x = x + offset.x;
    const int32_t world_y = y + block.y;
    const int32_t world_z = z + offset.z;
    if (world_x < base_x || world_x >= base_x + 16 || world_z < base_z || world_z >= base_z + 16 ||
        world_y < kMinY || world_y >= kMinY + kHeight)
      continue;
    const int32_t local_x = world_x - base_x;
    const int32_t local_z = world_z - base_z;
    if (block.marker != 0) {
      // `TemplateStructurePiece.handleDataMarker`: the marker block itself is
      // dropped by the associated processor, and its metadata names the loot
      // table the chest one cell below carries. Only the chunk that owns the
      // chest writes the block entity; a crossing hull's other chunks see
      // nothing.
      const char* table = marker_loot_table(templ.name, kWgPieceMarkers[block.marker - 1]);
      const int32_t chest_y = world_y - 1;
      if (table != nullptr && chest_y >= kMinY)
        chest_markers.emplace_back(world_x, chest_y, world_z, table);
      // `IglooPiece.handleDataMarker` clears the marker cell itself; a
      // shipwreck's marker is already air through `STRUCTURE_AND_AIR`.
      if (!ignore_air)
        air_markers.emplace_back(world_x, world_y, world_z);
      continue;
    }
    if (std::strcmp(state.name, "minecraft:structure_block") == 0)
      continue;
    if (ignore_air && is_air_state(BlockStateKey{state.name, ""}))
      continue;
    std::string properties = wg_piece_rotate_properties(state.properties, rotation);
    // `APPLY_WATERLOGGING`: a cell that held water fills the placed block's
    // waterlogged property. Generation holds source water only, so the
    // flowing-fluid flood after vanilla's loop has nothing to do.
    if (apply_waterlogging && !properties.empty() && has_property(properties, "waterlogged") &&
        chunk.block_state_at(local_x, world_y, local_z).name == "minecraft:water")
      properties = set_property(properties, "waterlogged", "true");
    if (chunk.set_block_state(local_x, world_y, local_z,
                              BlockStateKey{state.name, std::move(properties)}))
      ++placed;
  }
  for (const auto& [air_x, air_y, air_z] : air_markers) {
    const int32_t local_air_x = air_x - base_x;
    const int32_t local_air_z = air_z - base_z;
    if (chunk.block_state_at(local_air_x, air_y, local_air_z).name == "minecraft:air")
      continue;
    if (chunk.set_block_state(local_air_x, air_y, local_air_z, BlockStateKey{"minecraft:air", ""}))
      ++placed;
  }
  for (const auto& [chest_x, chest_y, chest_z, table] : chest_markers) {
    if (chunk.block_state_at(chest_x - base_x, chest_y, chest_z - base_z).name != "minecraft:chest")
      continue;
    add_chest_loot(chunk, chest_x, chest_y, chest_z, table, world_seed);
  }
  return placed;
}

// `ShipwreckPiece.postProcess`, after `adjusted_y`.
uint32_t place_piece(Chunk& chunk, const WgShipwreckStart& start, WgStructureHeights& heights) {
  return place_template(chunk, *start.templ, start.rotation, start.x, adjusted_y(start, heights),
                        start.z, start.world_seed, true, true);
}


// `ScatteredFeaturePiece`'s coordinate and block-state transforms, shared by
// the swamp hut and the desert pyramid. `place` maps a piece-local cell through
// `getWorldX`/`getWorldZ`, mirrors (SOUTH/WEST) then rotates (EAST/WEST) the
// state, and records each touched cell's original so the caller can count
// changed cells rather than writes.
class ScatteredWriter {
public:
  ScatteredWriter(Chunk& chunk_in, uint8_t direction_in, int32_t min_x_in, int32_t max_x_in,
                  int32_t min_z_in, int32_t max_z_in, int32_t base_y_in)
      : chunk(chunk_in),
        direction(direction_in),
        min_x(min_x_in),
        max_x(max_x_in),
        min_z(min_z_in),
        max_z(max_z_in),
        base_y(base_y_in) {}

  uint32_t changed() const { return changed_; }

  std::pair<int32_t, int32_t> world_xz(int32_t local_x, int32_t local_z) const {
    switch (direction) {
    case 0:
      return {min_x + local_x, max_z - local_z};
    case 1:
      return {min_x + local_z, min_z + local_x};
    case 2:
      return {min_x + local_x, min_z + local_z};
    default:
      return {max_x - local_z, min_z + local_x};
    }
  }

  void place_public(const BlockStateKey& state, int32_t local_x, int32_t local_y,
                    int32_t local_z) {
    place(state, local_x, local_y, local_z);
  }

  void place(const BlockStateKey& state, int32_t local_x, int32_t local_y, int32_t local_z) {
    int32_t world_x = 0;
    int32_t world_z = 0;
    switch (direction) {
    case 0: // north
      world_x = min_x + local_x;
      world_z = max_z - local_z;
      break;
    case 1: // east
      world_x = min_x + local_z;
      world_z = min_z + local_x;
      break;
    case 2: // south
      world_x = min_x + local_x;
      world_z = min_z + local_z;
      break;
    default: // west
      world_x = max_x - local_z;
      world_z = min_z + local_x;
      break;
    }
    const int32_t world_y = base_y + local_y;
    const int32_t base_x = chunk.x * 16;
    const int32_t base_z = chunk.z * 16;
    if (world_x < base_x || world_x >= base_x + 16 || world_z < base_z ||
        world_z >= base_z + 16 || world_y < kMinY || world_y >= kMinY + kHeight)
      return;
    BlockStateKey transformed = state;
    if (orientation_mirrors(direction))
      transformed.properties = mirror_left_right(transformed.properties);
    transformed.properties =
        wg_piece_rotate_properties(transformed.properties, orientation_rotation(direction));
    const int32_t local_column_x = world_x - base_x;
    const int32_t local_column_z = world_z - base_z;
    const BlockStateKey before = chunk.block_state_at(local_column_x, world_y, local_column_z);
    if (before == transformed)
      return;
    if (chunk.set_block_state(local_column_x, world_y, local_column_z, transformed)) {
      original_.try_emplace({world_x, world_y, world_z}, before);
      ++changed_;
    }
  }

  void generate_box(int32_t x0, int32_t y0, int32_t z0, int32_t x1, int32_t y1, int32_t z1,
                    const BlockStateKey& edge, const BlockStateKey& fill, bool skip_air = false) {
    for (int32_t y = y0; y <= y1; ++y)
      for (int32_t x = x0; x <= x1; ++x)
        for (int32_t z = z0; z <= z1; ++z) {
          if (skip_air && is_air_state(get_block(x, y, z)))
            continue;
          const bool is_edge =
              y == y0 || y == y1 || x == x0 || x == x1 || z == z0 || z == z1;
          place(is_edge ? edge : fill, x, y, z);
        }
  }

  BlockStateKey get_block(int32_t local_x, int32_t local_y, int32_t local_z) const {
    int32_t world_x = 0;
    int32_t world_z = 0;
    switch (direction) {
    case 0:
      world_x = min_x + local_x;
      world_z = max_z - local_z;
      break;
    case 1:
      world_x = min_x + local_z;
      world_z = min_z + local_x;
      break;
    case 2:
      world_x = min_x + local_x;
      world_z = min_z + local_z;
      break;
    default:
      world_x = max_x - local_z;
      world_z = min_z + local_x;
      break;
    }
    const int32_t base_x = chunk.x * 16;
    const int32_t base_z = chunk.z * 16;
    const int32_t world_y = base_y + local_y;
    if (world_x < base_x || world_x >= base_x + 16 || world_z < base_z ||
        world_z >= base_z + 16 || world_y < kMinY || world_y >= kMinY + kHeight)
      return BlockStateKey{"minecraft:air", ""};
    return chunk.block_state_at(world_x - base_x, world_y, world_z - base_z);
  }

  void fill_column_down(const BlockStateKey& state, int32_t local_x, int32_t start_y,
                        int32_t local_z) {
    int32_t world_x = 0;
    int32_t world_z = 0;
    switch (direction) {
    case 0:
      world_x = min_x + local_x;
      world_z = max_z - local_z;
      break;
    case 1:
      world_x = min_x + local_z;
      world_z = min_z + local_x;
      break;
    case 2:
      world_x = min_x + local_x;
      world_z = min_z + local_z;
      break;
    default:
      world_x = max_x - local_z;
      world_z = min_z + local_x;
      break;
    }
    const int32_t base_x = chunk.x * 16;
    const int32_t base_z = chunk.z * 16;
    if (world_x < base_x || world_x >= base_x + 16 || world_z < base_z ||
        world_z >= base_z + 16)
      return;
    int32_t world_y = base_y + start_y;
    while (world_y > kMinY + 1 &&
           is_replaceable_by_structures(chunk.block_state_at(world_x - base_x, world_y,
                                                              world_z - base_z))) {
      BlockStateKey transformed = state;
      if (orientation_mirrors(direction))
        transformed.properties = mirror_left_right(transformed.properties);
      transformed.properties =
          wg_piece_rotate_properties(transformed.properties, orientation_rotation(direction));
      const BlockStateKey before =
          chunk.block_state_at(world_x - base_x, world_y, world_z - base_z);
      if (before == transformed) {
        --world_y;
        continue;
      }
      if (chunk.set_block_state(world_x - base_x, world_y, world_z - base_z, transformed)) {
        original_.try_emplace({world_x, world_y, world_z}, before);
        ++changed_;
      }
      --world_y;
    }
  }

  Chunk& chunk;
  uint8_t direction;
  int32_t min_x;
  int32_t max_x;
  int32_t min_z;
  int32_t max_z;
  int32_t base_y;
  uint32_t changed_ = 0;
  std::map<std::tuple<int32_t, int32_t, int32_t>, BlockStateKey> original_;
};

} // namespace

struct WgGeneratedHeights::Impl {
  explicit Impl(const WgOverworldGenerator& generator_in) : generator(generator_in) {}
  const WgOverworldGenerator& generator;
  std::unordered_map<uint64_t, Chunk> chunks;
};

WgGeneratedHeights::WgGeneratedHeights(const WgOverworldGenerator& generator)
    : impl_(std::make_unique<Impl>(generator)) {}

WgGeneratedHeights::~WgGeneratedHeights() = default;

int32_t WgGeneratedHeights::height(int32_t block_x, int32_t block_z, WgStructureHeightmap type) {
  const int32_t chunk_x = floor_div16(block_x);
  const int32_t chunk_z = floor_div16(block_z);
  const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(chunk_x)) << 32) |
                       static_cast<uint32_t>(chunk_z);
  auto it = impl_->chunks.find(key);
  if (it == impl_->chunks.end()) {
    it = impl_->chunks.emplace(key, Chunk{}).first;
    fill_generated_surface_chunk(impl_->generator, chunk_x, chunk_z, it->second);
  }
  const int32_t local_x = block_x - chunk_x * 16;
  const int32_t local_z = block_z - chunk_z * 16;
  if (type == WgStructureHeightmap::kWorldSurface)
    return it->second.height_at(HeightmapType::WorldSurface, local_x, local_z);
  if (type == WgStructureHeightmap::kMotionBlockingNoLeaves)
    return it->second.height_at(HeightmapType::MotionBlockingNoLeaves, local_x, local_z);
  // `OCEAN_FLOOR_WG` is not one of the heightmaps the bridge materialises (the
  // client never receives it), so its `MATERIAL_MOTION_BLOCKING` answer is
  // walked here: `block_blocks_motion` alone, one past the highest cell it
  // accepts. This is the same predicate `HeightmapType::OceanFloor` carries.
  for (int32_t y = kMinY + kHeight - 1; y >= kMinY; --y) {
    if (block_blocks_motion(it->second.block_state_at(local_x, y, local_z).name))
      return y + 1;
  }
  return kMinY;
}

WgPieceBox wg_piece_box(const WgPieceTemplate& templ, uint32_t rotation, int32_t x, int32_t y,
                        int32_t z) {
  const XZ a = rotate_pivot(0, 0, rotation, templ.pivot_x, templ.pivot_z);
  const XZ b =
      rotate_pivot(templ.size_x - 1, templ.size_z - 1, rotation, templ.pivot_x, templ.pivot_z);
  WgPieceBox box;
  box.min_x = x + std::min(a.x, b.x);
  box.max_x = x + std::max(a.x, b.x);
  box.min_z = z + std::min(a.z, b.z);
  box.max_z = z + std::max(a.z, b.z);
  box.min_y = y;
  box.max_y = y + templ.size_y - 1;
  return box;
}

std::string wg_piece_rotate_properties(std::string_view properties, uint32_t rotation) {
  if (properties.empty() || (rotation & 3u) == 0)
    return std::string(properties);
  const std::map<std::string, std::string> parsed = parse_properties(properties);
  std::map<std::string, std::string> out;
  for (const auto& [key, value] : parsed) {
    if (key == "facing") {
      out[key] = rotate_direction(value.c_str(), rotation);
    } else if (key == "axis" && (rotation & 1u) != 0) {
      out[key] = value == "x" ? "z" : (value == "z" ? "x" : value);
    } else if (is_horizontal_connection(key)) {
      out[rotate_direction(key.c_str(), rotation)] = value;
    } else {
      out[key] = value;
    }
  }
  return join_properties(out);
}

const WgPieceTemplate* wg_piece_template_by_name(const char* name) {
  constexpr size_t kCount = sizeof(kWgPieceTemplates) / sizeof(kWgPieceTemplates[0]);
  for (size_t i = 0; i < kCount; ++i) {
    if (std::strcmp(kWgPieceTemplates[i].name, name) == 0)
      return &kWgPieceTemplates[i];
  }
  return nullptr;
}


namespace {

BlockStateKey sand_state() { return BlockStateKey{"minecraft:sand", ""}; }
BlockStateKey sandstone_state() { return BlockStateKey{"minecraft:sandstone", ""}; }
BlockStateKey cut_sandstone_state() { return BlockStateKey{"minecraft:cut_sandstone", ""}; }
BlockStateKey chiseled_sandstone_state() {
  return BlockStateKey{"minecraft:chiseled_sandstone", ""};
}
BlockStateKey orange_terracotta_state() {
  return BlockStateKey{"minecraft:orange_terracotta", ""};
}
BlockStateKey blue_terracotta_state() { return BlockStateKey{"minecraft:blue_terracotta", ""}; }
BlockStateKey sandstone_stairs_state(const char* facing) {
  return BlockStateKey{"minecraft:sandstone_stairs", std::string("facing=") + facing +
                                                       ",half=bottom,shape=straight,waterlogged=false"};
}
BlockStateKey sandstone_slab_state() {
  return BlockStateKey{"minecraft:sandstone_slab", "type=bottom,waterlogged=false"};
}
BlockStateKey tnt_state() { return BlockStateKey{"minecraft:tnt", "unstable=false"}; }
BlockStateKey pressure_plate_state() {
  return BlockStateKey{"minecraft:stone_pressure_plate", "powered=false"};
}

void add_brushable_loot(Chunk& chunk, int32_t world_x, int32_t world_y, int32_t world_z,
                        const char* table, int64_t seed) {
  for (const nbt::Value& be : chunk.block_entities)
    if (block_entity_matches(be, world_x, world_y, world_z))
      return;
  std::vector<std::pair<std::string, nbt::Value>> fields;
  fields.emplace_back("id", nbt::make_string("minecraft:brushable_block"));
  fields.emplace_back("x", nbt::make_int(world_x));
  fields.emplace_back("y", nbt::make_int(world_y));
  fields.emplace_back("z", nbt::make_int(world_z));
  fields.emplace_back("LootTable", nbt::make_string(table));
  fields.emplace_back("LootTableSeed", nbt::make_long(seed));
  chunk.block_entities.push_back(nbt::make_compound(std::move(fields)));
}

} // namespace

WgDesertPyramidStart wg_desert_pyramid_start(int64_t seed, int32_t chunk_x, int32_t chunk_z,
                                              WgClimateSampler& sampler,
                                              WgStructureHeights& heights) {
  WgDesertPyramidStart start;
  const WgStructureSet* set = wg_structure_set_by_name("minecraft:desert_pyramids");
  if (set == nullptr || !wg_structure_is_chunk(seed, *set, chunk_x, chunk_z))
    return start;
  const WgStructure* structure = wg_structure_by_name("minecraft:desert_pyramid");
  if (structure == nullptr)
    return start;

  const int32_t min_x = chunk_x * 16;
  const int32_t min_z = chunk_z * 16;
  const int32_t center_x = min_x + 8;
  const int32_t center_z = min_z + 8;
  const int32_t center_y =
      heights.height(center_x, center_z, WgStructureHeightmap::kWorldSurface) - 1;
  if (!wg_structure_start_biome_is_valid(sampler, *structure, center_x, center_y, center_z))
    return start;

  // `SinglePieceStructure.getLowestY`: the four corners one block past the
  // 21 x 21 footprint, `WORLD_SURFACE_WG` first-occupied minus one.
  int32_t lowest = heights.height(min_x, min_z, WgStructureHeightmap::kWorldSurface) - 1;
  lowest = std::min(lowest,
                    heights.height(min_x, min_z + 21, WgStructureHeightmap::kWorldSurface) - 1);
  lowest = std::min(lowest,
                    heights.height(min_x + 21, min_z, WgStructureHeightmap::kWorldSurface) - 1);
  lowest = std::min(
      lowest, heights.height(min_x + 21, min_z + 21, WgStructureHeightmap::kWorldSurface) - 1);
  if (lowest < 63) // `chunkGenerator.getSeaLevel()`
    return start;

  // `DesertPyramidPiece`'s constructor draws the horizontal direction from the
  // structure's context random; the piece box is 21 x 15 x 21.
  WgLegacyRandom context(0);
  seed_large_feature(context, seed, chunk_x, chunk_z);
  const uint8_t direction = static_cast<uint8_t>(context.next_int(4));
  start.structure = structure;
  start.world_seed = seed;
  start.chunk_x = chunk_x;
  start.chunk_z = chunk_z;
  start.direction = direction;
  start.x = min_x;
  start.y = 64;
  start.z = min_z;
  if (direction == 0 || direction == 2) {
    start.min_x = min_x;
    start.max_x = min_x + 20;
    start.min_z = min_z;
    start.max_z = min_z + 20;
  } else {
    start.min_x = min_x;
    start.max_x = min_x + 20;
    start.min_z = min_z;
    start.max_z = min_z + 20;
  }
  start.min_y = 64;
  start.max_y = 64 + 14;
  start.ground_y = lowest;
  start.valid = true;
  return start;
}


namespace {

const char* const kUnderwaterWarm[] = {
    "minecraft:underwater_ruin/warm_1", "minecraft:underwater_ruin/warm_2",
    "minecraft:underwater_ruin/warm_3", "minecraft:underwater_ruin/warm_4",
    "minecraft:underwater_ruin/warm_5", "minecraft:underwater_ruin/warm_6",
    "minecraft:underwater_ruin/warm_7", "minecraft:underwater_ruin/warm_8"};
const char* const kUnderwaterBigWarm[] = {
    "minecraft:underwater_ruin/big_warm_4", "minecraft:underwater_ruin/big_warm_5",
    "minecraft:underwater_ruin/big_warm_6", "minecraft:underwater_ruin/big_warm_7"};
const char* const kUnderwaterBrick[] = {
    "minecraft:underwater_ruin/brick_1", "minecraft:underwater_ruin/brick_2",
    "minecraft:underwater_ruin/brick_3", "minecraft:underwater_ruin/brick_4",
    "minecraft:underwater_ruin/brick_5", "minecraft:underwater_ruin/brick_6",
    "minecraft:underwater_ruin/brick_7", "minecraft:underwater_ruin/brick_8"};
const char* const kUnderwaterBigBrick[] = {
    "minecraft:underwater_ruin/big_brick_1", "minecraft:underwater_ruin/big_brick_2",
    "minecraft:underwater_ruin/big_brick_3", "minecraft:underwater_ruin/big_brick_8"};
const char* const kUnderwaterCracked[] = {
    "minecraft:underwater_ruin/cracked_1", "minecraft:underwater_ruin/cracked_2",
    "minecraft:underwater_ruin/cracked_3", "minecraft:underwater_ruin/cracked_4",
    "minecraft:underwater_ruin/cracked_5", "minecraft:underwater_ruin/cracked_6",
    "minecraft:underwater_ruin/cracked_7", "minecraft:underwater_ruin/cracked_8"};
const char* const kUnderwaterBigCracked[] = {
    "minecraft:underwater_ruin/big_cracked_1", "minecraft:underwater_ruin/big_cracked_2",
    "minecraft:underwater_ruin/big_cracked_3", "minecraft:underwater_ruin/big_cracked_8"};
const char* const kUnderwaterMossy[] = {
    "minecraft:underwater_ruin/mossy_1", "minecraft:underwater_ruin/mossy_2",
    "minecraft:underwater_ruin/mossy_3", "minecraft:underwater_ruin/mossy_4",
    "minecraft:underwater_ruin/mossy_5", "minecraft:underwater_ruin/mossy_6",
    "minecraft:underwater_ruin/mossy_7", "minecraft:underwater_ruin/mossy_8"};
const char* const kUnderwaterBigMossy[] = {
    "minecraft:underwater_ruin/big_mossy_1", "minecraft:underwater_ruin/big_mossy_2",
    "minecraft:underwater_ruin/big_mossy_3", "minecraft:underwater_ruin/big_mossy_8"};

template <size_t N>
const char* pick_name(const char* const (&names)[N], WgLegacyRandom& random) {
  return names[random.next_int(static_cast<int32_t>(N))];
}

void push_ocean_piece(WgOceanRuinStart& start, const char* name, uint32_t rotation, int32_t x,
                      int32_t y, int32_t z, float integrity, uint8_t cold, uint8_t large) {
  if (start.piece_count >= WgOceanRuinStart::kMaxPieces)
    return;
  const WgPieceTemplate* templ = wg_piece_template_by_name(name);
  if (templ == nullptr)
    return;
  WgOceanRuinPiece& piece = start.pieces[start.piece_count++];
  piece.templ = templ;
  piece.rotation = rotation;
  piece.x = x;
  piece.y = y;
  piece.z = z;
  piece.integrity = integrity;
  piece.cold = cold;
  piece.large = large;
}

void add_ocean_piece(WgOceanRuinStart& start, WgLegacyRandom& random, const WgOceanRuinConfig& cfg,
                     int32_t x, int32_t y, int32_t z, uint32_t rotation, bool large,
                     float integrity) {
  if (cfg.cold == 0) {
    const char* name = large ? pick_name(kUnderwaterBigWarm, random)
                             : pick_name(kUnderwaterWarm, random);
    push_ocean_piece(start, name, rotation, x, y, z, integrity, cfg.cold, large ? 1 : 0);
    return;
  }
  const char* const* brick = large ? kUnderwaterBigBrick : kUnderwaterBrick;
  const char* const* cracked = large ? kUnderwaterBigCracked : kUnderwaterCracked;
  const char* const* mossy = large ? kUnderwaterBigMossy : kUnderwaterMossy;
  const int32_t count = static_cast<int32_t>(large ? 4 : 8);
  const int32_t index = random.next_int(count);
  push_ocean_piece(start, brick[index], rotation, x, y, z, integrity, cfg.cold, large ? 1 : 0);
  push_ocean_piece(start, cracked[index], rotation, x, y, z, 0.7f, cfg.cold, large ? 1 : 0);
  push_ocean_piece(start, mossy[index], rotation, x, y, z, 0.5f, cfg.cold, large ? 1 : 0);
}

int32_t ocean_next_int(WgLegacyRandom& random, int32_t min, int32_t max) {
  return min + random.next_int(max - min + 1);
}

struct OceanXZ {
  int32_t x;
  int32_t z;
};

OceanXZ ocean_transform(int32_t x, int32_t z, uint32_t rotation) {
  switch (rotation & 3u) {
  case 1:
    return OceanXZ{-z, x};
  case 2:
    return OceanXZ{-x, -z};
  case 3:
    return OceanXZ{z, -x};
  default:
    return OceanXZ{x, z};
  }
}

} // namespace


namespace {

const char* const kPortalTemplates[] = {
    "minecraft:ruined_portal/portal_1",  "minecraft:ruined_portal/portal_2",
    "minecraft:ruined_portal/portal_3",  "minecraft:ruined_portal/portal_4",
    "minecraft:ruined_portal/portal_5",  "minecraft:ruined_portal/portal_6",
    "minecraft:ruined_portal/portal_7",  "minecraft:ruined_portal/portal_8",
    "minecraft:ruined_portal/portal_9",  "minecraft:ruined_portal/portal_10"};
const char* const kGiantPortalTemplates[] = {
    "minecraft:ruined_portal/giant_portal_1", "minecraft:ruined_portal/giant_portal_2",
    "minecraft:ruined_portal/giant_portal_3"};

int32_t portal_random_between(WgLegacyRandom& random, int32_t min, int32_t max) {
  return min + random.next_int(max - min + 1);
}

struct PortalXZ {
  int32_t x;
  int32_t z;
};

PortalXZ portal_transform(int32_t x, int32_t z, uint32_t rotation, uint8_t mirror,
                          int32_t pivot_x, int32_t pivot_z) {
  if (mirror != 0)
    x = -x;
  switch (rotation & 3u) {
  case 1:
    return PortalXZ{pivot_x + pivot_z - z, pivot_z - pivot_x + x};
  case 2:
    return PortalXZ{pivot_x + pivot_x - x, pivot_z + pivot_z - z};
  case 3:
    return PortalXZ{pivot_x - pivot_z + z, pivot_x + pivot_z - x};
  default:
    return PortalXZ{x, z};
  }
}

std::string mirror_front_back(std::string_view properties) {
  if (properties.empty())
    return std::string(properties);
  const std::map<std::string, std::string> parsed = parse_properties(properties);
  const auto facing = parsed.find("facing");
  const bool stair_on_x =
      facing != parsed.end() && (facing->second == "east" || facing->second == "west");
  std::map<std::string, std::string> out;
  for (const auto& [key, value] : parsed) {
    if (key == "facing") {
      if (value == "east")
        out[key] = "west";
      else if (value == "west")
        out[key] = "east";
      else
        out[key] = value;
    } else {
      out[key] = value;
    }
  }
  if (stair_on_x) {
    const auto shape = out.find("shape");
    if (shape != out.end()) {
      if (shape->second == "inner_left")
        shape->second = "inner_right";
      else if (shape->second == "inner_right")
        shape->second = "inner_left";
      else if (shape->second == "outer_left")
        shape->second = "outer_right";
      else if (shape->second == "outer_right")
        shape->second = "outer_left";
    }
  }
  return join_properties(out);
}

bool portal_protected_block(const std::string& name) {
  return name == "minecraft:bedrock" || name == "minecraft:spawner" ||
         name == "minecraft:chest" || name == "minecraft:end_portal_frame" ||
         name == "minecraft:reinforced_deepslate" || name == "minecraft:trial_spawner" ||
         name == "minecraft:vault";
}

bool portal_is_stairs(const std::string& name) {
  return name.size() >= 7 && name.compare(name.size() - 7, 7, "_stairs") == 0;
}
bool portal_is_slab(const std::string& name) {
  return name.size() >= 5 && name.compare(name.size() - 5, 5, "_slab") == 0;
}
bool portal_is_wall(const std::string& name) {
  return name.size() >= 5 && name.compare(name.size() - 5, 5, "_wall") == 0;
}

std::string stone_bricks_for_blackstone(const std::string& name) {
  if (name == "minecraft:cobblestone" || name == "minecraft:mossy_cobblestone")
    return "minecraft:blackstone";
  if (name == "minecraft:stone")
    return "minecraft:polished_blackstone";
  if (name == "minecraft:stone_bricks" || name == "minecraft:mossy_stone_bricks")
    return "minecraft:polished_blackstone_bricks";
  if (name == "minecraft:stone_stairs")
    return "minecraft:polished_blackstone_stairs";
  if (name == "minecraft:stone_brick_stairs" || name == "minecraft:mossy_stone_brick_stairs")
    return "minecraft:polished_blackstone_brick_stairs";
  if (name == "minecraft:cobblestone_stairs" || name == "minecraft:mossy_cobblestone_stairs")
    return "minecraft:blackstone_stairs";
  if (name == "minecraft:stone_slab" || name == "minecraft:smooth_stone_slab")
    return "minecraft:polished_blackstone_slab";
  if (name == "minecraft:stone_brick_slab" || name == "minecraft:mossy_stone_brick_slab")
    return "minecraft:polished_blackstone_brick_slab";
  if (name == "minecraft:cobblestone_slab" || name == "minecraft:mossy_cobblestone_slab")
    return "minecraft:blackstone_slab";
  if (name == "minecraft:stone_brick_wall" || name == "minecraft:mossy_stone_brick_wall")
    return "minecraft:polished_blackstone_brick_wall";
  if (name == "minecraft:cobblestone_wall" || name == "minecraft:mossy_cobblestone_wall")
    return "minecraft:blackstone_wall";
  if (name == "minecraft:chiseled_stone_bricks")
    return "minecraft:chiseled_polished_blackstone";
  if (name == "minecraft:cracked_stone_bricks")
    return "minecraft:cracked_polished_blackstone_bricks";
  if (name == "minecraft:iron_bars")
    return "minecraft:iron_chain";
  return name;
}

BlockStateKey portal_age_block(const BlockStateKey& state, float mossiness,
                               WgLegacyRandom& random) {
  BlockStateKey out = state;
  if (state.name == "minecraft:stone_bricks" || state.name == "minecraft:stone" ||
      state.name == "minecraft:chiseled_stone_bricks") {
    if (random.next_float() >= 0.5f)
      return out;
    const bool mossy = random.next_float() < mossiness;
    if (random.next_int(2) == 0) {
      out.name = mossy ? "minecraft:mossy_stone_bricks" : "minecraft:cracked_stone_bricks";
      out.properties.clear();
    } else {
      out.name = mossy ? "minecraft:mossy_stone_brick_stairs" : "minecraft:stone_brick_stairs";
      const char* facing = (const char*[]){ "north", "east", "south", "west" }[random.next_int(4)];
      const char* half = random.next_boolean() ? "top" : "bottom";
      out.properties = std::string("facing=") + facing + ",half=" + half +
                       ",shape=straight,waterlogged=false";
    }
    return out;
  }
  if (portal_is_stairs(state.name)) {
    if (random.next_float() >= 0.5f)
      return out;
    if (random.next_int(2) == 0) {
      out.name = "minecraft:mossy_stone_brick_stairs";
    } else {
      out.name = "minecraft:mossy_stone_brick_slab";
      out.properties = "type=bottom,waterlogged=false";
    }
    return out;
  }
  if (portal_is_slab(state.name)) {
    if (random.next_float() < mossiness) {
      out.name = "minecraft:mossy_stone_brick_slab";
    }
    return out;
  }
  if (portal_is_wall(state.name)) {
    if (random.next_float() < mossiness)
      out.name = "minecraft:mossy_stone_brick_wall";
    return out;
  }
  if (state.name == "minecraft:obsidian" && random.next_float() < 0.15f)
    out.name = "minecraft:crying_obsidian";
  return out;
}

} // namespace


namespace {

uint8_t rotate_dir(uint8_t direction, uint32_t rotation) {
  // Direction ordinals: 0 down, 1 up, 2 north, 3 south, 4 west, 5 east.
  if (direction < 2)
    return direction;
  const uint8_t horizontal[4] = {2, 5, 3, 4}; // north, east, south, west
  int32_t index = 0;
  for (int32_t i = 0; i < 4; ++i)
    if (horizontal[i] == direction)
      index = i;
  index = (index + static_cast<int32_t>(rotation & 3u)) & 3;
  return horizontal[index];
}

struct JigsawInfo {
  int32_t x = 0, y = 0, z = 0;
  uint8_t front = 0, top = 0, joint = 0;
  uint16_t name = 0, target = 0, pool = 0, final_state = 0;
  int16_t placement_priority = 0;
  int16_t selection_priority = 0;
};

struct JPiece {
  const WgPieceTemplate* templ = nullptr;
  uint32_t rotation = 0;
  int32_t x = 0, y = 0, z = 0;
  int32_t ground_delta = 1;
  uint16_t processors = 0xFFFF;
  uint8_t terrain_matching = 0;
  WgPieceBox box;
};

struct JFree {
  std::vector<WgPieceBox> occupied;
};

bool jbox_intersects(const WgPieceBox& a, const WgPieceBox& b) {
  return a.min_x < b.max_x && b.min_x < a.max_x && a.min_y < b.max_y && b.min_y < a.max_y &&
         a.min_z < b.max_z && b.min_z < a.max_z;
}

bool jbox_inside(const WgPieceBox& outer, const WgPieceBox& inner) {
  return inner.min_x >= outer.min_x && inner.max_x <= outer.max_x &&
         inner.min_y >= outer.min_y && inner.max_y <= outer.max_y &&
         inner.min_z >= outer.min_z && inner.max_z <= outer.max_z;
}

const char* jigsaw_string(uint16_t index) { return kWgJigsawStringTable[index]; }

int32_t pool_index_by_name(const char* name) {
  constexpr size_t kCount = sizeof(kWgTemplatePoolNames) / sizeof(kWgTemplatePoolNames[0]);
  for (size_t i = 0; i < kCount; ++i)
    if (std::strcmp(name, kWgTemplatePoolNames[i]) == 0)
      return static_cast<int32_t>(i);
  return -1;
}

bool pool_is_empty(uint16_t pool) {
  return pool < sizeof(kWgTemplatePools) / sizeof(kWgTemplatePools[0]) &&
         kWgTemplatePools[pool].element_count == 0;
}

const WgPoolElementRow& pool_element(uint16_t pool, uint32_t index) {
  return kWgPoolElements[kWgTemplatePools[pool].element_offset + index];
}

const WgPieceTemplate* element_template(const WgPoolElementRow& element) {
  if (element.kind == 0 || element.template_index >=
                               sizeof(kWgPieceTemplates) / sizeof(kWgPieceTemplates[0]))
    return nullptr;
  return &kWgPieceTemplates[element.template_index];
}

int32_t pool_max_size(uint16_t pool) {
  if (pool >= sizeof(kWgTemplatePools) / sizeof(kWgTemplatePools[0]))
    return 0;
  int32_t max_size = 0;
  const WgTemplatePoolRow& row = kWgTemplatePools[pool];
  for (uint32_t i = 0; i < row.element_count; ++i) {
    const WgPieceTemplate* templ = element_template(pool_element(pool, i));
    if (templ != nullptr)
      max_size = std::max(max_size, static_cast<int32_t>(templ->size_y));
  }
  return max_size;
}

std::vector<uint16_t> shuffled_pool(uint16_t pool, WgLegacyRandom& random) {
  std::vector<uint16_t> out;
  if (pool >= sizeof(kWgTemplatePools) / sizeof(kWgTemplatePools[0]))
    return out;
  const WgTemplatePoolRow& row = kWgTemplatePools[pool];
  out.reserve(row.element_count);
  for (uint32_t i = 0; i < row.element_count; ++i)
    out.push_back(static_cast<uint16_t>(i));
  for (size_t i = out.size(); i > 1; --i) {
    const size_t swap = static_cast<size_t>(random.next_int(static_cast<int32_t>(i)));
    std::swap(out[i - 1], out[swap]);
  }
  return out;
}

std::vector<uint8_t> shuffled_rotations(WgLegacyRandom& random) {
  std::vector<uint8_t> out{0, 1, 2, 3};
  for (size_t i = out.size(); i > 1; --i) {
    const size_t swap = static_cast<size_t>(random.next_int(static_cast<int32_t>(i)));
    std::swap(out[i - 1], out[swap]);
  }
  return out;
}

std::vector<JigsawInfo> shuffled_jigsaws(const WgPieceTemplate& templ, int32_t position_x,
                                         int32_t position_y, int32_t position_z,
                                         uint32_t rotation, WgLegacyRandom& random) {
  std::vector<JigsawInfo> out;
  out.reserve(templ.jigsaw_count);
  for (uint32_t i = 0; i < templ.jigsaw_count; ++i) {
    const WgPieceJigsaw& jigsaw = kWgPieceJigsaws[templ.jigsaw_offset + i];
    const XZ offset = rotate_pivot(jigsaw.x, jigsaw.z, rotation, templ.pivot_x, templ.pivot_z);
    out.push_back(JigsawInfo{position_x + offset.x, position_y + jigsaw.y,
                             position_z + offset.z, rotate_dir(jigsaw.front, rotation),
                             rotate_dir(jigsaw.top, rotation), jigsaw.joint, jigsaw.name,
                             jigsaw.target, jigsaw.pool, jigsaw.final_state,
                             jigsaw.placement_priority, jigsaw.selection_priority});
  }
  for (size_t i = out.size(); i > 1; --i) {
    const size_t swap = static_cast<size_t>(random.next_int(static_cast<int32_t>(i)));
    std::swap(out[i - 1], out[swap]);
  }
  std::stable_sort(out.begin(), out.end(), [](const JigsawInfo& a, const JigsawInfo& b) {
    return a.selection_priority > b.selection_priority;
  });
  return out;
}

bool can_attach(const JigsawInfo& source, const JigsawInfo& target) {
  return source.front == (target.front ^ 1) &&
         (source.joint == 0 || source.top == target.top) &&
         std::strcmp(jigsaw_string(source.target), jigsaw_string(target.name)) == 0;
}

int32_t direction_step_x(uint8_t direction) {
  return direction == 5 ? 1 : (direction == 4 ? -1 : 0);
}
int32_t direction_step_z(uint8_t direction) {
  return direction == 3 ? 1 : (direction == 2 ? -1 : 0);
}
int32_t direction_step_y(uint8_t direction) {
  return direction == 1 ? 1 : (direction == 0 ? -1 : 0);
}

} // namespace

WgVillageStart wg_village_start(int64_t seed, int32_t chunk_x, int32_t chunk_z,
                                WgClimateSampler& sampler, WgStructureHeights& heights) {
  WgVillageStart start;
  const WgStructureSet* set = wg_structure_set_by_name("minecraft:villages");
  if (set == nullptr || !wg_structure_is_chunk(seed, *set, chunk_x, chunk_z))
    return start;

  const int32_t center_x = chunk_x * 16 + 8;
  const int32_t center_z = chunk_z * 16 + 8;
  const int32_t village_center_y =
      heights.height(center_x, center_z, WgStructureHeightmap::kWorldSurface) - 1;

  WgLegacyRandom pick_random(0);
  seed_large_feature(pick_random, seed, chunk_x, chunk_z);
  int32_t total = 0;
  for (uint32_t i = 0; i < set->entry_count; ++i)
    total += static_cast<int32_t>(kWgStructureSetEntries[set->entry_offset + i].weight);
  if (total <= 0)
    return start;
  int32_t choice = pick_random.next_int(total);
  const WgStructure* structure = nullptr;
  for (uint32_t i = 0; i < set->entry_count; ++i) {
    const WgStructureSetEntry& entry = kWgStructureSetEntries[set->entry_offset + i];
    choice -= static_cast<int32_t>(entry.weight);
    if (choice >= 0)
      continue;
    structure = wg_structure_by_name(entry.structure);
    break;
  }
  if (structure == nullptr ||
      !wg_structure_start_biome_is_valid(sampler, *structure, center_x, village_center_y, center_z))
    return start;

  const WgVillageConfig* config = nullptr;
  for (const WgVillageConfig& candidate : kWgVillageConfigs) {
    if (std::strcmp(candidate.name, structure->name) == 0) {
      config = &candidate;
      break;
    }
  }
  if (config == nullptr)
    return start;
  const uint16_t start_pool = config->start_pool;
  if (start_pool >= sizeof(kWgTemplatePools) / sizeof(kWgTemplatePools[0]))
    return start;
  const uint32_t start_count = kWgTemplatePools[start_pool].element_count;
  if (start_count == 0)
    return start;

  WgLegacyRandom random(0);
  seed_large_feature(random, seed, chunk_x, chunk_z);
  const uint32_t rotation = static_cast<uint32_t>(random.next_int(4));
  const uint32_t center_choice = static_cast<uint32_t>(random.next_int(static_cast<int32_t>(start_count)));
  const WgPoolElementRow& center_element = pool_element(start_pool, center_choice);
  const WgPieceTemplate* center_template = element_template(center_element);
  if (center_template == nullptr)
    return start;

  JPiece center_piece;
  center_piece.templ = center_template;
  center_piece.rotation = rotation;
  center_piece.x = chunk_x * 16;
  center_piece.y = 0;
  center_piece.z = chunk_z * 16;
  center_piece.ground_delta = 1;
  center_piece.processors = center_element.processor_list;
  center_piece.terrain_matching = center_element.projection;
  center_piece.box = wg_piece_box(*center_template, rotation, center_piece.x, 0, center_piece.z);
  const int32_t box_center_x = (center_piece.box.min_x + center_piece.box.max_x) / 2;
  const int32_t box_center_z = (center_piece.box.min_z + center_piece.box.max_z) / 2;
  const int32_t bottom_y =
      heights.height(box_center_x, box_center_z, WgStructureHeightmap::kWorldSurface);
  const int32_t old_absolute_ground = center_piece.box.min_y + center_piece.ground_delta;
  const int32_t move_y = bottom_y - old_absolute_ground;
  center_piece.y += move_y;
  center_piece.box.min_y += move_y;
  center_piece.box.max_y += move_y;
  const int32_t village_ground_y = bottom_y;

  struct Queued {
    JPiece piece;
    std::shared_ptr<JFree> free;
    int32_t depth;
  };
  std::vector<JPiece> assembled;
  assembled.push_back(center_piece);

  WgPieceBox bounds;
  bounds.min_x = box_center_x - 80;
  bounds.max_x = box_center_x + 80;
  bounds.min_z = box_center_z - 80;
  bounds.max_z = box_center_z + 80;
  bounds.min_y = std::max(village_ground_y - 80, kWgMinY);
  bounds.max_y = std::min(village_ground_y + 80, kWgMinY + kWgHeight - 1);
  auto context_free = std::make_shared<JFree>();
  context_free->occupied.push_back(center_piece.box);
  std::deque<Queued> queue;
  queue.push_back(Queued{center_piece, context_free, 0});

  const auto free_contains = [&](const std::shared_ptr<JFree>& free, const WgPieceBox& box) {
    if (!jbox_inside(bounds, box))
      return false;
    for (const WgPieceBox& occupied : free->occupied)
      if (jbox_intersects(box, occupied))
        return false;
    return true;
  };

  while (!queue.empty() && assembled.size() < WgVillageStart::kMaxPieces) {
    const Queued source = queue.front();
    queue.pop_front();
    const JPiece& source_piece = source.piece;
    if (source_piece.templ == nullptr)
      continue;
    auto source_free = std::make_shared<JFree>();
    source_free->occupied.push_back(source_piece.box);
    const int32_t source_box_y = source_piece.box.min_y;
    int32_t source_jigsaw_base_height = std::numeric_limits<int32_t>::min();

    bool placed_for_source = false;
    const std::vector<JigsawInfo> source_jigsaws =
        shuffled_jigsaws(*source_piece.templ, source_piece.x, source_piece.y, source_piece.z,
                         source_piece.rotation, random);
    for (const JigsawInfo& source_jigsaw : source_jigsaws) {
      const int32_t target_pool = pool_index_by_name(jigsaw_string(source_jigsaw.pool));
      if (target_pool < 0)
        continue;
      const uint16_t pool = static_cast<uint16_t>(target_pool);
      if (pool_is_empty(pool) &&
          std::strcmp(jigsaw_string(source_jigsaw.pool), "minecraft:empty") != 0)
        continue;
      const int32_t fallback_pool = kWgTemplatePools[pool].fallback;
      if (fallback_pool < 0 ||
          fallback_pool >= static_cast<int32_t>(sizeof(kWgTemplatePools) /
                                                sizeof(kWgTemplatePools[0])))
        continue;
      const bool attach_inside = jbox_inside(source_piece.box,
                                             WgPieceBox{source_jigsaw.x,
                                                        source_jigsaw.y,
                                                        source_jigsaw.z,
                                                        source_jigsaw.x,
                                                        source_jigsaw.y,
                                                        source_jigsaw.z});
      const std::shared_ptr<JFree> children_free =
          attach_inside ? source_free : source.free;
      const int32_t source_local_y = source_jigsaw.y - source_box_y;
      const int32_t target_x = source_jigsaw.x + direction_step_x(source_jigsaw.front);
      const int32_t target_y = source_jigsaw.y + direction_step_y(source_jigsaw.front);
      const int32_t target_z = source_jigsaw.z + direction_step_z(source_jigsaw.front);

      std::vector<const WgPoolElementRow*> target_elements;
      if (source.depth != 6) {
        const std::vector<uint16_t> pool_order = shuffled_pool(pool, random);
        target_elements.reserve(pool_order.size());
        for (uint16_t element_index : pool_order)
          target_elements.push_back(&pool_element(pool, element_index));
      }
      const std::vector<uint16_t> fallback_order =
          shuffled_pool(static_cast<uint16_t>(fallback_pool), random);
      for (uint16_t element_index : fallback_order)
        target_elements.push_back(
            &pool_element(static_cast<uint16_t>(fallback_pool), element_index));

      if (std::getenv("PLUSMC_WG_DEBUG") != nullptr)
        std::printf("  source jig pool=%s targetPool=%d count=%zu fallback=%zu\n",
                    jigsaw_string(source_jigsaw.pool), target_pool, target_elements.size(),
                    fallback_order.size());
      bool placed = false;
      for (const WgPoolElementRow* element : target_elements) {
        const WgPoolElementRow& row = *element;
        if (row.kind == 0)
          break;
        const WgPieceTemplate* target_template = element_template(row);
        if (target_template == nullptr)
          continue;
        for (uint8_t target_rotation : shuffled_rotations(random)) {
          const std::vector<JigsawInfo> target_jigsaws =
              shuffled_jigsaws(*target_template, 0, 0, 0, target_rotation, random);
          const WgPieceBox hack_box =
              wg_piece_box(*target_template, target_rotation, 0, 0, 0);
          int32_t expand_to = 0;
          if (hack_box.max_y - hack_box.min_y + 1 <= 16) {
            for (const JigsawInfo& jigsaw : target_jigsaws) {
              const int32_t front_x = jigsaw.x + direction_step_x(jigsaw.front);
              const int32_t front_z = jigsaw.z + direction_step_z(jigsaw.front);
              if (front_x >= hack_box.min_x && front_x <= hack_box.max_x &&
                  jigsaw.y >= hack_box.min_y && jigsaw.y <= hack_box.max_y &&
                  front_z >= hack_box.min_z && front_z <= hack_box.max_z)
                continue;
              const int32_t child_pool = pool_index_by_name(jigsaw_string(jigsaw.pool));
              if (child_pool < 0)
                continue;
              const int32_t child_fallback = kWgTemplatePools[child_pool].fallback;
              expand_to = std::max(
                  expand_to, std::max(pool_max_size(static_cast<uint16_t>(child_pool)),
                                      child_fallback >= 0
                                          ? pool_max_size(static_cast<uint16_t>(child_fallback))
                                          : 0));
            }
          }
          for (const JigsawInfo& target_jigsaw : target_jigsaws) {
            if (!can_attach(source_jigsaw, target_jigsaw))
              continue;
            const int32_t raw_x = target_x - target_jigsaw.x;
            const int32_t raw_y = target_y - target_jigsaw.y;
            const int32_t raw_z = target_z - target_jigsaw.z;
            WgPieceBox target_box =
                wg_piece_box(*target_template, target_rotation, raw_x, raw_y, raw_z);
            const int32_t target_local_y = target_jigsaw.y;
            const int32_t delta_y = source_local_y - target_local_y +
                                    direction_step_y(source_jigsaw.front);
            int32_t target_box_y = 0;
            const bool source_rigid = source_piece.terrain_matching == 0;
            const bool target_rigid = row.projection == 0;
            if (source_rigid && target_rigid) {
              target_box_y = source_box_y + delta_y;
            } else {
              if (source_jigsaw_base_height == std::numeric_limits<int32_t>::min())
                source_jigsaw_base_height =
                    heights.height(source_jigsaw.x, source_jigsaw.z,
                                   WgStructureHeightmap::kWorldSurface);
              target_box_y = source_jigsaw_base_height - target_local_y;
            }
            const int32_t y_offset = target_box_y - target_box.min_y;
            const int32_t target_pos_y = raw_y + y_offset;
            target_box.min_y += y_offset;
            target_box.max_y += y_offset;
            if (expand_to > 0) {
              const int32_t new_size =
                  std::max(expand_to + 1, target_box.max_y - target_box.min_y + 1);
              target_box.max_y = std::max(target_box.max_y, target_box.min_y + new_size);
            }
            if (!free_contains(children_free, target_box)) {
              if (std::getenv("PLUSMC_WG_DEBUG") != nullptr)
                std::printf("    reject collision box %d,%d,%d..%d,%d,%d expand=%d\n",
                            target_box.min_x, target_box.min_y, target_box.min_z,
                            target_box.max_x, target_box.max_y, target_box.max_z, expand_to);
              continue;
            }
            children_free->occupied.push_back(target_box);
            JPiece target_piece;
            target_piece.templ = target_template;
            target_piece.rotation = target_rotation;
            target_piece.x = raw_x;
            target_piece.y = target_pos_y;
            target_piece.z = raw_z;
            target_piece.ground_delta =
                target_rigid ? source_piece.ground_delta - delta_y : 1;
            target_piece.processors = row.processor_list;
            target_piece.terrain_matching = row.projection;
            target_piece.box = target_box;
            if (std::getenv("PLUSMC_WG_DEBUG") != nullptr)
              std::printf("    accept %s rot=%u pos=%d,%d,%d box=%d,%d,%d..%d,%d,%d\n",
                          target_template->name, target_rotation, raw_x, target_pos_y, raw_z,
                          target_box.min_x, target_box.min_y, target_box.min_z,
                          target_box.max_x, target_box.max_y, target_box.max_z);
            assembled.push_back(target_piece);
            if (source.depth + 1 <= 6)
              queue.push_back(Queued{target_piece, children_free, source.depth + 1});
            placed = true;
            break;
          }
          if (placed)
            break;
        }
        if (placed)
          break;
      }
      if (placed) {
        placed_for_source = true;
        break;
      }
    }
    (void)placed_for_source;
  }

  start.valid = true;
  start.structure = structure;
  start.world_seed = seed;
  start.chunk_x = chunk_x;
  start.chunk_z = chunk_z;
  start.rotation = rotation;
  start.piece_count = static_cast<uint32_t>(
      std::min<size_t>(assembled.size(), WgVillageStart::kMaxPieces));
  for (uint32_t i = 0; i < start.piece_count; ++i) {
    const JPiece& piece = assembled[i];
    start.pieces[i].templ = piece.templ;
    start.pieces[i].rotation = piece.rotation;
    start.pieces[i].x = piece.x;
    start.pieces[i].y = piece.y;
    start.pieces[i].z = piece.z;
    start.pieces[i].processor_list = piece.processors;
    start.pieces[i].terrain_matching = piece.terrain_matching;
  }
  return start;
}

uint32_t wg_place_village(Chunk& chunk, const WgVillageStart& start,
                          WgStructureHeights& heights) {
  if (!start.valid)
    return 0;
  const int32_t base_x = chunk.x * 16;
  const int32_t base_z = chunk.z * 16;
  uint32_t changed = 0;

  const auto apply_rules = [&](const WgState& original, uint16_t processor_list, int32_t world_x,
                               int32_t world_y, int32_t world_z,
                               const BlockStateKey& world_state) -> BlockStateKey {
    BlockStateKey state{original.name, original.properties};
    if (processor_list == 0xFFFF ||
        processor_list >= sizeof(kWgPieceProcessorLists) / sizeof(kWgPieceProcessorLists[0]))
      return state;
    const WgPieceProcessorList& list = kWgPieceProcessorLists[processor_list];
    WgLegacyRandom random(wg_mth_get_seed(world_x, world_y, world_z));
    for (uint16_t i = 0; i < list.rule_count; ++i) {
      const WgPieceProcessorRule& rule = kWgPieceProcessorRules[list.rule_offset + i];
      bool input_match = false;
      const char* input = jigsaw_string(rule.input);
      if (rule.input_kind == 0 || rule.input_kind == 1) {
        input_match = state.name == input;
        if (input_match && rule.input_kind == 1)
          input_match = random.next_float() < rule.probability;
      } else if (rule.input_kind == 2) {
        if (std::strcmp(input, "minecraft:doors") == 0)
          input_match = state.name.size() >= 5 &&
                        state.name.compare(state.name.size() - 5, 5, "_door") == 0;
      } else {
        input_match = state.name == input;
      }
      if (!input_match)
        continue;
      if (rule.location_kind == 1 &&
          world_state.name != jigsaw_string(rule.location))
        continue;
      const WgState& output = kWgPieceStates[rule.output_state];
      state.name = output.name;
      state.properties = output.properties;
      break;
    }
    return state;
  };

  const auto final_state_for = [&](const WgPieceTemplate& templ, int32_t local_x, int32_t local_y,
                                   int32_t local_z) -> const char* {
    for (uint32_t i = 0; i < templ.jigsaw_count; ++i) {
      const WgPieceJigsaw& jigsaw = kWgPieceJigsaws[templ.jigsaw_offset + i];
      if (jigsaw.x == local_x && jigsaw.y == local_y && jigsaw.z == local_z)
        return kWgJigsawFinalStates[jigsaw.final_state];
    }
    return nullptr;
  };

  for (uint32_t piece_index = 0; piece_index < start.piece_count; ++piece_index) {
    const WgJigsawPiece& piece = start.pieces[piece_index];
    if (piece.templ == nullptr || piece.templ->palette_count == 0)
      continue;
    const WgPieceTemplate& templ = *piece.templ;
    WgLegacyRandom palette_random(wg_mth_get_seed(piece.x, piece.y, piece.z));
    const uint32_t palette_index = static_cast<uint32_t>(
        palette_random.next_int(static_cast<int32_t>(templ.palette_count)));
    const WgPiecePalette& palette = kWgPiecePalettes[templ.palette_offset + palette_index];
    for (uint32_t i = 0; i < templ.block_count; ++i) {
      const WgPieceBlock& block = kWgPieceBlocks[templ.block_offset + i];
      const WgState& palette_state =
          kWgPieceStates[kWgPiecePaletteStates[palette.state_offset + block.state]];
      const XZ offset = rotate_pivot(block.x, block.z, piece.rotation, templ.pivot_x,
                                     templ.pivot_z);
      const int32_t world_x = piece.x + offset.x;
      const int32_t world_z = piece.z + offset.z;
      const int32_t world_y = piece.y + block.y;
      if (world_x < base_x || world_x >= base_x + 16 || world_z < base_z ||
          world_z >= base_z + 16 || world_y < kMinY || world_y >= kMinY + kHeight)
        continue;
      if (std::strcmp(palette_state.name, "minecraft:structure_block") == 0)
        continue;
      if (std::strcmp(palette_state.name, "minecraft:jigsaw") == 0) {
        const char* final_state =
            final_state_for(templ, block.x, block.y, block.z);
        if (final_state == nullptr || std::strcmp(final_state, "minecraft:structure_void") == 0)
          continue;
        // `final_state` is `name[props]`; parse the bracket form.
        std::string text(final_state);
        BlockStateKey key{text, ""};
        const size_t bracket = text.find('[');
        if (bracket != std::string::npos && text.back() == ']') {
          key.name = text.substr(0, bracket);
          key.properties = text.substr(bracket + 1, text.size() - bracket - 2);
        }
        if (piece.terrain_matching != 0)
          key = apply_rules(palette_state, piece.processor_list, world_x, world_y, world_z,
                            chunk.block_state_at(world_x - base_x, world_y, world_z - base_z));
        if (chunk.set_block_state(world_x - base_x, world_y, world_z - base_z, key))
          ++changed;
        continue;
      }
      // Vanilla reads the world state at the block's unadjusted `pos` for every
      // processor, whatever `GravityProcessor` later does to the y, so the
      // terrain-matching and ordinary pieces read the same cell here; only
      // `final_y` below depends on `terrain_matching`.
      BlockStateKey state = apply_rules(palette_state, piece.processor_list, world_x, world_y,
                                        world_z,
                                        chunk.block_state_at(world_x - base_x, world_y,
                                                             world_z - base_z));
      state.properties = wg_piece_rotate_properties(state.properties, piece.rotation);
      int32_t final_y = world_y;
      if (piece.terrain_matching != 0)
        final_y = heights.height(world_x, world_z, WgStructureHeightmap::kWorldSurface) + block.y;
      if (final_y < kMinY || final_y >= kMinY + kHeight)
        continue;
      if (chunk.set_block_state(world_x - base_x, final_y, world_z - base_z, state))
        ++changed;
    }
  }
  return changed;
}


WgRuinedPortalStart wg_ruined_portal_start(int64_t seed, int32_t chunk_x, int32_t chunk_z,
                                           WgClimateSampler& sampler,
                                           WgStructureHeights& heights) {
  WgRuinedPortalStart start;
  const WgStructureSet* set = wg_structure_set_by_name("minecraft:ruined_portals");
  if (set == nullptr || !wg_structure_is_chunk(seed, *set, chunk_x, chunk_z))
    return start;

  WgLegacyRandom context(0);
  seed_large_feature(context, seed, chunk_x, chunk_z);

  // `Structure.generate`'s weighted member pick.
  const WgStructure* structure = nullptr;
  int32_t total = 0;
  for (uint32_t i = 0; i < set->entry_count; ++i)
    total += static_cast<int32_t>(kWgStructureSetEntries[set->entry_offset + i].weight);
  if (total <= 0)
    return start;
  int32_t choice = context.next_int(total);
  for (uint32_t i = 0; i < set->entry_count; ++i) {
    const WgStructureSetEntry& entry = kWgStructureSetEntries[set->entry_offset + i];
    choice -= static_cast<int32_t>(entry.weight);
    if (choice >= 0)
      continue;
    structure = wg_structure_by_name(entry.structure);
    break;
  }
  if (structure == nullptr)
    return start;

  // The structure's own context random starts here; the set pick above used the
  // same `setLargeFeatureSeed` stream in vanilla's `Structure.generate`.
  WgLegacyRandom random(0);
  seed_large_feature(random, seed, chunk_x, chunk_z);

  const WgRuinedPortalConfig* config = nullptr;
  for (const WgRuinedPortalConfig& candidate : kWgRuinedPortalConfigs) {
    if (std::strcmp(candidate.name, structure->name) == 0) {
      config = &candidate;
      break;
    }
  }
  if (config == nullptr || config->setup_count == 0)
    return start;
  const WgRuinedPortalSetup* setup = nullptr;
  if (config->setup_count == 1) {
    setup = &kWgRuinedPortalSetups[config->setup_offset];
  } else {
    float weight = 0.0f;
    for (uint16_t i = 0; i < config->setup_count; ++i)
      weight += kWgRuinedPortalSetups[config->setup_offset + i].weight;
    float pick = random.next_float();
    for (uint16_t i = 0; i < config->setup_count; ++i) {
      const WgRuinedPortalSetup& candidate = kWgRuinedPortalSetups[config->setup_offset + i];
      pick -= candidate.weight / weight;
      if (pick < 0.0f) {
        setup = &candidate;
        break;
      }
    }
    if (setup == nullptr)
      setup = &kWgRuinedPortalSetups[config->setup_offset + config->setup_count - 1];
  }

  bool air_pocket = false;
  if (setup->air_pocket == 1.0f)
    air_pocket = true;
  else if (setup->air_pocket > 0.0f)
    air_pocket = random.next_float() < setup->air_pocket;

  const bool giant = random.next_float() < 0.05f;
  const char* template_name =
      giant ? kGiantPortalTemplates[random.next_int(3)]
            : kPortalTemplates[random.next_int(10)];
  const WgPieceTemplate* templ = wg_piece_template_by_name(template_name);
  if (templ == nullptr)
    return start;
  const uint32_t rotation = static_cast<uint32_t>(random.next_int(4));
  const uint8_t mirror = random.next_float() < 0.5f ? 0 : 1;
  const int32_t pivot_x = templ->size_x / 2;
  const int32_t pivot_z = templ->size_z / 2;

  const int32_t base_x = chunk_x * 16;
  const int32_t base_z = chunk_z * 16;
  const int32_t y_span = templ->size_y;
  PortalXZ corner0 = portal_transform(0, 0, rotation, mirror, pivot_x, pivot_z);
  PortalXZ corner1 = portal_transform(templ->size_x - 1, templ->size_z - 1, rotation, mirror,
                                      pivot_x, pivot_z);
  const int32_t min_x = base_x + std::min(corner0.x, corner1.x);
  const int32_t max_x = base_x + std::max(corner0.x, corner1.x);
  const int32_t min_z = base_z + std::min(corner0.z, corner1.z);
  const int32_t max_z = base_z + std::max(corner0.z, corner1.z);
  const int32_t center_x = (min_x + max_x) / 2;
  const int32_t center_z = (min_z + max_z) / 2;
  const auto height_type = setup->placement == 2 ? WgStructureHeightmap::kOceanFloor
                                                 : WgStructureHeightmap::kWorldSurface;
  const int32_t surface_y = heights.height(center_x, center_z, height_type) - 1;

  int32_t projected = surface_y;
  if (setup->placement == 5) { // in_nether
    if (air_pocket)
      projected = portal_random_between(random, 32, 100);
    else if (random.next_float() < 0.5f)
      projected = portal_random_between(random, 27, 29);
    else
      projected = portal_random_between(random, 29, 100);
  } else if (setup->placement == 3) { // in_mountain
    const int32_t max_y = surface_y - y_span;
    projected = 70 < max_y ? portal_random_between(random, 70, max_y) : max_y;
  } else if (setup->placement == 4) { // underground
    const int32_t max_y = surface_y - y_span;
    projected = -49 < max_y ? portal_random_between(random, -49, max_y) : max_y;
  } else if (setup->placement == 1) { // partly_buried
    projected = surface_y - y_span + portal_random_between(random, 2, 8);
  }
  const int32_t min_y = -49;
  for (; projected > min_y; --projected) {
    int32_t solid = 0;
    const int32_t xs[4] = {min_x, max_x, min_x, max_x};
    const int32_t zs[4] = {min_z, min_z, max_z, max_z};
    for (int32_t i = 0; i < 4; ++i) {
      const int32_t first_free = heights.height(xs[i], zs[i], height_type);
      if (projected >= first_free)
        continue;
      if (++solid == 3)
        break;
    }
    if (solid >= 3)
      break;
  }

  start.valid = true;
  start.structure = structure;
  start.world_seed = seed;
  start.chunk_x = chunk_x;
  start.chunk_z = chunk_z;
  start.templ = templ;
  start.rotation = rotation;
  start.mirror = mirror;
  start.placement = setup->placement;
  start.cold = setup->cold;
  start.air_pocket = air_pocket ? 1 : 0;
  start.overgrown = setup->overgrown;
  start.vines = setup->vines;
  start.blackstone = setup->blackstone;
  start.mossiness = setup->mossiness;
  start.x = base_x;
  start.y = projected;
  start.z = base_z;
  start.pivot_x = pivot_x;
  start.pivot_z = pivot_z;
  start.min_x = min_x;
  start.max_x = max_x;
  start.min_z = min_z;
  start.max_z = max_z;
  start.min_y = projected;
  start.max_y = projected + templ->size_y - 1;
  return start;
}

uint32_t wg_place_ruined_portal(Chunk& chunk, const WgRuinedPortalStart& start,
                                 WgStructureHeights& heights) {
  if (!start.valid || start.templ == nullptr)
    return 0;
  const WgPieceTemplate& templ = *start.templ;
  if (templ.palette_count == 0)
    return 0;
  const int32_t base_x = chunk.x * 16;
  const int32_t base_z = chunk.z * 16;
  WgLegacyRandom random(wg_mth_get_seed(start.x, start.y, start.z));
  WgLegacyRandom palette_random(wg_mth_get_seed(start.x, start.y, start.z));
  const uint32_t palette_index = static_cast<uint32_t>(
      palette_random.next_int(static_cast<int32_t>(templ.palette_count)));
  const WgPiecePalette& palette = kWgPiecePalettes[templ.palette_offset + palette_index];

  struct Pending {
    int32_t x, y, z;
    BlockStateKey state;
  };
  std::vector<Pending> pending;
  for (uint32_t i = 0; i < templ.block_count; ++i) {
    const WgPieceBlock& block = kWgPieceBlocks[templ.block_offset + i];
    const WgState& state =
        kWgPieceStates[kWgPiecePaletteStates[palette.state_offset + block.state]];
    const PortalXZ offset = portal_transform(block.x, block.z, start.rotation, start.mirror,
                                              start.pivot_x, start.pivot_z);
    const int32_t world_x = start.x + offset.x;
    const int32_t world_y = start.y + block.y;
    const int32_t world_z = start.z + offset.z;
    if (world_x < base_x || world_x >= base_x + 16 || world_z < base_z ||
        world_z >= base_z + 16 || world_y < kMinY || world_y >= kMinY + kHeight)
      continue;
    if (block.marker != 0)
      continue;
    if (std::strcmp(state.name, "minecraft:structure_block") == 0)
      continue;
    if (is_air_state(BlockStateKey{state.name, ""}) && (start.air_pocket == 0))
      continue;

    BlockStateKey key{state.name, state.properties};
    if (start.mirror != 0)
      key.properties = mirror_front_back(key.properties);
    key.properties = wg_piece_rotate_properties(key.properties, start.rotation);

    // `RuleProcessor`: gold 30%, lava/magma per placement, netherrack 7%.
    WgLegacyRandom rule_random(wg_mth_get_seed(world_x, world_y, world_z));
    if (key.name == "minecraft:gold_block" && rule_random.next_float() < 0.3f) {
      key = BlockStateKey{"minecraft:air", ""};
    } else if (key.name == "minecraft:lava") {
      if (start.placement == 2)
        key = BlockStateKey{"minecraft:magma_block", ""};
      else if (start.cold != 0)
        key = BlockStateKey{"minecraft:netherrack", ""};
      else if (rule_random.next_float() < 0.2f)
        key = BlockStateKey{"minecraft:magma_block", ""};
    } else if (start.cold == 0 && key.name == "minecraft:netherrack" &&
               rule_random.next_float() < 0.07f) {
      key = BlockStateKey{"minecraft:magma_block", ""};
    }

    key = portal_age_block(key, start.mossiness, rule_random);
    if (start.blackstone != 0) {
      const std::string replaced = stone_bricks_for_blackstone(key.name);
      if (replaced != key.name) {
        const std::string old_props = key.properties;
        key.name = replaced;
        if (key.name.find("_stairs") != std::string::npos)
          key.properties = old_props;
        else if (key.name.find("_slab") != std::string::npos) {
          key.properties = "type=bottom,waterlogged=false";
          for (const auto& [k, v] : parse_properties(old_props))
            if (k == "type")
              key.properties = "type=" + v + ",waterlogged=false";
        } else {
          key.properties.clear();
        }
      }
    }
    // `ProtectedBlockProcessor`: a cell the feature stage may not replace is
    // dropped entirely.
    if (portal_protected_block(chunk.block_state_at(world_x - base_x, world_y,
                                                    world_z - base_z).name))
      continue;
    // `LavaSubmergedBlockProcessor`: a non-full block placed into lava becomes
    // lava again. The pieces' full cubes are the stone-family blocks; stairs,
    // slabs, walls, fences and bars are not.
    const BlockStateKey current = chunk.block_state_at(world_x - base_x, world_y,
                                                       world_z - base_z);
    if (current.name == "minecraft:lava" &&
        (portal_is_stairs(key.name) || portal_is_slab(key.name) || portal_is_wall(key.name) ||
         key.name == "minecraft:iron_bars" || key.name == "minecraft:iron_chain"))
      key = BlockStateKey{"minecraft:lava", ""};
    pending.push_back(Pending{world_x, world_y, world_z, std::move(key)});
  }

  uint32_t changed = 0;
  for (const Pending& block : pending)
    if (chunk.set_block_state(block.x - base_x, block.y, block.z - base_z, block.state))
      ++changed;

  // `spreadNetherrack`, the drip columns, vines and leaves. The pass runs over
  // the piece's box only, like `postProcess`'s `getBoundingBox` loop.
  const bool follow_ground = start.placement == 0 || start.placement == 2;
  const int32_t center_x = (start.min_x + start.max_x) / 2;
  const int32_t center_z = (start.min_z + start.max_z) / 2;
  constexpr float kProbability[] = {1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f,
                                    0.9f, 0.9f, 0.8f, 0.7f, 0.6f, 0.4f, 0.2f};
  const int32_t max_distance = 14;
  const int32_t average_width = (start.max_x - start.min_x + start.max_z - start.min_z) / 2;
  const int32_t distance_adjustment = random.next_int(std::max(1, 8 - average_width / 2));
  for (int32_t x = center_x - max_distance; x <= center_x + max_distance; ++x) {
    for (int32_t z = center_z - max_distance; z <= center_z + max_distance; ++z) {
      const int32_t distance = std::abs(x - center_x) + std::abs(z - center_z);
      const int32_t adjusted = std::max(0, distance + distance_adjustment);
      if (adjusted >= max_distance)
        continue;
      if (!(random.next_double() < kProbability[adjusted]))
        continue;
      const int32_t surface = heights.height(x, z, WgStructureHeightmap::kWorldSurface) - 1;
      const int32_t y = follow_ground ? surface : std::min(start.min_y, surface);
      if (std::abs(y - start.min_y) > 3)
        continue;
      if (x < base_x || x >= base_x + 16 || z < base_z || z >= base_z + 16 ||
          y < kMinY || y >= kMinY + kHeight)
        continue;
      const BlockStateKey current = chunk.block_state_at(x - base_x, y, z - base_z);
      if (current.name == "minecraft:air" || current.name == "minecraft:obsidian" ||
          current.name == "minecraft:lava" || portal_protected_block(current.name))
        continue;
      const BlockStateKey netherrack{
          "minecraft:netherrack", ""};
      if (chunk.set_block_state(x - base_x, y, z - base_z, netherrack))
        ++changed;
      if (start.overgrown != 0 && random.next_float() < 0.5f) {
        if (y + 1 < kMinY + kHeight &&
            chunk.block_state_at(x - base_x, y + 1, z - base_z).name == "minecraft:air") {
          if (chunk.set_block_state(x - base_x, y + 1, z - base_z,
                                    BlockStateKey{"minecraft:jungle_leaves", "persistent=true"}))
            ++changed;
        }
      }
      int32_t drip_y = y - 1;
      for (int32_t cap = 8; cap > 0 && random.next_float() < 0.5f; --cap) {
        if (drip_y < kMinY || chunk.block_state_at(x - base_x, drip_y, z - base_z).name !=
                                  "minecraft:air")
          break;
        const bool magma = start.cold == 0 && random.next_float() < 0.07f;
        if (chunk.set_block_state(x - base_x, drip_y, z - base_z,
                                  BlockStateKey{magma ? "minecraft:magma_block"
                                                      : "minecraft:netherrack",
                                                ""}))
          ++changed;
        --drip_y;
      }
    }
  }
  return changed;
}


WgOceanRuinStart wg_ocean_ruin_start(int64_t seed, int32_t chunk_x, int32_t chunk_z,
                                     WgClimateSampler& sampler, WgStructureHeights& heights) {
  WgOceanRuinStart start;
  const WgStructureSet* set = wg_structure_set_by_name("minecraft:ocean_ruins");
  if (set == nullptr || !wg_structure_is_chunk(seed, *set, chunk_x, chunk_z))
    return start;

  const int32_t center_x = chunk_x * 16 + 8;
  const int32_t center_z = chunk_z * 16 + 8;
  const int32_t center_y =
      heights.height(center_x, center_z, WgStructureHeightmap::kOceanFloor) - 1;
  WgLegacyRandom context(0);
  seed_large_feature(context, seed, chunk_x, chunk_z);
  const uint32_t rotation = static_cast<uint32_t>(context.next_int(4));
  // The set carries both members; `Structure.generate` picks the first one
  // whose biome set accepts the centre column, then `StructureStart` keeps
  // that structure. The generated tables preserve the registry order.
  const WgStructure* structure = nullptr;
  const WgOceanRuinConfig* cfg = nullptr;
  for (uint32_t i = 0; i < set->entry_count; ++i) {
    const WgStructureSetEntry& entry = kWgStructureSetEntries[set->entry_offset + i];
    const WgStructure* candidate = wg_structure_by_name(entry.structure);
    if (candidate == nullptr)
      continue;
    if (!wg_structure_start_biome_is_valid(sampler, *candidate, center_x, center_y, center_z))
      continue;
    structure = candidate;
    cfg = (std::strcmp(candidate->name, "minecraft:ocean_ruin_cold") == 0)
              ? &kWgOceanRuinConfigs[0]
              : &kWgOceanRuinConfigs[1];
    break;
  }
  if (structure == nullptr || cfg == nullptr)
    return start;

  const bool large = context.next_float() <= cfg->large_probability;
  start.valid = true;
  start.structure = structure;
  start.world_seed = seed;
  start.chunk_x = chunk_x;
  start.chunk_z = chunk_z;
  start.cold = cfg->cold;
  start.large = large ? 1 : 0;
  const int32_t x = chunk_x * 16;
  const int32_t z = chunk_z * 16;
  add_ocean_piece(start, context, *cfg, x, 90, z, rotation, large, large ? 0.9f : 0.8f);

  if (!large || context.next_float() > cfg->cluster_probability)
    return start;

  // `OceanRuinPieces.addClusterRuins`.
  const OceanXZ parent_corner = ocean_transform(15, 15, rotation);
  const int32_t parent_min_x = std::min(x, x + parent_corner.x);
  const int32_t parent_max_x = std::max(x, x + parent_corner.x);
  const int32_t parent_min_z = std::min(z, z + parent_corner.z);
  const int32_t parent_max_z = std::max(z, z + parent_corner.z);
  const int32_t bottom_min_x = parent_min_x;
  const int32_t bottom_min_z = parent_min_z;

  std::array<std::pair<int32_t, int32_t>, 8> positions{};
  positions[0] = {-16 + ocean_next_int(context, 1, 8), 16 + ocean_next_int(context, 1, 7)};
  positions[1] = {-16 + ocean_next_int(context, 1, 8), ocean_next_int(context, 1, 7)};
  positions[2] = {-16 + ocean_next_int(context, 1, 8), -16 + ocean_next_int(context, 4, 8)};
  positions[3] = {ocean_next_int(context, 1, 7), 16 + ocean_next_int(context, 1, 7)};
  positions[4] = {ocean_next_int(context, 1, 7), -16 + ocean_next_int(context, 4, 6)};
  positions[5] = {16 + ocean_next_int(context, 1, 7), 16 + ocean_next_int(context, 3, 8)};
  positions[6] = {16 + ocean_next_int(context, 1, 7), ocean_next_int(context, 1, 7)};
  positions[7] = {16 + ocean_next_int(context, 1, 7), -16 + ocean_next_int(context, 4, 8)};
  for (auto& position : positions) {
    position.first += bottom_min_x;
    position.second += bottom_min_z;
  }
  std::vector<std::pair<int32_t, int32_t>> available(positions.begin(), positions.end());
  const int32_t ruins = ocean_next_int(context, 4, 8);
  for (int32_t i = 0; i < ruins && !available.empty(); ++i) {
    const int32_t index = context.next_int(static_cast<int32_t>(available.size()));
    const auto [pos_x, pos_z] = available[static_cast<size_t>(index)];
    available.erase(available.begin() + index);
    const uint32_t next_rotation = static_cast<uint32_t>(context.next_int(4));
    const OceanXZ corner = ocean_transform(5, 6, next_rotation);
    const int32_t next_x = pos_x + corner.x;
    const int32_t next_z = pos_z + corner.z;
    const int32_t next_min_x = std::min(pos_x, next_x);
    const int32_t next_max_x = std::max(pos_x, next_x);
    const int32_t next_min_z = std::min(pos_z, next_z);
    const int32_t next_max_z = std::max(pos_z, next_z);
    if (next_max_x >= parent_min_x && next_min_x <= parent_max_x && next_max_z >= parent_min_z &&
        next_min_z <= parent_max_z)
      continue;
    add_ocean_piece(start, context, *cfg, pos_x, 90, pos_z, next_rotation, false, 0.8f);
  }
  return start;
}

uint32_t wg_place_ocean_ruin(Chunk& chunk, const WgOceanRuinStart& start,
                              WgStructureHeights& heights) {
  if (!start.valid)
    return 0;
  const int32_t base_x = chunk.x * 16;
  const int32_t base_z = chunk.z * 16;
  uint32_t changed = 0;
  struct Pending {
    int32_t x, y, z;
    BlockStateKey state;
  };
  struct Marker {
    int32_t x, y, z;
    std::string metadata;
  };

  for (uint32_t piece_index = 0; piece_index < start.piece_count; ++piece_index) {
    const WgOceanRuinPiece& piece = start.pieces[piece_index];
    if (piece.templ == nullptr || piece.templ->palette_count == 0)
      continue;
    const int32_t y =
        heights.height(piece.x, piece.z, WgStructureHeightmap::kOceanFloor);
    WgLegacyRandom palette_random(wg_mth_get_seed(piece.x, y, piece.z));
    const uint32_t palette_index = static_cast<uint32_t>(
        palette_random.next_int(static_cast<int32_t>(piece.templ->palette_count)));
    const WgPiecePalette& palette =
        kWgPiecePalettes[piece.templ->palette_offset + palette_index];

    std::vector<Pending> pending;
    std::vector<Marker> markers;
    for (uint32_t i = 0; i < piece.templ->block_count; ++i) {
      const WgPieceBlock& block = kWgPieceBlocks[piece.templ->block_offset + i];
      const WgState& state =
          kWgPieceStates[kWgPiecePaletteStates[palette.state_offset + block.state]];
      const XZ offset = rotate_pivot(block.x, block.z, piece.rotation, piece.templ->pivot_x,
                                     piece.templ->pivot_z);
      const int32_t world_x = piece.x + offset.x;
      const int32_t world_y = y + block.y;
      const int32_t world_z = piece.z + offset.z;
      if (block.marker != 0) {
        if (world_x >= base_x && world_x < base_x + 16 && world_z >= base_z &&
            world_z < base_z + 16)
          markers.push_back(
              Marker{world_x, world_y, world_z, kWgPieceMarkers[block.marker - 1]});
        continue;
      }
      if (std::strcmp(state.name, "minecraft:structure_block") == 0)
        continue;
      if (is_air_state(BlockStateKey{state.name, ""}))
        continue;
      if (world_x < base_x || world_x >= base_x + 16 || world_z < base_z ||
          world_z >= base_z + 16 || world_y < kMinY || world_y >= kMinY + kHeight)
        continue;
      // `BlockRotProcessor`: a fresh `RandomSource.create(Mth.getSeed(pos))` per
      // cell, skipped when the draw is above the integrity.
      WgLegacyRandom rot_random(wg_mth_get_seed(world_x, world_y, world_z));
      if (rot_random.next_float() > piece.integrity)
        continue;
      std::string properties = wg_piece_rotate_properties(state.properties, piece.rotation);
      pending.push_back(Pending{world_x, world_y, world_z,
                                BlockStateKey{state.name, std::move(properties)}});
    }

    // `CappedProcessor` around the suspicious-block rule: shuffle every
    // processed cell, then replace at most five sand/gravel cells.
    WgLegacyRandom capped_random(wg_mth_get_seed(piece.x, y, piece.z));
    std::vector<uint32_t> order(pending.size());
    for (uint32_t i = 0; i < order.size(); ++i)
      order[i] = i;
    for (size_t i = order.size(); i > 1; --i) {
      const size_t swap = static_cast<size_t>(capped_random.next_int(static_cast<int32_t>(i)));
      std::swap(order[i - 1], order[swap]);
    }
    int32_t replaced = 0;
    const char* suspicious_name = piece.cold ? "minecraft:suspicious_gravel"
                                             : "minecraft:suspicious_sand";
    const char* candidate_name = piece.cold ? "minecraft:gravel" : "minecraft:sand";
    const char* archaeology = piece.cold ? "minecraft:archaeology/ocean_ruin_cold"
                                        : "minecraft:archaeology/ocean_ruin_warm";
    for (uint32_t index : order) {
      if (replaced >= 5)
        break;
      Pending& block = pending[index];
      if (block.state.name != candidate_name)
        continue;
      block.state.name = suspicious_name;
      add_brushable_loot(chunk, block.x, block.y, block.z, archaeology, start.world_seed);
      ++replaced;
    }

    for (const Pending& block : pending) {
      if (chunk.set_block_state(block.x - base_x, block.y, block.z - base_z, block.state))
        ++changed;
    }

    for (const Marker& marker : markers) {
      const int32_t local_x = marker.x - base_x;
      const int32_t local_z = marker.z - base_z;
      if (marker.metadata == "chest") {
        const bool waterlogged =
            chunk.block_state_at(local_x, marker.y, local_z).name == "minecraft:water";
        const BlockStateKey chest{
            "minecraft:chest",
            std::string("facing=north,type=single,waterlogged=") +
                (waterlogged ? "true" : "false")};
        if (chunk.set_block_state(local_x, marker.y, local_z, chest)) {
          ++changed;
          add_chest_loot(chunk, marker.x, marker.y, marker.z,
                         piece.large ? "minecraft:chests/underwater_ruin_big"
                                     : "minecraft:chests/underwater_ruin_small",
                         start.world_seed);
        }
      } else if (marker.metadata == "drowned") {
        const BlockStateKey state{marker.y > 63 ? "minecraft:air" : "minecraft:water", ""};
        if (chunk.set_block_state(local_x, marker.y, local_z, state))
          ++changed;
      }
    }
  }
  return changed;
}


uint32_t wg_place_desert_pyramid(Chunk& chunk, const WgDesertPyramidStart& start,
                                  WgStructureHeights& heights) {
  (void)heights;
  if (!start.valid)
    return 0;
  const int32_t base_min_x = start.min_x;
  const int32_t base_max_x = start.max_x;
  const int32_t base_min_z = start.min_z;
  const int32_t base_max_z = start.max_z;
  // `updateHeightPositionToLowestGroundHeight(level, -random.nextInt(3))`.
  WgLegacyRandom placement_random(wg_mth_get_seed(start.x, 64, start.z));
  const int32_t base_y = start.ground_y - placement_random.next_int(3);
  ScatteredWriter writer(chunk, start.direction, base_min_x, base_max_x, base_min_z, base_max_z,
                         base_y);

  const BlockStateKey air{"minecraft:air", ""};
  const BlockStateKey sand = sand_state();
  const BlockStateKey sandstone = sandstone_state();
  const BlockStateKey cut = cut_sandstone_state();
  const BlockStateKey chiseled = chiseled_sandstone_state();
  const BlockStateKey orange = orange_terracotta_state();
  const BlockStateKey blue = blue_terracotta_state();

  writer.generate_box(0, -4, 0, 20, 0, 20, sandstone, sandstone);
  for (int32_t pos = 1; pos <= 9; ++pos) {
    writer.generate_box(pos, pos, pos, 20 - pos, pos, 20 - pos, sandstone, sandstone);
    writer.generate_box(pos + 1, pos, pos + 1, 19 - pos, pos, 19 - pos, air, air);
  }
  for (int32_t x = 0; x < 21; ++x)
    for (int32_t z = 0; z < 21; ++z)
      writer.fill_column_down(sandstone, x, -5, z);

  const BlockStateKey north = sandstone_stairs_state("north");
  const BlockStateKey south = sandstone_stairs_state("south");
  const BlockStateKey east = sandstone_stairs_state("east");
  const BlockStateKey west = sandstone_stairs_state("west");
  writer.generate_box(0, 0, 0, 4, 9, 4, sandstone, air);
  writer.generate_box(1, 10, 1, 3, 10, 3, sandstone, sandstone);
  writer.place_public(north, 2, 10, 0);
  writer.place_public(south, 2, 10, 4);
  writer.place_public(east, 0, 10, 2);
  writer.place_public(west, 4, 10, 2);
  writer.generate_box(16, 0, 0, 20, 9, 4, sandstone, air);
  writer.generate_box(17, 10, 1, 19, 10, 3, sandstone, sandstone);
  writer.place_public(north, 18, 10, 0);
  writer.place_public(south, 18, 10, 4);
  writer.place_public(east, 16, 10, 2);
  writer.place_public(west, 20, 10, 2);
  writer.generate_box(8, 0, 0, 12, 4, 4, sandstone, air);
  writer.generate_box(9, 1, 0, 11, 3, 4, air, air);
  writer.place_public(cut, 9, 1, 1);
  writer.place_public(cut, 9, 2, 1);
  writer.place_public(cut, 9, 3, 1);
  writer.place_public(cut, 10, 3, 1);
  writer.place_public(cut, 11, 3, 1);
  writer.place_public(cut, 11, 2, 1);
  writer.place_public(cut, 11, 1, 1);
  writer.generate_box(4, 1, 1, 8, 3, 3, sandstone, air);
  writer.generate_box(4, 1, 2, 8, 2, 2, air, air);
  writer.generate_box(12, 1, 1, 16, 3, 3, sandstone, air);
  writer.generate_box(12, 1, 2, 16, 2, 2, air, air);
  writer.generate_box(5, 4, 5, 15, 4, 15, sandstone, sandstone);
  writer.generate_box(9, 4, 9, 11, 4, 11, air, air);
  writer.generate_box(8, 1, 8, 8, 3, 8, cut, cut);
  writer.generate_box(12, 1, 8, 12, 3, 8, cut, cut);
  writer.generate_box(8, 1, 12, 8, 3, 12, cut, cut);
  writer.generate_box(12, 1, 12, 12, 3, 12, cut, cut);
  writer.generate_box(1, 1, 5, 4, 4, 11, sandstone, sandstone);
  writer.generate_box(16, 1, 5, 19, 4, 11, sandstone, sandstone);
  writer.generate_box(6, 7, 9, 6, 7, 11, sandstone, sandstone);
  writer.generate_box(14, 7, 9, 14, 7, 11, sandstone, sandstone);
  writer.generate_box(5, 5, 9, 5, 7, 11, cut, cut);
  writer.generate_box(15, 5, 9, 15, 7, 11, cut, cut);
  writer.place_public(air, 5, 5, 10);
  writer.place_public(air, 5, 6, 10);
  writer.place_public(air, 6, 6, 10);
  writer.place_public(air, 15, 5, 10);
  writer.place_public(air, 15, 6, 10);
  writer.place_public(air, 14, 6, 10);
  writer.generate_box(2, 4, 4, 2, 6, 4, air, air);
  writer.generate_box(18, 4, 4, 18, 6, 4, air, air);
  writer.place_public(north, 2, 4, 5);
  writer.place_public(north, 2, 3, 4);
  writer.place_public(north, 18, 4, 5);
  writer.place_public(north, 18, 3, 4);
  writer.generate_box(1, 1, 3, 2, 2, 3, sandstone, sandstone);
  writer.generate_box(18, 1, 3, 19, 2, 3, sandstone, sandstone);
  writer.place_public(sandstone, 1, 1, 2);
  writer.place_public(sandstone, 19, 1, 2);
  writer.place_public(sandstone_slab_state(), 1, 2, 2);
  writer.place_public(sandstone_slab_state(), 19, 2, 2);
  writer.place_public(west, 2, 1, 2);
  writer.place_public(east, 18, 1, 2);
  writer.generate_box(4, 3, 5, 4, 3, 17, sandstone, sandstone);
  writer.generate_box(16, 3, 5, 16, 3, 17, sandstone, sandstone);
  writer.generate_box(3, 1, 5, 4, 2, 16, air, air);
  writer.generate_box(15, 1, 5, 16, 2, 16, air, air);
  for (int32_t z = 5; z <= 17; z += 2) {
    writer.place_public(cut, 4, 1, z);
    writer.place_public(chiseled, 4, 2, z);
    writer.place_public(cut, 16, 1, z);
    writer.place_public(chiseled, 16, 2, z);
  }
  writer.place_public(orange, 10, 0, 7);
  writer.place_public(orange, 10, 0, 8);
  writer.place_public(orange, 9, 0, 9);
  writer.place_public(orange, 11, 0, 9);
  writer.place_public(orange, 8, 0, 10);
  writer.place_public(orange, 12, 0, 10);
  writer.place_public(orange, 7, 0, 10);
  writer.place_public(orange, 13, 0, 10);
  writer.place_public(orange, 9, 0, 11);
  writer.place_public(orange, 11, 0, 11);
  writer.place_public(orange, 10, 0, 12);
  writer.place_public(orange, 10, 0, 13);
  writer.place_public(blue, 10, 0, 10);
  for (int32_t x = 0; x <= 20; x += 20) {
    writer.place_public(cut, x, 2, 1);
    writer.place_public(orange, x, 2, 2);
    writer.place_public(cut, x, 2, 3);
    writer.place_public(cut, x, 3, 1);
    writer.place_public(orange, x, 3, 2);
    writer.place_public(cut, x, 3, 3);
    writer.place_public(orange, x, 4, 1);
    writer.place_public(chiseled, x, 4, 2);
    writer.place_public(orange, x, 4, 3);
    writer.place_public(cut, x, 5, 1);
    writer.place_public(orange, x, 5, 2);
    writer.place_public(cut, x, 5, 3);
    writer.place_public(orange, x, 6, 1);
    writer.place_public(chiseled, x, 6, 2);
    writer.place_public(orange, x, 6, 3);
    writer.place_public(orange, x, 7, 1);
    writer.place_public(orange, x, 7, 2);
    writer.place_public(orange, x, 7, 3);
    writer.place_public(cut, x, 8, 1);
    writer.place_public(cut, x, 8, 2);
    writer.place_public(cut, x, 8, 3);
  }
  for (int32_t x = 2; x <= 18; x += 16) {
    writer.place_public(cut, x - 1, 2, 0);
    writer.place_public(orange, x, 2, 0);
    writer.place_public(cut, x + 1, 2, 0);
    writer.place_public(cut, x - 1, 3, 0);
    writer.place_public(orange, x, 3, 0);
    writer.place_public(cut, x + 1, 3, 0);
    writer.place_public(orange, x - 1, 4, 0);
    writer.place_public(chiseled, x, 4, 0);
    writer.place_public(orange, x + 1, 4, 0);
    writer.place_public(cut, x - 1, 5, 0);
    writer.place_public(orange, x, 5, 0);
    writer.place_public(cut, x + 1, 5, 0);
    writer.place_public(orange, x - 1, 6, 0);
    writer.place_public(chiseled, x, 6, 0);
    writer.place_public(orange, x + 1, 6, 0);
    writer.place_public(orange, x - 1, 7, 0);
    writer.place_public(orange, x, 7, 0);
    writer.place_public(orange, x + 1, 7, 0);
    writer.place_public(cut, x - 1, 8, 0);
    writer.place_public(cut, x, 8, 0);
    writer.place_public(cut, x + 1, 8, 0);
  }
  writer.generate_box(8, 4, 0, 12, 6, 0, cut, cut);
  writer.place_public(air, 8, 6, 0);
  writer.place_public(air, 12, 6, 0);
  writer.place_public(orange, 9, 5, 0);
  writer.place_public(chiseled, 10, 5, 0);
  writer.place_public(orange, 11, 5, 0);

  // The TNT cellar.
  writer.generate_box(8, -14, 8, 12, -11, 12, cut, cut);
  writer.generate_box(8, -10, 8, 12, -10, 12, chiseled, chiseled);
  writer.generate_box(8, -9, 8, 12, -9, 12, cut, cut);
  writer.generate_box(8, -8, 8, 12, -1, 12, sandstone, sandstone);
  writer.generate_box(9, -11, 9, 11, -1, 11, air, air);
  writer.place_public(pressure_plate_state(), 10, -11, 10);
  writer.generate_box(9, -13, 9, 11, -13, 11, tnt_state(), air);
  writer.place_public(air, 8, -11, 10);
  writer.place_public(air, 8, -10, 10);
  writer.place_public(chiseled, 7, -10, 10);
  writer.place_public(cut, 7, -11, 10);
  writer.place_public(air, 12, -11, 10);
  writer.place_public(air, 12, -10, 10);
  writer.place_public(chiseled, 13, -10, 10);
  writer.place_public(cut, 13, -11, 10);
  writer.place_public(air, 10, -11, 8);
  writer.place_public(air, 10, -10, 8);
  writer.place_public(chiseled, 10, -10, 7);
  writer.place_public(cut, 10, -11, 7);
  writer.place_public(air, 10, -11, 12);
  writer.place_public(air, 10, -10, 12);
  writer.place_public(chiseled, 10, -10, 13);
  writer.place_public(cut, 10, -11, 13);

  for (int32_t i = 0; i < 4; ++i) {
    const int32_t xo = (i == 1 ? 1 : (i == 3 ? -1 : 0)) * 2;
    const int32_t zo = (i == 0 ? -1 : (i == 2 ? 1 : 0)) * 2;
    const auto [world_x, world_z] = writer.world_xz(10 + xo, 10 + zo);
    const int32_t world_y = base_y - 11;
    const int32_t local_x = world_x - chunk.x * 16;
    const int32_t local_z = world_z - chunk.z * 16;
    if (local_x < 0 || local_x >= 16 || local_z < 0 || local_z >= 16 || world_y < kMinY)
      continue;
    if (chunk.block_state_at(local_x, world_y, local_z).name == "minecraft:chest")
      continue;
    const char* facing = reoriented_chest_facing(chunk, local_x, world_y, local_z);
    writer.place_public(BlockStateKey{"minecraft:chest",
                                      std::string("facing=") + facing +
                                          ",type=single,waterlogged=false"},
                        10 + xo, -11, 10 + zo);
    if (chunk.block_state_at(local_x, world_y, local_z).name == "minecraft:chest")
      add_chest_loot(chunk, world_x, world_y, world_z, "minecraft:chests/desert_pyramid",
                     start.world_seed);
  }

  // `addCellar` with roomCenter (16, -4, 13).
  const int32_t cx = 16;
  const int32_t cy = -4;
  const int32_t cz = 13;
  const BlockStateKey ccw = sandstone_stairs_state("east"); // rotate CCW 90 of default north
  writer.place_public(ccw, 13, -1, 17);
  writer.place_public(ccw, 14, -2, 17);
  writer.place_public(ccw, 15, -3, 17);
  const bool variant = placement_random.next_boolean();
  writer.place_public(sand, cx - 4, cy + 4, cz + 4);
  writer.place_public(sand, cx - 3, cy + 4, cz + 4);
  writer.place_public(sand, cx - 2, cy + 4, cz + 4);
  writer.place_public(sand, cx - 1, cy + 4, cz + 4);
  writer.place_public(sand, cx, cy + 4, cz + 4);
  writer.place_public(sand, cx - 2, cy + 3, cz + 4);
  writer.place_public(variant ? sand : sandstone, cx - 1, cy + 3, cz + 4);
  writer.place_public(!variant ? sand : sandstone, cx, cy + 3, cz + 4);
  writer.place_public(sand, cx - 1, cy + 2, cz + 4);
  writer.place_public(sandstone, cx, cy + 2, cz + 4);
  writer.place_public(sand, cx, cy + 1, cz + 4);
  writer.place_public(cut, cx, cy, cz);
  writer.generate_box(cx - 3, cy + 1, cz - 3, cx - 3, cy + 1, cz + 2, cut, cut, true);
  writer.generate_box(cx + 3, cy + 1, cz - 3, cx + 3, cy + 1, cz + 2, cut, cut, true);
  writer.generate_box(cx - 3, cy + 1, cz - 3, cx + 3, cy + 1, cz - 2, cut, cut, true);
  writer.generate_box(cx - 3, cy + 1, cz + 3, cx + 3, cy + 1, cz + 3, cut, cut, true);
  writer.generate_box(cx - 3, cy + 2, cz - 3, cx - 3, cy + 2, cz + 2, chiseled, chiseled, true);
  writer.generate_box(cx + 3, cy + 2, cz - 3, cx + 3, cy + 2, cz + 2, chiseled, chiseled, true);
  writer.generate_box(cx - 3, cy + 2, cz - 3, cx + 3, cy + 2, cz - 2, chiseled, chiseled, true);
  writer.generate_box(cx - 3, cy + 2, cz + 3, cx + 3, cy + 2, cz + 3, chiseled, chiseled, true);
  writer.generate_box(cx - 3, -1, cz - 3, cx - 3, -1, cz + 2, cut, cut, true);
  writer.generate_box(cx + 3, -1, cz - 3, cx + 3, -1, cz + 2, cut, cut, true);
  writer.generate_box(cx - 3, -1, cz - 3, cx + 3, -1, cz - 2, cut, cut, true);
  writer.generate_box(cx - 3, -1, cz + 3, cx + 3, -1, cz + 3, cut, cut, true);

  // `placeSandBox` and the room's decorative shell. The potential sand cells
  // are the same set `placeSand` records.
  std::vector<std::tuple<int32_t, int32_t, int32_t>> potential;
  for (int32_t y = cy + 1; y <= cy + 3; ++y)
    for (int32_t x = cx - 2; x <= cx + 2; ++x)
      for (int32_t z = cz - 2; z <= cz + 2; ++z)
        potential.emplace_back(x, y, z);
  for (const auto& [x, y, z] :
       std::initializer_list<std::tuple<int32_t, int32_t, int32_t>>{
           {cx + 3, cy + 1, cz}, {cx + 3, cy + 2, cz}, {cx - 3, cy + 1, cz},
           {cx - 3, cy + 2, cz}, {cx, cy + 1, cz + 3}, {cx, cy + 2, cz + 3},
           {cx, cy + 1, cz - 3}, {cx, cy + 2, cz - 3}})
    potential.emplace_back(x, y, z);

  // `placeCollapsedRoof` over x 14..18, z 11..15 at local y 0.
  for (int32_t x = cx - 2; x <= cx + 2; ++x)
    for (int32_t z = cz - 2; z <= cz + 2; ++z)
      writer.place_public(placement_random.next_float() < 0.33f ? sandstone : sand, x, cy + 4, z);

  writer.place_public(blue, cx, cy, cz);
  writer.place_public(orange, cx + 1, cy, cz - 1);
  writer.place_public(orange, cx + 1, cy, cz + 1);
  writer.place_public(orange, cx - 1, cy, cz - 1);
  writer.place_public(orange, cx - 1, cy, cz + 1);
  writer.place_public(orange, cx + 2, cy, cz);
  writer.place_public(orange, cx - 2, cy, cz);
  writer.place_public(orange, cx, cy, cz + 2);
  writer.place_public(orange, cx, cy, cz - 2);
  writer.place_public(orange, cx + 3, cy, cz);
  writer.place_public(cut, cx + 4, cy + 1, cz);
  writer.place_public(chiseled, cx + 4, cy + 2, cz);
  writer.place_public(orange, cx - 3, cy, cz);
  writer.place_public(cut, cx - 4, cy + 1, cz);
  writer.place_public(chiseled, cx - 4, cy + 2, cz);
  writer.place_public(orange, cx, cy, cz + 3);
  writer.place_public(orange, cx, cy, cz - 3);
  writer.place_public(cut, cx, cy + 1, cz - 4);
  writer.place_public(chiseled, cx, -2, cz - 4);

  // `afterPlace`: one suspicious cell at the collapsed-roof pick, then the
  // shuffled potential set, `nextInt(5, 8)` of it suspicious and the rest sand.
  const int32_t base_x = chunk.x * 16;
  const int32_t base_z = chunk.z * 16;
  const auto inside_chunk = [&](int32_t world_x, int32_t world_z) {
    return world_x >= base_x && world_x < base_x + 16 && world_z >= base_z &&
           world_z < base_z + 16;
  };
  WgLegacyRandom roof_random(wg_mth_get_seed(start.x + cx - 2, base_y, start.z + cz - 2));
  const int32_t roof_x = cx - 2 + roof_random.next_int(5);
  const int32_t roof_z = cz - 2 + roof_random.next_int(5);
  const auto [roof_world_x, roof_world_z] = writer.world_xz(roof_x, roof_z);
  if (inside_chunk(roof_world_x, roof_world_z)) {
    const int32_t roof_y = base_y + cy + 4;
    if (chunk.set_block_state(roof_world_x - base_x, roof_y, roof_world_z - base_z,
                              BlockStateKey{"minecraft:suspicious_sand", ""}))
      add_brushable_loot(chunk, roof_world_x, roof_y, roof_world_z,
                         "minecraft:archaeology/desert_pyramid", start.world_seed);
  }

  std::vector<std::tuple<int32_t, int32_t, int32_t>> unique;
  for (const auto& local : potential) {
    const auto [world_x, world_z] =
        writer.world_xz(std::get<0>(local), std::get<2>(local));
    const int32_t world_y = base_y + std::get<1>(local);
    if (!inside_chunk(world_x, world_z))
      continue;
    unique.emplace_back(world_x, world_y, world_z);
  }
  std::sort(unique.begin(), unique.end());
  unique.erase(std::unique(unique.begin(), unique.end()), unique.end());
  WgLegacyRandom pick_random(wg_mth_get_seed((start.min_x + start.max_x) / 2,
                                             (base_y - 4),
                                             (start.min_z + start.max_z) / 2));
  for (size_t i = unique.size(); i > 1; --i) {
    const size_t swap = static_cast<size_t>(pick_random.next_int(static_cast<int32_t>(i)));
    std::swap(unique[i - 1], unique[swap]);
  }
  const int32_t suspicious_count =
      std::min<int32_t>(static_cast<int32_t>(unique.size()), 5 + pick_random.next_int(3));
  for (size_t i = 0; i < unique.size(); ++i) {
    const auto [world_x, world_y, world_z] = unique[i];
    const bool suspicious = static_cast<int32_t>(i) < suspicious_count;
    if (suspicious) {
      if (chunk.set_block_state(world_x - base_x, world_y, world_z - base_z,
                                BlockStateKey{"minecraft:suspicious_sand", ""}))
        add_brushable_loot(chunk, world_x, world_y, world_z,
                           "minecraft:archaeology/desert_pyramid", start.world_seed);
    } else {
      chunk.set_block_state(world_x - base_x, world_y, world_z - base_z, sand);
    }
  }
  return writer.changed();
}


WgShipwreckStart wg_shipwreck_start(int64_t seed, int32_t chunk_x, int32_t chunk_z,
                                    WgClimateSampler& sampler, WgStructureHeights& heights) {
  WgShipwreckStart start;
  const WgStructureSet* set = wg_structure_set_by_name("minecraft:shipwrecks");
  if (set == nullptr || !wg_structure_is_chunk(seed, *set, chunk_x, chunk_z))
    return start;

  // `ChunkGenerator.createStructures`' weighted pick, with a fresh
  // `WorldgenRandom` (`LegacyRandomSource(0)`) seeded `setLargeFeatureSeed`.
  struct Option {
    const WgStructure* structure;
    uint32_t weight;
  };
  Option options[8];
  int32_t count = 0;
  int32_t total = 0;
  for (uint32_t i = 0; i < set->entry_count && count < 8; ++i) {
    const WgStructureSetEntry& entry = kWgStructureSetEntries[set->entry_offset + i];
    const WgStructure* structure = wg_structure_by_name(entry.structure);
    if (structure == nullptr)
      continue;
    options[count++] = Option{structure, entry.weight};
    total += static_cast<int32_t>(entry.weight);
  }
  if (count == 0 || total <= 0)
    return start;

  WgLegacyRandom pick(0);
  seed_large_feature(pick, seed, chunk_x, chunk_z);

  const int32_t center_x = chunk_x * 16 + 8;
  const int32_t center_z = chunk_z * 16 + 8;

  while (count > 0) {
    int32_t choice = pick.next_int(total);
    int32_t index = 0;
    while (index < count) {
      choice -= static_cast<int32_t>(options[index].weight);
      if (choice < 0)
        break;
      ++index;
    }
    const WgStructure* structure = options[index].structure;
    const bool beached = std::strcmp(structure->name, "minecraft:shipwreck_beached") == 0;

    // `Structure.generate` makes its own context random, reseeded for this
    // attempt; `Rotation.getRandom` then `Util.getRandom` are the two draws.
    WgLegacyRandom context(0);
    seed_large_feature(context, seed, chunk_x, chunk_z);
    const uint32_t rotation = static_cast<uint32_t>(context.next_int(4));
    const int32_t template_count = beached ? static_cast<int32_t>(sizeof(kWgShipwreckBeached))
                                           : static_cast<int32_t>(sizeof(kWgShipwreckOcean));
    const uint8_t* template_list = beached ? kWgShipwreckBeached : kWgShipwreckOcean;
    const WgPieceTemplate& templ =
        kWgPieceTemplates[template_list[context.next_int(template_count)]];

    // `onTopOfChunkCenter` reads the centre column; `isValidBiome` looks the
    // biome up at that point, one below the heightmap's first-free answer.
    const int32_t surface = heights.height(center_x, center_z,
                                           beached ? WgStructureHeightmap::kWorldSurface
                                                   : WgStructureHeightmap::kOceanFloor) -
                            1;
    if (wg_structure_start_biome_is_valid(sampler, *structure, center_x, surface, center_z)) {
      start.valid = true;
      start.structure = structure;
      start.templ = &templ;
      start.rotation = rotation;
      start.world_seed = seed;
      start.chunk_x = chunk_x;
      start.chunk_z = chunk_z;
      start.x = chunk_x * 16;
      start.y = kInitialY;
      start.z = chunk_z * 16;
      const WgPieceBox box = wg_piece_box(templ, rotation, start.x, start.y, start.z);
      start.min_x = box.min_x;
      start.min_y = box.min_y;
      start.min_z = box.min_z;
      start.max_x = box.max_x;
      start.max_y = box.max_y;
      start.max_z = box.max_z;
      return start;
    }

    // `options.remove(index); total -= weight;` and try the next member.
    total -= static_cast<int32_t>(options[index].weight);
    for (int32_t i = index; i + 1 < count; ++i)
      options[i] = options[i + 1];
    --count;
  }
  return start;
}

WgSwampHutStart wg_swamp_hut_start(int64_t seed, int32_t chunk_x, int32_t chunk_z,
                                   WgClimateSampler& sampler, WgStructureHeights& heights) {
  WgSwampHutStart start;
  const WgStructureSet* set = wg_structure_set_by_name("minecraft:swamp_huts");
  if (set == nullptr || !wg_structure_is_chunk(seed, *set, chunk_x, chunk_z))
    return start;
  const WgStructure* structure = wg_structure_by_name("minecraft:swamp_hut");
  if (structure == nullptr)
    return start;

  // `Structure.GenerationContext`'s own random, then the piece constructor's
  // `getRandomHorizontalDirection`: HORIZONTAL is north, east, south, west.
  WgLegacyRandom context(0);
  seed_large_feature(context, seed, chunk_x, chunk_z);
  const uint8_t direction = static_cast<uint8_t>(context.next_int(4));

  // `onTopOfChunkCenter(WORLD_SURFACE_WG)` supplies the biome probe's position;
  // the piece itself is placed at the chunk's minimum corner, y=64.
  const int32_t center_x = chunk_x * 16 + 8;
  const int32_t center_z = chunk_z * 16 + 8;
  // `getFirstOccupiedHeight` is the heightmap's first-free answer minus one.
  const int32_t center_y =
      heights.height(center_x, center_z, WgStructureHeightmap::kWorldSurface) - 1;
  if (!wg_structure_start_biome_is_valid(sampler, *structure, center_x, center_y, center_z))
    return start;

  start.structure = structure;
  start.direction = direction;
  start.chunk_x = chunk_x;
  start.chunk_z = chunk_z;
  start.x = chunk_x * 16;
  start.y = kSwampHutY;
  start.z = chunk_z * 16;
  // `StructurePiece.makeBoundingBox`: a north/south orientation puts the width
  // on x and the depth on z; east/west swaps them.
  if (direction == 0 || direction == 2) {
    start.min_x = start.x;
    start.max_x = start.x + kSwampHutWidth - 1;
    start.min_z = start.z;
    start.max_z = start.z + kSwampHutDepth - 1;
  } else {
    start.min_x = start.x;
    start.max_x = start.x + kSwampHutDepth - 1;
    start.min_z = start.z;
    start.max_z = start.z + kSwampHutWidth - 1;
  }
  start.min_y = kSwampHutY;
  start.max_y = kSwampHutY + kSwampHutHeight - 1;

  // `ScatteredFeaturePiece.updateAverageGroundHeight(level, chunkBB, 0)`: the
  // mean of the footprint columns' `MOTION_BLOCKING_NO_LEAVES` heights, over
  // the intersection with the decorating chunk. The whole footprint is in the
  // source chunk, so every cell is counted.
  int64_t total = 0;
  int32_t count = 0;
  const int32_t chunk_min_x = chunk_x * 16;
  const int32_t chunk_min_z = chunk_z * 16;
  for (int32_t z = start.min_z; z <= start.max_z; ++z) {
    for (int32_t x = start.min_x; x <= start.max_x; ++x) {
      if (x < chunk_min_x || x >= chunk_min_x + 16 || z < chunk_min_z || z >= chunk_min_z + 16)
        continue;
      total += heights.height(x, z, WgStructureHeightmap::kMotionBlockingNoLeaves);
      ++count;
    }
  }
  if (count == 0)
    return start;
  start.ground_y = static_cast<int32_t>(total / count);
  start.valid = true;
  return start;
}

uint32_t wg_place_swamp_hut(Chunk& chunk, const WgSwampHutStart& start) {
  if (!start.valid)
    return 0;
  SwampHutWriter writer(chunk, start);
  return writer.run();
}

WgIglooStart wg_igloo_start(int64_t seed, int32_t chunk_x, int32_t chunk_z,
                            WgClimateSampler& sampler, WgStructureHeights& heights) {
  WgIglooStart start;
  const WgStructureSet* set = wg_structure_set_by_name("minecraft:igloos");
  if (set == nullptr || !wg_structure_is_chunk(seed, *set, chunk_x, chunk_z))
    return start;
  const WgStructure* structure = wg_structure_by_name("minecraft:igloo");
  if (structure == nullptr)
    return start;

  const int32_t center_x = chunk_x * 16 + 8;
  const int32_t center_z = chunk_z * 16 + 8;
  const int32_t center_y =
      heights.height(center_x, center_z, WgStructureHeightmap::kWorldSurface) - 1;
  if (!wg_structure_start_biome_is_valid(sampler, *structure, center_x, center_y, center_z))
    return start;

  // `IglooStructure.generatePieces`: one context random, `Rotation.getRandom`
  // then `addPieces`' own draws.
  WgLegacyRandom random(0);
  seed_large_feature(random, seed, chunk_x, chunk_z);
  start.rotation = static_cast<uint32_t>(random.next_int(4));
  start.x = chunk_x * 16;
  start.y = kInitialY;
  start.z = chunk_z * 16;

  const auto add = [&](const char* name, int32_t dx, int32_t dy, int32_t dz) {
    if (start.piece_count >= WgIglooStart::kMaxPieces)
      return;
    const WgPieceTemplate* templ = wg_piece_template_by_name(name);
    if (templ == nullptr)
      return;
    WgIglooPiece& piece = start.pieces[start.piece_count++];
    piece.templ = templ;
    piece.rotation = start.rotation;
    piece.x = start.x + dx;
    piece.y = start.y + dy;
    piece.z = start.z + dz;
  };

  if (random.next_double() < 0.5) {
    const int32_t depth = random.next_int(8) + 4;
    add("minecraft:igloo/bottom", 0, -3 - depth * 3, -2);
    for (int32_t i = 0; i < depth - 1; ++i)
      add("minecraft:igloo/middle", 2, -3 - i * 3, 4);
  }
  add("minecraft:igloo/top", 0, 0, 0);
  if (start.piece_count == 0)
    return start;

  start.valid = true;
  start.structure = structure;
  start.world_seed = seed;
  start.chunk_x = chunk_x;
  start.chunk_z = chunk_z;
  return start;
}

uint32_t wg_place_igloo(Chunk& chunk, const WgIglooStart& start, WgStructureHeights& heights) {
  if (!start.valid)
    return 0;
  const int32_t base_x = chunk.x * 16;
  const int32_t base_z = chunk.z * 16;
  uint32_t changed = 0;
  for (uint32_t i = 0; i < start.piece_count; ++i) {
    const WgIglooPiece& piece = start.pieces[i];
    const WgPieceTemplate& templ = *piece.templ;
    const IglooOffset offset = igloo_offset(templ);
    // `IglooPiece.postProcess`: the entrance is `(3 - offsetX, 0, -offsetZ)`
    // relative to the piece position; the surface height at that world column
    // moves the whole template.
    const XZ entrance =
        rotate_pivot(3 - offset.x, -offset.z, piece.rotation, templ.pivot_x, templ.pivot_z);
    const int32_t entrance_height = heights.height(piece.x + entrance.x, piece.z + entrance.z,
                                                   WgStructureHeightmap::kWorldSurface);
    const int32_t y = piece.y + entrance_height - kInitialY - 1;
    changed += place_template(chunk, templ, piece.rotation, piece.x, y, piece.z, start.world_seed,
                              false, false);

    if (std::strstr(templ.name, "/top") == nullptr)
      continue;
    const XZ trapdoor = rotate_pivot(3, 5, piece.rotation, templ.pivot_x, templ.pivot_z);
    const int32_t trap_x = piece.x + trapdoor.x;
    const int32_t trap_z = piece.z + trapdoor.z;
    if (trap_x < base_x || trap_x >= base_x + 16 || trap_z < base_z || trap_z >= base_z + 16 ||
        y - 1 < kMinY)
      continue;
    const BlockStateKey below = chunk.block_state_at(trap_x - base_x, y - 1, trap_z - base_z);
    if (is_air_state(below) || below.name == "minecraft:ladder")
      continue;
    const BlockStateKey snow{"minecraft:snow_block", ""};
    if (chunk.block_state_at(trap_x - base_x, y, trap_z - base_z) == snow)
      continue;
    if (chunk.set_block_state(trap_x - base_x, y, trap_z - base_z, snow))
      ++changed;
  }
  return changed;
}

WgBuriedTreasureStart wg_buried_treasure_start(int64_t seed, int32_t chunk_x, int32_t chunk_z,
                                               WgClimateSampler& sampler,
                                               WgStructureHeights& heights) {
  WgBuriedTreasureStart start;
  const WgStructureSet* set = wg_structure_set_by_name("minecraft:buried_treasures");
  if (set == nullptr || !wg_structure_is_chunk(seed, *set, chunk_x, chunk_z))
    return start;
  const WgStructure* structure = wg_structure_by_name("minecraft:buried_treasure");
  if (structure == nullptr)
    return start;
  const int32_t center_x = chunk_x * 16 + 8;
  const int32_t center_z = chunk_z * 16 + 8;
  const int32_t center_y =
      heights.height(center_x, center_z, WgStructureHeightmap::kOceanFloor) - 1;
  if (!wg_structure_start_biome_is_valid(sampler, *structure, center_x, center_y, center_z))
    return start;
  start.valid = true;
  start.structure = structure;
  start.world_seed = seed;
  start.chunk_x = chunk_x;
  start.chunk_z = chunk_z;
  start.x = chunk_x * 16 + 9; // `chunkPos.getBlockX(9)`
  start.z = chunk_z * 16 + 9;
  return start;
}

uint32_t wg_place_buried_treasure(Chunk& chunk, const WgBuriedTreasureStart& start,
                                  WgStructureHeights& heights) {
  if (!start.valid)
    return 0;
  const int32_t base_x = chunk.x * 16;
  const int32_t base_z = chunk.z * 16;
  const int32_t local_x = start.x - base_x;
  const int32_t local_z = start.z - base_z;
  if (local_x < 0 || local_x >= 16 || local_z < 0 || local_z >= 16)
    return 0;

  const auto is_hard = [](const std::string& name) {
    return name == "minecraft:sandstone" || name == "minecraft:stone" ||
           name == "minecraft:andesite" || name == "minecraft:granite" ||
           name == "minecraft:diorite";
  };
  uint32_t changed = 0;
  const auto write = [&](int32_t x, int32_t y, int32_t z, const BlockStateKey& state) {
    if (x < 0 || x >= 16 || z < 0 || z >= 16 || y < kMinY || y >= kMinY + kHeight)
      return;
    const BlockStateKey before = chunk.block_state_at(x, y, z);
    if (before == state)
      return;
    if (chunk.set_block_state(x, y, z, state))
      ++changed;
  };

  int32_t y = heights.height(start.x, start.z, WgStructureHeightmap::kOceanFloor);
  while (y > kMinY) {
    const BlockStateKey current = chunk.block_state_at(local_x, y, local_z);
    const BlockStateKey below = chunk.block_state_at(local_x, y - 1, local_z);
    if (!is_hard(below.name)) {
      --y;
      continue;
    }
    const BlockStateKey soft = (is_air_state(current) || is_liquid_state(current))
                                   ? BlockStateKey{"minecraft:sand", ""}
                                   : current;
    // `Direction.values()`: down, up, north, south, west, east. `UP` is the
    // one direction whose relative cell may not be filled from below.
    struct Step {
      int32_t dx, dy, dz;
      bool up;
    };
    static const Step kSteps[6] = {{0, -1, 0, false}, {0, 1, 0, true},   {0, 0, -1, false},
                                   {0, 0, 1, false},  {-1, 0, 0, false}, {1, 0, 0, false}};
    for (const Step& step : kSteps) {
      const int32_t x = local_x + step.dx;
      const int32_t ry = y + step.dy;
      const int32_t z = local_z + step.dz;
      if (x < 0 || x >= 16 || z < 0 || z >= 16 || ry < kMinY || ry >= kMinY + kHeight)
        continue;
      const BlockStateKey relative = chunk.block_state_at(x, ry, z);
      if (!is_air_state(relative) && !is_liquid_state(relative))
        continue;
      const BlockStateKey below_relative = ry - 1 < kMinY ? BlockStateKey{"minecraft:bedrock", ""}
                                                          : chunk.block_state_at(x, ry - 1, z);
      if ((is_air_state(below_relative) || is_liquid_state(below_relative)) && !step.up)
        write(x, ry, z, below);
      else
        write(x, ry, z, soft);
    }
    if (chunk.block_state_at(local_x, y, local_z).name != "minecraft:chest") {
      const char* facing = reoriented_chest_facing(chunk, local_x, y, local_z);
      BlockStateKey chest{"minecraft:chest",
                          std::string("facing=") + facing + ",type=single,waterlogged=false"};
      write(local_x, y, local_z, chest);
      if (chunk.block_state_at(local_x, y, local_z).name == "minecraft:chest")
        add_chest_loot(chunk, start.x, y, start.z, "minecraft:chests/buried_treasure",
                       start.world_seed);
    }
    return changed;
  }
  return changed;
}

WgStructureApplyStats apply_generated_structures(const WgOverworldGenerator& generator,
                                                 Chunk& chunk) {
  WgStructureApplyStats stats;
  std::unique_ptr<WgClimateSampler> sampler;
  std::unique_ptr<WgGeneratedHeights> heights;
  const auto ensure_terrain = [&]() {
    if (sampler == nullptr) {
      sampler = std::make_unique<WgClimateSampler>(generator.state());
      heights = std::make_unique<WgGeneratedHeights>(generator);
    }
  };

  // A buried treasure chest sits at the source chunk's (9, 9) column.
  if (const WgStructureSet* set = wg_structure_set_by_name("minecraft:buried_treasures")) {
    if (wg_structure_is_chunk(generator.seed(), *set, chunk.x, chunk.z)) {
      ensure_terrain();
      ++stats.candidates;
      const WgBuriedTreasureStart start =
          wg_buried_treasure_start(generator.seed(), chunk.x, chunk.z, *sampler, *heights);
      if (start.valid) {
        ++stats.starts;
        const uint32_t placed = wg_place_buried_treasure(chunk, start, *heights);
        if (placed > 0)
          ++stats.pieces;
        stats.blocks += placed;
      }
    }
  }

  // The desert pyramid is a single 21 x 21 piece anchored at the source
  // chunk's minimum corner, so only that chunk can own it.
  if (const WgStructureSet* set = wg_structure_set_by_name("minecraft:desert_pyramids")) {
    if (wg_structure_is_chunk(generator.seed(), *set, chunk.x, chunk.z)) {
      ensure_terrain();
      ++stats.candidates;
      const WgDesertPyramidStart start =
          wg_desert_pyramid_start(generator.seed(), chunk.x, chunk.z, *sampler, *heights);
      if (start.valid && start.max_x >= chunk.x * 16 && start.min_x < chunk.x * 16 + 16 &&
          start.max_z >= chunk.z * 16 && start.min_z < chunk.z * 16 + 16) {
        ++stats.starts;
        const uint32_t placed = wg_place_desert_pyramid(chunk, start, *heights);
        if (placed > 0)
          ++stats.pieces;
        stats.blocks += placed;
      }
    }
  }

  // Ocean ruins and their clusters reach two chunks from the source; each
  // piece is snapped to the ocean floor independently.
  if (const WgStructureSet* set = wg_structure_set_by_name("minecraft:ocean_ruins")) {
    for (int32_t dz = -kWgPieceChunkReach; dz <= kWgPieceChunkReach; ++dz) {
      for (int32_t dx = -kWgPieceChunkReach; dx <= kWgPieceChunkReach; ++dx) {
        const int32_t source_x = chunk.x + dx;
        const int32_t source_z = chunk.z + dz;
        if (!wg_structure_is_chunk(generator.seed(), *set, source_x, source_z))
          continue;
        ensure_terrain();
        ++stats.candidates;
        const WgOceanRuinStart start =
            wg_ocean_ruin_start(generator.seed(), source_x, source_z, *sampler, *heights);
        if (!start.valid)
          continue;
        bool touches = false;
        for (uint32_t i = 0; i < start.piece_count && !touches; ++i) {
          const WgOceanRuinPiece& piece = start.pieces[i];
          if (piece.templ == nullptr)
            continue;
          const WgPieceBox box =
              wg_piece_box(*piece.templ, piece.rotation, piece.x, piece.y, piece.z);
          touches = box.max_x >= chunk.x * 16 && box.min_x < chunk.x * 16 + 16 &&
                    box.max_z >= chunk.z * 16 && box.min_z < chunk.z * 16 + 16;
        }
        if (!touches)
          continue;
        ++stats.starts;
        const uint32_t placed = wg_place_ocean_ruin(chunk, start, *heights);
        if (placed > 0)
          ++stats.pieces;
        stats.blocks += placed;
      }
    }
  }

  // Ruined portals are one template piece, up to 21 wide.
  if (const WgStructureSet* set = wg_structure_set_by_name("minecraft:ruined_portals")) {
    for (int32_t dz = -kWgPieceChunkReach; dz <= kWgPieceChunkReach; ++dz) {
      for (int32_t dx = -kWgPieceChunkReach; dx <= kWgPieceChunkReach; ++dx) {
        const int32_t source_x = chunk.x + dx;
        const int32_t source_z = chunk.z + dz;
        if (!wg_structure_is_chunk(generator.seed(), *set, source_x, source_z))
          continue;
        ensure_terrain();
        ++stats.candidates;
        const WgRuinedPortalStart start =
            wg_ruined_portal_start(generator.seed(), source_x, source_z, *sampler, *heights);
        if (!start.valid || start.max_x < chunk.x * 16 || start.min_x >= chunk.x * 16 + 16 ||
            start.max_z < chunk.z * 16 || start.min_z >= chunk.z * 16 + 16)
          continue;
        ++stats.starts;
        const uint32_t placed = wg_place_ruined_portal(chunk, start, *heights);
        if (placed > 0)
          ++stats.pieces;
        stats.blocks += placed;
      }
    }
  }

  // Jigsaw villages reach two chunks from the source; assembly is deterministic
  // from the source chunk's seed and the surface heights.
  if (const WgStructureSet* set = wg_structure_set_by_name("minecraft:villages")) {
    for (int32_t dz = -kWgPieceChunkReach; dz <= kWgPieceChunkReach; ++dz) {
      for (int32_t dx = -kWgPieceChunkReach; dx <= kWgPieceChunkReach; ++dx) {
        const int32_t source_x = chunk.x + dx;
        const int32_t source_z = chunk.z + dz;
        if (!wg_structure_is_chunk(generator.seed(), *set, source_x, source_z))
          continue;
        ensure_terrain();
        ++stats.candidates;
        const WgVillageStart start =
            wg_village_start(generator.seed(), source_x, source_z, *sampler, *heights);
        if (!start.valid)
          continue;
        bool touches = false;
        for (uint32_t i = 0; i < start.piece_count && !touches; ++i) {
          const WgJigsawPiece& piece = start.pieces[i];
          if (piece.templ == nullptr)
            continue;
          const WgPieceBox box =
              wg_piece_box(*piece.templ, piece.rotation, piece.x, piece.y, piece.z);
          touches = box.max_x >= chunk.x * 16 && box.min_x < chunk.x * 16 + 16 &&
                    box.max_z >= chunk.z * 16 && box.min_z < chunk.z * 16 + 16;
        }
        if (!touches)
          continue;
        ++stats.starts;
        const uint32_t placed = wg_place_village(chunk, start, *heights);
        if (placed > 0)
          ++stats.pieces;
        stats.blocks += placed;
      }
    }
  }

  // An igloo's pieces reach at most one chunk from their source; the scan
  // covers that window and the box test filters the pieces.
  if (const WgStructureSet* set = wg_structure_set_by_name("minecraft:igloos")) {
    for (int32_t dz = -kWgPieceChunkReach; dz <= kWgPieceChunkReach; ++dz) {
      for (int32_t dx = -kWgPieceChunkReach; dx <= kWgPieceChunkReach; ++dx) {
        const int32_t source_x = chunk.x + dx;
        const int32_t source_z = chunk.z + dz;
        if (!wg_structure_is_chunk(generator.seed(), *set, source_x, source_z))
          continue;
        ensure_terrain();
        ++stats.candidates;
        const WgIglooStart start =
            wg_igloo_start(generator.seed(), source_x, source_z, *sampler, *heights);
        if (!start.valid)
          continue;
        bool touches = false;
        for (uint32_t i = 0; i < start.piece_count && !touches; ++i) {
          const WgIglooPiece& piece = start.pieces[i];
          const WgPieceBox box =
              wg_piece_box(*piece.templ, piece.rotation, piece.x, piece.y, piece.z);
          touches = box.max_x >= chunk.x * 16 && box.min_x < chunk.x * 16 + 16 &&
                    box.max_z >= chunk.z * 16 && box.min_z < chunk.z * 16 + 16;
        }
        if (!touches)
          continue;
        ++stats.starts;
        const uint32_t placed = wg_place_igloo(chunk, start, *heights);
        if (placed > 0)
          ++stats.pieces;
        stats.blocks += placed;
      }
    }
  }

  // A shipwreck template's box reaches at most one chunk west and one east of
  // its source chunk (`kWgPieceChunkReach`), so a source outside that window
  // cannot write here.
  if (const WgStructureSet* set = wg_structure_set_by_name("minecraft:shipwrecks")) {
    for (int32_t dz = -kWgPieceChunkReach; dz <= kWgPieceChunkReach; ++dz) {
      for (int32_t dx = -kWgPieceChunkReach; dx <= kWgPieceChunkReach; ++dx) {
        const int32_t source_x = chunk.x + dx;
        const int32_t source_z = chunk.z + dz;
        if (!wg_structure_is_chunk(generator.seed(), *set, source_x, source_z))
          continue;
        ensure_terrain();
        ++stats.candidates;
        const WgShipwreckStart start =
            wg_shipwreck_start(generator.seed(), source_x, source_z, *sampler, *heights);
        if (!start.valid || !box_hits_chunk(start, chunk.x, chunk.z))
          continue;
        ++stats.starts;
        const uint32_t placed = place_piece(chunk, start, *heights);
        if (placed > 0)
          ++stats.pieces;
        stats.blocks += placed;
      }
    }
  }

  // A swamp hut's whole 7 x 9 box starts at the source chunk's minimum corner,
  // so only the chunk itself can be its source. Vanilla's set order puts
  // shipwrecks before swamp huts; the two steps above follow it.
  if (const WgStructureSet* set = wg_structure_set_by_name("minecraft:swamp_huts")) {
    if (wg_structure_is_chunk(generator.seed(), *set, chunk.x, chunk.z)) {
      ensure_terrain();
      ++stats.candidates;
      const WgSwampHutStart start =
          wg_swamp_hut_start(generator.seed(), chunk.x, chunk.z, *sampler, *heights);
      if (start.valid) {
        ++stats.starts;
        const uint32_t placed = wg_place_swamp_hut(chunk, start);
        if (placed > 0)
          ++stats.pieces;
        stats.blocks += placed;
      }
    }
  }
  return stats;
}

} // namespace mc::world
