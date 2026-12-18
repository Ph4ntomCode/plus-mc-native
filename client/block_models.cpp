// SPDX-License-Identifier: GPL-3.0-or-later

#include "block_models.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "asset_cache.h"
#include "json.hpp"

namespace mc::client {
namespace {

constexpr double kPi = 3.14159265358979323846;

// Face ordinals shared with MeshQuad: 0 +Y, 1 -Y, 2 -Z, 3 +Z, 4 -X, 5 +X.
constexpr const char* kFaceNames[6] = {"up", "down", "north", "south", "west", "east"};
struct V3 {
  double x = 0, y = 0, z = 0;
};

V3 operator-(const V3& a, const V3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator+(const V3& a, const V3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }

// Same handedness conventions as the blockstate JSON:
//   x: right-handed around +X (+Y becomes +Z at +90)
//   y: clockwise when viewed from above (-Z becomes +X at +90)
//   z: right-handed around +Z
V3 rotate_axis(const V3& p, char axis, double degrees) {
  const double radians = degrees * kPi / 180.0;
  const double c = std::cos(radians);
  const double s = std::sin(radians);
  switch (axis) {
  case 'x':
    return {p.x, p.y * c - p.z * s, p.y * s + p.z * c};
  case 'y':
    return {p.x * c - p.z * s, p.y, p.x * s + p.z * c};
  case 'z':
    return {p.x * c - p.y * s, p.x * s + p.y * c, p.z};
  default:
    return p;
  }
}

int face_from_name(std::string_view name) {
  for (int face = 0; face < 6; ++face) {
    if (name == kFaceNames[face])
      return face;
  }
  return -1;
}

V3 normal_for_face(int face) {
  switch (face) {
  case 0:
    return {0, 1, 0};
  case 1:
    return {0, -1, 0};
  case 2:
    return {0, 0, -1};
  case 3:
    return {0, 0, 1};
  case 4:
    return {-1, 0, 0};
  case 5:
    return {1, 0, 0};
  default:
    return {0, 0, 0};
  }
}

int face_from_normal(const V3& n) {
  const double ax = std::fabs(n.x), ay = std::fabs(n.y), az = std::fabs(n.z);
  if (ay >= ax && ay >= az)
    return n.y >= 0 ? 0 : 1;
  if (az >= ax)
    return n.z >= 0 ? 3 : 2;
  return n.x >= 0 ? 5 : 4;
}

struct TextureDef {
  std::string ref;
  bool force_translucent = false;
};

struct ResolvedTexture {
  std::string name;
  bool force_translucent = false;
  bool valid() const { return !name.empty(); }
};

struct ModelEntry {
  std::string model;
  double rot_x = 0;
  double rot_y = 0;
  bool uvlock = false;
};

struct LoadedModel {
  std::vector<pj::J> elements;
  std::unordered_map<std::string, TextureDef> textures;
  bool has_elements = false;
  bool ambient_occlusion = true;
};

struct ElementRotation {
  bool present = false;
  V3 origin{8, 8, 8};
  char axis = 'y';
  double angle = 0;
  bool rescale = false;
};

std::string_view trim_path(std::string_view text) {
  while (!text.empty() && (text.front() == '/' || text.front() == ' '))
    text.remove_prefix(1);
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
    text.remove_suffix(1);
  return text;
}

std::string model_asset_path(std::string_view id) {
  id = trim_path(id);
  std::string ns = "minecraft";
  std::string_view path = id;
  const std::size_t colon = id.find(':');
  if (colon != std::string_view::npos) {
    ns.assign(id.substr(0, colon));
    path = id.substr(colon + 1);
    if (ns.empty())
      ns = "minecraft";
  }
  if (path.size() >= 5 && path.substr(path.size() - 5) == ".json")
    path.remove_suffix(5);
  return "assets/" + ns + "/models/" + std::string(path) + ".json";
}

std::string blockstate_asset_path(std::string_view block_name) {
  block_name = trim_path(block_name);
  std::string ns = "minecraft";
  std::string_view path = block_name;
  const std::size_t colon = block_name.find(':');
  if (colon != std::string_view::npos) {
    ns.assign(block_name.substr(0, colon));
    path = block_name.substr(colon + 1);
    if (ns.empty())
      ns = "minecraft";
  }
  if (path.size() >= 5 && path.substr(path.size() - 5) == ".json")
    path.remove_suffix(5);
  return "assets/" + ns + "/blockstates/" + std::string(path) + ".json";
}

bool ends_with(std::string_view text, std::string_view suffix) {
  return text.size() >= suffix.size() &&
         text.substr(text.size() - suffix.size()) == suffix;
}

void append_pairs(std::string_view text,
                  std::vector<std::pair<std::string, std::string>>* out) {
  out->clear();
  if (text.empty())
    return;
  std::size_t start = 0;
  while (start <= text.size()) {
    std::size_t comma = text.find(',', start);
    if (comma == std::string_view::npos)
      comma = text.size();
    const std::string_view part = text.substr(start, comma - start);
    const std::size_t eq = part.find('=');
    if (eq != std::string_view::npos && eq > 0 && eq + 1 < part.size())
      out->emplace_back(std::string(part.substr(0, eq)),
                        std::string(part.substr(eq + 1)));
    if (comma == text.size())
      break;
    start = comma + 1;
  }
}

bool read_numbers(const pj::J* value, std::size_t count, double* out) {
  if (value == nullptr || !value->is_array())
    return false;
  const auto& items = value->array_items();
  if (items.size() < count)
    return false;
  for (std::size_t i = 0; i < count; ++i) {
    if (!items[i].is_number())
      return false;
    out[i] = items[i].as_number();
  }
  return true;
}

bool text_matches(const pj::J& value, const std::string& state_value) {
  if (value.is_string())
    return value.as_string() == state_value;
  if (value.is_bool())
    return std::string(value.as_bool() ? "true" : "false") == state_value;
  if (value.is_number()) {
    const double number = value.as_number();
    const long long integer = static_cast<long long>(number);
    if (std::fabs(number - static_cast<double>(integer)) < 1e-9)
      return std::to_string(integer) == state_value;
    return false;
  }
  if (value.is_array()) {
    for (const pj::J& item : value.array_items())
      if (text_matches(item, state_value))
        return true;
  }
  return false;
}

bool eval_condition(const pj::J& condition,
                    const std::unordered_map<std::string, std::string>& state) {
  if (!condition.is_object())
    return false;
  for (const auto& [key, value] : condition.object_items()) {
    if (key == "OR") {
      if (!value.is_array())
        return false;
      bool any = false;
      for (const pj::J& child : value.array_items()) {
        if (eval_condition(child, state)) {
          any = true;
          break;
        }
      }
      if (!any)
        return false;
    } else if (key == "AND") {
      if (!value.is_array())
        return false;
      for (const pj::J& child : value.array_items())
        if (!eval_condition(child, state))
          return false;
    } else {
      const auto it = state.find(key);
      const std::string state_value = it == state.end() ? std::string() : it->second;
      if (!text_matches(value, state_value))
        return false;
    }
  }
  return true;
}

bool parse_entry(const pj::J& value, ModelEntry* entry) {
  if (!value.is_object())
    return false;
  const pj::J* model = value.find("model");
  if (model == nullptr || !model->is_string() || model->as_string().empty())
    return false;
  entry->model = model->as_string();
  entry->rot_x = 0;
  entry->rot_y = 0;
  entry->uvlock = false;
  if (const pj::J* x = value.find("x"); x != nullptr && x->is_number())
    entry->rot_x = x->as_number();
  if (const pj::J* y = value.find("y"); y != nullptr && y->is_number())
    entry->rot_y = y->as_number();
  if (const pj::J* uvlock = value.find("uvlock");
      uvlock != nullptr && uvlock->is_bool())
    entry->uvlock = uvlock->as_bool();
  return true;
}

// A variant/apply array is a weighted list of alternatives; pick the first
// valid object deterministically.
void append_apply_entries(const pj::J& apply, std::vector<ModelEntry>* entries) {
  if (apply.is_object()) {
    ModelEntry entry;
    if (parse_entry(apply, &entry))
      entries->push_back(std::move(entry));
    return;
  }
  if (!apply.is_array())
    return;
  for (const pj::J& item : apply.array_items()) {
    ModelEntry entry;
    if (parse_entry(item, &entry)) {
      entries->push_back(std::move(entry));
      break;
    }
  }
}

bool parse_texture_def(const pj::J& value, TextureDef* out) {
  if (value.is_string()) {
    out->ref = value.as_string();
    out->force_translucent = false;
    return !out->ref.empty();
  }
  if (!value.is_object())
    return false;
  const pj::J* sprite = value.find("sprite");
  if (sprite == nullptr || !sprite->is_string())
    return false;
  out->ref = sprite->as_string();
  out->force_translucent = false;
  if (const pj::J* force = value.find("force_translucent");
      force != nullptr && force->is_bool())
    out->force_translucent = force->as_bool();
  return !out->ref.empty();
}

ResolvedTexture resolve_texture_ref(
    const std::string& input,
    const std::unordered_map<std::string, TextureDef>& textures) {
  ResolvedTexture out;
  std::string ref = input;
  bool force = false;
  for (int depth = 0; depth < 32; ++depth) {
    if (ref.empty() || ref[0] != '#')
      break;
    const auto it = textures.find(ref.substr(1));
    if (it == textures.end())
      return {};
    force = force || it->second.force_translucent;
    ref = it->second.ref;
  }
  if (ref.empty() || ref[0] == '#')
    return {};
  constexpr std::string_view kMinecraft = "minecraft:";
  if (ref.compare(0, kMinecraft.size(), kMinecraft) == 0)
    ref.erase(0, kMinecraft.size());
  if (ref.empty())
    return {};
  out.name = std::move(ref);
  out.force_translucent = force;
  return out;
}

ElementRotation parse_element_rotation(const pj::J* rotation) {
  ElementRotation out;
  if (rotation == nullptr || !rotation->is_object())
    return out;
  const pj::J* origin = rotation->find("origin");
  double values[3] = {8, 8, 8};
  if (origin != nullptr && read_numbers(origin, 3, values))
    out.origin = {values[0], values[1], values[2]};
  const pj::J* axis = rotation->find("axis");
  if (axis == nullptr || !axis->is_string())
    return ElementRotation{};
  const std::string& axis_name = axis->as_string();
  if (axis_name == "x")
    out.axis = 'x';
  else if (axis_name == "y")
    out.axis = 'y';
  else if (axis_name == "z")
    out.axis = 'z';
  else
    return ElementRotation{};
  const pj::J* angle = rotation->find("angle");
  if (angle == nullptr || !angle->is_number())
    return ElementRotation{};
  out.angle = angle->as_number();
  if (const pj::J* rescale = rotation->find("rescale");
      rescale != nullptr && rescale->is_bool())
    out.rescale = rescale->as_bool();
  out.present = true;
  return out;
}

V3 apply_element_rotation(V3 point, const ElementRotation& rotation) {
  if (!rotation.present)
    return point;
  point = point - rotation.origin;
  if (rotation.rescale) {
    // BlockElementRotation.computeRescale: for a single-axis rotation the
    // perpendicular axes scale by 1 / max(|cos|, |sin|), keeping the rotated
    // extent from shrinking or overflowing at non-90-degree angles.
    const double radians = rotation.angle * kPi / 180.0;
    const double c = std::cos(radians);
    const double s = std::sin(radians);
    const double factor = 1.0 / std::max(std::fabs(c), std::fabs(s));
    if (rotation.axis == 'x') {
      point.y *= factor;
      point.z *= factor;
    } else if (rotation.axis == 'y') {
      point.x *= factor;
      point.z *= factor;
    } else {
      point.x *= factor;
      point.y *= factor;
    }
  }
  point = rotate_axis(point, rotation.axis, rotation.angle);
  return point + rotation.origin;
}

V3 apply_blockstate_rotation(V3 point, double rot_x, double rot_y) {
  const V3 center{8, 8, 8};
  point = point - center;
  if (rot_x != 0)
    point = rotate_axis(point, 'x', rot_x);
  if (rot_y != 0)
    point = rotate_axis(point, 'y', rot_y);
  return point + center;
}

int rotate_face(int face, double rot_x, double rot_y) {
  if (face < 0 || face >= 6)
    return face;
  V3 normal = normal_for_face(face);
  if (rot_x != 0)
    normal = rotate_axis(normal, 'x', rot_x);
  if (rot_y != 0)
    normal = rotate_axis(normal, 'y', rot_y);
  return face_from_normal(normal);
}

// BlockMath's per-face local-to-global frames. A face's local UV plane uses
// +Z as the outward normal, so these rotations line up the local frame with
// the world face before the blockstate rotation is applied.
V3 face_local_to_global(int face, const V3& v) {
  switch (face) {
  case 0:
    return rotate_axis(v, 'x', -90); // up
  case 1:
    return rotate_axis(v, 'x', 90); // down
  case 2:
    return rotate_axis(v, 'y', 180); // north
  case 4:
    return rotate_axis(v, 'y', 90); // west
  case 5:
    return rotate_axis(v, 'y', -90); // east
  default:
    return v; // south
  }
}

V3 global_to_face_local(int face, const V3& v) {
  switch (face) {
  case 0:
    return rotate_axis(v, 'x', 90);
  case 1:
    return rotate_axis(v, 'x', -90);
  case 2:
    return rotate_axis(v, 'y', -180);
  case 4:
    return rotate_axis(v, 'y', -90);
  case 5:
    return rotate_axis(v, 'y', 90);
  default:
    return v;
  }
}

// Vanilla's uvlock: rotate the face UVs by the inverse of the blockstate
// rotation's face transform, so the texture keeps its original orientation
// while the blockstate rotates the geometry.
void apply_uv_lock(int face, double rot_x, double rot_y, double* u, double* v) {
  const int new_side = rotate_face(face, rot_x, rot_y);
  V3 local{*u - 0.5, *v - 0.5, 0.0};
  V3 world = face_local_to_global(new_side, local);
  if (rot_y != 0)
    world = rotate_axis(world, 'y', -rot_y);
  if (rot_x != 0)
    world = rotate_axis(world, 'x', -rot_x);
  const V3 back = global_to_face_local(face, world);
  *u = back.x + 0.5;
  *v = back.y + 0.5;
}

// Corners in vanilla FaceInfo vertex order, which is also the order UVs use
// (corner index shifted by the face rotation). Keeping one order here is what
// makes the north/south and down UV orientations match vanilla.
void base_corners(int face, double x1, double y1, double z1, double x2, double y2,
                  double z2, V3 corners[4]) {
  switch (face) {
  case 0: // up (+Y)
    corners[0] = {x1, y2, z1};
    corners[1] = {x1, y2, z2};
    corners[2] = {x2, y2, z2};
    corners[3] = {x2, y2, z1};
    break;
  case 1: // down (-Y)
    corners[0] = {x1, y1, z2};
    corners[1] = {x1, y1, z1};
    corners[2] = {x2, y1, z1};
    corners[3] = {x2, y1, z2};
    break;
  case 2: // north (-Z)
    corners[0] = {x2, y2, z1};
    corners[1] = {x2, y1, z1};
    corners[2] = {x1, y1, z1};
    corners[3] = {x1, y2, z1};
    break;
  case 3: // south (+Z)
    corners[0] = {x1, y2, z2};
    corners[1] = {x1, y1, z2};
    corners[2] = {x2, y1, z2};
    corners[3] = {x2, y2, z2};
    break;
  case 4: // west (-X)
    corners[0] = {x1, y2, z1};
    corners[1] = {x1, y1, z1};
    corners[2] = {x1, y1, z2};
    corners[3] = {x1, y2, z2};
    break;
  default: // east (+X)
    corners[0] = {x2, y2, z2};
    corners[1] = {x2, y1, z2};
    corners[2] = {x2, y1, z1};
    corners[3] = {x2, y2, z1};
    break;
  }
}

// FaceBakery.defaultFaceUV, using the normalized [min, max] element extents.
void default_uv(int face, double x1, double y1, double z1, double x2, double y2,
                double z2, double uv[4]) {
  switch (face) {
  case 0: // up
    uv[0] = x1;
    uv[1] = z1;
    uv[2] = x2;
    uv[3] = z2;
    break;
  case 1: // down
    uv[0] = x1;
    uv[1] = 16.0 - z2;
    uv[2] = x2;
    uv[3] = 16.0 - z1;
    break;
  case 2: // north
    uv[0] = 16.0 - x2;
    uv[1] = 16.0 - y2;
    uv[2] = 16.0 - x1;
    uv[3] = 16.0 - y1;
    break;
  case 3: // south
    uv[0] = x1;
    uv[1] = 16.0 - y2;
    uv[2] = x2;
    uv[3] = 16.0 - y1;
    break;
  case 4: // west
    uv[0] = z1;
    uv[1] = 16.0 - y2;
    uv[2] = z2;
    uv[3] = 16.0 - y1;
    break;
  default: // east
    uv[0] = 16.0 - z2;
    uv[1] = 16.0 - y2;
    uv[2] = 16.0 - z1;
    uv[3] = 16.0 - y1;
    break;
  }
}

void build_element(const pj::J& element,
                   const std::unordered_map<std::string, TextureDef>& textures,
                   double rot_x, double rot_y, bool uvlock, std::vector<ModelFace>* out) {
  if (!element.is_object())
    return;
  double from[3] = {}, to[3] = {};
  if (!read_numbers(element.find("from"), 3, from) ||
      !read_numbers(element.find("to"), 3, to))
    return;
  if (!element.has("faces"))
    return;
  const pj::J* faces = element.find("faces");
  if (faces == nullptr || !faces->is_object())
    return;

  const double x1 = std::min(from[0], to[0]);
  const double x2 = std::max(from[0], to[0]);
  const double y1 = std::min(from[1], to[1]);
  const double y2 = std::max(from[1], to[1]);
  const double z1 = std::min(from[2], to[2]);
  const double z2 = std::max(from[2], to[2]);
  const ElementRotation rotation = parse_element_rotation(element.find("rotation"));

  bool shade_up = false;
  bool shade_down = false;
  if (const pj::J* override_dir = element.find("shade_direction_override");
      override_dir != nullptr && override_dir->is_string()) {
    if (override_dir->as_string() == "up")
      shade_up = true;
    else if (override_dir->as_string() == "down")
      shade_down = true;
  }

  for (int face = 0; face < 6; ++face) {
    const pj::J* face_obj = faces->find(kFaceNames[face]);
    if (face_obj == nullptr || !face_obj->is_object())
      continue;
    const pj::J* texture_value = face_obj->find("texture");
    if (texture_value == nullptr || !texture_value->is_string())
      continue;
    const ResolvedTexture texture = resolve_texture_ref(texture_value->as_string(), textures);
    if (!texture.valid())
      continue;

    double uv[4];
    if (!read_numbers(face_obj->find("uv"), 4, uv))
      default_uv(face, x1, y1, z1, x2, y2, z2, uv);

    int uv_rotation = 0;
    if (const pj::J* rotation_value = face_obj->find("rotation");
        rotation_value != nullptr && rotation_value->is_number())
      uv_rotation = static_cast<int>(std::lround(rotation_value->as_number()));
    uv_rotation %= 360;
    if (uv_rotation < 0)
      uv_rotation += 360;

    // BlockElementFace.getU/getV: rotation permutes the four FaceInfo vertex
    // indices. It never moves UV coordinates away from their axis-aligned
    // bounds, which matters for non-square UVs such as the lectern's sides.
    double uv_corners[4][2] = {};
    const int uv_shift = (uv_rotation / 90) % 4;
    for (int corner = 0; corner < 4; ++corner) {
      const int vertex = (corner + uv_shift) % 4;
      const double u = (vertex == 0 || vertex == 1) ? uv[0] : uv[2];
      const double v = (vertex == 0 || vertex == 3) ? uv[1] : uv[3];
      uv_corners[corner][0] = u / 16.0;
      uv_corners[corner][1] = v / 16.0;
    }

    int cullface = -1;
    if (const pj::J* cull = face_obj->find("cullface");
        cull != nullptr && cull->is_string())
      cullface = face_from_name(cull->as_string());
    int tint_index = -1;
    if (const pj::J* tint = face_obj->find("tintindex");
        tint != nullptr && tint->is_number())
      tint_index = static_cast<int>(tint->as_int());
    bool face_shade_up = shade_up;
    bool face_shade_down = shade_down;
    if (const pj::J* override_dir = face_obj->find("shade_direction_override");
        override_dir != nullptr && override_dir->is_string()) {
      if (override_dir->as_string() == "up")
        face_shade_up = true;
      else if (override_dir->as_string() == "down")
        face_shade_down = true;
    }

    if (uvlock) {
      for (int corner = 0; corner < 4; ++corner)
        apply_uv_lock(face, rot_x, rot_y, &uv_corners[corner][0],
                      &uv_corners[corner][1]);
    }

    V3 corners[4];
    base_corners(face, x1, y1, z1, x2, y2, z2, corners);
    for (int corner = 0; corner < 4; ++corner) {
      corners[corner] = apply_element_rotation(corners[corner], rotation);
      corners[corner] = apply_blockstate_rotation(corners[corner], rot_x, rot_y);
    }
    // The baked face direction comes from the final rotated geometry, not
    // just the element's source face: rotated AO elements (lectern, dripstone,
    // sculk sensor...) need their real cardinal facing for light and culling.
    V3 normal = normal_for_face(face);
    if (rotation.present)
      normal = rotate_axis(normal, rotation.axis, rotation.angle);
    if (rot_x != 0)
      normal = rotate_axis(normal, 'x', rot_x);
    if (rot_y != 0)
      normal = rotate_axis(normal, 'y', rot_y);
    const int final_face = face_from_normal(normal);
    const int final_cullface = cullface < 0 ? -1 : rotate_face(cullface, rot_x, rot_y);

    ModelFace result;
    for (int corner = 0; corner < 4; ++corner) {
      result.corner[corner][0] = static_cast<float>(corners[corner].x / 16.0);
      result.corner[corner][1] = static_cast<float>(corners[corner].y / 16.0);
      result.corner[corner][2] = static_cast<float>(corners[corner].z / 16.0);
      result.uv[corner][0] = static_cast<float>(uv_corners[corner][0]);
      result.uv[corner][1] = static_cast<float>(uv_corners[corner][1]);
    }
    result.face = final_face;
    result.cullface = final_cullface;
    result.tint_index = tint_index;
    result.texture = texture.name;
    result.force_translucent = texture.force_translucent;
    result.shade_up = face_shade_up;
    result.shade_down = face_shade_down;
    out->push_back(std::move(result));
  }
}

} // namespace

struct BlockModelLibrary::Impl {
  AssetCacheManifest manifest;
  std::unordered_map<std::string, const AssetCacheFile*> files;
  std::unordered_map<std::string, std::shared_ptr<pj::J>> blockstate_cache;
  std::unordered_map<std::string, std::shared_ptr<LoadedModel>> model_cache;
  std::unordered_map<std::string, ResolvedBlockModel> resolved_cache;
  bool loaded = false;
  bool has_geometry = false;

