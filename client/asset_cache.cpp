// SPDX-License-Identifier: GPL-3.0-or-later

#include "asset_cache.h"

#include <zlib.h>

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
// Where the title screen expects the six panorama faces inside the cache.
constexpr const char* kPanoramaDir = "assets/minecraft/textures/gui/title/background/";
// A single asset is never this big; a jar entry claiming to be is refused rather
// than allocated (the same bound the old direct-jar reader used).
constexpr std::uint64_t kMaxEntryBytes = 128ull * 1024 * 1024;

std::uint16_t rd16(const std::uint8_t* p) {
  return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}

std::uint32_t rd32(const std::uint8_t* p) {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
         (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

// A client jar is a normal ZIP. The bounded package reader in modapi caps the
// whole archive at 256 MB, which a real game jar can exceed, so the client reads
// the entries it needs with its own small reader.
struct ZipEntry {
  std::uint16_t method = 0;
  std::uint64_t compressed = 0;
  std::uint64_t uncompressed = 0;
  std::uint64_t offset = 0;
};

class ZipFile {
public:
  bool open(const fs::path& path, std::string* error) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
      *error = "cannot read " + path.string();
      return false;
    }
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size < 22) {
      *error = "not a zip archive: " + path.string();
      return false;
    }
    in.seekg(0);
    data_.resize(static_cast<std::size_t>(size));
    in.read(reinterpret_cast<char*>(data_.data()), size);
    if (!in) {
      *error = "short read on " + path.string();
      return false;
    }
    const std::size_t floor = data_.size() > 22 + 65535 ? data_.size() - 22 - 65535 : 0;
    std::size_t eocd = data_.size();
    for (std::size_t i = data_.size() - 22;; --i) {
      if (rd32(&data_[i]) == 0x06054b50u) {
        eocd = i;
        break;
      }
      if (i == floor)
        break;
    }
    if (eocd == data_.size()) {
      *error = "no zip directory in " + path.string();
      return false;
    }
    const std::uint32_t count = rd16(&data_[eocd + 10]);
    const std::uint32_t directory = rd32(&data_[eocd + 16]);
    if (directory >= data_.size()) {
      *error = "bad zip directory in " + path.string();
      return false;
    }
    std::size_t pos = directory;
    for (std::uint32_t i = 0; i < count; ++i) {
      if (pos + 46 > data_.size() || rd32(&data_[pos]) != 0x02014b50u)
        break;
      const std::uint16_t name_len = rd16(&data_[pos + 28]);
      const std::uint16_t extra_len = rd16(&data_[pos + 30]);
      const std::uint16_t comment_len = rd16(&data_[pos + 32]);
      if (pos + 46 + name_len > data_.size())
        break;
      ZipEntry entry;
      entry.method = rd16(&data_[pos + 10]);
      entry.compressed = rd32(&data_[pos + 20]);
      entry.uncompressed = rd32(&data_[pos + 24]);
      entry.offset = rd32(&data_[pos + 42]);
      names_.emplace_back(reinterpret_cast<const char*>(&data_[pos + 46]), name_len);
      entries_[names_.back()] = entry;
      pos += 46 + name_len + extra_len + comment_len;
    }
    return true;
  }

  // Every entry name, in directory order.
  const std::vector<std::string>& names() const {
    return names_;
  }

  bool read(const std::string& name, std::vector<std::uint8_t>* out) const {
    const auto it = entries_.find(name);
    if (it == entries_.end())
      return false;
    const ZipEntry& entry = it->second;
    if (entry.uncompressed > kMaxEntryBytes || entry.offset + 30 > data_.size() ||
        rd32(&data_[entry.offset]) != 0x04034b50u)
      return false;
    const std::uint16_t name_len = rd16(&data_[entry.offset + 26]);
    const std::uint16_t extra_len = rd16(&data_[entry.offset + 28]);
    const std::size_t start =
        static_cast<std::size_t>(entry.offset) + 30 + name_len + extra_len;
    if (start + entry.compressed > data_.size())
      return false;
    if (entry.method == 0) {
      out->assign(data_.begin() + static_cast<std::ptrdiff_t>(start),
                  data_.begin() + static_cast<std::ptrdiff_t>(start + entry.compressed));
      return out->size() == entry.uncompressed;
    }
    if (entry.method != 8)
      return false;
    out->assign(entry.uncompressed == 0 ? 1 : entry.uncompressed, 0);
    z_stream stream{};
    if (inflateInit2(&stream, -MAX_WBITS) != Z_OK)
      return false;
    stream.next_in = const_cast<Bytef*>(&data_[start]);
    stream.avail_in = static_cast<uInt>(entry.compressed);
    stream.next_out = out->data();
    stream.avail_out = static_cast<uInt>(out->size());
    const int rc = inflate(&stream, Z_FINISH);
    const uLong produced = stream.total_out;
    inflateEnd(&stream);
    out->resize(static_cast<std::size_t>(produced));
    return rc == Z_STREAM_END && produced == entry.uncompressed;
  }

