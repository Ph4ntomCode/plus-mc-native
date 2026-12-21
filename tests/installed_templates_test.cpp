// SPDX-License-Identifier: GPL-3.0-or-later
#include "content/installed_jar.h"
#include "world/installed_templates.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <zlib.h>

using namespace mc::world;
namespace fs = std::filesystem;

namespace {

int failures = 0;
#define CHECK(cond)                                                                                \
  do {                                                                                             \
    if (!(cond)) {                                                                                 \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                         \
      ++failures;                                                                                  \
    }                                                                                              \
  } while (0)

std::uint32_t rd32(const std::vector<std::uint8_t>& b, std::size_t at) {
  return static_cast<std::uint32_t>(b[at]) | (static_cast<std::uint32_t>(b[at + 1]) << 8) |
         (static_cast<std::uint32_t>(b[at + 2]) << 16) |
         (static_cast<std::uint32_t>(b[at + 3]) << 24);
}
void put16(std::vector<std::uint8_t>& b, std::size_t at, std::uint16_t v) {
  b[at] = static_cast<std::uint8_t>(v & 0xff);
  b[at + 1] = static_cast<std::uint8_t>((v >> 8) & 0xff);
}
void put32(std::vector<std::uint8_t>& b, std::size_t at, std::uint32_t v) {
  b[at] = static_cast<std::uint8_t>(v & 0xff);
  b[at + 1] = static_cast<std::uint8_t>((v >> 8) & 0xff);
  b[at + 2] = static_cast<std::uint8_t>((v >> 16) & 0xff);
  b[at + 3] = static_cast<std::uint8_t>((v >> 24) & 0xff);
}
void append16(std::vector<std::uint8_t>& b, std::uint16_t v) {
  b.push_back(static_cast<std::uint8_t>(v & 0xff));
  b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xff));
}
void append32(std::vector<std::uint8_t>& b, std::uint32_t v) {
  append16(b, static_cast<std::uint16_t>(v & 0xffff));
  append16(b, static_cast<std::uint16_t>((v >> 16) & 0xffff));
}

std::string sha1_of(const std::vector<std::uint8_t>& bytes) {
  mc::content::detail::Sha1 sha;
  sha.update(bytes.data(), bytes.size());
  return sha.hex();
}

std::vector<std::uint8_t> deflate_raw(const std::vector<std::uint8_t>& plain) {
  z_stream stream{};
  if (deflateInit2(&stream, Z_BEST_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) !=
      Z_OK)
    return {};
  std::vector<std::uint8_t> out(deflateBound(&stream, plain.size()) + 16);
  stream.next_in = const_cast<Bytef*>(plain.empty() ? nullptr : plain.data());
  stream.avail_in = static_cast<uInt>(plain.size());
  stream.next_out = out.data();
  stream.avail_out = static_cast<uInt>(out.size());
  const int rc = deflate(&stream, Z_FINISH);
  out.resize(stream.total_out);
  deflateEnd(&stream);
  if (rc != Z_STREAM_END)
    return {};
  return out;
}

struct EntrySpec {
  std::string name;
  std::vector<std::uint8_t> data;  // plain bytes for method 0, compressed bytes when precompressed
  std::vector<std::uint8_t> plain; // plain payload when precompressed (for crc/size)
  std::uint16_t method = 0;
  bool descriptor = false;
  bool descriptor_sig = true;
  bool precompressed = false;
  std::vector<std::uint8_t> local_extra;
  std::vector<std::uint8_t> central_extra;
  std::uint32_t crc_override = 0;
  bool has_crc_override = false;
  std::uint32_t comp_override = 0;
  bool has_comp_override = false;
  std::uint32_t uncomp_override = 0;
  bool has_uncomp_override = false;
};

struct Built {
  std::vector<std::uint8_t> bytes;
  struct Info {
    std::size_t local = 0;
    std::size_t data = 0;
    std::size_t central = 0;
    std::size_t descriptor = 0;
    std::uint32_t crc = 0;
    std::uint32_t comp = 0;
    std::uint32_t uncomp = 0;
    std::uint16_t flags = 0;
    std::uint16_t method = 0;
  };
  std::vector<Info> entries;
  std::size_t cd_offset = 0;
  std::size_t cd_size = 0;
  std::size_t eocd = 0;
  std::string comment;
};

