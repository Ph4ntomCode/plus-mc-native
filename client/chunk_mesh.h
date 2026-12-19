// SPDX-License-Identifier: GPL-3.0-or-later
//
// Chunk section meshing (Phase 14B steps 3 and 5).
//
// `docs/PHASE14.md` §4: "section palette decode -> per-face quads with the
// block's texture and light, into a streaming world". A decoded chunk's cells
// become one quad per face that is actually visible (the neighbour is not
// opaque), carrying
//
//   * the atlas tile of the block face, chosen by the game's model conventions
//     (`block/<name>_top`, `_side`, `_bottom`; `grass_block`'s dirt bottom; a
//     log's bark sides and ring ends), and
//   * the light of the cell the face looks *into* — sky and block light from the
//     packet's arrays — times vanilla's face shade (top 1.0, north/south 0.8,
//     east/west 0.6, bottom 0.5).
//
// Two layers, deliberately:
//
//   * `MeshCache` meshes one column and owns every resolved name/tile, so the
//     streaming mesher resolves a block name once for the session instead of
//     once per column per update;
//   * `StreamingMesh` keeps one column's quads and rebuilds only the columns a
//     chunk arrival (or a neighbour's arrival, or a chunk being unloaded) can
//     have changed. The rasteriser reads the per-column batches *in place* in
//     column order, so a streaming frame copies no quads and draws in the same
//     order a from-scratch mesh would.
//
// Everything here is pure: no SDL, no file access, no socket.

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "atlas.h"
#include "block_models.h"
#include "chunk_data.h"
#include "chunk_store.h"

namespace mc::client {

// How the rasteriser treats a quad's texture alpha. Opaque and cutout quads
// draw in the solid pass with depth writes; cutout discards alpha below 0.5.
// Translucent quads blend after solids (water, ice, stained glass).
enum class RenderLayer : std::uint8_t { Opaque = 0, Cutout = 1, Translucent = 2 };

struct MeshQuad {
  // Block-space corners; the quad is the face of a unit cube or a model face.
  float corner[4][3] = {};
  // Tile-space texture coordinates (0..1) for the same four corners.
  float uv[4][2] = {};
  // Atlas tile index at level 0; -1 when the block has no tile in the cache
  // (then the mesher counts it in `untextured` and draws nothing for it).
  int tile = -1;
  // 0..15, the light of the cell the face looks into.
  int light = 0;
  // Light curve x face shade, 0..255.
  std::uint8_t shade = 255;
  // RGB multiplier from the atlas tile (grass/foliage/water tint).
  std::uint32_t tint = 0xFFFFFF;
  // Which face: 0 = +Y, 1 = -Y, 2 = -Z, 3 = +Z, 4 = -X, 5 = +X.
  int face = 0;
  // Section y the quad belongs to (for the summary and culling by distance).
  int section_y = 0;
  // Draw-layer classification and per-corner brightness for smooth lighting.
  RenderLayer layer = RenderLayer::Opaque;
  // Per-corner brightness 0..255 in corner order. All zero means use `shade`
  // as one flat value (keeps the synthetic-cache tests byte-exact).
  std::uint8_t corner_shade[4] = {0, 0, 0, 0};
  // Cross plants, rails and other non-AO model faces must be drawn from both
  // sides; ordinary cube/model faces are back-face culled against the eye.
  bool double_sided = false;

  bool operator==(const MeshQuad&) const = default;
};

struct WorldMesh {
  std::vector<MeshQuad> quads;
  int sections = 0;
  int solid_blocks = 0;
  // Block names that had no atlas tile; the top few are reported so a missing
  // cache texture is visible instead of a hole.
  std::vector<std::string> untextured;
  std::int64_t untextured_faces = 0;
};

// One chunk column's faces, in the mesher's own cell order.
struct ColumnMesh {
  std::vector<MeshQuad> quads;
  int sections = 0;
  int solid_blocks = 0;
  std::int64_t untextured_faces = 0;
};

// The tiles a block's six faces use, resolved from the atlas by the model
// conventions below. Any of them may be -1 when the cache lacks that texture.
struct BlockTiles {
  int top = -1;
  int side = -1;
  int bottom = -1;
};

// Finds a column by chunk coordinate. Null means the client does not hold it,
// so the faces at that border are drawn (nothing hides them).
using ChunkLookup = std::function<const DecodedChunk*(int cx, int cz)>;

// Meshes columns, resolving palette ids, block names, tiles and transparency
// once each. One instance per batch (or per session, for the streaming mesh).
// `models` is optional; when present, vanilla blockstate/model JSON is used
// for blocks it resolves, and blocks without geometry use the fallback.
class MeshCache {
public:
  explicit MeshCache(const BlockAtlas& atlas, bool terrain = false,
                     const BlockModelLibrary* models = nullptr)
      : atlas_(atlas), terrain_(terrain), models_(models) {}

