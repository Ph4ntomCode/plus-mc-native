// SPDX-License-Identifier: GPL-3.0-or-later
//
// Synthetic regressions for the vanilla block-model loader and the mesher's
// modeless fallbacks. No installed game assets are read: the test builds a
// tiny stored-ZIP synthetic jar, prepares a normal asset cache from it, and
// resolves fixture JSON in memory through `BlockModelLibrary`.
//
// Pinned here:
//   * uvlock true/false under blockstate rotation, asserting every UV corner
//     (top face y=90 and north face x=90);
//   * vanilla FaceInfo UV corner pairing for north/south/down faces, non-square
//     face UV rotation, and default UVs without an explicit `uv`;
//   * element rotation around x/y/z with an explicit origin, a -22.5-degree
//     lectern-like rotation with and without rescale, and an element rotated
//     about x combined with a blockstate y rotation, checking the normal-derived
//     final face and every corner;
//   * model-mode fallbacks for water, lava, bubble_column, chest and
//     moving_piston, plus modeless transparent blocks reported in missing()
//     while air stays unreported.

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <zlib.h>

#include "asset_cache.h"
#include "block_models.h"
#include "chunk_mesh.h"
#include "sha1.h"
#include "world/registry.h"

namespace {

namespace fs = std::filesystem;
using mc::client::AssetCacheManifest;
using mc::client::AtlasTile;
using mc::client::BlockAtlas;
using mc::client::BlockModelLibrary;
using mc::client::ColumnMesh;
using mc::client::DecodedChunk;
using mc::client::DecodedSection;
using mc::client::MeshCache;
using mc::client::MeshQuad;
using mc::client::ModelFace;
using mc::client::RenderLayer;
using mc::client::ResolvedBlockModel;

int failures = 0;

void check(bool condition, const std::string& message) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", message.c_str());
    ++failures;
  }
}

bool near(float actual, float expected, float tolerance = 1e-5f) {
  return std::fabs(actual - expected) <= tolerance;
}

bool near3(const float actual[3], const float expected[3], float tolerance = 1e-5f) {
  return near(actual[0], expected[0], tolerance) && near(actual[1], expected[1], tolerance) &&
         near(actual[2], expected[2], tolerance);
}

void put16(std::string* out, std::uint16_t value) {
  out->push_back(static_cast<char>(value & 0xFF));
  out->push_back(static_cast<char>((value >> 8) & 0xFF));
}

void put32(std::string* out, std::uint32_t value) {
  out->push_back(static_cast<char>(value & 0xFF));
  out->push_back(static_cast<char>((value >> 8) & 0xFF));
  out->push_back(static_cast<char>((value >> 16) & 0xFF));
  out->push_back(static_cast<char>((value >> 24) & 0xFF));
}

struct ZipInput {
  std::string name;
  std::string data;
};

// A minimal stored ZIP writer: enough for the installed-jar reader, with no
// external zip tool and no compression dependency beyond CRC32.
std::string stored_zip(const std::vector<ZipInput>& entries) {
  struct Entry {
    std::string name;
    std::uint32_t crc = 0;
    std::uint32_t size = 0;
    std::uint32_t offset = 0;
  };
  std::string bytes;
  std::vector<Entry> directory;
  for (const ZipInput& input : entries) {
    Entry entry;
    entry.name = input.name;
    entry.size = static_cast<std::uint32_t>(input.data.size());
    entry.crc =
        static_cast<std::uint32_t>(crc32(0L, reinterpret_cast<const Bytef*>(input.data.data()),
                                         static_cast<uInt>(input.data.size())));
    entry.offset = static_cast<std::uint32_t>(bytes.size());
    put32(&bytes, 0x04034b50u); // local file header
    put16(&bytes, 20);          // version needed
    put16(&bytes, 0);           // flags
    put16(&bytes, 0);           // stored
    put16(&bytes, 0);           // time
    put16(&bytes, 0x21);        // date
    put32(&bytes, entry.crc);
    put32(&bytes, entry.size);
    put32(&bytes, entry.size);
    put16(&bytes, static_cast<std::uint16_t>(entry.name.size()));
    put16(&bytes, 0); // extra length
    bytes += entry.name;
    bytes += input.data;
    directory.push_back(std::move(entry));
  }
  const std::uint32_t directory_offset = static_cast<std::uint32_t>(bytes.size());
  for (const Entry& entry : directory) {
    put32(&bytes, 0x02014b50u); // central directory header
    put16(&bytes, 20);          // version made by
    put16(&bytes, 20);          // version needed
    put16(&bytes, 0);           // flags
    put16(&bytes, 0);           // stored
    put16(&bytes, 0);           // time
    put16(&bytes, 0x21);        // date
    put32(&bytes, entry.crc);
    put32(&bytes, entry.size);
    put32(&bytes, entry.size);
    put16(&bytes, static_cast<std::uint16_t>(entry.name.size()));
    put16(&bytes, 0); // extra length
    put16(&bytes, 0); // comment length
    put16(&bytes, 0); // disk start
    put16(&bytes, 0); // internal attributes
    put32(&bytes, 0); // external attributes
    put32(&bytes, entry.offset);
    bytes += entry.name;
  }
  const std::uint32_t directory_size = static_cast<std::uint32_t>(bytes.size()) - directory_offset;
  put32(&bytes, 0x06054b50u); // end of central directory
  put16(&bytes, 0);           // this disk
  put16(&bytes, 0);           // directory start disk
  put16(&bytes, static_cast<std::uint16_t>(directory.size()));
  put16(&bytes, static_cast<std::uint16_t>(directory.size()));
  put32(&bytes, directory_size);
  put32(&bytes, directory_offset);
  put16(&bytes, 0); // comment length
  return bytes;
}