Built build_zip(const std::vector<EntrySpec>& specs, const std::string& comment = {}) {
  Built built;
  for (const EntrySpec& e : specs) {
    const std::uint32_t crc = e.has_crc_override
                                  ? e.crc_override
                                  : mc::content::InstalledJar::crc32_bytes(
                                        e.precompressed ? e.plain.data() : e.data.data(),
                                        e.precompressed ? e.plain.size() : e.data.size());
    const std::uint32_t uncomp =
        e.has_uncomp_override
            ? e.uncomp_override
            : static_cast<std::uint32_t>(e.precompressed ? e.plain.size() : e.data.size());
    std::vector<std::uint8_t> compressed;
    if (e.method == 8 && !e.precompressed)
      compressed = deflate_raw(e.data);
    else
      compressed = e.data;
    const std::uint32_t comp =
        e.has_comp_override ? e.comp_override : static_cast<std::uint32_t>(compressed.size());
    const std::uint16_t flags = static_cast<std::uint16_t>(e.descriptor ? 0x0008u : 0u);
    Built::Info info;
    info.local = built.bytes.size();
    info.crc = crc;
    info.comp = comp;
    info.uncomp = uncomp;
    info.flags = flags;
    info.method = e.method;
    append32(built.bytes, 0x04034b50u);
    append16(built.bytes, 20);
    append16(built.bytes, flags);
    append16(built.bytes, e.method);
    append16(built.bytes, 0);
    append16(built.bytes, 0);
    append32(built.bytes, e.descriptor ? 0 : crc);
    append32(built.bytes, e.descriptor ? 0 : comp);
    append32(built.bytes, e.descriptor ? 0 : uncomp);
    append16(built.bytes, static_cast<std::uint16_t>(e.name.size()));
    append16(built.bytes, static_cast<std::uint16_t>(e.local_extra.size()));
    built.bytes.insert(built.bytes.end(), e.name.begin(), e.name.end());
    built.bytes.insert(built.bytes.end(), e.local_extra.begin(), e.local_extra.end());
    info.data = built.bytes.size();
    built.bytes.insert(built.bytes.end(), compressed.begin(), compressed.end());
    if (e.descriptor) {
      info.descriptor = built.bytes.size();
      if (e.descriptor_sig)
        append32(built.bytes, 0x08074b50u);
      append32(built.bytes, crc);
      append32(built.bytes, comp);
      append32(built.bytes, uncomp);
    }
    built.entries.push_back(info);
  }
  built.cd_offset = built.bytes.size();
  for (std::size_t i = 0; i < specs.size(); ++i) {
    const EntrySpec& e = specs[i];
    const Built::Info& info = built.entries[i];
    built.entries[i].central = built.bytes.size();
    append32(built.bytes, 0x02014b50u);
    append16(built.bytes, 20);
    append16(built.bytes, 20);
    append16(built.bytes, info.flags);
    append16(built.bytes, info.method);
    append16(built.bytes, 0);
    append16(built.bytes, 0);
    append32(built.bytes, info.crc);
    append32(built.bytes, info.comp);
    append32(built.bytes, info.uncomp);
    append16(built.bytes, static_cast<std::uint16_t>(e.name.size()));
    append16(built.bytes, static_cast<std::uint16_t>(e.central_extra.size()));
    append16(built.bytes, 0);
    append16(built.bytes, 0);
    append16(built.bytes, 0);
    append32(built.bytes, 0);
    append32(built.bytes, static_cast<std::uint32_t>(info.local));
    built.bytes.insert(built.bytes.end(), e.name.begin(), e.name.end());
    built.bytes.insert(built.bytes.end(), e.central_extra.begin(), e.central_extra.end());
  }
  built.cd_size = built.bytes.size() - built.cd_offset;
  built.eocd = built.bytes.size();
  built.comment = comment;
  append32(built.bytes, 0x06054b50u);
  append16(built.bytes, 0);
  append16(built.bytes, 0);
  append16(built.bytes, static_cast<std::uint16_t>(specs.size()));
  append16(built.bytes, static_cast<std::uint16_t>(specs.size()));
  append32(built.bytes, static_cast<std::uint32_t>(built.cd_size));
  append32(built.bytes, static_cast<std::uint32_t>(built.cd_offset));
  append16(built.bytes, static_cast<std::uint16_t>(comment.size()));
  built.bytes.insert(built.bytes.end(), comment.begin(), comment.end());
  return built;
}

fs::path write_install(const fs::path& root, const std::string& version,
                       const std::vector<std::uint8_t>& jar_bytes,
                       const std::string& profile_sha_override = {}) {
  const fs::path dir = root / "versions" / version;
  fs::create_directories(dir);
  const fs::path jar_path = dir / (version + ".jar");
  {
    std::ofstream out(jar_path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(jar_bytes.data()),
              static_cast<std::streamsize>(jar_bytes.size()));
  }
  fs::path profile = jar_path;
  profile.replace_extension(".json");
  const std::string digest =
      profile_sha_override.empty() ? sha1_of(jar_bytes) : profile_sha_override;
  {
    std::ofstream out(profile, std::ios::trunc);
    out << "{\"downloads\":{\"client\":{\"sha1\":\"" << digest << "\"}},"
        << "\"assetIndex\":{\"id\":\"test-index\",\"sha1\":"
           "\"0123456789abcdef0123456789abcdef01234567\"}}\n";
  }
  return jar_path;
}

