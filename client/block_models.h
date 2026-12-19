// SPDX-License-Identifier: GPL-3.0-or-later
//
// Vanilla block-state and block-model resolution (Phase 14D rendering).
//
// Read-only: the installed game's blockstates/<name>.json and
// models/<namespace>/<path>.json are decoded in memory through the verified
// asset manifest and never copied to disk. The resolver selects the variant or
// multipart models a block state asks for, inherits parent models, resolves
// texture variables and returns model-space faces in block-local coordinates
// (0..1) ready for the chunk mesher to place in the world.
//
// Synthetic test caches that carry no blockstate/model files simply report
// `available() == false`; the mesher then keeps its procedural fallback.

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "asset_cache.h"

namespace mc::client {

// Face ordinal shared with MeshQuad: 0 +Y (up), 1 -Y (down), 2 -Z (north),
// 3 +Z (south), 4 -X (west), 5 +X (east).
struct ModelFace {
  // Four corners in block-local space (0..1), in the same order as `uv`.
  float corner[4][3] = {};
  // Normalised tile coordinates (0..1), (0,0) is the texture's top-left.
  float uv[4][2] = {};
  // Which side of the block this face looks out of (0..5 above).
  int face = 0;
  // Cull direction from the model (`cullface`), or -1 when absent.
  int cullface = -1;
  // >= 0 when the model asks for a biome/block tint (`tintindex`).
  int tint_index = -1;
  // Atlas-style texture name, e.g. "block/oak_planks".
  std::string texture;
  // True when the texture object in the model marks `force_translucent`.
  bool force_translucent = false;
  // Element-level `shade_direction_override` (cross plants use "up").
  bool shade_up = false;
  bool shade_down = false;
};

struct ResolvedBlockModel {
  std::vector<ModelFace> faces;
  // Model's ambientocclusion flag (defaults to true).
  bool ambient_occlusion = true;
  // True when the blockstate selected at least one model with geometry.
  bool resolved = false;
};

// Resolves block-state names and properties to model faces. One instance is
// shared by the streaming mesh cache for the lifetime of the client/atlas.
class BlockModelLibrary {
public:
  BlockModelLibrary();
  ~BlockModelLibrary();
  BlockModelLibrary(BlockModelLibrary&&) noexcept;
  BlockModelLibrary& operator=(BlockModelLibrary&&) noexcept;
  BlockModelLibrary(const BlockModelLibrary&) = delete;
  BlockModelLibrary& operator=(const BlockModelLibrary&) = delete;

  // Retains the installed asset manifest and checks whether blockstate/model
  // files exist in it. Returns false with `error` when the manifest has no
  // geometry data (synthetic fixtures are allowed to omit it).
  bool load(const AssetCacheManifest& manifest, std::string* error = nullptr);

  // True when blockstates and block models are available.
  bool available() const;

  // Resolves the selected model(s) for `block_name` ("minecraft:oak_stairs")
  // and its canonical property string ("facing=east,half=bottom,shape=straight").
  // Returns false when no blockstate/model exists or it defines no geometry
  // (fluids and block entities use the mesher's procedural fallback).
  // Results are cached by block name and property string.
  bool resolve(const std::string& block_name, const std::string& properties,
               ResolvedBlockModel* out);

  // Drops cached resolved models. The loaded manifest stays.
  void clear();

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace mc::client
