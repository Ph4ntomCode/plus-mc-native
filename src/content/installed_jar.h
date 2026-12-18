// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <vector>
#include <zlib.h>

#include "../../client/sha1.h"
#include "json.hpp"

namespace mc::content {
namespace fs = std::filesystem;

// A single asset is never this big; a jar entry claiming to be is refused rather
// than allocated (the same bound the old direct-jar reader used).
constexpr std::uint64_t kMaxEntryBytes = 128ull * 1024 * 1024;

inline std::uint16_t rd16(const std::uint8_t* p) {
  return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}

inline std::uint32_t rd32(const std::uint8_t* p) {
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

class InstalledJar {
public:
  std::string index_id;
  std::string index_digest;
  bool open(const fs::path& path, std::string* error, std::string_view expected = {}) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
      *error = "cannot read " + path.string();
      return false;
    }
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size < 22 || size > 512 * 1024 * 1024) {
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
    // Bind the exact bytes we decode to an installed launcher's profile.
    fs::path profile = path;
    profile.replace_extension(".json");
    std::error_code ec;
    const auto installed = fs::canonical(path, ec);
    if (ec || path.extension() != ".jar" ||
        installed.parent_path().parent_path().filename() != "versions" ||
        installed != fs::canonical(path.parent_path(), ec) / path.filename() || ec) {
      *error = "expected an installed client under versions/<profile>/";
      return false;
    }
    try {
      std::ifstream stream(profile);
      const std::string text((std::istreambuf_iterator<char>(stream)), {});
      const auto doc = pj::J::parse(text);
      const auto& digest = doc.at("downloads").at("client").at("sha1");
      if (!digest.is_string() || (!expected.empty() && digest.as_string() != expected) ||
          digest.as_string() != mc::client::sha1_hex(data_.data(), data_.size())) {
        *error = "installed client jar disagrees with " + profile.string();
        return false;
      }
      const auto& index = doc.at("assetIndex");
      index_id = index.at("id").as_string();
      index_digest = index.at("sha1").as_string();
      if (index_id.empty() || index_digest.size() != 40) {
        *error = "missing asset index metadata in " + profile.string();
        return false;
      }
    } catch (const std::exception&) {
      *error = "missing or invalid installed Minecraft profile " + profile.string();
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
    const std::size_t start = static_cast<std::size_t>(entry.offset) + 30 + name_len + extra_len;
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

inline std::vector<fs::path> game_roots() {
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

} // namespace mc::content
