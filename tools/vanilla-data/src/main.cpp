// SPDX-License-Identifier: GPL-3.0-or-later
// Read a local server installation and emit only version compatibility metadata.

#include "json.hpp"

#include <zlib.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

namespace {

[[noreturn]] void fail(const std::string& msg) {
  std::cerr << "error: " << msg << "\n";
  std::exit(1);
}

void write_file(const fs::path& path, const std::string& data) {
  fs::create_directories(path.parent_path());
  if (fs::is_symlink(path) ||
      (fs::exists(path) && (!fs::is_regular_file(path) || fs::hard_link_count(path) != 1)))
    fail("refusing linked or non-regular metadata output: " + path.string());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out)
    fail("cannot write " + path.string());
  out.write(data.data(), static_cast<std::streamsize>(data.size()));
  if (!out)
    fail("write failed: " + path.string());
}

uint16_t rd16(const std::vector<uint8_t>& b, size_t off) {
  // The | operands promote to int; cast the result back explicitly so no
  // -Wconversion warning (implicit int -> uint16_t narrowing) is emitted.
  return static_cast<uint16_t>(static_cast<uint16_t>(b[off]) |
                               (static_cast<uint16_t>(b[off + 1]) << 8));
}
uint32_t rd32(const std::vector<uint8_t>& b, size_t off) {
  return static_cast<uint32_t>(
      static_cast<uint32_t>(b[off]) | (static_cast<uint32_t>(b[off + 1]) << 8) |
      (static_cast<uint32_t>(b[off + 2]) << 16) | (static_cast<uint32_t>(b[off + 3]) << 24));
}

class ZipReader {
public:
  struct Entry {
    std::string name;
    uint16_t method = 0;
    uint32_t csize = 0;
    uint32_t usize = 0;
    size_t local_offset = 0;
  };

  bool open(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
      return false;
    data_.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return parse();
  }

  bool open_nested(std::vector<uint8_t> bytes) {
    data_ = std::move(bytes);
    entries_.clear();
    return parse();
  }

  bool parse() {
    if (data_.size() < 22)
      return false;
    // Locate End Of Central Directory record (search backwards from the end).
    size_t eocd = static_cast<size_t>(-1);
    size_t lo = data_.size() > 22 + 65535 ? data_.size() - 22 - 65535 : 0;
    for (size_t i = data_.size() - 22; i >= lo; --i) {
      if (rd32(data_, i) == 0x06054b50u) {
        eocd = i;
        break;
      }
      if (i == 0)
        break;
    }
    if (eocd == static_cast<size_t>(-1))
      return false;
    size_t cd_offset = rd32(data_, eocd + 16);
    uint16_t total = rd16(data_, eocd + 10);
    size_t pos = cd_offset;
    for (uint16_t n = 0; n < total; ++n) {
      if (pos + 46 > data_.size() || rd32(data_, pos) != 0x02014b50u)
        return false;
      Entry e;
      e.method = rd16(data_, pos + 10);
      e.csize = rd32(data_, pos + 20);
      e.usize = rd32(data_, pos + 24);
      uint16_t name_len = rd16(data_, pos + 28);
      uint16_t extra_len = rd16(data_, pos + 30);
      uint16_t comment_len = rd16(data_, pos + 32);
      e.local_offset = rd32(data_, pos + 42);
      if (pos + 46 + name_len > data_.size())
        return false;
      e.name.assign(reinterpret_cast<const char*>(&data_[pos + 46]), name_len);
      entries_.push_back(std::move(e));
      pos += 46u + name_len + extra_len + comment_len;
    }
    return true;
  }

  const std::vector<Entry>& entries() const {
    return entries_;
  }

  const Entry* find_exact(const std::string& name) const {
    for (const auto& e : entries_)
      if (e.name == name)
        return &e;
    return nullptr;
  }

  // Extract a single entry's bytes.
  std::vector<uint8_t> extract(const Entry& e) const {
    if (e.local_offset + 30 > data_.size() || rd32(data_, e.local_offset) != 0x04034b50u) {
      throw std::runtime_error("zip: bad local header for " + e.name);
    }
    uint16_t name_len = rd16(data_, e.local_offset + 26);
    uint16_t extra_len = rd16(data_, e.local_offset + 28);
    size_t start = e.local_offset + 30u + name_len + extra_len;
    if (start + e.csize > data_.size())
      throw std::runtime_error("zip: truncated entry " + e.name);
    const uint8_t* src = &data_[start];
    if (e.method == 0) { // stored
      return std::vector<uint8_t>(src, src + e.csize);
    }
    if (e.method == 8) { // deflate — raw DEFLATE inside ZIP, no zlib wrapper
      z_stream zs{};
      if (inflateInit2(&zs, -MAX_WBITS) != Z_OK)
        throw std::runtime_error("zip: inflateInit failed for " + e.name);
      std::vector<uint8_t> out(e.usize ? e.usize : 1);
      zs.next_in = const_cast<Bytef*>(src);
      zs.avail_in = static_cast<uInt>(e.csize);
      zs.next_out = out.data();
      zs.avail_out = static_cast<uInt>(out.size());
      int rc = inflate(&zs, Z_FINISH);
      bool ok = (rc == Z_STREAM_END);
      uLong produced = zs.total_out;
      inflateEnd(&zs);
      if (!ok)
        throw std::runtime_error("zip: inflate failed for " + e.name);
      out.resize(produced);
      return out;
    }
    throw std::runtime_error("zip: unsupported method " + std::to_string(e.method) + " for " +
                             e.name);
  }

private:
  std::vector<uint8_t> data_;
  std::vector<Entry> entries_;
};