  bool load(const AssetCacheManifest& source, std::string* error) {
    manifest = source;
    files.clear();
    blockstate_cache.clear();
    model_cache.clear();
    resolved_cache.clear();
    loaded = true;
    has_geometry = false;
    files.reserve(manifest.files.size());
    bool has_blockstates = false;
    bool has_models = false;
    for (const AssetCacheFile& entry : manifest.files) {
      files.emplace(entry.path, &entry);
      if (!ends_with(entry.path, ".json"))
        continue;
      if (entry.path.find("/blockstates/") != std::string::npos)
        has_blockstates = true;
      else if (entry.path.find("/models/") != std::string::npos)
        has_models = true;
    }
    if (manifest.source == nullptr || !has_blockstates || !has_models) {
      if (error != nullptr)
        *error = manifest.source == nullptr
                     ? "installed asset source is not available for block models"
                     : "asset cache has no blockstate/model JSON files";
      return false;
    }
    has_geometry = true;
    return true;
  }

  const AssetCacheFile* find_file(const std::string& path) const {
    const auto it = files.find(path);
    return it == files.end() ? nullptr : it->second;
  }

  bool read_json(const std::string& path, pj::J* out) const {
    const AssetCacheFile* entry = find_file(path);
    if (entry == nullptr)
      return false;
    std::string bytes;
    std::string error;
    if (!read_installed_asset(manifest, *entry, &bytes, &error))
      return false;
    try {
      *out = pj::J::parse(bytes);
    } catch (...) {
      return false;
    }
    return out->is_object();
  }