bool open_bytes(mc::content::InstalledJar& jar, const fs::path& root, const std::string& version,
                const std::vector<std::uint8_t>& bytes, std::string* error = nullptr,
                bool pass_expected = true) {
  const fs::path path = write_install(root, version, bytes);
  std::string local;
  std::string& err = error ? *error : local;
  return jar.open(path, &err,
                  pass_expected ? std::string_view(sha1_of(bytes)) : std::string_view());
}

int count_directory_entries(const char* path) {
  std::error_code ec;
  int count = 0;
  std::filesystem::directory_iterator it(path, ec);
  std::filesystem::directory_iterator end;
  while (!ec && it != end) {
    ++count;
    it.increment(ec);
  }
  return ec ? -1 : count;
}

int open_handle_count() {
#if defined(_WIN32)
  DWORD count = 0;
  return GetProcessHandleCount(GetCurrentProcess(), &count) ? static_cast<int>(count) : -1;
#elif defined(__APPLE__)
  return count_directory_entries("/dev/fd");
#elif defined(__linux__)
  return count_directory_entries("/proc/self/fd");
#else
  return -1;
#endif
}

void adversarial_tests() {
  const fs::path root = fs::temp_directory_path() / "plusmc-installed-jar-test";
  std::error_code ec;
  fs::remove_all(root, ec);
  fs::create_directories(root);

  const std::vector<std::uint8_t> plain = {'h', 'e', 'l', 'l', 'o', ' ', 'j', 'a', 'r'};
  EntrySpec stored;
  stored.name = "data/a.txt";
  stored.data = plain;
  EntrySpec deflated;
  deflated.name = "data/b.bin";
  deflated.data = plain;
  deflated.method = 8;
  EntrySpec described;
  described.name = "data/c.txt";
  described.data = plain;
  described.descriptor = true;
  EntrySpec described_nosig;
  described_nosig.name = "data/d.txt";
  described_nosig.data = plain;
  described_nosig.descriptor = true;
  described_nosig.descriptor_sig = false;
  const std::vector<EntrySpec> good_specs = {stored, deflated, described, described_nosig};
  const Built good = build_zip(good_specs, "comment");

  {
    mc::content::InstalledJar jar;
    std::string error;
    const fs::path path = write_install(root, "good", good.bytes);
    const std::string digest = sha1_of(good.bytes);
    if (!jar.open(path, &error, digest))
      std::fprintf(stderr, "good open failed: %s\n", error.c_str());
    CHECK(error.empty());
    CHECK(jar.index_id == "test-index");
    CHECK(jar.index_digest == "0123456789abcdef0123456789abcdef01234567");
    CHECK(jar.names().size() == 4);
    CHECK(jar.names()[0] == "data/a.txt" && jar.names()[2] == "data/c.txt");
    std::vector<std::uint8_t> out;
    CHECK(jar.read("data/a.txt", &out) && out == plain);
    CHECK(jar.read("data/b.bin", &out) && out == plain);
    CHECK(jar.read("data/c.txt", &out) && out == plain);
    CHECK(jar.read("data/d.txt", &out) && out == plain);
    out = {1, 2, 3};
    CHECK(!jar.read("missing", &out) && out.empty());
    CHECK(!jar.open(path, &error, "wrong-sha") && !error.empty());
    // Failed open preserved the previous archive and its metadata.
    CHECK(jar.names().size() == 4);
    CHECK(jar.index_id == "test-index");
    CHECK(jar.read("data/b.bin", &out) && out == plain);
  }

  // Longest valid EOCD comment (65535 bytes) must still be found by the
  // bounded tail scan.
  {
    const Built longest = build_zip(good_specs, std::string(65535, 'x'));
    mc::content::InstalledJar jar;
    std::string error;
    const fs::path path = write_install(root, "longcomment", longest.bytes);
    CHECK(jar.open(path, &error, sha1_of(longest.bytes)));
    CHECK(jar.names().size() == 4);
    std::vector<std::uint8_t> out;
    CHECK(jar.read("data/b.bin", &out) && out == plain);
  }

  // Profile digest mismatch / wrong expected digest.
  {
    mc::content::InstalledJar jar;
    const fs::path path = write_install(root, "badsha", good.bytes, "deadbeef");
    std::string error;
    CHECK(!jar.open(path, &error));
    CHECK(!jar.open(write_install(root, "good2", good.bytes), &error,
                    "0000000000000000000000000000000000000000"));
  }

  auto reject = [&](const std::string& name, const std::vector<std::uint8_t>& bytes) {
    mc::content::InstalledJar jar;
    std::string error;
    const fs::path path = write_install(root, name, bytes);
    const std::string digest = sha1_of(bytes);
    if (jar.open(path, &error, digest)) {
      std::fprintf(stderr, "FAIL adversarial case accepted: %s\n", name.c_str());
      ++failures;
    }
  };

  // CRC-32 corruption with matching local/central headers: open succeeds, read
  // must fail and clear the output.
  {
    std::vector<std::uint8_t> bad = good.bytes;
    const Built::Info& info = good.entries[0];
    put32(bad, info.local + 14, info.crc ^ 1u);
    put32(bad, info.central + 16, info.crc ^ 1u);
    mc::content::InstalledJar jar;
    std::string error;
    const fs::path path = write_install(root, "badcrc", bad);
    CHECK(jar.open(path, &error, sha1_of(bad)));
    std::vector<std::uint8_t> out = {9};
    CHECK(!jar.read("data/a.txt", &out) && out.empty());
  }
  // Deflated stream with trailing compressed garbage.
  {
    EntrySpec e;
    e.name = "data/junk.bin";
    e.method = 8;
    e.precompressed = true;
    e.plain = plain;
    e.data = deflate_raw(plain);
    e.data.push_back(0x42);
    std::vector<EntrySpec> specs = {e};
    const Built b = build_zip(specs);
    mc::content::InstalledJar jar;
    std::string error;
    const fs::path path = write_install(root, "deflatejunk", b.bytes);
    CHECK(jar.open(path, &error, sha1_of(b.bytes)));
    std::vector<std::uint8_t> out = {9};
    CHECK(!jar.read("data/junk.bin", &out) && out.empty());
  }
  // Trailing bytes after EOCD comment and mismatched comment length.
  {
    std::vector<std::uint8_t> bad = good.bytes;
    bad.push_back(0);
    reject("trailing", bad);
    bad = good.bytes;
    put16(bad, good.eocd + 20, static_cast<std::uint16_t>(good.comment.size() + 1));
    reject("commentlen", bad);
  }
  // Multi-disk fields and ZIP64 sentinels.
  {
    std::vector<std::uint8_t> bad = good.bytes;
    put16(bad, good.eocd + 4, 1);
    reject("multidisk", bad);
    bad = good.bytes;
    put16(bad, good.eocd + 10, 0xffff);
    put16(bad, good.eocd + 8, 0xffff);
    reject("zip64count", bad);
    bad = good.bytes;
    put32(bad, good.eocd + 12, 0xffffffffu);
    reject("zip64cdsize", bad);
    bad = good.bytes;
    put32(bad, good.eocd + 16, 0xffffffffu);
    reject("zip64cdoffset", bad);
    // ZIP64 locator immediately before EOCD.
    bad = good.bytes;
    std::vector<std::uint8_t> with_locator(bad.begin(), bad.begin() + static_cast<long>(good.eocd));
    std::vector<std::uint8_t> locator(20, 0);
    put32(locator, 0, 0x07064b50u);
    with_locator.insert(with_locator.end(), locator.begin(), locator.end());
    with_locator.insert(with_locator.end(), bad.begin() + static_cast<long>(good.eocd), bad.end());
    // The EOCD now sits 20 bytes later: cd_offset + cd_size disagrees too, but
    // it is still rejected (and the explicit locator check fires when the EOCD
    // is otherwise reachable).
    reject("zip64locator", with_locator);
  }
  // Central-directory bounds/trailing bytes.
  {
    std::vector<std::uint8_t> bad = good.bytes;
    put32(bad, good.eocd + 12, static_cast<std::uint32_t>(good.cd_size + 1));
    reject("cdsize", bad);
    bad = good.bytes;
    std::vector<std::uint8_t> extended(bad.begin(), bad.begin() + static_cast<long>(good.eocd));
    extended.push_back(0);
    extended.insert(extended.end(), bad.begin() + static_cast<long>(good.eocd), bad.end());
    const std::size_t moved_eocd = good.eocd + 1;
    put32(extended, moved_eocd + 12, static_cast<std::uint32_t>(good.cd_size + 1));
    put32(extended, moved_eocd + 16, static_cast<std::uint32_t>(good.cd_offset));
    reject("cdtrailing", extended);
  }
  // Hidden bytes before the first local header or between the entries and the
  // central directory break the exact-layout guarantee.
  {
    std::vector<std::uint8_t> gap = good.bytes;
    gap.insert(gap.begin() + static_cast<long>(good.cd_offset), 4, 0);
    const std::size_t moved = good.eocd + 4;
    put32(gap, moved + 16, static_cast<std::uint32_t>(good.cd_offset + 4));
    reject("hiddengap", gap);
    std::vector<std::uint8_t> prefix(4, 0);
    prefix.insert(prefix.end(), good.bytes.begin(), good.bytes.end());
    const std::size_t eocd = good.eocd + 4;
    put32(prefix, eocd + 16, static_cast<std::uint32_t>(good.cd_offset + 4));
    for (const Built::Info& info : good.entries) {
      const std::size_t central = info.central + 4;
      const std::uint32_t old_offset = rd32(prefix, central + 42);
      put32(prefix, central + 42, old_offset + 4);
    }
    reject("hiddenprefix", prefix);
  }
  // ZIP64 extra fields and malformed extras.
  {
    EntrySpec e;
    e.name = "data/z64";
    e.data = plain;
    e.local_extra = {1, 0, 0, 0}; // id 1, len 0
    const Built b = build_zip({e});
    reject("zip64extra", b.bytes);
    EntrySpec m = e;
    m.local_extra = {0x34, 0x12, 5, 0, 1, 2}; // truncated payload
    const Built b2 = build_zip({m});
    reject("badextra", b2.bytes);
  }
  // Duplicate names and unsafe names.
  {
    EntrySpec a;
    a.name = "data/dup";
    a.data = plain;
    EntrySpec b = a;
    const Built dup = build_zip({a, b});
    reject("duplicate", dup.bytes);
    EntrySpec bad = a;
    bad.name = "../escape";
    reject("unsafe", build_zip({bad}).bytes);
    bad.name = "a\\b";
    reject("backslash", build_zip({bad}).bytes);
    bad.name = "a//b";
    reject("double-slash", build_zip({bad}).bytes);
  }
  // Local header disagreements.
  {
    std::vector<std::uint8_t> bad = good.bytes;
    const Built::Info& info = good.entries[0];
    bad[info.local + 30] = 'X'; // local name
    reject("localname", bad);
    bad = good.bytes;
    put16(bad, info.local + 8, 8); // local method
    reject("localmethod", bad);
    bad = good.bytes;
    put32(bad, info.local + 14, info.crc ^ 2u); // local crc
    reject("localcrc", bad);
    bad = good.bytes;
    put32(bad, info.local + 18, info.comp + 1u);
    reject("localcomp", bad);
    bad = good.bytes;
    put16(bad, info.local + 6, static_cast<std::uint16_t>(info.flags ^ 0x0008u));
    reject("localflags", bad);
    bad = good.bytes;
    put16(bad, info.local + 6, 0x0001u); // encrypted flag in local only
    reject("encrypted", bad);
    bad = good.bytes;
    put32(bad, info.central + 42, static_cast<std::uint32_t>(info.local + 1)); // misaligned offset
    reject("badoffset", bad);
  }
  // Data descriptor corruption.
  {
    std::vector<std::uint8_t> bad = good.bytes;
    const Built::Info& info = good.entries[2];
    put32(bad, info.descriptor + 4, info.crc ^ 1u);
    reject("descriptor", bad);
    EntrySpec e;
    e.name = "data/bad-desc-local";
    e.data = plain;
    e.descriptor = true;
    // Build then set local CRC nonzero: the local header of a descriptor entry
    // must zero its fields.
    Built b = build_zip({e});
    put32(b.bytes, b.entries[0].local + 14, b.entries[0].crc);
    reject("descriptor-local", b.bytes);
  }
  // Size bounds / decompression exactness.
  {
    EntrySpec e;
    e.name = "data/huge";
    e.data = plain;
    e.uncomp_override = static_cast<std::uint32_t>(mc::content::kMaxEntryBytes + 1);
    e.has_uncomp_override = true;
    reject("huge", build_zip({e}).bytes);
    EntrySpec z;
    z.name = "data/overshoot";
    z.method = 8;
    z.precompressed = true;
    z.plain = plain;
    z.data = deflate_raw(plain);
    z.uncomp_override = static_cast<std::uint32_t>(plain.size() - 1);
    z.has_uncomp_override = true;
    z.crc_override = mc::content::InstalledJar::crc32_bytes(plain.data(), plain.size());
    z.has_crc_override = true;
    Built b = build_zip({z});
    mc::content::InstalledJar jar;
    std::string error;
    const fs::path path = write_install(root, "overshoot", b.bytes);
    CHECK(jar.open(path, &error, sha1_of(b.bytes)));
    std::vector<std::uint8_t> out = {9};
    CHECK(!jar.read("data/overshoot", &out) && out.empty());
  }
  // Entry data overlapping the central directory / too large.
  {
    std::vector<std::uint8_t> bad = good.bytes;
    const Built::Info& info = good.entries[0];
    put32(bad, info.local + 18, static_cast<std::uint32_t>(bad.size()));
    put32(bad, info.central + 20, static_cast<std::uint32_t>(bad.size()));
    reject("databounds", bad);
  }
  // Archive changed between open and read: fstat identity rejects the read.
  {
    mc::content::InstalledJar jar;
    const fs::path path = write_install(root, "mutate", good.bytes);
    std::string error;
    CHECK(jar.open(path, &error, sha1_of(good.bytes)));
    std::vector<std::uint8_t> changed = good.bytes;
    changed[good.entries[0].data] ^= 0xff;
    {
      // Rewrite the same inode in place (truncate/write) so size is unchanged
      // while mtime/ctime move.
      std::ofstream out(path, std::ios::binary | std::ios::in | std::ios::out | std::ios::trunc);
      out.write(reinterpret_cast<const char*>(changed.data()),
                static_cast<std::streamsize>(changed.size()));
    }
    std::vector<std::uint8_t> out = {9};
    CHECK(!jar.read("data/a.txt", &out) && out.empty());
  }
  // Concurrent readers while the writer reopens two valid archives.
  {
    mc::content::InstalledJar jar;
    const fs::path path_a = write_install(root, "concurrent-a", good.bytes);
    const fs::path path_b = write_install(root, "concurrent-b", good.bytes);
    const std::string digest = sha1_of(good.bytes);
    std::string error;
    CHECK(jar.open(path_a, &error, digest));
    std::atomic<bool> writing{true};
    std::atomic<int> bad{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {
      threads.emplace_back([&]() {
        while (writing.load(std::memory_order_relaxed)) {
          std::vector<std::uint8_t> out;
          if (!jar.read("data/b.bin", &out) || out != plain)
            bad.fetch_add(1);
        }
      });
    }
    // `names()` is not called concurrently with open; reads are.
    for (int n = 0; n < 60; ++n) {
      std::string open_error;
      if (!jar.open((n % 2 == 0) ? path_b : path_a, &open_error, digest))
        bad.fetch_add(1);
    }
    writing.store(false, std::memory_order_relaxed);
    for (std::thread& t : threads)
      t.join();
    CHECK(bad.load() == 0);
    std::vector<std::uint8_t> out;
    CHECK(jar.read("data/b.bin", &out) && out == plain);
  }
  fs::remove_all(root, ec);
}

void concurrent_null_error_tests() {
  const fs::path root = fs::temp_directory_path() / "plusmc-installed-jar-concurrent-test";
  std::error_code ec;
  fs::remove_all(root, ec);
  fs::create_directories(root);

  const std::vector<std::uint8_t> plain = {'h', 'e', 'l', 'l', 'o', ' ', 'j', 'a', 'r'};
  EntrySpec stored;
  stored.name = "data/a.txt";
  stored.data = plain;
  EntrySpec deflated;
  deflated.name = "data/b.bin";
  deflated.data = plain;
  deflated.method = 8;
  const Built good = build_zip({stored, deflated}, "concurrent");
  const std::string valid_digest = sha1_of(good.bytes);
  const fs::path valid_path = write_install(root, "valid", good.bytes);

  std::vector<std::uint8_t> corrupt = good.bytes;
  corrupt.push_back(0);
  const std::string corrupt_digest = sha1_of(corrupt);
  const fs::path corrupt_path = write_install(root, "corrupt", corrupt);
  const fs::path mismatch_path = write_install(root, "mismatch", good.bytes, "deadbeef");
  const fs::path missing_path = root / "versions" / "missing" / "missing.jar";

  auto run_once = [&](int thread, int iteration) {
    mc::content::InstalledJar jar;
    std::vector<std::uint8_t> out;
    const int mode = (iteration + thread) % 5;
    if (mode == 0) {
      return jar.open(valid_path, nullptr, valid_digest) && jar.index_id == "test-index" &&
             jar.index_digest == "0123456789abcdef0123456789abcdef01234567" &&
             jar.names().size() == 2 && jar.read("data/a.txt", &out) && out == plain &&
             jar.read("data/b.bin", &out) && out == plain;
    }
    if (mode == 1)
      return jar.open(valid_path, nullptr) && jar.read("data/b.bin", &out) && out == plain;
    out = {9};
    if (mode == 2)
      return !jar.open(corrupt_path, nullptr, corrupt_digest) && jar.names().empty() &&
             jar.index_id.empty() && !jar.read("data/a.txt", &out) && out.empty();
    if (mode == 3)
      return !jar.open(mismatch_path, nullptr) && jar.names().empty() && jar.index_id.empty() &&
             !jar.read("data/a.txt", &out) && out.empty();
    return !jar.open(missing_path, nullptr) && jar.names().empty() && jar.index_id.empty() &&
           !jar.read("data/a.txt", &out) && out.empty();
  };

  auto run_workload = [&](int thread_count, int iterations) {
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<int> bad{0};
    std::vector<std::thread> threads;
    threads.reserve(static_cast<std::size_t>(thread_count));
    for (int t = 0; t < thread_count; ++t) {
      threads.emplace_back([&, t]() {
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire))
          std::this_thread::yield();
        for (int n = 0; n < iterations; ++n) {
          if (!run_once(t, n))
            bad.fetch_add(1, std::memory_order_relaxed);
        }
      });
    }
    while (ready.load(std::memory_order_acquire) != thread_count)
      std::this_thread::yield();
    go.store(true, std::memory_order_release);
    for (std::thread& thread : threads)
      thread.join();
    return bad.load(std::memory_order_relaxed);
  };

  CHECK(run_workload(2, 5) == 0);
  const int bad = run_workload(8, 200);
  if (bad != 0)
    std::fprintf(stderr, "concurrent null-error workload: %d failure(s)\n", bad);
  CHECK(bad == 0);

  // Measure handle release around repeated open/read operations while one
  // jar stays alive. This exercises both successful archive replacement and
  // failed opens that must close their handles while preserving the previous
  // archive. Keeping the jar alive also avoids counting MinGW libstdc++'s
  // leaked winpthreads rwlock handles in std::shared_mutex destruction.
  {
    mc::content::InstalledJar jar;
    std::vector<std::uint8_t> out;
    CHECK(jar.open(valid_path, nullptr, valid_digest));
    CHECK(jar.read("data/b.bin", &out) && out == plain);
    const int handles_before = open_handle_count();
    int serial_bad = 0;
    for (int n = 0; n < 200; ++n) {
      bool ok = false;
      if (n % 4 == 0)
        ok = jar.open(valid_path, nullptr);
      else if (n % 4 == 1)
        ok = !jar.open(corrupt_path, nullptr, corrupt_digest);
      else if (n % 4 == 2)
        ok = !jar.open(mismatch_path, nullptr);
      else
        ok = !jar.open(missing_path, nullptr);
      out = {9};
      if (!ok || jar.index_id != "test-index" || jar.names().size() != 2 ||
          !jar.read("data/b.bin", &out) || out != plain)
        ++serial_bad;
    }
    const int handles_after = open_handle_count();
    CHECK(serial_bad == 0);
    if (handles_before >= 0) {
      if (handles_after != handles_before)
        std::fprintf(stderr, "open handle count changed: %d -> %d\n", handles_before,
                     handles_after);
      CHECK(handles_after == handles_before);
    }
  }
  fs::remove_all(root, ec);
}

