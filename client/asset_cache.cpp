// SPDX-License-Identifier: GPL-3.0-or-later

#include "asset_cache.h"

#include "content/installed_jar.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <string_view>
#include <system_error>
#include <vector>

#include "json.hpp"
#include "sha1.h"

namespace mc::client {
namespace {

namespace fs = std::filesystem;

constexpr const char* kManifestName = "cache.json";
constexpr const char* kAssetsPrefix = "assets/";
// Where the title screen expects the six panorama faces inside the installed game.
constexpr const char* kPanoramaDir = "assets/minecraft/textures/gui/title/background/";
using ZipFile = mc::content::InstalledJar;
using mc::content::game_roots;
using mc::content::kMaxEntryBytes;

// A relative asset path, refusing traversal, absolute names and Windows
// separators. `assets/../escape.txt` has no place in the cache.
std::string safe_asset_rel(std::string_view name) {
  if (name.empty() || name.find('\0') != std::string_view::npos ||
      name.find('\\') != std::string_view::npos || name.front() == '/')
    return {};
  std::size_t start = 0;
  while (start <= name.size()) {
    const std::size_t slash = name.find('/', start);
    const std::size_t end = slash == std::string_view::npos ? name.size() : slash;
    const std::string_view part = name.substr(start, end - start);
    if (part.empty() || part == "." || part == "..")
      return {};
    if (slash == std::string_view::npos)
      break;
    start = slash + 1;
  }
  return std::string(name);
}

bool read_text(const fs::path& path, std::string* out) {
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return false;
  out->assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  return true;
}

bool write_text(const fs::path& path, const std::string& text) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out)
    return false;
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
  return static_cast<bool>(out);
}

std::string iso_utc_now() {
  const std::time_t now = std::time(nullptr);
  std::tm tm{};
#if defined(_WIN32)
  gmtime_s(&tm, &now);
#else
  gmtime_r(&now, &tm);
#endif
  char buffer[32] = {};
  std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &tm);
  return buffer;
}

std::string json_escape(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 8);
  for (const char ch : text) {
    switch (ch) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (static_cast<unsigned char>(ch) < 0x20) {
          char escaped[7] = {};
          std::snprintf(escaped, sizeof(escaped), "\\u%04x",
                        static_cast<unsigned char>(ch));
          out += escaped;
        } else {
          out.push_back(ch);
        }
        break;
    }
  }
  return out;
}

// The newest client jar in the install, preferring the release the client
// targets (26.3) when the player has it.
fs::path find_client_jar(const fs::path& root) {
  std::error_code ec;
  fs::path best;
  int best_score = -1;
  std::filesystem::file_time_type best_time{};
  for (const auto& entry : fs::directory_iterator(root / "versions", ec)) {
    if (!entry.is_directory(ec))
      continue;
    for (const auto& file : fs::directory_iterator(entry.path(), ec)) {
      if (!file.is_regular_file(ec) || file.path().extension() != ".jar")
        continue;
      const std::string name = entry.path().filename().string();
      const int score = name == "26.3" ? 3 : (name.rfind("26.", 0) == 0 ? 2 : 0);
      const auto time = fs::last_write_time(file.path(), ec);
      if (score > best_score || (score == best_score && time > best_time)) {
        best = file.path();
        best_score = score;
        best_time = time;
      }
    }
  }
  return best;
}

// A game root: the install directory, or the directory tree around a jar that
// was passed directly.
bool resolve_root(const std::string& where, fs::path* root, fs::path* jar) {
  std::error_code ec;
  if (!where.empty()) {
    const fs::path given(where);
    if (fs::is_regular_file(given, ec)) {
      *jar = given;
      *root = given.parent_path().parent_path().parent_path();
      return given.extension() == ".jar" && given.parent_path().parent_path().filename() == "versions";
    }
    if (fs::is_directory(given, ec)) {
      *root = given;
      return true;
    }
    // Named but not there: report that, rather than quietly reading a different
    // install than the one that was asked for.
    return false;
  }
  for (const fs::path& candidate : game_roots()) {
    if (fs::is_directory(candidate / "versions", ec)) {
      *root = candidate;
      return true;
    }
  }
  return false;
}