  // Meshes `chunk` into `out`, replacing whatever it held. `lookup` supplies the
  // neighbouring columns for cross-column faces and their light.
  void mesh(const DecodedChunk& chunk, const ChunkLookup& lookup, ColumnMesh* out);

  // Block names this cache had no tile for, with the number of columns that
  // needed them. Sorted when read (see `WorldMesh::untextured`).
  const std::map<std::string, int>& missing() const {
    return missing_;
  }
  std::vector<std::string> missing_names(std::size_t limit) const;

private:
  // Everything one block state needs to mesh a cell or hide a neighbour face.
  // Built once per registry id and shared across sections/columns; the model
  // faces are copied once here, not once per cell.
  struct NamedTiles {
    BlockTiles tiles; // legacy cube fallback (and chest/fluid lookups)
    std::string name;
    std::string properties;
    bool skip = false;        // nothing visible to emit
    bool transparent = false; // legacy block_is_transparent classification
    bool full_opaque = false; // hides model cullfaces / contributes AO
    bool use_model = false;
    bool ambient_occlusion = true;
    RenderLayer layer = RenderLayer::Opaque;
    ResolvedBlockModel model;
    std::vector<int> model_tiles; // aligned with model.faces
    bool is_fluid = false;
    bool is_water = false;
    bool is_lava = false;
    int fluid_level = 0;
    int fluid_still_tile = -1;
    int fluid_flow_tile = -1;
    bool is_chest = false;
    int chest_tile = -1;
  };

  // Registry id -> cached block-state entry. Insertion is by shared_ptr, so
  // palette/raw pointers stay valid when later neighbour ids populate the map.
  const NamedTiles* info_for(int id);
  void fill_info(int id, NamedTiles* entry);

  const BlockAtlas& atlas_;
  bool terrain_;
  const BlockModelLibrary* models_ = nullptr;
  std::unordered_map<std::int32_t, std::shared_ptr<NamedTiles>> state_cache_;
  std::shared_ptr<NamedTiles> air_info_;
  // Per-section palette slot -> cached state entry, reused across sections.
  std::vector<const NamedTiles*> palette_;
  std::map<std::string, int> missing_;
};

// Meshes every chunk against every other in one batch, in column order. This is
// the one-shot form the mesh test and the first frame use; it shares `MeshCache`
// with the streaming path, so the two can never drift apart.
void build_world_mesh(const std::vector<DecodedChunk>& chunks, const BlockAtlas& atlas,
                      WorldMesh* out, const BlockModelLibrary* models = nullptr);

// The live world's meshes: one per held column.
class StreamingMesh {
public:
  explicit StreamingMesh(const BlockAtlas& atlas, bool terrain = false,
                         const BlockModelLibrary* models = nullptr)
      : atlas_(atlas), terrain_(terrain), models_(models), cache_(atlas, terrain, models) {}

  // Rebuilds up to `max_columns` of `dirty` (plus any held column that has no
  // mesh yet) and leaves the rest in `dirty` for the next call. Columns the
  // store no longer holds are dropped. Returns the number of columns meshed.
  int update(const ChunkStore& store, std::vector<std::pair<int, int>>* dirty,
             int max_columns = 1 << 30);

  // The per-column quads, in column order (x, then z). Stable until the next
  // update; the rasteriser walks them in place.
  const std::vector<const std::vector<MeshQuad>*>& batches() const {
    return batches_;
  }

  int columns() const {
    return static_cast<int>(columns_.size());
  }
  int sections() const {
    return sections_;
  }
  long long quads() const {
    return quads_;
  }
  long long solid_blocks() const {
    return solid_blocks_;
  }
  long long untextured_faces() const {
    return untextured_faces_;
  }
  const std::vector<std::string>& untextured() const {
    return untextured_;
  }

  // True when every cached column equals a from-scratch mesh of the same store,
  // and no held column is missing from the cache. This is the invariant that
  // makes incremental meshing safe to trust: it is checked by the streaming
  // smoke run and by the unit test.
  bool matches_rebuild(const ChunkStore& store) const;

private:
  void refresh();

  const BlockAtlas& atlas_;
  bool terrain_;
  const BlockModelLibrary* models_ = nullptr;
  MeshCache cache_;
  std::map<std::pair<int, int>, ColumnMesh> columns_;
  std::vector<const std::vector<MeshQuad>*> batches_;
  std::vector<std::string> untextured_;
  int sections_ = 0;
  long long quads_ = 0;
  long long solid_blocks_ = 0;
  long long untextured_faces_ = 0;
};

BlockTiles block_tiles(const std::string& block_name, const BlockAtlas& atlas);

// True for a block a face can be seen through (air, fluids, plants, glass...).
// Anything not listed is treated as opaque, which can only hide a face that a
// conservative mesher would have drawn inside another block.
bool block_is_transparent(const std::string& block_name);

} // namespace mc::client
