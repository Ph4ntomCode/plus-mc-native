// SPDX-License-Identifier: GPL-3.0-or-later

#include "raster.h"

#include <algorithm>
#include <cmath>

namespace mc::client {
namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kNear = 0.05f;
// The vanilla overworld sky at morning: a pale blue that deepens towards the
// zenith. Fog fades a distant face into the horizon colour.
constexpr std::uint32_t kSkyZenith = 0x00789BFF;
constexpr std::uint32_t kSkyHorizon = 0x00C6DCFF;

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
struct ClipVertex {
  Vec3 position;
  float u = 0, v = 0;
};
ClipVertex lerp(const ClipVertex& a, const ClipVertex& b, float t) {
  return ClipVertex{Vec3{a.position.x + (b.position.x - a.position.x) * t,
                         a.position.y + (b.position.y - a.position.y) * t,
                         a.position.z + (b.position.z - a.position.z) * t},
                    a.u + (b.u - a.u) * t, a.v + (b.v - a.v) * t};
}

struct ScreenVertex {
  float x = 0, y = 0; // pixels
  float inv_z = 0;    // 1/camera-z; larger is nearer, and 1/inv_z is the depth
  float u_over_z = 0, v_over_z = 0;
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

std::uint32_t sample_tile(const BlockAtlas& atlas, int level, int tile, float u, float v) {
  const int actual_level = (level <= 0 || atlas.mips.empty()) ? 0 : level;
  const Image& image = (actual_level == 0)
                           ? atlas.image
                           : atlas.mips[static_cast<std::size_t>(std::min<std::size_t>(
                                 static_cast<std::size_t>(actual_level), atlas.mips.size() - 1))];
  const int tile_size = std::max(1, image.width / std::max(1, atlas.columns));
  const int origin_x = (tile % atlas.columns) * tile_size;
  const int origin_y = (tile / atlas.columns) * tile_size;
  const int x = origin_x + std::clamp(static_cast<int>(u * static_cast<float>(tile_size)), 0,
                                      tile_size - 1);
  const int y = origin_y + std::clamp(static_cast<int>(v * static_cast<float>(tile_size)), 0,
                                      tile_size - 1);
  if (x < 0 || y < 0 || x >= image.width || y >= image.height)
    return 0;
  const std::size_t at = (static_cast<std::size_t>(y) * static_cast<std::size_t>(image.width) +
                          static_cast<std::size_t>(x)) *
                         4;
  return (static_cast<std::uint32_t>(image.rgba[at]) << 16) |
         (static_cast<std::uint32_t>(image.rgba[at + 1]) << 8) |
         static_cast<std::uint32_t>(image.rgba[at + 2]);
}

void raster_triangle(std::uint32_t* pixels, float* depth, int width, int height,
                     const BlockAtlas& atlas, const ScreenVertex& a, const ScreenVertex& b,
                     const ScreenVertex& c, int level, int tile, int shade, float fog_start,
                     float fog_end, RenderStats* stats) {
  const float area = edge(a, b, c.x, c.y);
  if (std::fabs(area) < 1e-6f)
    return;
  const float inv_area = 1.0f / area;
  int min_x = std::max(0, static_cast<int>(std::floor(std::min({a.x, b.x, c.x}))));
  int max_x = std::min(width - 1, static_cast<int>(std::ceil(std::max({a.x, b.x, c.x}))));
  int min_y = std::max(0, static_cast<int>(std::floor(std::min({a.y, b.y, c.y}))));
  int max_y = std::min(height - 1, static_cast<int>(std::ceil(std::max({a.y, b.y, c.y}))));
  if (min_x > max_x || min_y > max_y)
    return;
  const float shade_scale = static_cast<float>(shade) / 255.0f;
  for (int py = min_y; py <= max_y; ++py) {
    const float sample_y = static_cast<float>(py) + 0.5f;
    for (int px = min_x; px <= max_x; ++px) {
      const float sample_x = static_cast<float>(px) + 0.5f;
      const float w0 = edge(b, c, sample_x, sample_y) * inv_area;
      const float w1 = edge(c, a, sample_x, sample_y) * inv_area;
      const float w2 = 1.0f - w0 - w1;
      if (w0 < 0 || w1 < 0 || w2 < 0)
        continue;
      const float inv_z = w0 * a.inv_z + w1 * b.inv_z + w2 * c.inv_z;
      if (inv_z <= 0)
        continue;
      const std::size_t at = static_cast<std::size_t>(py) * static_cast<std::size_t>(width) +
                             static_cast<std::size_t>(px);
      if (inv_z <= depth[at])
        continue;
      depth[at] = inv_z;
      const float z = 1.0f / inv_z;
      const float u = (w0 * a.u_over_z + w1 * b.u_over_z + w2 * c.u_over_z) * z;
      const float v = (w0 * a.v_over_z + w1 * b.v_over_z + w2 * c.v_over_z) * z;
      std::uint32_t colour = sample_tile(atlas, level, tile, u, v);
      colour = scale(colour, shade_scale);
      const float fog = (fog_end > fog_start)
                            ? std::clamp((z - fog_start) / (fog_end - fog_start), 0.0f, 1.0f)
                            : 0.0f;
      if (fog > 0)
        colour = mix(colour, kSkyHorizon, fog);
      pixels[at] = colour;
      ++stats->pixels;
    }
  }
}

// The billboard's triangle: the same depth test and coverage rule as a textured
// quad, without a texture or fog — one flat colour for the whole face.
struct SolidVertex {
  float x = 0;
  float y = 0;
  float inv_z = 0;
};

void raster_solid_triangle(std::uint32_t* pixels, float* depth, int width, int height,
                           const SolidVertex& a, const SolidVertex& b, const SolidVertex& c,
                           std::uint32_t colour, RenderStats* stats) {
  const float area = (b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y);
  if (std::fabs(area) < 1e-6f)
    return;
  const float inv_area = 1.0f / area;
  int min_x = std::max(0, static_cast<int>(std::floor(std::min({a.x, b.x, c.x}))));
  int max_x = std::min(width - 1, static_cast<int>(std::ceil(std::max({a.x, b.x, c.x}))));
  int min_y = std::max(0, static_cast<int>(std::floor(std::min({a.y, b.y, c.y}))));
  int max_y = std::min(height - 1, static_cast<int>(std::ceil(std::max({a.y, b.y, c.y}))));
  if (min_x > max_x || min_y > max_y)
    return;
  for (int py = min_y; py <= max_y; ++py) {
    const float sample_y = static_cast<float>(py) + 0.5f;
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
      const std::size_t at = static_cast<std::size_t>(py) * static_cast<std::size_t>(width) +
                             static_cast<std::size_t>(px);
      if (inv_z <= depth[at])
        continue;
      depth[at] = inv_z;
      pixels[at] = colour;
      ++stats->billboard_pixels;
    }
  }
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