bool valid_digest(const std::string& hash) {
  return hash.size() == 40 && hash.find_first_not_of("0123456789abcdef") == std::string::npos;
}

// The panorama faces are not in the jar in 26.3 (it ships 1x1 placeholders);
// they live in the game's asset store, addressed by the version's asset index.
bool panorama_objects(const fs::path& root, const ZipFile& jar, std::vector<fs::path>* objects,
                      std::string* index_id) {
  if (jar.index_id.empty() || jar.index_id.find_first_not_of(
          "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != std::string::npos)
    return false;
  const auto index = root / "assets" / "indexes" / (jar.index_id + ".json");
  std::string text;
  std::error_code ec;
  if (!read_text(index, &text) || sha1_hex(text) != jar.index_digest)
    return false;
  pj::J doc;
  try {
    doc = pj::J::parse(text);
  } catch (const std::exception&) {
    return false;
  }
  const pj::J* all = doc.find("objects");
  if (all == nullptr || !all->is_object())
    return false;
  std::vector<fs::path> found;
  bool complete = true;
  for (int i = 0; i < 6 && complete; ++i) {
    const std::string name = "minecraft/textures/gui/title/background/panorama_" +
                             std::to_string(i) + ".png";
    const pj::J* meta = all->find(name);
    const pj::J* hash = meta != nullptr ? meta->find("hash") : nullptr;
    if (hash == nullptr || !hash->is_string() || !valid_digest(hash->as_string())) {
      complete = false;
      break;
    }
    const std::string digest = hash->as_string();
    const fs::path object = root / "assets" / "objects" / digest.substr(0, 2) / digest;
    if (!fs::is_regular_file(object, ec)) {
      complete = false;
      break;
    }
    found.push_back(object);
  }
  if (complete) {
    *objects = std::move(found);
    *index_id = jar.index_id;
    return true;
  }
  return false;
}

} // namespace

struct AssetSource {
  ZipFile jar;
};

std::string default_asset_cache_root() {
  if (const char* env = std::getenv("PLUSMC_ASSET_CACHE"); env != nullptr && env[0] != '\0')
    return env;
  const char* home = std::getenv("HOME");
  const std::string home_text = home != nullptr ? home : "";
#if defined(_WIN32)
  if (const char* appdata = std::getenv("APPDATA"); appdata != nullptr && appdata[0] != '\0')
    return (fs::path(appdata) / "plusMC" / "assets").string();
#endif
#if defined(__APPLE__)
  if (!home_text.empty())
    return (fs::path(home_text) / "Library" / "Application Support" / "plusMC" / "assets")
        .string();
#endif
  if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg != nullptr && xdg[0] != '\0')
    return (fs::path(xdg) / "plusmc" / "assets").string();
  if (!home_text.empty())
    return (fs::path(home_text) / ".local" / "share" / "plusmc" / "assets").string();
  return "plusmc-assets";
}

std::string asset_cache_dir_for(const std::string& root, const std::string& version) {
  if (root.empty())
    return {};
  if (version.empty())
    return root;
  return (fs::path(root) / version).string();
}