bool write_file(const fs::path& path, const std::string& bytes) {
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
  if (ec)
    return false;
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out)
    return false;
  out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  return static_cast<bool>(out);
}

// The JSON fixtures are the whole synthetic asset universe. None is copied
// from a Minecraft installation.
std::map<std::string, std::string> fixture_json() {
  return {
      // uvlock: top face, blockstate y=90. Raw UVs are [0,0,8,4]; with uvlock
      // the top-face UVs rotate to (1-v, u), so the asymmetric square maps
      // exactly to the corners asserted below.
      {"assets/minecraft/blockstates/test_uvlock.json", R"json(
{
  "variants": {
    "locked=true": {"model": "minecraft:block/test_uvlock", "y": 90, "uvlock": true},
    "locked=false": {"model": "minecraft:block/test_uvlock", "y": 90, "uvlock": false}
  }
}
)json"},
      {"assets/minecraft/models/block/test_uvlock.json", R"json(
{
  "textures": {"all": "block/stone"},
  "elements": [
    {
      "from": [0, 0, 0],
      "to": [16, 16, 16],
      "faces": {"up": {"texture": "#all", "uv": [0, 0, 8, 4]}}
    }
  ]
}
)json"},
      // uvlock on a side face under blockstate x=90: north rotates to up and
      // the locked UVs turn 180 degrees in the face plane: (1-u, 1-v).
      {"assets/minecraft/blockstates/test_uvlock_x.json", R"json(
{
  "variants": {
    "locked=true": {"model": "minecraft:block/test_uvlock_north", "x": 90, "uvlock": true},
    "locked=false": {"model": "minecraft:block/test_uvlock_north", "x": 90, "uvlock": false}
  }
}
)json"},
      {"assets/minecraft/models/block/test_uvlock_north.json", R"json(
{
  "textures": {"all": "block/stone"},
  "elements": [
    {
      "from": [0, 0, 0],
      "to": [16, 16, 16],
      "faces": {"north": {"texture": "#all", "uv": [1, 2, 3, 4]}}
    }
  ]
}
)json"},
      // Vanilla FaceInfo corner mapping for the three faces that used to
      // mirror U or V, plus a non-square UV rotated by 90 degrees (the lectern
      // side case): rotation must permute corners, never rescale the bounds.
      {"assets/minecraft/blockstates/test_uv_faces.json", R"json(
{"variants": {"": {"model": "minecraft:block/test_uv_faces"}}}
)json"},
      {"assets/minecraft/models/block/test_uv_faces.json", R"json(
{
  "textures": {"all": "block/stone"},
  "elements": [
    {
      "from": [0, 0, 0],
      "to": [16, 16, 16],
      "faces": {
        "down": {"texture": "#all", "uv": [1, 2, 9, 10]},
        "north": {"texture": "#all", "uv": [1, 2, 9, 10]},
        "south": {"texture": "#all", "uv": [1, 2, 9, 10]},
        "east": {"texture": "#all", "uv": [2, 16, 15, 8], "rotation": 90},
        "west": {"texture": "#all", "uv": [2, 8, 15, 16], "rotation": 90}
      }
    }
  ]
}
)json"},
      // A missing `uv` uses FaceBakery.defaultFaceUV for each face.
      {"assets/minecraft/blockstates/test_default_uv.json", R"json(
{"variants": {"": {"model": "minecraft:block/test_default_uv"}}}
)json"},
      {"assets/minecraft/models/block/test_default_uv.json", R"json(
{
  "textures": {"all": "block/stone"},
  "elements": [
    {
      "from": [4, 2, 6],
      "to": [12, 10, 14],
      "faces": {
        "up": {"texture": "#all"},
        "down": {"texture": "#all"},
        "north": {"texture": "#all"},
        "south": {"texture": "#all"},
        "west": {"texture": "#all"},
        "east": {"texture": "#all"}
      }
    }
  ]
}
)json"},
      // The lectern's sloped top: -22.5 degrees around X with and without
      // vanilla's rescale, which stretches the perpendicular axes by
      // 1/max(|cos|, |sin|) before rotating.
      {"assets/minecraft/blockstates/test_rot_angles.json", R"json(
{"variants": {"": {"model": "minecraft:block/test_rot_angles"}}}
)json"},
      {"assets/minecraft/models/block/test_rot_angles.json", R"json(
{
  "textures": {"all": "block/stone", "alt": "block/dirt"},
  "elements": [
    {
      "from": [0, 12, 3],
      "to": [16, 16, 16],
      "rotation": {"origin": [8, 8, 8], "axis": "x", "angle": -22.5},
      "faces": {"up": {"texture": "#all", "uv": [0, 1, 16, 14]}}
    },
    {
      "from": [0, 12, 3],
      "to": [16, 16, 16],
      "rotation": {"origin": [8, 8, 8], "axis": "x", "angle": -22.5, "rescale": true},
      "faces": {"up": {"texture": "#alt", "uv": [0, 1, 16, 14]}}
    }
  ]
}
)json"},
      // Rotated elements with an explicit origin. test_rot_x is reused with a
      // blockstate y=90 rotation to exercise combined element + blockstate
      // normal derivation.
      {"assets/minecraft/blockstates/test_rot_x.json", R"json(
{"variants": {"": {"model": "minecraft:block/test_rot_x"}}}
)json"},
      {"assets/minecraft/blockstates/test_rot_combined.json", R"json(
{"variants": {"": {"model": "minecraft:block/test_rot_x", "y": 90}}}
)json"},
      {"assets/minecraft/models/block/test_rot_x.json", R"json(
{
  "textures": {"all": "block/stone"},
  "elements": [
    {
      "from": [4, 0, 4],
      "to": [12, 8, 8],
      "rotation": {"origin": [8, 8, 8], "axis": "x", "angle": 90},
      "faces": {"north": {"texture": "#all", "uv": [0, 0, 16, 16]}}
    }
  ]
}
)json"},
      {"assets/minecraft/blockstates/test_rot_y.json", R"json(
{"variants": {"": {"model": "minecraft:block/test_rot_y"}}}
)json"},
      {"assets/minecraft/models/block/test_rot_y.json", R"json(
{
  "textures": {"all": "block/stone"},
  "elements": [
    {
      "from": [4, 0, 4],
      "to": [12, 8, 8],
      "rotation": {"origin": [8, 8, 8], "axis": "y", "angle": 90},
      "faces": {"east": {"texture": "#all", "uv": [0, 0, 16, 16]}}
    }
  ]
}
)json"},
      {"assets/minecraft/blockstates/test_rot_z.json", R"json(
{"variants": {"": {"model": "minecraft:block/test_rot_z"}}}
)json"},
      {"assets/minecraft/models/block/test_rot_z.json", R"json(
{
  "textures": {"all": "block/stone"},
  "elements": [
    {
      "from": [4, 4, 4],
      "to": [12, 12, 12],
      "rotation": {"origin": [8, 8, 8], "axis": "z", "angle": 90},
      "faces": {"east": {"texture": "#all", "uv": [0, 0, 16, 16]}}
    }
  ]
}
)json"},
      // Modeless blocks: their blockstates resolve to models with no elements.
      {"assets/minecraft/blockstates/water.json",
       R"json({"variants": {"": {"model": "minecraft:block/water"}}})json"},
      {"assets/minecraft/models/block/water.json",
       R"json({"textures": {"particle": "block/water_still"}})json"},
      {"assets/minecraft/blockstates/lava.json",
       R"json({"variants": {"": {"model": "minecraft:block/lava"}}})json"},
      {"assets/minecraft/models/block/lava.json",
       R"json({"textures": {"particle": "block/lava_still"}})json"},
      {"assets/minecraft/blockstates/bubble_column.json",
       R"json({"variants": {"": {"model": "minecraft:block/bubble_column"}}})json"},
      {"assets/minecraft/models/block/bubble_column.json",
       R"json({"textures": {"particle": "block/water_still"}})json"},
      {"assets/minecraft/blockstates/chest.json",
       R"json({"variants": {"": {"model": "minecraft:block/chest"}}})json"},
      {"assets/minecraft/models/block/chest.json",
       R"json({"textures": {"particle": "block/oak_planks"}})json"},
      {"assets/minecraft/blockstates/moving_piston.json",
       R"json({"variants": {"": {"model": "minecraft:block/moving_piston"}}})json"},
      {"assets/minecraft/models/block/moving_piston.json",
       R"json({"textures": {"particle": "block/piston"}})json"},
      {"assets/minecraft/blockstates/end_gateway.json",
       R"json({"variants": {"": {"model": "minecraft:block/end_gateway"}}})json"},
      {"assets/minecraft/models/block/end_gateway.json",
       R"json({"textures": {"particle": "block/stone"}})json"},
  };
}