void cache_tests() {
  installed_template_cache_clear_for_test();
  installed_template_cache_set_budget_for_test(4 * 1024 * 1024);
  installed_template_cache_clear_for_test();
  InstalledTemplateCacheStats stats = installed_template_cache_stats();
  CHECK(stats.budget_bytes == 4 * 1024 * 1024);
  CHECK(stats.used_bytes == 0 && stats.entries == 0);
  CHECK(installed_piece(kWgPieceTemplates[0]) != nullptr);
  stats = installed_template_cache_stats();
  CHECK(stats.misses == 1 && stats.hits == 0);
  CHECK(stats.entries == 1 && stats.used_bytes > 0 && stats.used_bytes <= stats.budget_bytes);
  const PieceLayoutPtr first = installed_piece(kWgPieceTemplates[0]);
  const PieceLayoutPtr again = installed_piece(kWgPieceTemplates[0]);
  CHECK(first == again);
  stats = installed_template_cache_stats();
  CHECK(stats.hits == 2);

  // Shared budget across pieces and fossils; evicted pointers stay valid.
  installed_template_cache_set_budget_for_test(1);
  stats = installed_template_cache_stats();
  CHECK(stats.entries == 0 && stats.used_bytes == 0 && stats.evictions >= 1);
  installed_template_cache_clear_for_test();
  installed_template_cache_set_budget_for_test(4 * 1024 * 1024);
  installed_template_cache_clear_for_test();
  std::vector<PieceLayoutPtr> held_pieces;
  for (size_t i = 0; i < 5 && i < std::size(kWgPieceTemplates); ++i)
    held_pieces.push_back(installed_piece(kWgPieceTemplates[i]));
  FossilLayoutPtr held_fossil = installed_fossil(kWgFossilTemplates[0]);
  CHECK(held_fossil != nullptr);
  for (const auto& piece : held_pieces)
    CHECK(piece != nullptr && !piece->blocks.empty());
  // Shrink to a budget smaller than the sum of the cached entries: used stays
  // bounded and evictions are counted; previously returned pointers survive.
  const size_t one_piece_bytes = installed_template_cache_stats().used_bytes;
  installed_template_cache_set_budget_for_test(one_piece_bytes > 1 ? one_piece_bytes / 2 : 1);
  stats = installed_template_cache_stats();
  CHECK(stats.used_bytes <= stats.budget_bytes);
  CHECK(stats.evictions > 0);
  for (const auto& piece : held_pieces)
    CHECK(piece != nullptr);
  CHECK(held_fossil != nullptr);

  // Concurrent first lookups deduplicate one decode.
  installed_template_cache_clear_for_test();
  installed_template_cache_set_budget_for_test(4 * 1024 * 1024);
  installed_template_cache_clear_for_test();
  const WgPieceTemplate& target = kWgPieceTemplates[1 < std::size(kWgPieceTemplates) ? 1 : 0];
  std::vector<PieceLayoutPtr> results(8);
  std::vector<std::thread> threads;
  for (size_t i = 0; i < results.size(); ++i)
    threads.emplace_back([&, i]() { results[i] = installed_piece(target); });
  for (std::thread& t : threads)
    t.join();
  for (const auto& result : results) {
    CHECK(result != nullptr);
    CHECK(result == results[0]);
  }
  stats = installed_template_cache_stats();
  CHECK(stats.misses == 1);
  CHECK(stats.hits == results.size() - 1);
  // Test hook restores the default-sized budget for later suitlets.
  installed_template_cache_set_budget_for_test(4 * 1024 * 1024);
  installed_template_cache_clear_for_test();
}