bool read_asset_cache(const std::string& cache_dir, const std::string& where,
                      AssetCacheManifest* manifest,
                      std::string* error) {
  if (cache_dir.empty()) {
    *error = "no asset cache directory";
    return false;
  }
  const fs::path file = fs::path(cache_dir) / kManifestName;
  std::string text;
  if (!read_text(file, &text)) {
    *error = "no " + std::string(kManifestName) + " in " + cache_dir;
    return false;
  }
  pj::J doc;
  try {
    doc = pj::J::parse(text);
  } catch (const std::exception& exc) {
    *error = file.string() + ": " + exc.what();
    return false;
  }
  AssetCacheManifest out;
  const pj::J* format = doc.find("format");
  if (format == nullptr || !format->is_number() || format->as_int() != 2) {
    *error = file.string() + ": unsupported cache format";
    return false;
  }
  out.format = static_cast<int>(format->as_int());
  const auto text_field = [&](const char* key) {
    const pj::J* value = doc.find(key);
    return value != nullptr && value->is_string() ? value->as_string() : std::string();
  };
  out.version = text_field("version");
  out.asset_index = text_field("assetIndex");
  out.source_jar = text_field("sourceJar");
  out.source_store = text_field("sourceStore");
  out.generated_at = text_field("generatedAtUtc");
  // Never use the manifest as authority for where to read. Resolve the live
  // installation independently, even if the previous jar is still present.
  // A cache prepared for cache-only runs (`PLUSMC_ASSET_CACHE_BYTES`) carries
  // its own source snapshot inside the cache directory; that snapshot is used
  // only when it is provably inside this cache and no live install is present.
  fs::path root, jar;
  std::error_code ec;
  bool cache_snapshot = false;
  if (!resolve_root(where, &root, &jar)) {
    const fs::path cache_root = fs::weakly_canonical(fs::path(cache_dir), ec);
    if (!ec) {
      const fs::path snap_jar = fs::weakly_canonical(fs::path(out.source_jar), ec);
      const fs::path snap_store = fs::weakly_canonical(fs::path(out.source_store), ec);
      const auto inside_cache = [&](const fs::path& p) {
        const fs::path rel = p.lexically_relative(cache_root);
        return !rel.empty() && *rel.begin() != "..";
      };
      ec.clear();
      if (inside_cache(snap_jar) && inside_cache(snap_store) &&
          fs::is_regular_file(snap_jar, ec) && !ec &&
          fs::is_directory(snap_store, ec) && !ec && snap_store.filename() == "assets" &&
          snap_store.parent_path().filename() == "source") {
        jar = snap_jar;
        root = snap_store.parent_path();
        cache_snapshot = true;
      }
    }
    if (!cache_snapshot) {
      *error = "no Minecraft install found";
      return false;
    }
  } else {
    if (jar.empty())
      jar = find_client_jar(root);
    if (jar.empty() || fs::canonical(jar, ec) != out.source_jar || ec ||
        fs::weakly_canonical(root / "assets", ec) != out.source_store || ec) {
      *error = "Minecraft installation changed";
      return false;
    }
  }
  out.source = std::make_shared<AssetSource>();
  if (!out.source->jar.open(jar, error, {}, true))
    return false;
  std::vector<fs::path> faces;
  std::string index_id;
  if (!out.asset_index.empty() || !out.source->jar.index_id.empty()) {
    if (!panorama_objects(root, out.source->jar, &faces, &index_id) || index_id != out.asset_index) {
      *error = "installed panorama index missing or changed";
      return false;
    }
  }
  const pj::J* files = doc.find("files");
  if (files == nullptr || !files->is_array()) {
    *error = file.string() + ": no files array";
    return false;
  }
  for (const pj::J& item : files->array_items()) {
    if (!item.is_object())
      continue;
    AssetCacheFile entry;
    const pj::J* path = item.find("path");
    const pj::J* size = item.find("size");
    const pj::J* digest = item.find("sha1");
    if (path == nullptr || !path->is_string() || size == nullptr || !size->is_number() ||
        digest == nullptr || !digest->is_string())
      continue;
    entry.path = path->as_string();
    entry.size = static_cast<std::uint64_t>(size->as_int());
    entry.sha1 = digest->as_string();
    if (entry.path.rfind(kAssetsPrefix, 0) != 0 || safe_asset_rel(entry.path).empty() ||
        !valid_digest(entry.sha1) || entry.size > kMaxEntryBytes) {
      *error = "invalid asset metadata for " + entry.path;
      return false;
    }
    out.files.push_back(std::move(entry));
  }
  for (size_t i = 0; i < faces.size(); ++i) {
    const auto* entry = find_asset_cache_file(out, std::string(kPanoramaDir) + "panorama_" + std::to_string(i) + ".png");
    if (!entry || entry->sha1 != faces[i].filename()) {
      *error = "panorama disagrees with installed index";
      return false;
    }
  }
  *manifest = std::move(out);
  return true;
}

const AssetCacheFile* find_asset_cache_file(const AssetCacheManifest& manifest,
                                            const std::string& path) {
  for (const AssetCacheFile& entry : manifest.files) {
    if (entry.path == path)
      return &entry;
  }
  return nullptr;
}