private:
  std::vector<std::uint8_t> data_;
  std::vector<std::string> names_;
  std::map<std::string, ZipEntry> entries_;
};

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

std::vector<fs::path> game_roots() {
  std::vector<fs::path> roots;
  // An explicit install wins outright: a user (or a test) who pins the directory
  // means that directory, not "that one and then whatever else is lying around".
  if (const char* env = std::getenv("PLUSMC_MINECRAFT_DIR"); env != nullptr && env[0] != '\0')
    return {fs::path(env)};
  if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
    // Dawn keeps its installs under its cache directory.
    roots.emplace_back(fs::path(home) / ".dawn" / "cache" / "minecraft");
    roots.emplace_back(fs::path(home) / "Library" / "Application Support" / "minecraft");
    roots.emplace_back(fs::path(home) / ".minecraft");
  }
  if (const char* appdata = std::getenv("APPDATA"); appdata != nullptr && appdata[0] != '\0')
    roots.emplace_back(fs::path(appdata) / ".minecraft");
  return roots;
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
      fs::path probe = given.parent_path();
      for (int level = 0; level < 4 && !probe.empty(); ++level) {
        if (fs::is_directory(probe / "assets" / "indexes", ec)) {
          *root = probe;
          return true;
        }
        probe = probe.parent_path();
      }
      *root = given.parent_path();
      return true;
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

// The panorama faces are not in the jar in 26.3 (it ships 1x1 placeholders);
// they live in the game's asset store, addressed by the version's asset index.
bool panorama_objects(const fs::path& root, std::vector<fs::path>* objects,
                      std::string* index_id) {
  std::error_code ec;
  std::vector<fs::path> indexes;
  for (const auto& entry : fs::directory_iterator(root / "assets" / "indexes", ec)) {
    if (entry.is_regular_file(ec) && entry.path().extension() == ".json")
      indexes.push_back(entry.path());
  }
  std::sort(indexes.begin(), indexes.end(), [](const fs::path& a, const fs::path& b) {
    std::error_code inner;
    return fs::last_write_time(a, inner) > fs::last_write_time(b, inner);
  });
  for (const fs::path& index : indexes) {
    std::string text;
    if (!read_text(index, &text))
      continue;
    pj::J doc;
    try {
      doc = pj::J::parse(text);
    } catch (const std::exception&) {
      continue;
    }
    const pj::J* all = doc.find("objects");
    if (all == nullptr || !all->is_object())
      continue;
    std::vector<fs::path> found;
    bool complete = true;
    for (int i = 0; i < 6 && complete; ++i) {
      const std::string name = "minecraft/textures/gui/title/background/panorama_" +
                               std::to_string(i) + ".png";
      const pj::J* meta = all->find(name);
      const pj::J* hash = meta != nullptr ? meta->find("hash") : nullptr;
      if (hash == nullptr || !hash->is_string() || hash->as_string().size() != 40) {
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
      *index_id = index.stem().string();
      return true;
    }
  }
  return false;
}

// Writes `bytes` at `dest` inside the build directory and returns its digest, so
// the manifest is written from what actually landed on disk. The whole build
// directory is renamed into place at the end, so a per-file temp name would only
// double the syscalls (11k of them on 26.3) without adding safety.
bool write_asset(const fs::path& dest, const std::vector<std::uint8_t>& bytes,
                 AssetCacheFile* out) {
  std::error_code ec;
  fs::create_directories(dest.parent_path(), ec);
  std::ofstream file(dest, std::ios::binary | std::ios::trunc);
  if (!file)
    return false;
  if (!bytes.empty())
    file.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
  if (!file)
    return false;
  out->size = static_cast<std::uint64_t>(bytes.size());
  out->sha1 = sha1_hex(bytes.data(), bytes.size());
  return true;
}

} // namespace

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