  const pj::J* get_blockstate(const std::string& block_name) {
    const std::string path = blockstate_asset_path(block_name);
    const auto found = blockstate_cache.find(path);
    if (found != blockstate_cache.end())
      return found->second.get();
    std::shared_ptr<pj::J> parsed;
    pj::J document;
    if (read_json(path, &document))
      parsed = std::make_shared<pj::J>(std::move(document));
    const auto inserted = blockstate_cache.emplace(path, std::move(parsed));
    return inserted.first->second.get();
  }

  std::shared_ptr<LoadedModel> get_model_path(
      const std::string& path, std::unordered_set<std::string>& visiting) {
    const auto cached = model_cache.find(path);
    if (cached != model_cache.end())
      return cached->second;
    if (visiting.find(path) != visiting.end())
      return nullptr;
    pj::J document;
    if (!read_json(path, &document)) {
      model_cache.emplace(path, nullptr);
      return nullptr;
    }
    visiting.insert(path);
    auto model = std::make_shared<LoadedModel>();
    try {
      if (const pj::J* parent = document.find("parent");
          parent != nullptr && parent->is_string() && !parent->as_string().empty()) {
        auto parent_model =
            get_model_path(model_asset_path(parent->as_string()), visiting);
        if (parent_model != nullptr) {
          model->elements = parent_model->elements;
          model->textures = parent_model->textures;
          model->has_elements = parent_model->has_elements;
          model->ambient_occlusion = parent_model->ambient_occlusion;
        }
      }
      if (const pj::J* textures = document.find("textures");
          textures != nullptr && textures->is_object()) {
        for (const auto& [name, value] : textures->object_items()) {
          TextureDef def;
          if (parse_texture_def(value, &def))
            model->textures[name] = std::move(def);
        }
      }
      if (const pj::J* elements = document.find("elements");
          elements != nullptr && elements->is_array()) {
        model->elements.clear();
        for (const pj::J& element : elements->array_items()) {
          if (element.is_object())
            model->elements.push_back(element);
        }
        model->has_elements = !model->elements.empty();
      }
      if (const pj::J* occlusion = document.find("ambientocclusion");
          occlusion != nullptr && occlusion->is_bool())
        model->ambient_occlusion = occlusion->as_bool();
    } catch (...) {
      visiting.erase(path);
      model_cache.emplace(path, nullptr);
      return nullptr;
    }
    visiting.erase(path);
    model_cache.emplace(path, model);
    return model;
  }

