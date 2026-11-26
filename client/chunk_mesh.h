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
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "atlas.h"
#include "chunk_data.h"
#include "chunk_store.h"

namespace mc::client {

struct MeshQuad {
  // Block-space corners; the quad is the face of a unit cube.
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
  // Which face: 0 = +Y, 1 = -Y, 2 = -Z, 3 = +Z, 4 = -X, 5 = +X.
  int face = 0;
  // Section y the quad belongs to (for the summary and culling by distance).
  int section_y = 0;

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
class MeshCache {
public:
  explicit MeshCache(const BlockAtlas& atlas) : atlas_(atlas) {}

  // Meshes `chunk` into `out`, replacing whatever it held. `lookup` supplies the
  // neighbouring columns for cross-column faces and their light.
  void mesh(const DecodedChunk& chunk, const ChunkLookup& lookup, ColumnMesh* out);

  // Block names this cache had no tile for, with the number of columns that
  // needed them. Sorted when read (see `WorldMesh::untextured`).
  const std::map<std::string, int>& missing() const { return missing_; }
  std::vector<std::string> missing_names(std::size_t limit) const;

private:
  struct NamedTiles {
    BlockTiles tiles;
    bool transparent = false;
  };
  std::string_view name_of(int id);

  const BlockAtlas& atlas_;
  // Registry id -> name, resolved through the shared block-state table.
  std::vector<std::string> names_;
  // Registry id -> 1 transparent / 2 opaque, 0 unknown. Every face asks this;
  // without the cache a face check built a string and scanned the name table.
  std::vector<char> transparent_;
  // Block name -> tiles and transparency (a cache's names repeat across
  // columns, so this is what keeps a streaming remesh cheap).
  std::unordered_map<std::string, NamedTiles> named_;
  // Per-section palette slot -> NamedTiles, reusing one vector across sections.
  std::vector<NamedTiles> tiles_;
  std::map<std::string, int> missing_;
};

// Meshes every chunk against every other in one batch, in column order. This is
// the one-shot form the mesh test and the first frame use; it shares `MeshCache`
// with the streaming path, so the two can never drift apart.
void build_world_mesh(const std::vector<DecodedChunk>& chunks, const BlockAtlas& atlas,
                      WorldMesh* out);

// The live world's meshes: one per held column.
class StreamingMesh {
public:
  explicit StreamingMesh(const BlockAtlas& atlas) : atlas_(atlas), cache_(atlas) {}

  // Rebuilds up to `max_columns` of `dirty` (plus any held column that has no
  // mesh yet) and leaves the rest in `dirty` for the next call. Columns the
  // store no longer holds are dropped. Returns the number of columns meshed.
  int update(const ChunkStore& store, std::vector<std::pair<int, int>>* dirty,
             int max_columns = 1 << 30);

  // The per-column quads, in column order (x, then z). Stable until the next
  // update; the rasteriser walks them in place.
  const std::vector<const std::vector<MeshQuad>*>& batches() const { return batches_; }

  int columns() const { return static_cast<int>(columns_.size()); }
  int sections() const { return sections_; }
  long long quads() const { return quads_; }
  long long solid_blocks() const { return solid_blocks_; }
  long long untextured_faces() const { return untextured_faces_; }
  const std::vector<std::string>& untextured() const { return untextured_; }

  // True when every cached column equals a from-scratch mesh of the same store,
  // and no held column is missing from the cache. This is the invariant that
  // makes incremental meshing safe to trust: it is checked by the streaming
  // smoke run and by the unit test.
  bool matches_rebuild(const ChunkStore& store) const;

private:
  void refresh();

  const BlockAtlas& atlas_;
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