bool read_installed_asset(const AssetCacheManifest& manifest, const AssetCacheFile& entry,
                          std::string* bytes, std::string* error) {
  if (!manifest.asset_index.empty() && entry.path.rfind(std::string(kPanoramaDir) + "panorama_", 0) == 0) {
    const auto object = fs::path(manifest.source_store) / "objects" / entry.sha1.substr(0, 2) / entry.sha1;
    std::error_code ec;
    if (fs::file_size(object, ec) != entry.size || ec || !read_text(object, bytes)) {
      *error = "missing or incomplete installed object for " + entry.path;
      return false;
    }
  } else {
    std::vector<std::uint8_t> data;
    if (!manifest.source->jar.read(entry.path, &data)) {
      *error = "installed jar is missing " + entry.path;
      return false;
    }
    bytes->assign(data.begin(), data.end());
  }
  if (bytes->size() != entry.size || sha1_hex(bytes->data(), bytes->size()) != entry.sha1) {
    *error = "installed asset failed verification: " + entry.path;
    return false;
  }
  return true;
}

std::string find_asset_cache(const std::string& root, const std::string& version) {
  std::error_code ec;
  if (root.empty())
    return {};
  std::vector<fs::path> candidates;
  for (const auto& entry : fs::directory_iterator(root, ec)) {
    if (!entry.is_directory(ec))
      continue;
    if (!fs::is_regular_file(entry.path() / kManifestName, ec))
      continue;
    candidates.push_back(entry.path());
  }
  if (candidates.empty())
    return {};
  if (!version.empty()) {
    for (const fs::path& candidate : candidates) {
      if (candidate.filename().string() == version)
        return candidate.string();
    }
  }
  std::sort(candidates.begin(), candidates.end(), [](const fs::path& a, const fs::path& b) {
    std::error_code inner;
    return fs::last_write_time(a / kManifestName, inner) >
           fs::last_write_time(b / kManifestName, inner);
  });
  return candidates.front().string();
}

std::string resolve_install_root(const std::string& where) {
  fs::path root, jar;
  if (!resolve_root(where, &root, &jar))
    return {};
  return root.string();
}

float install_panorama_speed(const std::string& install_root) {
  if (install_root.empty())
    return 1.0f;
  std::string text;
  if (!read_text(fs::path(install_root) / "options.txt", &text))
    return 1.0f;
  constexpr std::string_view kKey = "panoramaSpeed:";
  const std::size_t at = text.find(kKey);
  if (at == std::string::npos)
    return 1.0f;
  const char* begin = text.c_str() + at + kKey.size();
  char* end = nullptr;
  const float value = std::strtof(begin, &end);
  if (end == begin || !(value >= 0.0f))
    return 1.0f;
  return std::min(value, 1.0f);
}