// Builds a synthetic install (jar, profile, panorama store, asset index) and
// prepares/reads a normal cache manifest from it. Every byte is generated by
// this test.
bool make_fixture_manifest(const fs::path& base, AssetCacheManifest* manifest, std::string* error) {
  const fs::path install = base / "install";
  const fs::path cache_root = base / "cache";
  const fs::path version = "test-1";
  const fs::path jar_path = install / "versions" / version / "test-1.jar";

  std::vector<ZipInput> jar_entries;
  for (const auto& [path, bytes] : fixture_json())
    jar_entries.push_back({path, bytes});
  const std::string jar_bytes = stored_zip(jar_entries);
  if (!write_file(jar_path, jar_bytes)) {
    *error = "cannot write synthetic jar";
    return false;
  }

  std::string index = "{\"objects\":{";
  for (int i = 0; i < 6; ++i) {
    const std::string object = "synthetic panorama face " + std::to_string(i);
    const std::string digest = mc::client::sha1_hex(object);
    const fs::path object_path = install / "assets" / "objects" / digest.substr(0, 2) / digest;
    if (!write_file(object_path, object)) {
      *error = "cannot write synthetic panorama object";
      return false;
    }
    if (i != 0)
      index += ",";
    index += "\"minecraft/textures/gui/title/background/panorama_" + std::to_string(i) +
             ".png\":{\"hash\":\"" + digest + "\",\"size\":" + std::to_string(object.size()) + "}";
  }
  index += "}}";
  const fs::path index_path = install / "assets" / "indexes" / "7.json";
  if (!write_file(index_path, index)) {
    *error = "cannot write synthetic asset index";
    return false;
  }

  const std::string profile =
      "{\"downloads\":{\"client\":{\"sha1\":\"" + mc::client::sha1_hex(jar_bytes) +
      "\"}},\"assetIndex\":{\"id\":\"7\",\"sha1\":\"" + mc::client::sha1_hex(index) + "\"}}";
  if (!write_file(install / "versions" / version / "test-1.json", profile)) {
    *error = "cannot write synthetic profile";
    return false;
  }

  mc::client::PrepareAssetsOptions options;
  options.minecraft_dir = install.string();
  options.cache_dir = cache_root.string();
  options.version = "test-1";
  mc::client::PrepareAssetsSummary prepared;
  if (!mc::client::prepare_asset_cache(options, &prepared)) {
    *error = prepared.error.empty() ? "cannot prepare synthetic asset cache" : prepared.error;
    return false;
  }
  std::string read_error;
  if (!mc::client::read_asset_cache(prepared.cache_dir, install.string(), manifest, &read_error)) {
    *error = read_error.empty() ? "cannot read synthetic asset manifest" : read_error;
    return false;
  }
  return true;
}

