// SPDX-License-Identifier: GPL-3.0-or-later
//
// A first-person view of a chunk mesh, drawn on the CPU (Phase 14B step 3).
//
// The frame buffer is the client's own ARGB buffer, one `std::uint32_t` per
// pixel (`0x00RRGGBB`, which is what SDL's ARGB8888 surface holds on a
// little-endian machine). Quads are transformed into camera space, clipped
// against the near plane, projected and rasterised as perspective-correct
// triangles into a z-buffer, sampling the block atlas' mip chain and multiplying
// by the quad's baked shade (face brightness x light).
//
// This is deliberately a software rasteriser and not SDL_RenderGeometry: SDL's
// geometry path is affine per triangle, so a block face at an angle shears, and
// it has no depth buffer. At the ~5k quads a spawn view holds, the CPU path is
// comfortably inside a frame.

#pragma once

#include <cstdint>
#include <vector>

#include "atlas.h"
#include "chunk_mesh.h"

namespace mc::client {

struct Camera {
  // Eye position in block space (the server's synchronise-position packet puts
  // the feet at `y`; the caller adds vanilla's 1.62 eye height).
  double x = 0, y = 0, z = 0;
  // Vanilla yaw/pitch in degrees: yaw 0 looks towards +Z, pitch positive looks
  // down.
  float yaw = 0;
  float pitch = 0;
  float fov = 70.0f;
  // Fog: full colour past `fog_end`, none before `fog_start`.
  float fog_start = 64.0f;
  float fog_end = 112.0f;
  std::uint32_t zenith = 0x00789BFF, horizon = 0x00C6DCFF;
  // True when the eye is inside a water block: the rasteriser switches to
  // dense blue water fog and tints the frame instead of showing an air sky.
  bool underwater = false;
};

struct RenderStats {
  int quads = 0;
  int triangles = 0;
  std::int64_t pixels = 0;
  // Entity billboards drawn after the terrain, and the pixels they covered (a
  // billboard behind a hill writes none).
  int billboards = 0;
  std::int64_t billboard_pixels = 0;
};

// An entity, drawn as a camera-facing box (14C's entities slice): a stand-in for
// a mob model, two triangles of one flat colour, depth-tested against the
// terrain the same frame already wrote. `y` is the feet, the same origin the
// player's synchronise-position packet uses.
struct Billboard {
  double x = 0, y = 0, z = 0;
  float width = 0.9f;
  float height = 1.8f;
  // 0x00RRGGBB, the frame buffer's own order.
  std::uint32_t colour = 0xFFFFFFFF;
};

// Fills `pixels` (width*height, ARGB8888) with the sky gradient and the mesh.
void render_world(std::uint32_t* pixels, int width, int height, const BlockAtlas& atlas,
                  const std::vector<MeshQuad>& quads, const Camera& camera, RenderStats* stats);

// The same frame from per-column quad lists, read in place in the order given
// (the streaming mesh's own order). This is what a live world draws: a column
// that was just remeshed is one batch, and no frame copies the other columns'
// quads. `render_world` is this with a single batch.
// `billboards`, when given, are drawn after the mesh into the same depth buffer:
// an entity behind a block stays behind it.
void render_world_batches(std::uint32_t* pixels, int width, int height,
                          const BlockAtlas& atlas,
                          const std::vector<const std::vector<MeshQuad>*>& batches,
                          const Camera& camera, RenderStats* stats,
                          const std::vector<Billboard>* billboards = nullptr);

} // namespace mc::client