bool prepare_asset_cache(const PrepareAssetsOptions& options, PrepareAssetsSummary* summary) {
  PrepareAssetsSummary out;
  fs::path root, jar;
  if (!resolve_root(options.minecraft_dir, &root, &jar)) {
    out.error = options.minecraft_dir.empty() ? "no Minecraft install found"
                                              : "no Minecraft install at " + options.minecraft_dir;
    *summary = std::move(out);
    return false;
  }
  std::error_code ec;
  out.source_store = fs::weakly_canonical(root / "assets", ec).string();
  if (jar.empty())
    jar = find_client_jar(root);
  if (jar.empty()) {
    out.error = "no client jar under " + root.string();
    *summary = std::move(out);
    return false;
  }
  out.source_jar = fs::canonical(jar, ec).string();

  ZipFile zip;
  std::string error;
  std::vector<std::string> skipped_unsafe;
  if (!zip.open(jar, &error, {}, true, &skipped_unsafe)) {
    out.error = error;
    *summary = std::move(out);
    return false;
  }

  // `version.json` inside the jar names the release; a jar that carries none is
  // named after itself (`client-26.3.jar`).
  std::string version = options.version;
  if (version.empty()) {
    std::vector<std::uint8_t> doc_bytes;
    if (zip.read("version.json", &doc_bytes)) {
      try {
        const pj::J doc = pj::J::parse(
            std::string(reinterpret_cast<const char*>(doc_bytes.data()), doc_bytes.size()));
        const pj::J* id = doc.find("id");
        if (id != nullptr && id->is_string())
          version = id->as_string();
      } catch (const std::exception&) {
        // A malformed version.json is not fatal; the file name still names it.
      }
    }
    if (version.empty()) {
      const std::string name = jar.stem().string();
      if (name.rfind("client-", 0) == 0)
        version = name.substr(7);
    }
  }
  if (version.empty()) {
    out.error = "cannot tell which version " + jar.string() + " is; pass --version";
    *summary = std::move(out);
    return false;
  }
  if (version == "." || version == ".." || version.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") !=
      std::string::npos) {
    out.error = "version id has unsafe characters: " + version;
    *summary = std::move(out);
    return false;
  }
  out.version = version;

  const std::string cache_dir = asset_cache_dir_for(
      options.cache_dir.empty() ? default_asset_cache_root() : options.cache_dir, version);
  out.cache_dir = cache_dir;
  const fs::path build = fs::path(cache_dir) / "cache.json.new";
  const auto game = fs::canonical(root, ec);
  const auto destination = fs::weakly_canonical(fs::absolute(cache_dir), ec);
  const auto relative = destination.lexically_relative(game);
  if (ec || (!relative.empty() && *relative.begin() != "..")) {
    out.error = "choose an asset index directory outside the Minecraft installation";
    *summary = std::move(out);
    return false;
  }
  fs::create_directories(cache_dir, ec);
  if (ec || fs::is_symlink(build, ec) ||
      (fs::exists(build, ec) && fs::hard_link_count(build, ec) != 1)) {
    out.error = "cannot create asset index in " + cache_dir;
    *summary = std::move(out);
    return false;
  }

  for (const std::string& name : skipped_unsafe)
    out.warnings.push_back("skipped unsafe jar entry " + name);
  // The jar's own assets: textures, block/item models, blockstates, language
  // files, fonts, shaders. Sorted so the manifest is byte-identical across runs.
  std::map<std::string, AssetCacheFile> files;
  for (const std::string& name : zip.names()) {
    if (name.size() <= std::strlen(kAssetsPrefix) ||
        name.compare(0, std::strlen(kAssetsPrefix), kAssetsPrefix) != 0)
      continue;
    if (!name.empty() && name.back() == '/')
      continue; // a directory entry
    const std::string rel = safe_asset_rel(name);
    if (rel.empty()) {
      out.warnings.push_back("skipped unsafe jar entry " + name);
      continue;
    }
    std::vector<std::uint8_t> bytes;
    if (!zip.read(name, &bytes)) {
      out.warnings.push_back("could not read " + name + " from the jar");
      continue;
    }
    AssetCacheFile entry;
    entry.path = rel;
    entry.size = bytes.size();
    entry.sha1 = sha1_hex(bytes.data(), bytes.size());
    files[rel] = std::move(entry);
  }

  // The six panorama faces the title screen pans: the jar ships placeholders in
  // 26.3, so they come from the game's own store.
  std::vector<fs::path> faces;
  std::string index_id;
  if (panorama_objects(root, zip, &faces, &index_id)) {
    out.asset_index = index_id;
    for (int i = 0; i < 6; ++i) {
      std::string bytes;
      if (!read_text(faces[static_cast<std::size_t>(i)], &bytes)) {
        out.error = "cannot read installed panorama_" + std::to_string(i);
        *summary = std::move(out);
        return false;
      }
      const std::string rel =
          std::string(kPanoramaDir) + "panorama_" + std::to_string(i) + ".png";
      AssetCacheFile entry;
      entry.path = rel;
      entry.size = bytes.size();
      entry.sha1 = sha1_hex(bytes.data(), bytes.size());
      if (entry.sha1 != faces[static_cast<std::size_t>(i)].filename().string()) {
        out.error = "installed object failed verification: " + rel;
        *summary = std::move(out);
        return false;
      }
      files[rel] = std::move(entry);
    }
  } else {
    out.error = "missing or invalid installed panorama index " + zip.index_id;
    *summary = std::move(out);
    return false;
  }

  // Optional cache-only snapshot: copy the jar and the panorama index/objects
  // into the cache so the client can render after the install is deleted.
  // Normal caches stay metadata-only; asset_cache_test checks that.
  const char* cache_bytes_env = std::getenv("PLUSMC_ASSET_CACHE_BYTES");
  const bool cache_bytes = cache_bytes_env != nullptr && cache_bytes_env[0] != '\0' &&
                           std::string(cache_bytes_env) != "0";
  if (cache_bytes) {
    const fs::path snap_root = fs::path(cache_dir) / "source";
    const fs::path snap_assets = snap_root / "assets";
    fs::create_directories(snap_assets, ec);
    if (ec) {
      out.error = "cannot create cache source snapshot in " + cache_dir;
      *summary = std::move(out);
      return false;
    }
    // Keep the installed layout under versions/<profile>/: ZipFile::open binds
    // the jar to its profile JSON and its digest.
    const fs::path snap_version = snap_root / "versions" / jar.parent_path().filename();
    fs::create_directories(snap_version, ec);
    if (ec) {
      out.error = "cannot create cache version snapshot: " + ec.message();
      *summary = std::move(out);
      return false;
    }
    for (const auto& entry : fs::directory_iterator(jar.parent_path(), ec)) {
      if (ec)
        break;
      if (!entry.is_regular_file(ec))
        continue;
      fs::copy_file(entry.path(), snap_version / entry.path().filename(),
                    fs::copy_options::overwrite_existing, ec);
      if (ec)
        break;
    }
    if (ec) {
      out.error = "cannot copy client version into cache: " + ec.message();
      *summary = std::move(out);
      return false;
    }
    const fs::path snap_jar = snap_version / jar.filename();
    const fs::path src_index = root / "assets" / "indexes" / (out.asset_index + ".json");
    const fs::path dst_index = snap_assets / "indexes" / (out.asset_index + ".json");
    fs::create_directories(dst_index.parent_path(), ec);
    fs::copy_file(src_index, dst_index, fs::copy_options::overwrite_existing, ec);
    if (ec) {
      out.error = "cannot copy asset index into cache: " + ec.message();
      *summary = std::move(out);
      return false;
    }
    for (const fs::path& face : faces) {
      const fs::path dst = snap_assets / "objects" / face.parent_path().filename() /
                           face.filename();
      fs::create_directories(dst.parent_path(), ec);
      fs::copy_file(face, dst, fs::copy_options::overwrite_existing, ec);
      if (ec) {
        out.error = "cannot copy panorama object into cache: " + ec.message();
        *summary = std::move(out);
        return false;
      }
    }
    out.source_jar = fs::canonical(snap_jar, ec).string();
    if (ec) {
      out.error = "cannot resolve cache source jar: " + ec.message();
      *summary = std::move(out);
      return false;
    }
    out.source_store = fs::canonical(snap_assets, ec).string();
    if (ec) {
      out.error = "cannot resolve cache source store: " + ec.message();
      *summary = std::move(out);
      return false;
    }
  }

  std::string manifest = "{\n";
  manifest += "  \"format\": 2,\n";
  manifest += "  \"version\": \"" + json_escape(version) + "\",\n";
  manifest += "  \"assetIndex\": \"" + json_escape(out.asset_index) + "\",\n";
  manifest += "  \"sourceJar\": \"" + json_escape(out.source_jar) + "\",\n";
  manifest += "  \"sourceStore\": \"" + json_escape(out.source_store) + "\",\n";
  manifest += "  \"generatedAtUtc\": \"" + iso_utc_now() + "\",\n";
  manifest += "  \"files\": [\n";
  std::uint64_t bytes_total = 0;
  bool first = true;
  for (const auto& [path, entry] : files) {
    if (!first)
      manifest += ",\n";
    first = false;
    manifest += "    {\"path\": \"" + json_escape(path) + "\", \"size\": " +
                std::to_string(entry.size) + ", \"sha1\": \"" + entry.sha1 + "\"}";
    bytes_total += entry.size;
  }
  manifest += "\n  ]\n}\n";
  if (!write_text(build, manifest)) {
    out.error = "cannot write " + build.string();
    *summary = std::move(out);
    return false;
  }
  fs::rename(build, fs::path(cache_dir) / kManifestName, ec);
  if (ec) {
    out.error = "cannot save asset index: " + ec.message();
    *summary = std::move(out);
    return false;
  }

  out.files = static_cast<std::int64_t>(files.size());
  out.bytes = bytes_total;
  out.ok = true;
  *summary = std::move(out);
  return true;
}

} // namespace mc::client