void check_uv(const ModelFace& face, const float expected[4][2], const char* label) {
  for (int corner = 0; corner < 4; ++corner) {
    check(near(face.uv[corner][0], expected[corner][0], 1e-5f) &&
              near(face.uv[corner][1], expected[corner][1], 1e-5f),
          std::string(label) + ": corner " + std::to_string(corner) + " UV mismatch");
  }
}

void check_corners(const ModelFace& face, const float expected[4][3], const char* label) {
  for (int corner = 0; corner < 4; ++corner) {
    check(near3(face.corner[corner], expected[corner], 1e-5f),
          std::string(label) + ": corner " + std::to_string(corner) + " position mismatch");
  }
}

void check_uvlock(BlockModelLibrary& library) {
  {
    ResolvedBlockModel locked, unlocked;
    check(library.resolve("minecraft:test_uvlock", "locked=true", &locked),
          "uvlock top y=90 resolves");
    check(library.resolve("minecraft:test_uvlock", "locked=false", &unlocked),
          "unlocked top y=90 resolves");
    if (locked.faces.size() == 1 && unlocked.faces.size() == 1) {
      check(locked.faces[0].face == 0, "uvlock top y=90 keeps the up face");
      check(unlocked.faces[0].face == 0, "unlocked top y=90 keeps the up face");
      static constexpr float kLocked[4][2] = {
          {1.0f, 0.0f}, {0.75f, 0.0f}, {0.75f, 0.5f}, {1.0f, 0.5f}};
      static constexpr float kUnlocked[4][2] = {
          {0.0f, 0.0f}, {0.0f, 0.25f}, {0.5f, 0.25f}, {0.5f, 0.0f}};
      check_uv(locked.faces[0], kLocked, "top y=90 UV locked");
      check_uv(unlocked.faces[0], kUnlocked, "top y=90 UV unlocked");
      check(!near(locked.faces[0].uv[0][0], unlocked.faces[0].uv[0][0], 1e-3f),
            "uvlock changes a top-face corner under y=90");
    } else {
      check(false, "uvlock top y=90 should resolve one face");
    }
  }
  {
    ResolvedBlockModel locked, unlocked;
    check(library.resolve("minecraft:test_uvlock_x", "locked=true", &locked),
          "uvlock north x=90 resolves");
    check(library.resolve("minecraft:test_uvlock_x", "locked=false", &unlocked),
          "unlocked north x=90 resolves");
    if (locked.faces.size() == 1 && unlocked.faces.size() == 1) {
      check(locked.faces[0].face == 0, "uvlock north x=90 rotates the face to up");
      check(unlocked.faces[0].face == 0, "unlocked north x=90 rotates the face to up");
      static constexpr float kLocked[4][2] = {
          {0.9375f, 0.875f}, {0.9375f, 0.75f}, {0.8125f, 0.75f}, {0.8125f, 0.875f}};
      static constexpr float kUnlocked[4][2] = {
          {0.0625f, 0.125f}, {0.0625f, 0.25f}, {0.1875f, 0.25f}, {0.1875f, 0.125f}};
      check_uv(locked.faces[0], kLocked, "north x=90 UV locked");
      check_uv(unlocked.faces[0], kUnlocked, "north x=90 UV unlocked");
    } else {
      check(false, "uvlock north x=90 should resolve one face");
    }
  }
}

const ModelFace* find_face(const ResolvedBlockModel& model, int face) {
  for (const ModelFace& candidate : model.faces)
    if (candidate.face == face)
      return &candidate;
  return nullptr;
}

