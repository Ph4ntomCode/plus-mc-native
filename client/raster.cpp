// SPDX-License-Identifier: GPL-3.0-or-later

#include "raster.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

namespace mc::client {
namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kNear = 0.05f;

// Underwater look: vanilla's deep blue fog and a subtle blue-green frame tint.
constexpr std::uint32_t kWaterSkyTop = 0x00102E5A;
constexpr std::uint32_t kWaterSkyBottom = 0x002A5C99;
constexpr std::uint32_t kWaterFog = 0x002A5C99;
constexpr std::uint32_t kWaterTint = 0x001E5F86;
constexpr float kWaterFogStart = 0.5f;
constexpr float kWaterFogEnd = 22.0f;
constexpr float kWaterTintStrength = 0.22f;

// Outward normals of the six block faces, in MeshQuad::face order (+Y, -Y, -Z,
// +Z, -X, +X). Back-face culling uses this normal rather than the corner
// winding because legacy cube corners and model faces do not share one winding.
constexpr float kFaceNormal[6][3] = {
    {0.0f, 1.0f, 0.0f},  {0.0f, -1.0f, 0.0f}, {0.0f, 0.0f, -1.0f},
    {0.0f, 0.0f, 1.0f},  {-1.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f},
};

struct Vec3 {
  float x = 0, y = 0, z = 0;
};

Vec3 operator-(const Vec3& a, const Vec3& b) {
  return {a.x - b.x, a.y - b.y, a.z - b.z};
}
float dot(const Vec3& a, const Vec3& b) {
  return a.x * b.x + a.y * b.y + a.z * b.z;
}
Vec3 cross(const Vec3& a, const Vec3& b) {
  return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
Vec3 normalize(const Vec3& v) {
  const float length = std::sqrt(dot(v, v));
  return length > 0 ? Vec3{v.x / length, v.y / length, v.z / length} : Vec3{0, 0, 1};
}

// A camera-space polygon vertex carries its world-space texture coordinate: the
// UV is affine over a planar quad, so clipping may interpolate both together.
// `shade` is 0..1 per corner when smooth lighting is present; 1 otherwise.
struct ClipVertex {
  Vec3 position;
  float u = 0, v = 0;
  float shade = 1.0f;
};
ClipVertex lerp(const ClipVertex& a, const ClipVertex& b, float t) {
  return ClipVertex{Vec3{a.position.x + (b.position.x - a.position.x) * t,
                         a.position.y + (b.position.y - a.position.y) * t,
                         a.position.z + (b.position.z - a.position.z) * t},
                    a.u + (b.u - a.u) * t, a.v + (b.v - a.v) * t,
                    a.shade + (b.shade - a.shade) * t};
}

struct ScreenVertex {
  float x = 0, y = 0; // pixels
  float inv_z = 0;    // 1/camera-z; larger is nearer, and 1/inv_z is the depth
  float u_over_z = 0, v_over_z = 0;
  float shade_over_z = 0; // per-vertex brightness / camera-z (smooth path)
};

float edge(const ScreenVertex& a, const ScreenVertex& b, float px, float py) {
  return (b.x - a.x) * (py - a.y) - (b.y - a.y) * (px - a.x);
}

std::uint32_t mix(std::uint32_t a, std::uint32_t b, float t) {
  t = std::clamp(t, 0.0f, 1.0f);
  const auto channel = [](std::uint32_t c, int shift) {
    return static_cast<float>((c >> shift) & 0xFF);
  };
  const int r = static_cast<int>(channel(a, 16) + (channel(b, 16) - channel(a, 16)) * t);
  const int g = static_cast<int>(channel(a, 8) + (channel(b, 8) - channel(a, 8)) * t);
  const int bl = static_cast<int>(channel(a, 0) + (channel(b, 0) - channel(a, 0)) * t);
  return (static_cast<std::uint32_t>(r) << 16) | (static_cast<std::uint32_t>(g) << 8) |
         static_cast<std::uint32_t>(bl);
}

std::uint32_t tint_colour(std::uint32_t colour, std::uint32_t tint) {
  const auto channel = [](std::uint32_t c, int shift) -> std::uint32_t {
    return (c >> shift) & 0xFFu;
  };
  const std::uint32_t r = channel(colour, 16) * channel(tint, 16) / 255u;
  const std::uint32_t g = channel(colour, 8) * channel(tint, 8) / 255u;
  const std::uint32_t b = channel(colour, 0) * channel(tint, 0) / 255u;
  return (r << 16) | (g << 8) | b;
}

std::uint32_t scale(std::uint32_t colour, float factor) {
  const auto channel = [factor](std::uint32_t c, int shift) {
    const float value = static_cast<float>((c >> shift) & 0xFF) * factor;
    return static_cast<std::uint32_t>(std::clamp(value, 0.0f, 255.0f));
  };
  return (channel(colour, 16) << 16) | (channel(colour, 8) << 8) | channel(colour, 0);
}

// The atlas level whose texels are closest to one per pixel. A 16x16 tile has
// 256 texels, so a quad drawn over `pixels` pixels needs the level that shrinks
// the tile until its texels are about a pixel each — *more* minification is a
// *higher* level (a face covering 4x4 pixels samples the 4x4 mip, level 2). A
// magnified face is level 0.
int mip_for(float pixels, const BlockAtlas& atlas) {
  const int levels = static_cast<int>(atlas.mips.size());
  if (levels == 0 || pixels >= 256.0f)
    return 0;
  const float ratio = std::sqrt(256.0f / std::max(pixels, 0.25f));
  const int level = static_cast<int>(std::lround(std::log2(ratio)));
  return std::clamp(level, 0, levels);
}

// One tile's base pointer inside one mip level. Built once per quad, so the
// per-pixel path only multiplies/clamps two UV coordinates and reads RGBA.
struct TileSampler {
  const std::uint8_t* rgba = nullptr;
  int stride = 0;
  int tile_size = 0;
  int origin_x = 0, origin_y = 0;
  bool valid = false;
};

TileSampler make_sampler(const BlockAtlas& atlas, int level, int tile) {
  if (tile < 0 || atlas.columns <= 0)
    return {};
  int actual_level = 0;
  if (level > 0 && !atlas.mips.empty())
    actual_level = std::min(level, static_cast<int>(atlas.mips.size()));
  const Image& image = actual_level == 0 ? atlas.image : atlas.mips[static_cast<std::size_t>(actual_level - 1)];
  if (!image.valid())
    return {};
  const int tile_size = std::max(1, image.width / atlas.columns);
  const int origin_x = (tile % atlas.columns) * tile_size;
  const int origin_y = (tile / atlas.columns) * tile_size;
  if (origin_x < 0 || origin_y < 0 || origin_x + tile_size > image.width ||
      origin_y + tile_size > image.height)
    return {};
  TileSampler sampler;
  sampler.rgba = image.rgba.data();
  sampler.stride = image.width;
  sampler.tile_size = tile_size;
  sampler.origin_x = origin_x;
  sampler.origin_y = origin_y;
  sampler.valid = true;
  return sampler;
}

// Returns 0xAARRGGBB, so the rasteriser can cut out transparent texels and
// blend translucent ones with the texture's real alpha.
inline std::uint32_t sample_tile(const TileSampler& sampler, float u, float v) {
  const int tx = std::clamp(static_cast<int>(u * static_cast<float>(sampler.tile_size)), 0,
                            sampler.tile_size - 1);
  const int ty = std::clamp(static_cast<int>(v * static_cast<float>(sampler.tile_size)), 0,
                            sampler.tile_size - 1);
  const std::uint8_t* texel =
      sampler.rgba +
      (static_cast<std::size_t>(sampler.origin_y + ty) * static_cast<std::size_t>(sampler.stride) +
       static_cast<std::size_t>(sampler.origin_x + tx)) *
          4;
  return (static_cast<std::uint32_t>(texel[3]) << 24) |
         (static_cast<std::uint32_t>(texel[0]) << 16) |
         (static_cast<std::uint32_t>(texel[1]) << 8) | static_cast<std::uint32_t>(texel[2]);
}

inline float fog_amount(float z, float fog_start, float fog_end) {
  return (fog_end > fog_start) ? std::clamp((z - fog_start) / (fog_end - fog_start), 0.0f, 1.0f)
                               : 0.0f;
}

// Flat-shaded opaque/cutout triangle. Kept byte-for-byte compatible with the
// original path for opaque legacy geometry: no alpha test, same shade and fog
// arithmetic, same depth rule. Edge weights advance incrementally across each
// scanline and the depth test runs before texture sampling.
void raster_triangle(std::uint32_t* pixels, float* depth, int width, int clip_y0, int clip_y1,
                     const ScreenVertex& a, const ScreenVertex& b, const ScreenVertex& c,
                     const TileSampler& sampler, std::uint32_t tint, int shade, bool cutout,
                     float fog_start, float fog_end, std::uint32_t fog_colour, RenderStats* stats) {
  const float area = edge(a, b, c.x, c.y);
  if (std::fabs(area) < 1e-6f)
    return;
  const float inv_area = 1.0f / area;
  const int min_x =
      std::max(0, static_cast<int>(std::floor(std::min({a.x, b.x, c.x}))));
  const int max_x =
      std::min(width - 1, static_cast<int>(std::ceil(std::max({a.x, b.x, c.x}))));
  const int min_y = std::max(clip_y0, static_cast<int>(std::floor(std::min({a.y, b.y, c.y}))));
  const int max_y =
      std::min(clip_y1 - 1, static_cast<int>(std::ceil(std::max({a.y, b.y, c.y}))));
  if (min_x > max_x || min_y > max_y)
    return;
  const float shade_scale = static_cast<float>(shade) / 255.0f;
  const float start_x = static_cast<float>(min_x) + 0.5f;
  const float start_y = static_cast<float>(min_y) + 0.5f;
  const float dw0_dx = -(c.y - b.y) * inv_area;
  const float dw0_dy = (c.x - b.x) * inv_area;
  const float dw1_dx = -(a.y - c.y) * inv_area;
  const float dw1_dy = (a.x - c.x) * inv_area;
  float w0_row = edge(b, c, start_x, start_y) * inv_area;
  float w1_row = edge(c, a, start_x, start_y) * inv_area;
  for (int py = min_y; py <= max_y; ++py) {
    float w0 = w0_row;
    float w1 = w1_row;
    const std::size_t row = static_cast<std::size_t>(py) * static_cast<std::size_t>(width);
    for (int px = min_x; px <= max_x; ++px, w0 += dw0_dx, w1 += dw1_dx) {
      const float w2 = 1.0f - w0 - w1;
      if (w0 < 0 || w1 < 0 || w2 < 0)
        continue;
      const float inv_z = w0 * a.inv_z + w1 * b.inv_z + w2 * c.inv_z;
      if (inv_z <= 0)
        continue;
      const std::size_t at = row + static_cast<std::size_t>(px);
      if (inv_z <= depth[at])
        continue;
      const float z = 1.0f / inv_z;
      const float u = (w0 * a.u_over_z + w1 * b.u_over_z + w2 * c.u_over_z) * z;
      const float v = (w0 * a.v_over_z + w1 * b.v_over_z + w2 * c.v_over_z) * z;
      const std::uint32_t sample = sample_tile(sampler, u, v);
      if (cutout && (sample >> 24) < 128)
        continue; // cutout: leaves, plants and grass overlays keep crisp holes
      depth[at] = inv_z;
      std::uint32_t colour = sample & 0xFFFFFFu;
      if (tint != 0xFFFFFFu)
        colour = tint_colour(colour, tint);
      colour = scale(colour, shade_scale);
      const float fog = fog_amount(z, fog_start, fog_end);
      if (fog > 0)
        colour = mix(colour, fog_colour, fog);
      pixels[at] = colour;
      ++stats->pixels;
    }
    w0_row += dw0_dy;
    w1_row += dw1_dy;
  }
}

// Smooth-shaded opaque/cutout triangle: the per-corner brightness is
// perspective-correct interpolated, then multiplied over tint and texture.
void raster_triangle_smooth(std::uint32_t* pixels, float* depth, int width, int clip_y0,
                            int clip_y1, const ScreenVertex& a, const ScreenVertex& b,
                            const ScreenVertex& c, const TileSampler& sampler,
                            std::uint32_t tint, bool cutout, float fog_start, float fog_end,
                            std::uint32_t fog_colour, RenderStats* stats) {
  const float area = edge(a, b, c.x, c.y);
  if (std::fabs(area) < 1e-6f)
    return;
  const float inv_area = 1.0f / area;
  const int min_x =
      std::max(0, static_cast<int>(std::floor(std::min({a.x, b.x, c.x}))));
  const int max_x =
      std::min(width - 1, static_cast<int>(std::ceil(std::max({a.x, b.x, c.x}))));
  const int min_y = std::max(clip_y0, static_cast<int>(std::floor(std::min({a.y, b.y, c.y}))));
  const int max_y =
      std::min(clip_y1 - 1, static_cast<int>(std::ceil(std::max({a.y, b.y, c.y}))));
  if (min_x > max_x || min_y > max_y)
    return;
  const float start_x = static_cast<float>(min_x) + 0.5f;
  const float start_y = static_cast<float>(min_y) + 0.5f;
  const float dw0_dx = -(c.y - b.y) * inv_area;
  const float dw0_dy = (c.x - b.x) * inv_area;
  const float dw1_dx = -(a.y - c.y) * inv_area;
  const float dw1_dy = (a.x - c.x) * inv_area;
  float w0_row = edge(b, c, start_x, start_y) * inv_area;
  float w1_row = edge(c, a, start_x, start_y) * inv_area;
  for (int py = min_y; py <= max_y; ++py) {
    float w0 = w0_row;
    float w1 = w1_row;
    const std::size_t row = static_cast<std::size_t>(py) * static_cast<std::size_t>(width);
    for (int px = min_x; px <= max_x; ++px, w0 += dw0_dx, w1 += dw1_dx) {
      const float w2 = 1.0f - w0 - w1;
      if (w0 < 0 || w1 < 0 || w2 < 0)
        continue;
      const float inv_z = w0 * a.inv_z + w1 * b.inv_z + w2 * c.inv_z;
      if (inv_z <= 0)
        continue;
      const std::size_t at = row + static_cast<std::size_t>(px);
      if (inv_z <= depth[at])
        continue;
      const float z = 1.0f / inv_z;
      const float u = (w0 * a.u_over_z + w1 * b.u_over_z + w2 * c.u_over_z) * z;
      const float v = (w0 * a.v_over_z + w1 * b.v_over_z + w2 * c.v_over_z) * z;
      const std::uint32_t sample = sample_tile(sampler, u, v);
      if (cutout && (sample >> 24) < 128)
        continue;
      depth[at] = inv_z;
      std::uint32_t colour = sample & 0xFFFFFFu;
      if (tint != 0xFFFFFFu)
        colour = tint_colour(colour, tint);
      const float shade =
          (w0 * a.shade_over_z + w1 * b.shade_over_z + w2 * c.shade_over_z) * z;
      colour = scale(colour, std::clamp(shade, 0.0f, 1.0f));
      const float fog = fog_amount(z, fog_start, fog_end);
      if (fog > 0)
        colour = mix(colour, fog_colour, fog);
      pixels[at] = colour;
      ++stats->pixels;
    }
    w0_row += dw0_dy;
    w1_row += dw1_dy;
  }
}

// Translucent triangle: alpha-blended over the solids already in the frame.
// The depth buffer is only tested (not written), so water/ice/glass do not hide
// each other; the pending quads are sorted back-to-front before this runs.
void raster_translucent_triangle(std::uint32_t* pixels, const float* depth, int width,
                                 int clip_y0, int clip_y1, const ScreenVertex& a,
                                 const ScreenVertex& b, const ScreenVertex& c,
                                 const TileSampler& sampler, std::uint32_t tint, bool smooth,
                                 int flat_shade, float fog_start, float fog_end,
                                 std::uint32_t fog_colour, RenderStats* stats) {
  const float area = edge(a, b, c.x, c.y);
  if (std::fabs(area) < 1e-6f)
    return;
  const float inv_area = 1.0f / area;
  const int min_x =
      std::max(0, static_cast<int>(std::floor(std::min({a.x, b.x, c.x}))));
  const int max_x =
      std::min(width - 1, static_cast<int>(std::ceil(std::max({a.x, b.x, c.x}))));
  const int min_y = std::max(clip_y0, static_cast<int>(std::floor(std::min({a.y, b.y, c.y}))));
  const int max_y =
      std::min(clip_y1 - 1, static_cast<int>(std::ceil(std::max({a.y, b.y, c.y}))));
  if (min_x > max_x || min_y > max_y)
    return;
  const float flat_scale = static_cast<float>(flat_shade) / 255.0f;
  const float start_x = static_cast<float>(min_x) + 0.5f;
  const float start_y = static_cast<float>(min_y) + 0.5f;
  const float dw0_dx = -(c.y - b.y) * inv_area;
  const float dw0_dy = (c.x - b.x) * inv_area;
  const float dw1_dx = -(a.y - c.y) * inv_area;
  const float dw1_dy = (a.x - c.x) * inv_area;
  float w0_row = edge(b, c, start_x, start_y) * inv_area;
  float w1_row = edge(c, a, start_x, start_y) * inv_area;
  for (int py = min_y; py <= max_y; ++py) {
    float w0 = w0_row;
    float w1 = w1_row;
    const std::size_t row = static_cast<std::size_t>(py) * static_cast<std::size_t>(width);
    for (int px = min_x; px <= max_x; ++px, w0 += dw0_dx, w1 += dw1_dx) {
      const float w2 = 1.0f - w0 - w1;
      if (w0 < 0 || w1 < 0 || w2 < 0)
        continue;
      const float inv_z = w0 * a.inv_z + w1 * b.inv_z + w2 * c.inv_z;
      if (inv_z <= 0)
        continue;
      const std::size_t at = row + static_cast<std::size_t>(px);
      if (inv_z <= depth[at])
        continue;
      const float z = 1.0f / inv_z;
      const float u = (w0 * a.u_over_z + w1 * b.u_over_z + w2 * c.u_over_z) * z;
      const float v = (w0 * a.v_over_z + w1 * b.v_over_z + w2 * c.v_over_z) * z;
      const std::uint32_t sample = sample_tile(sampler, u, v);
      const std::uint32_t alpha = sample >> 24;
      if (alpha == 0)
        continue;
      std::uint32_t colour = sample & 0xFFFFFFu;
      if (tint != 0xFFFFFFu)
        colour = tint_colour(colour, tint);
      const float shade =
          smooth
              ? std::clamp((w0 * a.shade_over_z + w1 * b.shade_over_z + w2 * c.shade_over_z) * z,
                           0.0f, 1.0f)
              : flat_scale;
      colour = scale(colour, shade);
      const float fog = fog_amount(z, fog_start, fog_end);
      if (fog > 0)
        colour = mix(colour, fog_colour, fog);
      const float source_alpha = static_cast<float>(alpha) / 255.0f;
      pixels[at] = mix(pixels[at], colour, source_alpha);
      ++stats->pixels;
    }
    w0_row += dw0_dy;
    w1_row += dw1_dy;
  }
}

// The billboard's triangle: the same depth test and coverage rule as a textured
// quad, without a texture or fog — one flat colour for the whole face.
struct SolidVertex {
  float x = 0;
  float y = 0;
  float inv_z = 0;
};

void raster_solid_triangle(std::uint32_t* pixels, float* depth, int width, int clip_y0,
                           int clip_y1, const SolidVertex& a, const SolidVertex& b,
                           const SolidVertex& c, std::uint32_t colour, RenderStats* stats) {
  const float area = (b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y);
  if (std::fabs(area) < 1e-6f)
    return;
  const float inv_area = 1.0f / area;
  const int min_x =
      std::max(0, static_cast<int>(std::floor(std::min({a.x, b.x, c.x}))));
  const int max_x =
      std::min(width - 1, static_cast<int>(std::ceil(std::max({a.x, b.x, c.x}))));
  const int min_y = std::max(clip_y0, static_cast<int>(std::floor(std::min({a.y, b.y, c.y}))));
  const int max_y =
      std::min(clip_y1 - 1, static_cast<int>(std::ceil(std::max({a.y, b.y, c.y}))));
  if (min_x > max_x || min_y > max_y)
    return;
  for (int py = min_y; py <= max_y; ++py) {
    const float sample_y = static_cast<float>(py) + 0.5f;
    const std::size_t row = static_cast<std::size_t>(py) * static_cast<std::size_t>(width);
    for (int px = min_x; px <= max_x; ++px) {
      const float sample_x = static_cast<float>(px) + 0.5f;
      const float w0 = ((b.x - sample_x) * (c.y - sample_y) -
                        (c.x - sample_x) * (b.y - sample_y)) *
                       inv_area;
      const float w1 = ((c.x - sample_x) * (a.y - sample_y) -
                        (a.x - sample_x) * (c.y - sample_y)) *
                       inv_area;
      const float w2 = 1.0f - w0 - w1;
      if (w0 < 0 || w1 < 0 || w2 < 0)
        continue;
      const float inv_z = w0 * a.inv_z + w1 * b.inv_z + w2 * c.inv_z;
      if (inv_z <= 0)
        continue;
      const std::size_t at = row + static_cast<std::size_t>(px);
      if (inv_z <= depth[at])
        continue;
      depth[at] = inv_z;
      pixels[at] = colour;
      ++stats->billboard_pixels;
    }
  }
}

// A projected triangle kept until the solid pass runs. Opaque and cutout
// triangles share this list so the parallel strips walk it in the same order.
struct TexturedTriangle {
  ScreenVertex v[3];
  TileSampler sampler;
  std::uint32_t tint = 0xFFFFFF;
  int flat_shade = 255;
  bool smooth = false;
  bool cutout = false;
  float min_y = 0.0f, max_y = 0.0f;
};

struct BillboardTriangle {
  SolidVertex v[3];
  std::uint32_t colour = 0xFFFFFFFF;
  float min_y = 0.0f, max_y = 0.0f;
};

// A projected translucent polygon kept until the solid pass and billboards are
// done; sorted back-to-front by camera-space depth.
struct PendingTranslucent {
  ScreenVertex vertex[8];
  int count = 0;
  TileSampler sampler;
  std::uint32_t tint = 0xFFFFFF;
  int flat_shade = 255;
  bool smooth = false;
  float depth_key = 0.0f;
  float min_y = 0.0f, max_y = 0.0f;
};

int strip_count(int width, int height) {
  const std::size_t pixels = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  if (pixels < 200000)
    return 1;
  const unsigned cores = std::thread::hardware_concurrency();
  if (cores <= 1)
    return 1;
  return static_cast<int>(std::min(4u, cores));
}

} // namespace

void render_world(std::uint32_t* pixels, int width, int height, const BlockAtlas& atlas,
                  const std::vector<MeshQuad>& quads, const Camera& camera, RenderStats* stats) {
  const std::vector<const std::vector<MeshQuad>*> batches{&quads};
  render_world_batches(pixels, width, height, atlas, batches, camera, stats);
}

void render_world_batches(std::uint32_t* pixels, int width, int height,
                          const BlockAtlas& atlas,
                          const std::vector<const std::vector<MeshQuad>*>& batches,
                          const Camera& camera, RenderStats* stats,
                          const std::vector<Billboard>* billboards) {
  RenderStats local;
  if (stats == nullptr)
    stats = &local;
  *stats = RenderStats{};
  if (pixels == nullptr || width <= 0 || height <= 0)
    return;

  const bool underwater = camera.underwater;
  const std::uint32_t fog_colour = underwater ? kWaterFog : camera.horizon;
  const float fog_start = underwater ? kWaterFogStart : camera.fog_start;
  const float fog_end = underwater ? kWaterFogEnd : camera.fog_end;

  if (underwater) {
    for (int y = 0; y < height; ++y) {
      const float t = static_cast<float>(y) / static_cast<float>(std::max(1, height - 1));
      const std::uint32_t colour = mix(kWaterSkyTop, kWaterSkyBottom, t);
      std::fill(pixels + static_cast<std::size_t>(y) * static_cast<std::size_t>(width),
                pixels + static_cast<std::size_t>(y + 1) * static_cast<std::size_t>(width), colour);
    }
  } else {
    for (int y = 0; y < height; ++y) {
      const float t = static_cast<float>(y) / static_cast<float>(std::max(1, height - 1));
      const std::uint32_t colour = mix(camera.zenith, camera.horizon, 0.15f + 0.85f * t);
      std::fill(pixels + static_cast<std::size_t>(y) * static_cast<std::size_t>(width),
                pixels + static_cast<std::size_t>(y + 1) * static_cast<std::size_t>(width), colour);
    }
  }

  // Scratch buffers survive across frames on the render thread, so a 60 FPS
  // loop does not allocate a few megabytes of depth each tick. The triangle
  // lists are ordinary locals (the strip workers read the main thread's list,
  // not a worker-local copy).
  thread_local std::vector<float> depth_scratch;
  depth_scratch.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
  std::fill(depth_scratch.begin(), depth_scratch.end(), 0.0f);
  float* const depth = depth_scratch.data();
  std::vector<TexturedTriangle> solid_triangles;
  std::vector<BillboardTriangle> billboard_triangles;
  std::vector<PendingTranslucent> translucent;
  solid_triangles.reserve(4096);
  billboard_triangles.reserve(256);
  translucent.reserve(1024);

  const float yaw = camera.yaw * kPi / 180.0f;
  const float pitch = camera.pitch * kPi / 180.0f;
  const Vec3 forward{-std::sin(yaw) * std::cos(pitch), -std::sin(pitch),
                     std::cos(yaw) * std::cos(pitch)};
  const Vec3 right = normalize(cross(forward, Vec3{0, 1, 0}));
  const Vec3 up = cross(right, forward);
  const Vec3 eye{static_cast<float>(camera.x), static_cast<float>(camera.y),
                 static_cast<float>(camera.z)};
  const float focal = (static_cast<float>(height) * 0.5f) / std::tan(camera.fov * kPi / 360.0f);
  const float cx = static_cast<float>(width) * 0.5f;
  const float cy = static_cast<float>(height) * 0.5f;

  ClipVertex polygon[8];
  ScreenVertex projected[8];
  for (const std::vector<MeshQuad>* batch : batches) {
    if (batch == nullptr)
      continue;
    for (const MeshQuad& quad : *batch) {
      // Back-face culling: a cube/model face whose outward normal points away
      // from the eye can never be visible. Non-AO model faces (cross plants,
      // rails) are double-sided and keep both faces.
      if (!quad.double_sided && quad.face >= 0 && quad.face < 6) {
        const float* n = kFaceNormal[quad.face];
        float mx = 0.0f, my = 0.0f, mz = 0.0f;
        for (int i = 0; i < 4; ++i) {
          mx += quad.corner[i][0];
          my += quad.corner[i][1];
          mz += quad.corner[i][2];
        }
        const float to_eye_x = eye.x - mx * 0.25f;
        const float to_eye_y = eye.y - my * 0.25f;
        const float to_eye_z = eye.z - mz * 0.25f;
        if (n[0] * to_eye_x + n[1] * to_eye_y + n[2] * to_eye_z <= 0.0f)
          continue;
      }

      const bool smooth = quad.corner_shade[0] != 0 || quad.corner_shade[1] != 0 ||
                          quad.corner_shade[2] != 0 || quad.corner_shade[3] != 0;
      int behind = 0;
      for (int i = 0; i < 4; ++i) {
        const Vec3 world{quad.corner[i][0], quad.corner[i][1], quad.corner[i][2]};
        const Vec3 delta = world - eye;
        polygon[i].position = Vec3{dot(delta, right), dot(delta, up), dot(delta, forward)};
        polygon[i].u = quad.uv[i][0];
        polygon[i].v = quad.uv[i][1];
        polygon[i].shade = smooth ? static_cast<float>(quad.corner_shade[i]) / 255.0f : 1.0f;
        if (polygon[i].position.z < kNear)
          ++behind;
      }
      if (behind == 4)
        continue;

      // Clip against the near plane.
      ClipVertex clipped[8];
      int count = 0;
      for (int i = 0; i < 4; ++i) {
        const ClipVertex& current = polygon[i];
        const ClipVertex& next = polygon[(i + 1) % 4];
        const bool current_in = current.position.z >= kNear;
        const bool next_in = next.position.z >= kNear;
        if (current_in)
          clipped[count++] = current;
        if (current_in != next_in) {
          const float t = (kNear - current.position.z) / (next.position.z - current.position.z);
          clipped[count++] = lerp(current, next, t);
        }
      }
      if (count < 3)
        continue;

      for (int i = 0; i < count; ++i) {
        const float inv_z = 1.0f / clipped[i].position.z;
        projected[i].x = cx + clipped[i].position.x * focal * inv_z;
        projected[i].y = cy - clipped[i].position.y * focal * inv_z;
        projected[i].inv_z = inv_z;
        projected[i].u_over_z = clipped[i].u * inv_z;
        projected[i].v_over_z = clipped[i].v * inv_z;
        projected[i].shade_over_z = smooth ? clipped[i].shade * inv_z : 0.0f;
      }
      float double_area = 0;
      for (int i = 0; i < count; ++i)
        double_area += projected[i].x * projected[(i + 1) % count].y -
                       projected[(i + 1) % count].x * projected[i].y;
      const int level = mip_for(std::fabs(double_area) * 0.5f, atlas);
      const TileSampler sampler = make_sampler(atlas, level, quad.tile);
      if (!sampler.valid)
        continue;

      if (quad.layer == RenderLayer::Translucent) {
        PendingTranslucent pending;
        pending.count = count;
        pending.sampler = sampler;
        pending.tint = quad.tint;
        pending.flat_shade = quad.shade;
        pending.smooth = smooth;
        float depth_sum = 0.0f;
        float min_y = projected[0].y, max_y = projected[0].y;
        for (int i = 0; i < count; ++i) {
          pending.vertex[i] = projected[i];
          depth_sum += clipped[i].position.z;
          min_y = std::min(min_y, projected[i].y);
          max_y = std::max(max_y, projected[i].y);
        }
        pending.depth_key = depth_sum / static_cast<float>(count);
        pending.min_y = min_y;
        pending.max_y = max_y;
        translucent.push_back(pending);
        ++stats->quads;
        stats->triangles += count - 2;
        continue;
      }

      const bool cutout = quad.layer == RenderLayer::Cutout;
      ++stats->quads;
      for (int i = 1; i + 1 < count; ++i) {
        TexturedTriangle tri;
        tri.v[0] = projected[0];
        tri.v[1] = projected[i];
        tri.v[2] = projected[i + 1];
        tri.sampler = sampler;
        tri.tint = quad.tint;
        tri.flat_shade = quad.shade;
        tri.smooth = smooth;
        tri.cutout = cutout;
        tri.min_y = std::min({tri.v[0].y, tri.v[1].y, tri.v[2].y});
        tri.max_y = std::max({tri.v[0].y, tri.v[1].y, tri.v[2].y});
        solid_triangles.push_back(tri);
        ++stats->triangles;
      }
    }
  }

  if (billboards != nullptr && !billboards->empty()) {
    // A camera-facing quad standing on the entity's feet, turned about the world's
    // up axis only (a billboard that pitched with the camera would lie down when a
    // player looked down). The depth buffer is the terrain's, so a mob behind a
    // hill writes nothing.
    const float facing_x = std::cos(yaw);
    const float facing_z = -std::sin(yaw);
    SolidVertex solid[8];
    for (const Billboard& billboard : *billboards) {
      const float half = billboard.width * 0.5f;
      const float fx = static_cast<float>(billboard.x);
      const float fy = static_cast<float>(billboard.y);
      const float fz = static_cast<float>(billboard.z);
      const Vec3 corners[4] = {
          {fx - facing_x * half, fy, fz - facing_z * half},
          {fx + facing_x * half, fy, fz + facing_z * half},
          {fx + facing_x * half, fy + billboard.height, fz + facing_z * half},
          {fx - facing_x * half, fy + billboard.height, fz - facing_z * half},
      };
      ClipVertex bb_polygon[4];
      int behind = 0;
      for (int i = 0; i < 4; ++i) {
        const Vec3 delta = corners[i] - eye;
        bb_polygon[i].position = Vec3{dot(delta, right), dot(delta, up), dot(delta, forward)};
        bb_polygon[i].u = 0.0f;
        bb_polygon[i].v = 0.0f;
        bb_polygon[i].shade = 1.0f;
        if (bb_polygon[i].position.z < kNear)
          ++behind;
      }
      if (behind == 4)
        continue;
      ClipVertex clipped[8];
      int count = 0;
      for (int i = 0; i < 4; ++i) {
        const ClipVertex& current = bb_polygon[i];
        const ClipVertex& next = bb_polygon[(i + 1) % 4];
        const bool current_in = current.position.z >= kNear;
        const bool next_in = next.position.z >= kNear;
        if (current_in)
          clipped[count++] = current;
        if (current_in != next_in) {
          const float t = (kNear - current.position.z) / (next.position.z - current.position.z);
          clipped[count++] = lerp(current, next, t);
        }
      }
      if (count < 3)
        continue;
      for (int i = 0; i < count; ++i) {
        const float inv_z = 1.0f / clipped[i].position.z;
        solid[i].x = cx + clipped[i].position.x * focal * inv_z;
        solid[i].y = cy - clipped[i].position.y * focal * inv_z;
        solid[i].inv_z = inv_z;
      }
      ++stats->billboards;
      for (int i = 1; i + 1 < count; ++i) {
        BillboardTriangle tri;
        tri.v[0] = solid[0];
        tri.v[1] = solid[i];
        tri.v[2] = solid[i + 1];
        tri.colour = billboard.colour;
        tri.min_y = std::min({tri.v[0].y, tri.v[1].y, tri.v[2].y});
        tri.max_y = std::max({tri.v[0].y, tri.v[1].y, tri.v[2].y});
        billboard_triangles.push_back(tri);
      }
    }
  }

  const int strips = strip_count(width, height);
  // Runs `body(y0, y1, stats)` over horizontal strips. Strips write disjoint
  // rows of the pixel and depth buffers, so each thread touches its own bytes
  // and the output stays identical to the single-threaded order.
  const auto run_parallel = [&](auto&& body) {
    if (strips <= 1) {
      body(0, height, stats);
      return;
    }
    std::vector<RenderStats> partial(static_cast<std::size_t>(strips));
    std::vector<std::thread> workers;
    workers.reserve(static_cast<std::size_t>(strips));
    for (int s = 0; s < strips; ++s) {
      const int y0 = height * s / strips;
      const int y1 = height * (s + 1) / strips;
      workers.emplace_back([&, s, y0, y1] { body(y0, y1, &partial[static_cast<std::size_t>(s)]); });
    }
    for (std::thread& worker : workers)
      worker.join();
    for (const RenderStats& part : partial) {
      stats->pixels += part.pixels;
      stats->billboard_pixels += part.billboard_pixels;
    }
  };

  // Pass 1: opaque/cutout terrain and then entity billboards. Terrain comes
  // first in every strip so billboards stay depth-tested behind hills.
  run_parallel([&](int y0, int y1, RenderStats* local_stats) {
    const float clip_top = static_cast<float>(y0) - 1.0f;
    const float clip_bottom = static_cast<float>(y1) + 1.0f;
    for (const TexturedTriangle& tri : solid_triangles) {
      if (tri.max_y < clip_top || tri.min_y > clip_bottom)
        continue;
      if (tri.smooth) {
        raster_triangle_smooth(pixels, depth, width, y0, y1, tri.v[0], tri.v[1], tri.v[2],
                               tri.sampler, tri.tint, tri.cutout, fog_start, fog_end,
                               fog_colour, local_stats);
      } else {
        raster_triangle(pixels, depth, width, y0, y1, tri.v[0], tri.v[1], tri.v[2], tri.sampler,
                        tri.tint, tri.flat_shade, tri.cutout, fog_start, fog_end, fog_colour,
                        local_stats);
      }
    }
    for (const BillboardTriangle& tri : billboard_triangles) {
      if (tri.max_y < clip_top || tri.min_y > clip_bottom)
        continue;
      raster_solid_triangle(pixels, depth, width, y0, y1, tri.v[0], tri.v[1], tri.v[2],
                            tri.colour, local_stats);
    }
  });

  if (!translucent.empty() || underwater) {
    if (!translucent.empty()) {
      std::stable_sort(translucent.begin(), translucent.end(),
                       [](const PendingTranslucent& a, const PendingTranslucent& b) {
                         return a.depth_key > b.depth_key;
                       });
    }
    // Pass 2: back-to-front translucent geometry (water, ice, glass), then the
    // underwater tint over every pixel in the strip.
    run_parallel([&](int y0, int y1, RenderStats* local_stats) {
      const float clip_top = static_cast<float>(y0) - 1.0f;
      const float clip_bottom = static_cast<float>(y1) + 1.0f;
      for (const PendingTranslucent& pending : translucent) {
        if (pending.max_y < clip_top || pending.min_y > clip_bottom)
          continue;
        for (int i = 1; i + 1 < pending.count; ++i) {
          raster_translucent_triangle(pixels, depth, width, y0, y1, pending.vertex[0],
                                      pending.vertex[i], pending.vertex[i + 1], pending.sampler,
                                      pending.tint, pending.smooth, pending.flat_shade, fog_start,
                                      fog_end, fog_colour, local_stats);
        }
      }
      if (underwater) {
        const std::size_t begin = static_cast<std::size_t>(y0) * static_cast<std::size_t>(width);
        const std::size_t end = static_cast<std::size_t>(y1) * static_cast<std::size_t>(width);
        for (std::size_t i = begin; i < end; ++i)
          pixels[i] = mix(pixels[i], kWaterTint, kWaterTintStrength);
      }
    });
  }
}

} // namespace mc::client