  for (int y = 0; y < height; ++y) {
    const float t = static_cast<float>(y) / static_cast<float>(std::max(1, height - 1));
    const std::uint32_t colour = mix(kSkyZenith, kSkyHorizon, 0.15f + 0.85f * t);
    std::fill(pixels + static_cast<std::size_t>(y) * static_cast<std::size_t>(width),
              pixels + static_cast<std::size_t>(y + 1) * static_cast<std::size_t>(width), colour);
  }
  std::vector<float> depth(static_cast<std::size_t>(width) * static_cast<std::size_t>(height),
                           0.0f);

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
      int behind = 0;
      for (int i = 0; i < 4; ++i) {
        const Vec3 world{quad.corner[i][0], quad.corner[i][1], quad.corner[i][2]};
        const Vec3 delta = world - eye;
        polygon[i].position = Vec3{dot(delta, right), dot(delta, up), dot(delta, forward)};
        polygon[i].u = quad.uv[i][0];
        polygon[i].v = quad.uv[i][1];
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
      }
      float double_area = 0;
      for (int i = 0; i < count; ++i)
        double_area += projected[i].x * projected[(i + 1) % count].y -
                       projected[(i + 1) % count].x * projected[i].y;
      const int level = mip_for(std::fabs(double_area) * 0.5f, atlas);
      ++stats->quads;
      for (int i = 1; i + 1 < count; ++i) {
        ++stats->triangles;
        raster_triangle(pixels, depth.data(), width, height, atlas, projected[0], projected[i],
                        projected[i + 1], level, quad.tile, quad.shade, camera.fog_start,
                        camera.fog_end, stats);
      }
    }
  }

  if (billboards == nullptr || billboards->empty())
    return;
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
    ClipVertex polygon[4];
    int behind = 0;
    for (int i = 0; i < 4; ++i) {
      const Vec3 delta = corners[i] - eye;
      polygon[i].position = Vec3{dot(delta, right), dot(delta, up), dot(delta, forward)};
      polygon[i].u = 0.0f;
      polygon[i].v = 0.0f;
      if (polygon[i].position.z < kNear)
        ++behind;
    }
    if (behind == 4)
      continue;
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
      solid[i].x = cx + clipped[i].position.x * focal * inv_z;
      solid[i].y = cy - clipped[i].position.y * focal * inv_z;
      solid[i].inv_z = inv_z;
    }
    ++stats->billboards;
    for (int i = 1; i + 1 < count; ++i)
      raster_solid_triangle(pixels, depth.data(), width, height, solid[0], solid[i],
                            solid[i + 1], billboard.colour, stats);
  }
}

} // namespace mc::client