void check_face_uvs(BlockModelLibrary& library) {
  {
    ResolvedBlockModel model;
    check(library.resolve("minecraft:test_uv_faces", "", &model), "face UV fixture resolves");
    check(model.faces.size() == 5, "face UV fixture resolves all five faces");
    if (model.faces.size() == 5) {
      const ModelFace* down = find_face(model, 1);
      const ModelFace* north = find_face(model, 2);
      const ModelFace* south = find_face(model, 3);
      const ModelFace* east = find_face(model, 5);
      const ModelFace* west = find_face(model, 4);
      check(down != nullptr && north != nullptr && south != nullptr && east != nullptr &&
                west != nullptr,
            "face UV fixture has one face in every tested direction");
      if (down != nullptr && north != nullptr && south != nullptr && east != nullptr &&
          west != nullptr) {
        static constexpr float kDown[4][2] = {{1.0f / 16.0f, 2.0f / 16.0f},
                                              {1.0f / 16.0f, 10.0f / 16.0f},
                                              {9.0f / 16.0f, 10.0f / 16.0f},
                                              {9.0f / 16.0f, 2.0f / 16.0f}};
        static constexpr float kNorth[4][2] = {{1.0f / 16.0f, 2.0f / 16.0f},
                                               {1.0f / 16.0f, 10.0f / 16.0f},
                                               {9.0f / 16.0f, 10.0f / 16.0f},
                                               {9.0f / 16.0f, 2.0f / 16.0f}};
        static constexpr float kSouth[4][2] = {{1.0f / 16.0f, 2.0f / 16.0f},
                                               {1.0f / 16.0f, 10.0f / 16.0f},
                                               {9.0f / 16.0f, 10.0f / 16.0f},
                                               {9.0f / 16.0f, 2.0f / 16.0f}};
        static constexpr float kEastRotated90[4][2] = {{2.0f / 16.0f, 8.0f / 16.0f},
                                                       {15.0f / 16.0f, 8.0f / 16.0f},
                                                       {15.0f / 16.0f, 16.0f / 16.0f},
                                                       {2.0f / 16.0f, 16.0f / 16.0f}};
        static constexpr float kWestRotated90[4][2] = {{2.0f / 16.0f, 16.0f / 16.0f},
                                                       {15.0f / 16.0f, 16.0f / 16.0f},
                                                       {15.0f / 16.0f, 8.0f / 16.0f},
                                                       {2.0f / 16.0f, 8.0f / 16.0f}};
        check_uv(*down, kDown, "down face vanilla UV corners");
        check_uv(*north, kNorth, "north face vanilla UV corners");
        check_uv(*south, kSouth, "south face vanilla UV corners");
        check_uv(*east, kEastRotated90, "east face 90-degree UV rotation corners");
        check_uv(*west, kWestRotated90, "west face 90-degree UV rotation corners");
        for (const ModelFace* face : {east, west}) {
          for (int corner = 0; corner < 4; ++corner) {
            check(face->uv[corner][0] >= 2.0f / 16.0f - 1e-6f &&
                      face->uv[corner][0] <= 15.0f / 16.0f + 1e-6f &&
                      face->uv[corner][1] >= 8.0f / 16.0f - 1e-6f &&
                      face->uv[corner][1] <= 1.0f + 1e-6f,
                  "rotated non-square UV stays inside its input bounds");
          }
        }
      }
    }
  }
  {
    ResolvedBlockModel model;
    check(library.resolve("minecraft:test_default_uv", "", &model), "default UV fixture resolves");
    check(model.faces.size() == 6, "default UV fixture resolves six faces");
    if (model.faces.size() == 6) {
      const ModelFace* up = find_face(model, 0);
      const ModelFace* down = find_face(model, 1);
      const ModelFace* north = find_face(model, 2);
      const ModelFace* south = find_face(model, 3);
      const ModelFace* west = find_face(model, 4);
      const ModelFace* east = find_face(model, 5);
      check(up != nullptr && down != nullptr && north != nullptr && south != nullptr &&
                west != nullptr && east != nullptr,
            "default UV fixture has all six faces");
      if (up != nullptr && down != nullptr && north != nullptr && south != nullptr &&
          west != nullptr && east != nullptr) {
        static constexpr float kUp[4][2] = {{4.0f / 16.0f, 6.0f / 16.0f},
                                            {4.0f / 16.0f, 14.0f / 16.0f},
                                            {12.0f / 16.0f, 14.0f / 16.0f},
                                            {12.0f / 16.0f, 6.0f / 16.0f}};
        static constexpr float kDown[4][2] = {{4.0f / 16.0f, 2.0f / 16.0f},
                                              {4.0f / 16.0f, 10.0f / 16.0f},
                                              {12.0f / 16.0f, 10.0f / 16.0f},
                                              {12.0f / 16.0f, 2.0f / 16.0f}};
        static constexpr float kNorth[4][2] = {{4.0f / 16.0f, 6.0f / 16.0f},
                                               {4.0f / 16.0f, 14.0f / 16.0f},
                                               {12.0f / 16.0f, 14.0f / 16.0f},
                                               {12.0f / 16.0f, 6.0f / 16.0f}};
        static constexpr float kSouth[4][2] = {{4.0f / 16.0f, 6.0f / 16.0f},
                                               {4.0f / 16.0f, 14.0f / 16.0f},
                                               {12.0f / 16.0f, 14.0f / 16.0f},
                                               {12.0f / 16.0f, 6.0f / 16.0f}};
        static constexpr float kWest[4][2] = {{6.0f / 16.0f, 6.0f / 16.0f},
                                              {6.0f / 16.0f, 14.0f / 16.0f},
                                              {14.0f / 16.0f, 14.0f / 16.0f},
                                              {14.0f / 16.0f, 6.0f / 16.0f}};
        static constexpr float kEast[4][2] = {{2.0f / 16.0f, 6.0f / 16.0f},
                                              {2.0f / 16.0f, 14.0f / 16.0f},
                                              {10.0f / 16.0f, 14.0f / 16.0f},
                                              {10.0f / 16.0f, 6.0f / 16.0f}};
        check_uv(*up, kUp, "default up UV");
        check_uv(*down, kDown, "default down UV");
        check_uv(*north, kNorth, "default north UV");
        check_uv(*south, kSouth, "default south UV");
        check_uv(*west, kWest, "default west UV");
        check_uv(*east, kEast, "default east UV");
      }
    }
  }
}