  std::shared_ptr<LoadedModel> get_model(const std::string& id) {
    std::unordered_set<std::string> visiting;
    return get_model_path(model_asset_path(id), visiting);
  }

  bool resolve_state(const std::string& block_name, const std::string& properties,
                     ResolvedBlockModel* out) {
    const pj::J* state = get_blockstate(block_name);
    if (state == nullptr)
      return false;
    std::vector<std::pair<std::string, std::string>> state_pairs;
    append_pairs(properties, &state_pairs);
    std::unordered_map<std::string, std::string> state_map;
    state_map.reserve(state_pairs.size() * 2 + 1);
    for (const auto& pair : state_pairs)
      state_map.emplace(pair.first, pair.second);

    std::vector<ModelEntry> entries;
    bool selected_variants = false;
    if (const pj::J* variants = state->find("variants");
        variants != nullptr && variants->is_object()) {
      selected_variants = true;
      const pj::J* chosen = nullptr;
      std::size_t best_score = 0;
      std::vector<std::pair<std::string, std::string>> key_pairs;
      for (const auto& [key, value] : variants->object_items()) {
        append_pairs(key, &key_pairs);
        bool matches = true;
        for (const auto& pair : key_pairs) {
          const auto it = state_map.find(pair.first);
          if (it == state_map.end() || it->second != pair.second) {
            matches = false;
            break;
          }
        }
        if (!matches)
          continue;
        const bool exact = key_pairs.size() == state_pairs.size();
        if (exact) {
          chosen = &value;
          break;
        }
        if (chosen == nullptr || key_pairs.size() > best_score) {
          chosen = &value;
          best_score = key_pairs.size();
        }
      }
      if (chosen != nullptr)
        append_apply_entries(*chosen, &entries);
    }
    if (!selected_variants) {
      if (const pj::J* multipart = state->find("multipart");
          multipart != nullptr && multipart->is_array()) {
        for (const pj::J& part : multipart->array_items()) {
          if (!part.is_object())
            continue;
          if (const pj::J* when = part.find("when");
              when != nullptr && !eval_condition(*when, state_map))
            continue;
          if (const pj::J* apply = part.find("apply"); apply != nullptr)
            append_apply_entries(*apply, &entries);
        }
      }
    }
    if (entries.empty())
      return false;

    ResolvedBlockModel result;
    for (const ModelEntry& entry : entries) {
      const auto model = get_model(entry.model);
      if (model == nullptr || !model->has_elements)
        continue;
      const std::size_t before = result.faces.size();
      for (const pj::J& element : model->elements)
        build_element(element, model->textures, entry.rot_x, entry.rot_y,
                      entry.uvlock, &result.faces);
      if (result.faces.size() > before)
        result.ambient_occlusion = result.ambient_occlusion && model->ambient_occlusion;
    }
    result.resolved = !result.faces.empty();
    if (result.resolved)
      *out = std::move(result);
    return result.resolved;
  }
};

BlockModelLibrary::BlockModelLibrary() : impl_(std::make_unique<Impl>()) {}
BlockModelLibrary::~BlockModelLibrary() = default;
BlockModelLibrary::BlockModelLibrary(BlockModelLibrary&&) noexcept = default;
BlockModelLibrary& BlockModelLibrary::operator=(BlockModelLibrary&&) noexcept = default;

bool BlockModelLibrary::load(const AssetCacheManifest& manifest, std::string* error) {
  if (!impl_)
    impl_ = std::make_unique<Impl>();
  return impl_->load(manifest, error);
}

bool BlockModelLibrary::available() const {
  return impl_ && impl_->loaded && impl_->has_geometry;
}

bool BlockModelLibrary::resolve(const std::string& block_name, const std::string& properties,
                                ResolvedBlockModel* out) {
  if (out == nullptr)
    return false;
  *out = ResolvedBlockModel{};
  if (!available())
    return false;
  try {
    std::string key = block_name;
    key.push_back('\0');
    key += properties;
    const auto cached = impl_->resolved_cache.find(key);
    if (cached != impl_->resolved_cache.end()) {
      *out = cached->second;
      return out->resolved;
    }
    ResolvedBlockModel result;
    const bool resolved = impl_->resolve_state(block_name, properties, &result);
    impl_->resolved_cache.emplace(std::move(key), result);
    *out = std::move(result);
    return resolved;
  } catch (...) {
    return false;
  }
}

void BlockModelLibrary::clear() {
  if (impl_)
    impl_->resolved_cache.clear();
}

} // namespace mc::client