bool read_asset_cache(const std::string& cache_dir, AssetCacheManifest* manifest,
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
  if (format == nullptr || !format->is_number() || format->as_int() < 1) {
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
    out.files.push_back(std::move(entry));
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

bool verify_asset_cache_file(const std::string& cache_dir, const AssetCacheFile& entry,
                             std::string* error) {
  const fs::path file = fs::path(cache_dir) / entry.path;
  std::error_code ec;
  if (!fs::is_regular_file(file, ec)) {
    *error = "asset cache is missing " + entry.path;
    return false;
  }
  std::string bytes;
  if (!read_text(file, &bytes)) {
    *error = "cannot read " + file.string();
    return false;
  }
  if (static_cast<std::uint64_t>(bytes.size()) != entry.size) {
    *error = "asset cache file " + entry.path + " is " +
             std::to_string(bytes.size()) + " bytes, the manifest says " +
             std::to_string(entry.size);
    return false;
  }
  const std::string digest = sha1_hex(bytes.data(), bytes.size());
  if (digest != entry.sha1) {
    *error = "asset cache file " + entry.path + " hashes to " + digest +
             ", the manifest says " + entry.sha1;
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
  out.source_store = (root / "assets").string();
  if (jar.empty())
    jar = find_client_jar(root);
  if (jar.empty()) {
    out.error = "no client jar under " + root.string();
    *summary = std::move(out);
    return false;
  }
  out.source_jar = jar.string();

  ZipFile zip;
  std::string error;
  if (!zip.open(jar, &error)) {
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
  if (version.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") !=
      std::string::npos) {
    out.error = "version id has unsafe characters: " + version;
    *summary = std::move(out);
    return false;
  }
  out.version = version;

  const std::string cache_dir = asset_cache_dir_for(
      options.cache_dir.empty() ? default_asset_cache_root() : options.cache_dir, version);
  out.cache_dir = cache_dir;
  const fs::path build = cache_dir + ".new";
  std::error_code ec;
  fs::remove_all(build, ec);
  fs::create_directories(build, ec);
  if (ec) {
    out.error = "cannot create " + build.string() + ": " + ec.message();
    *summary = std::move(out);
    return false;
  }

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
    if (!write_asset(build / rel, bytes, &entry)) {
      out.error = "cannot write " + (build / rel).string();
      fs::remove_all(build, ec);
      *summary = std::move(out);
      return false;
    }
    files[rel] = std::move(entry);
  }

  // The six panorama faces the title screen pans: the jar ships placeholders in
  // 26.3, so they come from the game's own store.
  std::vector<fs::path> faces;
  std::string index_id;
  if (panorama_objects(root, &faces, &index_id)) {
    out.asset_index = index_id;
    for (int i = 0; i < 6; ++i) {
      std::string bytes;
      if (!read_text(faces[static_cast<std::size_t>(i)], &bytes)) {
        out.warnings.push_back("cannot read panorama_" + std::to_string(i));
        continue;
      }
      const std::string rel =
          std::string(kPanoramaDir) + "panorama_" + std::to_string(i) + ".png";
      AssetCacheFile entry;
      entry.path = rel;
      if (!write_asset(build / rel,
                       std::vector<std::uint8_t>(bytes.begin(), bytes.end()), &entry)) {
        out.error = "cannot write " + (build / rel).string();
        fs::remove_all(build, ec);
        *summary = std::move(out);
        return false;
      }
      files[rel] = std::move(entry);
    }
  } else {
    out.warnings.push_back(
        "no asset index with the six panorama faces under " +
        (root / "assets" / "indexes").string() +
        "; the title screen's panorama will not be available from this cache");
  }

  std::string manifest = "{\n";
  manifest += "  \"format\": 1,\n";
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
  if (!write_text(build / kManifestName, manifest)) {
    out.error = "cannot write " + (build / kManifestName).string();
    fs::remove_all(build, ec);
    *summary = std::move(out);
    return false;
  }

  // Commit: the new tree replaces the old one in a single rename, so a reader
  // never sees a cache that is half of two builds.
  fs::remove_all(cache_dir, ec);
  fs::rename(build, cache_dir, ec);
  if (ec) {
    out.error = "cannot move " + build.string() + " to " + cache_dir + ": " + ec.message();
    fs::remove_all(build, ec);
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