void check_rotated_elements(BlockModelLibrary& library) {
  {
    ResolvedBlockModel model;
    check(library.resolve("minecraft:test_rot_x", "", &model), "element x rotation resolves");
    if (model.faces.size() == 1) {
      check(model.faces[0].face == 0, "element x=90 turns the north face up");
      static constexpr float kCorners[4][3] = {
          {0.75f, 0.75f, 0.5f}, {0.75f, 0.75f, 0.0f}, {0.25f, 0.75f, 0.0f}, {0.25f, 0.75f, 0.5f}};
      check_corners(model.faces[0], kCorners, "element x=90 origin corners");
    } else {
      check(false, "element x rotation should resolve one face");
    }
  }
  {
    ResolvedBlockModel model;
    check(library.resolve("minecraft:test_rot_y", "", &model), "element y rotation resolves");
    if (model.faces.size() == 1) {
      check(model.faces[0].face == 3, "element y=90 turns the east face south");
      static constexpr float kCorners[4][3] = {
          {0.5f, 0.5f, 0.75f}, {0.5f, 0.0f, 0.75f}, {0.75f, 0.0f, 0.75f}, {0.75f, 0.5f, 0.75f}};
      check_corners(model.faces[0], kCorners, "element y=90 origin corners");
    } else {
      check(false, "element y rotation should resolve one face");
    }
  }
  {
    ResolvedBlockModel model;
    check(library.resolve("minecraft:test_rot_z", "", &model), "element z rotation resolves");
    if (model.faces.size() == 1) {
      check(model.faces[0].face == 0, "element z=90 turns the east face up");
      static constexpr float kCorners[4][3] = {{0.25f, 0.75f, 0.75f},
                                               {0.75f, 0.75f, 0.75f},
                                               {0.75f, 0.75f, 0.25f},
                                               {0.25f, 0.75f, 0.25f}};
      check_corners(model.faces[0], kCorners, "element z=90 origin corners");
    } else {
      check(false, "element z rotation should resolve one face");
    }
  }
  {
    ResolvedBlockModel model;
    check(library.resolve("minecraft:test_rot_combined", "", &model),
          "element x + blockstate y resolves");
    if (model.faces.size() == 1) {
      // The element turns north up; the blockstate then rotates the model
      // about y. A loader that derives the face only from the blockstate would
      // call this face east, not up.
      check(model.faces[0].face == 0, "element x=90 + blockstate y=90 keeps the final face up");
      static constexpr float kCorners[4][3] = {
          {0.5f, 0.75f, 0.75f}, {1.0f, 0.75f, 0.75f}, {1.0f, 0.75f, 0.25f}, {0.5f, 0.75f, 0.25f}};
      check_corners(model.faces[0], kCorners, "element x=90 + blockstate y=90 corners");
    } else {
      check(false, "combined rotation should resolve one face");
    }
  }
}

void check_angle_and_rescale(BlockModelLibrary& library) {
  ResolvedBlockModel model;
  check(library.resolve("minecraft:test_rot_angles", "", &model),
        "lectern-angle rotations resolve");
  check(model.faces.size() == 2, "lectern-angle fixture resolves two faces");
  if (model.faces.size() == 2) {
    for (const ModelFace& face : model.faces)
      check(face.face == 0, "lectern-angle up face stays up after x=-22.5");
    check(model.faces[0].texture == "block/stone",
          "lectern-angle first face is the unrescaled element");
    check(model.faces[1].texture == "block/dirt",
          "lectern-angle second face is the rescaled element");
    static constexpr float kNoRescale[4][3] = {{0.0f, 0.842351f, 0.019946f},
                                               {0.0f, 1.153281f, 0.770598f},
                                               {1.0f, 1.153281f, 0.770598f},
                                               {1.0f, 0.842351f, 0.019946f}};
    static constexpr float kRescale[4][3] = {{0.0f, 0.870558f, -0.019607f},
                                             {0.0f, 1.207107f, 0.792893f},
                                             {1.0f, 1.207107f, 0.792893f},
                                             {1.0f, 0.870558f, -0.019607f}};
    check_corners(model.faces[0], kNoRescale, "element x=-22.5 corners");
    check_corners(model.faces[1], kRescale, "element x=-22.5 rescale corners");
    static constexpr float kUpUv[4][2] = {
        {0.0f, 1.0f / 16.0f}, {0.0f, 14.0f / 16.0f}, {1.0f, 14.0f / 16.0f}, {1.0f, 1.0f / 16.0f}};
    check_uv(model.faces[0], kUpUv, "element x=-22.5 UV");
    check_uv(model.faces[1], kUpUv, "element x=-22.5 rescale UV");
  }
}