// ---------------------------------------------------------------------------
// Metadata only. Never materialize the inner server jar, even temporarily.
void index_jar(const fs::path& jar_path, const fs::path& out_dir) {
  ZipReader zip;
  if (!zip.open(jar_path))
    fail("cannot open " + jar_path.string() + " as a zip archive");

  // Modern (26.x+) server downloads are *bundler* jars: the real server jar is
  // nested under META-INF/versions/<version>/server-<version>.jar. If we find
  // one, recurse into it and extract from there.
  const ZipReader::Entry* nested = nullptr;
  for (const auto& e : zip.entries()) {
    if (e.name.rfind("META-INF/versions/", 0) == 0 && e.name.size() > 5 &&
        e.name.compare(e.name.size() - 4, 4, ".jar") == 0) {
      std::string base = e.name.substr(e.name.rfind('/') + 1);
      if (base.rfind("server", 0) == 0) {
        nested = &e;
        break;
      }
    }
  }
  if (nested) {
    std::cout << "Bundler jar detected; using nested " << nested->name << "\n";
    if (!zip.open_nested(zip.extract(*nested)))
      fail("cannot read bundled server jar");
  }

  // version.json -> identify version, protocol, data version.
  const ZipReader::Entry* ver_entry = zip.find_exact("version.json");
  if (!ver_entry)
    fail("jar has no version.json (is this a Minecraft server jar?)");
  std::vector<uint8_t> ver_bytes = zip.extract(*ver_entry);
  pj::J ver = pj::J::parse(std::string(ver_bytes.begin(), ver_bytes.end()));

  std::string id =
      ver.find("id") && ver.at("id").is_string() ? ver.at("id").as_string() : "unknown";
  long long protocol = 0, world_version = 0;
  if (ver.find("protocol_version") && ver.at("protocol_version").is_number())
    protocol = ver.at("protocol_version").as_int();
  if (ver.find("world_version") && ver.at("world_version").is_number())
    world_version = ver.at("world_version").as_int();
  else if (ver.find("data_version") && ver.at("data_version").is_number())
    world_version = ver.at("data_version").as_int();

  // Output root: <out>/<version-id>/
  std::string dir_id;
  for (char c : id) {
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '-' || c == '_';
    if (ok)
      dir_id += c;
  }
  if (dir_id != id || id.empty() || id == "." || id == "..")
    fail("invalid installed version id");
  fs::path dest = out_dir / dir_id;
  const auto installation = fs::canonical(jar_path).parent_path();
  const auto output = fs::weakly_canonical(dest);
  // Compare existing ancestors by identity to catch case and symlink aliases.
  bool inside_installation = false;
  for (auto dir = output; !dir.empty(); dir = dir.parent_path()) {
    if (fs::exists(dir) && fs::equivalent(dir, installation)) {
      inside_installation = true;
      break;
    }
    if (dir == dir.root_path())
      break;
  }
  if (fs::is_symlink(dest) || inside_installation)
    fail("choose a metadata directory separate from the server installation");

  const std::string summary = "{\n  \"id\": \"" + id +
                              "\",\n  \"world_version\": " + std::to_string(world_version) +
                              ",\n  \"protocol_version\": " + std::to_string(protocol) + "\n}\n";
  write_file(dest / "compatibility.json", summary);
  std::cout << "Indexed " << id << " (protocol " << protocol << ") in " << dest.string() << "\n";
}
} // namespace

int main(int argc, char** argv) try {
  fs::path jar, out = "data/vanilla";
  for (int i = 1; i < argc; ++i) {
    const std::string arg(argv[i]);
    if (arg == "--help" || arg == "-h") {
      std::cout << "plusmc-vanilla-data --jar <installed server.jar> [--out <dir>]\n"
                << "Write version and protocol metadata only. No game downloads or extraction.\n";
      return 0;
    }
    if (arg == "--jar" && i + 1 < argc)
      jar = argv[++i];
    else if (arg == "--out" && i + 1 < argc)
      out = argv[++i];
    else
      fail("expected --jar <installed server.jar> [--out <dir>]");
  }
  if (jar.empty())
    fail("supply --jar <installed server.jar>");
  index_jar(jar, out);
  return 0;
} catch (const std::exception& exc) {
  fail(exc.what());
}