void real_layout_tests() {
  if (!installed_templates_available()) {
    std::exit(77);
  }
  size_t blocks = 0, connectors = 0, fossils = 0;
  for (const auto& t : kWgPieceTemplates) {
    const PieceLayoutPtr ptr = installed_piece(t);
    CHECK(ptr != nullptr);
    const PieceLayout& piece = *ptr;
    CHECK(piece.blocks.size() == t.block_count);
    CHECK(piece.palettes.size() == t.palette_count);
    CHECK(piece.connectors.size() == t.jigsaw_count);
    CHECK(ptr == installed_piece(t));
    blocks += piece.blocks.size();
    connectors += piece.connectors.size();
  }
  for (const auto& t : kWgFossilTemplates) {
    const FossilLayoutPtr ptr = installed_fossil(t);
    CHECK(ptr != nullptr);
    CHECK(ptr->size() == t.block_count);
    fossils += ptr->size();
  }
  std::printf("%zu structures (%zu blocks, %zu connectors), %zu fossils (%zu blocks)\n",
              std::size(kWgPieceTemplates), blocks, connectors, std::size(kWgFossilTemplates),
              fossils);
}

} // namespace

int main(int argc, char** argv) {
  const std::string_view mode = argc == 2 ? std::string_view(argv[1]) : std::string_view();
  if (mode == "--missing") {
    const auto* dir = std::getenv("PLUSMC_MINECRAFT_DIR");
    const PieceLayoutPtr piece = installed_piece(kWgPieceTemplates[0]);
    const FossilLayoutPtr fossil = installed_fossil(kWgFossilTemplates[0]);
    if (!dir || installed_templates_available() || piece == nullptr || !piece->blocks.empty() ||
        fossil == nullptr || !fossil->empty() || std::filesystem::exists(dir))
      return 1;
    return 0;
  }
  if (mode == "--adversarial") {
    adversarial_tests();
    if (failures != 0) {
      std::fprintf(stderr, "installed_templates_test: %d adversarial failure(s)\n", failures);
      return 1;
    }
    return 0;
  }
  if (mode == "--concurrent") {
    concurrent_null_error_tests();
    if (failures != 0) {
      std::fprintf(stderr, "installed_templates_test: %d concurrent failure(s)\n", failures);
      return 1;
    }
    return 0;
  }
  if (mode == "--cache") {
    if (!installed_templates_available())
      return 77;
    cache_tests();
    if (failures != 0) {
      std::fprintf(stderr, "installed_templates_test: %d cache failure(s)\n", failures);
      return 1;
    }
    return 0;
  }
  adversarial_tests();
  if (!installed_templates_available()) {
    if (failures != 0)
      return 1;
    return 77;
  }
  cache_tests();
  real_layout_tests();
  if (failures != 0) {
    std::fprintf(stderr, "installed_templates_test: %d failure(s)\n", failures);
    return 1;
  }
  return 0;
}