BlockAtlas test_atlas() {
  BlockAtlas atlas;
  // The mesher only needs names; the real atlas carries images.
  for (const char* name :
       {"block/stone", "block/water_still", "block/water_flow", "block/lava_still",
        "block/lava_flow", "block/oak_planks", "block/piston"})
    atlas.tiles.push_back(AtlasTile{"", name});
  return atlas;
}

std::int32_t state_id(const char* name, const char* properties) {
  const auto id = mc::world::full_block_states().lookup(mc::world::BlockStateKey{name, properties});
  if (!id) {
    check(false, std::string("registry has no ") + name + "[" + properties + "]");
    return 0;
  }
  return *id;
}

DecodedChunk single_cell_chunk(std::int32_t block_state) {
  DecodedChunk chunk;
  chunk.x = 0;
  chunk.z = 0;
  chunk.min_section_y = 0;
  DecodedSection section;
  section.y = 0;
  section.palette = {state_id("minecraft:air", ""), block_state};
  section.cells.assign(static_cast<std::size_t>(mc::client::kCellsPerSection), 0);
  section.cells[0] = 1; // world cell (0, 0, 0)
  chunk.sections.push_back(std::move(section));
  return chunk;
}

struct MeshResult {
  ColumnMesh column;
  std::map<std::string, int> missing;
  std::vector<std::string> missing_names;
};

MeshResult mesh_one_cell(const BlockAtlas& atlas, const BlockModelLibrary& library,
                         std::int32_t block_state) {
  MeshResult result;
  MeshCache cache(atlas, false, &library);
  const DecodedChunk chunk = single_cell_chunk(block_state);
  const mc::client::ChunkLookup lookup = [](int, int) -> const DecodedChunk* { return nullptr; };
  cache.mesh(chunk, lookup, &result.column);
  result.missing = cache.missing();
  result.missing_names = cache.missing_names(8);
  return result;
}

void check_fluid_fallback(const BlockAtlas& atlas, const BlockModelLibrary& library,
                          const char* name, const char* properties, const char* tile_name,
                          float expected_height, RenderLayer layer, const char* label) {
  const MeshResult result = mesh_one_cell(atlas, library, state_id(name, properties));
  check(result.column.quads.size() == 6, std::string(label) + ": an isolated cell draws six faces");
  check(result.column.solid_blocks == 1, std::string(label) + ": cell is drawn");
  check(result.missing.empty(), std::string(label) + ": no missing-texture report");
  bool saw_top = false;
  for (const MeshQuad& quad : result.column.quads) {
    check(quad.tile == atlas.index_of(tile_name), std::string(label) + ": tile is " + tile_name);
    check(quad.layer == layer, std::string(label) + ": render layer");
    check(quad.double_sided, std::string(label) + ": fluid face stays double-sided");
    if (quad.face == 0) {
      saw_top = true;
      for (int corner = 0; corner < 4; ++corner)
        check(near(quad.corner[corner][1], expected_height, 1e-5f),
              std::string(label) + ": fluid top sits at its expected height");
    }
    for (int corner = 0; corner < 4; ++corner)
      check(quad.corner[corner][1] <= expected_height + 1e-5f,
            std::string(label) + ": no corner above the fluid surface");
  }
  check(saw_top, std::string(label) + ": top face emitted");
}

void check_modeless_fallbacks(const BlockAtlas& atlas, const BlockModelLibrary& library) {
  const char* const water_tile = "block/water_still";
  const char* const lava_tile = "block/lava_still";

  check_fluid_fallback(atlas, library, "minecraft:water", "level=0", water_tile, 8.0f / 9.0f,
                       RenderLayer::Translucent, "water fallback");
  check_fluid_fallback(atlas, library, "minecraft:water", "level=4", "block/water_flow",
                       4.0f / 9.0f, RenderLayer::Translucent, "water flowing fallback");
  check_fluid_fallback(atlas, library, "minecraft:lava", "level=0", lava_tile, 8.0f / 9.0f,
                       RenderLayer::Opaque, "lava fallback");
  check_fluid_fallback(atlas, library, "minecraft:bubble_column", "drag=true", water_tile,
                       8.0f / 9.0f, RenderLayer::Translucent, "bubble column fallback");

  // The real 26.3 atlas holds no wide animated water-flow strip that the
  // 16-wide atlas can index, so a flowing cell falls back to the still tile.
  BlockAtlas without_flow;
  for (const char* name :
       {"block/stone", "block/water_still", "block/lava_still", "block/oak_planks", "block/piston"})
    without_flow.tiles.push_back(AtlasTile{"", name});
  check_fluid_fallback(without_flow, library, "minecraft:water", "level=4", water_tile, 4.0f / 9.0f,
                       RenderLayer::Translucent, "water flow-to-still fallback");

  {
    const MeshResult result = mesh_one_cell(
        atlas, library, state_id("minecraft:chest", "facing=north,type=single,waterlogged=false"));
    check(result.column.quads.size() == 6, "chest fallback: isolated chest draws six faces");
    check(result.column.solid_blocks == 1, "chest fallback: chest is drawn");
    check(result.missing.empty(), "chest fallback: no missing-texture report");
    bool saw_top = false, saw_bottom = false;
    for (const MeshQuad& quad : result.column.quads) {
      check(quad.tile == atlas.index_of("block/oak_planks"), "chest fallback: oak_planks tile");
      check(quad.layer == RenderLayer::Opaque, "chest fallback: opaque layer");
      if (quad.face == 0) {
        saw_top = true;
        for (int corner = 0; corner < 4; ++corner)
          check(near(quad.corner[corner][1], 14.0f / 16.0f, 1e-5f),
                "chest fallback: top is 14 px high");
      }
      if (quad.face == 1) {
        saw_bottom = true;
        for (int corner = 0; corner < 4; ++corner)
          check(near(quad.corner[corner][1], 0.0f, 1e-5f),
                "chest fallback: bottom is flush with the cell");
      }
      for (int corner = 0; corner < 4; ++corner) {
        const float x = quad.corner[corner][0];
        const float z = quad.corner[corner][2];
        check(near(x, 1.0f / 16.0f) || near(x, 15.0f / 16.0f),
              "chest fallback: x is inset by 1 px");
        check(near(z, 1.0f / 16.0f) || near(z, 15.0f / 16.0f),
              "chest fallback: z is inset by 1 px");
      }
    }
    check(saw_top && saw_bottom, "chest fallback: top and bottom faces emitted");
  }

  {
    const MeshResult result = mesh_one_cell(
        atlas, library, state_id("minecraft:moving_piston", "facing=north,type=normal"));
    check(result.column.quads.size() == 6,
          "moving_piston fallback: isolated piston draws six faces");
    check(result.column.solid_blocks == 1, "moving_piston fallback: piston is drawn");
    check(result.missing.empty(), "moving_piston fallback: no missing-texture report");
    for (const MeshQuad& quad : result.column.quads) {
      check(quad.tile == atlas.index_of("block/piston"),
            "moving_piston fallback: block/piston tile");
      check(quad.layer == RenderLayer::Opaque, "moving_piston fallback: opaque layer");
      check(!quad.double_sided, "moving_piston fallback: solid cube is not double-sided");
      for (int corner = 0; corner < 4; ++corner) {
        check(near(quad.corner[corner][0], 0.0f) || near(quad.corner[corner][0], 1.0f),
              "moving_piston fallback: full cube x extent");
        check(near(quad.corner[corner][1], 0.0f) || near(quad.corner[corner][1], 1.0f),
              "moving_piston fallback: full cube y extent");
        check(near(quad.corner[corner][2], 0.0f) || near(quad.corner[corner][2], 1.0f),
              "moving_piston fallback: full cube z extent");
      }
    }
  }

  {
    const MeshResult result = mesh_one_cell(atlas, library, state_id("minecraft:end_gateway", ""));
    check(result.column.quads.empty(), "skipped modeless transparent block draws no fallback cube");
    check(result.column.solid_blocks == 0,
          "skipped modeless transparent block is not counted as drawn");
    check(result.missing.count("end_gateway") == 1 && result.missing.at("end_gateway") > 0,
          "skipped modeless transparent block is reported in missing()");
    check(result.missing.count("air") == 0, "air is not reported in missing()");
    bool listed = false;
    for (const std::string& name : result.missing_names)
      listed = listed || name == "end_gateway";
    check(listed, "skipped modeless transparent block appears in missing_names()");
  }
}

} // namespace

int main() {
  const fs::path base =
      fs::temp_directory_path() /
      ("plusmc-block-models-" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::error_code ec;
  fs::remove_all(base, ec);
  fs::create_directories(base, ec);
  if (ec) {
    std::fprintf(stderr, "FAIL: cannot create temp fixture directory %s\n", base.string().c_str());
    return 1;
  }

  AssetCacheManifest manifest;
  std::string error;
  const bool fixture_ok = make_fixture_manifest(base, &manifest, &error);
  check(fixture_ok, "synthetic asset fixture prepares: " + error);

  if (fixture_ok) {
    BlockModelLibrary library;
    std::string load_error;
    check(library.load(manifest, &load_error),
          "synthetic asset cache loads block models: " + load_error);
    check(library.available(), "synthetic library reports geometry available");

    if (library.available()) {
      check_uvlock(library);
      check_face_uvs(library);
      check_rotated_elements(library);
      check_angle_and_rescale(library);
      const BlockAtlas atlas = test_atlas();
      check_modeless_fallbacks(atlas, library);
    }
  }

  fs::remove_all(base, ec);
  if (failures != 0) {
    std::fprintf(stderr, "block models: %d check(s) failed\n", failures);
    return 1;
  }
  std::printf("block models: all checks passed\n");
  std::printf("  uvlock: top y=90 and north x=90, exact UV corners with/without lock\n");
  std::printf("  uv: north/south/down corners, 90-degree non-square rotation, default UVs\n");
  std::printf("  rotations: element x/y/z origin corners and normal-derived faces\n");
  std::printf("  rotations: lectern -22.5-degree top with/without rescale\n");
  std::printf("  rotations: element x + blockstate y combined face and corners\n");
  std::printf("  fallbacks: water/lava/bubble column, flowing + flow-to-still, chest, piston\n");
  std::printf("  missing: skipped transparent modeless block reported, air omitted\n");
  return 0;
}
