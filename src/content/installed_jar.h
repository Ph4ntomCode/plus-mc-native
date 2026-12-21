// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>
#include <zlib.h>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "json.hpp"

namespace mc::content {
namespace fs = std::filesystem;

// Hard limits of the strict ZIP32 reader. A real client jar is far below the
// archive bound; an entry larger than 128 MiB is refused rather than allocated.
// The central directory is read into memory, so it has its own bound too.
constexpr std::uint64_t kMaxEntryBytes = 128ull * 1024 * 1024;
constexpr std::uint64_t kMaxArchiveBytes = 512ull * 1024 * 1024;
constexpr std::uint64_t kMaxCentralDirectoryBytes = 64ull * 1024 * 1024;
constexpr std::uint32_t kMaxEntries = 65534; // 0xFFFF is the ZIP64 sentinel

inline std::uint16_t rd16(const std::uint8_t* p) {
  return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}

inline std::uint32_t rd32(const std::uint8_t* p) {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
         (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

// A client jar is a normal ZIP32 archive. The reader never keeps the archive in
// memory: it validates the exact central/local directory layout once at open
// (strict ZIP32 only: no ZIP64, multi-disk archives, ambiguous names, hidden
// gaps or overlapping records), then decompresses one bounded entry at a time
// with positional reads. SHA-1/CRC-32 are integrity checks against accidental
// corruption and the launcher's profile, not cryptographic authentication.
struct ZipEntry {
  std::uint16_t method = 0;
  std::uint16_t flags = 0;
  std::uint32_t crc32 = 0;
  std::uint64_t compressed = 0;
  std::uint64_t uncompressed = 0;
  std::uint64_t offset = 0;
  std::uint64_t data_offset = 0;
  std::uint64_t descriptor_size = 0;
  std::uint16_t name_len = 0;
  std::uint16_t extra_len = 0;
};

namespace detail {

#if defined(_WIN32)
using NativeFile = HANDLE;
inline NativeFile invalid_native_file() {
  return INVALID_HANDLE_VALUE;
}
inline NativeFile open_read_only(const fs::path& path) {
  return CreateFileW(path.wstring().c_str(), GENERIC_READ,
                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                     FILE_FLAG_OVERLAPPED, nullptr);
}
inline bool valid_native_file(NativeFile file) {
  return file != INVALID_HANDLE_VALUE;
}
inline void close_native_file(NativeFile file) {
  if (file != INVALID_HANDLE_VALUE)
    CloseHandle(file);
}
#else
using NativeFile = int;
inline NativeFile invalid_native_file() {
  return -1;
}
inline NativeFile open_read_only(const fs::path& path) {
  return ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
}
inline bool valid_native_file(NativeFile file) {
  return file >= 0;
}
inline void close_native_file(NativeFile file) {
  if (file >= 0)
    ::close(file);
}
#endif

class NativeFileGuard {
public:
  explicit NativeFileGuard(NativeFile file = invalid_native_file()) : file_(file) {}
  ~NativeFileGuard() {
    reset();
  }
  NativeFileGuard(const NativeFileGuard&) = delete;
  NativeFileGuard& operator=(const NativeFileGuard&) = delete;
  NativeFileGuard(NativeFileGuard&& other) noexcept : file_(other.release()) {}
  NativeFileGuard& operator=(NativeFileGuard&& other) noexcept {
    if (this != &other)
      reset(other.release());
    return *this;
  }
  NativeFile get() const {
    return file_;
  }
  bool valid() const {
    return valid_native_file(file_);
  }
  NativeFile release() {
    const NativeFile file = file_;
    file_ = invalid_native_file();
    return file;
  }
  void reset(NativeFile file = invalid_native_file()) {
    if (valid_native_file(file_))
      close_native_file(file_);
    file_ = file;
  }

private:
  NativeFile file_;
};

#if defined(_WIN32)
struct ThreadReadEvent {
  HANDLE handle = nullptr;
  ~ThreadReadEvent() {
    if (handle != nullptr)
      CloseHandle(handle);
  }
  bool prepare() {
    if (handle == nullptr && (handle = CreateEventW(nullptr, FALSE, FALSE, nullptr)) == nullptr)
      return false;
    if (ResetEvent(handle) != 0)
      return true;
    CloseHandle(handle);
    handle = nullptr;
    return false;
  }
};

inline ThreadReadEvent& thread_read_event() {
  thread_local ThreadReadEvent event;
  return event;
}
#endif

inline std::uint32_t rotl32(std::uint32_t value, int bits) {
  return (value << bits) | (value >> (32 - bits));
}

inline void sha1_block(std::uint32_t state[5], const std::uint8_t block[64]) {
  std::uint32_t w[80];
  for (int i = 0; i < 16; ++i) {
    w[i] = (static_cast<std::uint32_t>(block[i * 4]) << 24) |
           (static_cast<std::uint32_t>(block[i * 4 + 1]) << 16) |
           (static_cast<std::uint32_t>(block[i * 4 + 2]) << 8) |
           static_cast<std::uint32_t>(block[i * 4 + 3]);
  }
  for (int i = 16; i < 80; ++i)
    w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
  std::uint32_t a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
  for (int i = 0; i < 80; ++i) {
    std::uint32_t f = 0, k = 0;
    if (i < 20) {
      f = (b & c) | (~b & d);
      k = 0x5A827999u;
    } else if (i < 40) {
      f = b ^ c ^ d;
      k = 0x6ED9EBA1u;
    } else if (i < 60) {
      f = (b & c) | (b & d) | (c & d);
      k = 0x8F1BBCDCu;
    } else {
      f = b ^ c ^ d;
      k = 0xCA62C1D6u;
    }
    const std::uint32_t temp = rotl32(a, 5) + f + e + k + w[i];
    e = d;
    d = c;
    c = rotl32(b, 30);
    b = a;
    a = temp;
  }
  state[0] += a;
  state[1] += b;
  state[2] += c;
  state[3] += d;
  state[4] += e;
}

class Sha1 {
public:
  void update(const std::uint8_t* data, std::size_t size) {
    total_ += size;
    if (buffered_ != 0) {
      const std::size_t take = std::min(size, sizeof(buffer_) - buffered_);
      std::memcpy(buffer_ + buffered_, data, take);
      buffered_ += take;
      data += take;
      size -= take;
      if (buffered_ == sizeof(buffer_)) {
        sha1_block(state_, buffer_);
        buffered_ = 0;
      }
    }
    while (size >= 64) {
      sha1_block(state_, data);
      data += 64;
      size -= 64;
    }
    if (size != 0) {
      std::memcpy(buffer_, data, size);
      buffered_ = size;
    }
  }

  std::string hex() {
    std::array<std::uint8_t, 128> tail{};
    if (buffered_ != 0)
      std::memcpy(tail.data(), buffer_, buffered_);
    tail[buffered_] = 0x80;
    const std::size_t tail_blocks = buffered_ + 1 + 8 <= 64 ? 1 : 2;
    const std::uint64_t bits = total_ * 8;
    for (int i = 0; i < 8; ++i)
      tail[tail_blocks * 64 - 1 - i] = static_cast<std::uint8_t>((bits >> (8 * i)) & 0xFF);
    for (std::size_t i = 0; i < tail_blocks; ++i)
      sha1_block(state_, tail.data() + i * 64);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(40);
    for (const std::uint32_t word : state_)
      for (int shift = 28; shift >= 0; shift -= 4)
        out.push_back(kHex[(word >> shift) & 0xF]);
    return out;
  }

private:
  std::uint32_t state_[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
  std::uint8_t buffer_[64] = {};
  std::size_t buffered_ = 0;
  std::uint64_t total_ = 0;
};

inline bool zip_extra_valid(const std::uint8_t* data, std::size_t size) {
  std::size_t pos = 0;
  while (pos < size) {
    if (size - pos < 4)
      return false; // truncated extra header
    const std::uint16_t id = rd16(data + pos);
    const std::uint16_t len = rd16(data + pos + 2);
    pos += 4;
    if (size - pos < len)
      return false; // truncated extra payload
    if (id == 0x0001u)
      return false; // ZIP64 extended information is refused
    pos += len;
  }
  return pos == size;
}

inline bool name_safe(const std::string& name) {
  if (name.empty() || name.size() > 65535 || name.find('\0') != std::string::npos ||
      name.find('\\') != std::string::npos || name.front() == '/')
    return false;
  std::size_t begin = 0;
  while (begin <= name.size()) {
    const std::size_t slash = name.find('/', begin);
    const std::size_t end = slash == std::string::npos ? name.size() : slash;
    const std::string_view part(name.data() + begin, end - begin);
    if (part == "." || part == "..")
      return false;
    if (slash == std::string::npos)
      break;
    if (end == begin && end + 1 != name.size())
      return false; // empty interior component ("a//b")
    begin = end + 1;
  }
  return true;
}

} // namespace detail

class InstalledJar {
private:
  struct FileIdentity {
    std::uint64_t dev = 0;
    std::uint64_t ino = 0;
    std::uint64_t size = 0;
    std::int64_t mtime_sec = 0;
    std::int64_t mtime_nsec = 0;
    std::int64_t ctime_sec = 0;
    std::int64_t ctime_nsec = 0;
    bool operator==(const FileIdentity& other) const = default;
  };

  struct Archive {
    detail::NativeFile fd = detail::invalid_native_file();
    FileIdentity identity{};
    std::uint64_t size = 0;
    std::vector<std::string> names;
    std::map<std::string, ZipEntry> entries;
    ~Archive() {
      detail::close_native_file(fd);
    }
  };

public:
  InstalledJar() = default;
  InstalledJar(const InstalledJar&) = delete;
  InstalledJar& operator=(const InstalledJar&) = delete;
  InstalledJar(InstalledJar&&) = delete;
  InstalledJar& operator=(InstalledJar&&) = delete;

  std::string index_id;
  std::string index_digest;

  // Opens, verifies and atomically publishes an installed client jar. On any
  // failure the previous archive (and its metadata) is left untouched and
  // `*error` describes the refusal. `expected` is the SHA-1 the launcher profile
  // must carry (empty accepts the profile's digest).
  bool open(const fs::path& path, std::string* error, std::string_view expected = {},
            bool skip_unsafe_names = false, std::vector<std::string>* skipped_unsafe = nullptr) {
    if (error == nullptr) {
      static std::string discard;
      error = &discard;
    }
    error->clear();
    // Bind the exact path to an installed launcher's profile before reading.
    fs::path profile = path;
    profile.replace_extension(".json");
    std::error_code ec;
    const auto canonical = fs::canonical(path, ec);
    if (ec || path.extension() != ".jar" ||
        canonical.parent_path().parent_path().filename() != "versions" ||
        canonical != fs::canonical(path.parent_path(), ec) / path.filename() || ec) {
      *error = "expected an installed client under versions/<profile>/";
      return false;
    }

    detail::NativeFileGuard fd(detail::open_read_only(path));
    if (!fd.valid()) {
      *error = "cannot read " + path.string();
      return false;
    }
    FileIdentity identity;
    if (!identity_of(fd.get(), &identity)) {
      *error = "cannot stat " + path.string();
      return false;
    }
    if (identity.size < 22 || identity.size > kMaxArchiveBytes) {
      *error = "not a zip archive: " + path.string();
      return false;
    }

    // Compute the archive digest with bounded positional reads; the jar never
    // stays resident in memory.
    detail::Sha1 sha;
    std::uint64_t pos = 0;
    std::array<std::uint8_t, 64 * 1024> hash_buf{};
    while (pos < identity.size) {
      const std::uint64_t want = std::min<std::uint64_t>(hash_buf.size(), identity.size - pos);
      if (!pread_exact(fd.get(), pos, hash_buf.data(), static_cast<std::size_t>(want))) {
        *error = "short read on " + path.string();
        return false;
      }
      sha.update(hash_buf.data(), static_cast<std::size_t>(want));
      pos += want;
    }
    const std::string computed = sha.hex();

    std::string profile_id;
    std::string profile_digest;
    try {
      std::ifstream stream(profile);
      if (!stream) {
        *error = "missing or invalid installed Minecraft profile " + profile.string();
        return false;
      }
      const std::string text((std::istreambuf_iterator<char>(stream)), {});
      const auto doc = pj::J::parse(text);
      const auto& digest = doc.at("downloads").at("client").at("sha1");
      if (!digest.is_string() || (!expected.empty() && digest.as_string() != expected) ||
          digest.as_string() != computed) {
        *error = "installed client jar disagrees with " + profile.string();
        return false;
      }
      const auto& index = doc.at("assetIndex");
      profile_id = index.at("id").as_string();
      profile_digest = index.at("sha1").as_string();
      if (profile_id.empty() || profile_digest.size() != 40) {
        *error = "missing asset index metadata in " + profile.string();
        return false;
      }
    } catch (const std::exception&) {
      *error = "missing or invalid installed Minecraft profile " + profile.string();
      return false;
    }

    auto archive = std::make_shared<Archive>();
    archive->fd = fd.release();
    archive->identity = identity;
    archive->size = identity.size;
    std::string parse_error;
    if (!parse_archive(*archive, &parse_error, skip_unsafe_names, skipped_unsafe)) {
      // `archive` owns the handle and closes it on destruction.
      *error = parse_error.empty() ? "invalid zip archive: " + path.string() : parse_error;
      return false;
    }
    FileIdentity after;
    if (!identity_of(archive->fd, &after) || !(after == identity)) {
      *error = "archive changed while opening: " + path.string();
      return false;
    }
    {
      std::unique_lock<std::shared_mutex> lock(mu_);
      archive_ = std::move(archive);
      index_id = std::move(profile_id);
      index_digest = std::move(profile_digest);
    }
    return true;
  }

  // Every entry name, in central-directory order. The returned reference is
  // only valid until the next successful open() on this object; callers must
  // not call names() concurrently with an open().
  const std::vector<std::string>& names() const {
    static const std::vector<std::string> empty;
    std::shared_ptr<const Archive> archive;
    {
      std::shared_lock<std::shared_mutex> lock(mu_);
      archive = archive_;
    }
    return archive ? archive->names : empty;
  }

  bool read(const std::string& name, std::vector<std::uint8_t>* out) const {
    if (out == nullptr)
      return false;
    out->clear();
    std::shared_ptr<const Archive> archive;
    {
      std::shared_lock<std::shared_mutex> lock(mu_);
      archive = archive_;
    }
    if (!archive)
      return false;
    const auto it = archive->entries.find(name);
    if (it == archive->entries.end())
      return false;
    return read_entry(*archive, name, it->second, out);
  }

private:
  static bool identity_of(detail::NativeFile fd, FileIdentity* out) {
#if defined(_WIN32)
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(fd, &info))
      return false;
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        GetFileType(fd) != FILE_TYPE_DISK)
      return false;
    out->dev = static_cast<std::uint64_t>(info.dwVolumeSerialNumber);
    out->ino = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) |
               static_cast<std::uint64_t>(info.nFileIndexLow);
    out->size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) |
                static_cast<std::uint64_t>(info.nFileSizeLow);
    const auto split_time = [](const FILETIME& file_time, std::int64_t* sec, std::int64_t* nsec) {
      ULARGE_INTEGER ticks{};
      ticks.LowPart = file_time.dwLowDateTime;
      ticks.HighPart = file_time.dwHighDateTime;
      const std::uint64_t total = ticks.QuadPart;
      *sec = static_cast<std::int64_t>(total / 10000000ull) - 11644473600ll;
      *nsec = static_cast<std::int64_t>((total % 10000000ull) * 100ull);
    };
    split_time(info.ftLastWriteTime, &out->mtime_sec, &out->mtime_nsec);
    split_time(info.ftCreationTime, &out->ctime_sec, &out->ctime_nsec);
    return true;
#else
    struct stat st{};
    if (::fstat(fd, &st) != 0)
      return false;
    if (!S_ISREG(st.st_mode))
      return false;
    out->dev = static_cast<std::uint64_t>(st.st_dev);
    out->ino = static_cast<std::uint64_t>(st.st_ino);
    out->size = static_cast<std::uint64_t>(st.st_size);
#if defined(__APPLE__)
    out->mtime_sec = st.st_mtimespec.tv_sec;
    out->mtime_nsec = st.st_mtimespec.tv_nsec;
    out->ctime_sec = st.st_ctimespec.tv_sec;
    out->ctime_nsec = st.st_ctimespec.tv_nsec;
#else
    out->mtime_sec = st.st_mtim.tv_sec;
    out->mtime_nsec = st.st_mtim.tv_nsec;
    out->ctime_sec = st.st_ctim.tv_sec;
    out->ctime_nsec = st.st_ctim.tv_nsec;
#endif
    return true;
#endif
  }

  static bool pread_exact(detail::NativeFile fd, std::uint64_t offset, void* dst,
                          std::size_t size) {
    if (size == 0)
      return true;
#if defined(_WIN32)
    auto* bytes = static_cast<std::uint8_t*>(dst);
    std::size_t done = 0;
    auto& event = detail::thread_read_event();
    while (done < size) {
      const std::uint64_t position = offset + done;
      if (position > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
        return false;
      if (!event.prepare())
        return false;
      OVERLAPPED overlapped{};
      overlapped.hEvent = event.handle;
      overlapped.Offset = static_cast<DWORD>(position & 0xFFFFFFFFull);
      overlapped.OffsetHigh = static_cast<DWORD>(position >> 32);
      const DWORD want = static_cast<DWORD>(
          std::min<std::size_t>(size - done, static_cast<std::size_t>(0x7FFFFFFFu)));
      DWORD got = 0;
      if (!ReadFile(fd, bytes + done, want, &got, &overlapped)) {
        if (GetLastError() != ERROR_IO_PENDING)
          return false;
        if (!GetOverlappedResult(fd, &overlapped, &got, TRUE))
          return false;
      }
      if (got == 0)
        return false;
      done += static_cast<std::size_t>(got);
    }
    return true;
#else
    auto* bytes = static_cast<std::uint8_t*>(dst);
    std::size_t done = 0;
    while (done < size) {
      if (offset + done > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max()))
        return false;
      const ssize_t got = ::pread(fd, bytes + done, size - done, static_cast<off_t>(offset + done));
      if (got < 0) {
        if (errno == EINTR)
          continue;
        return false;
      }
      if (got == 0)
        return false;
      done += static_cast<std::size_t>(got);
    }
    return true;
#endif
  }

  static bool parse_archive(Archive& archive, std::string* error, bool skip_unsafe_names = false,
                            std::vector<std::string>* skipped_unsafe = nullptr) {
    const std::uint64_t size = archive.size;
    const std::uint64_t search_floor = size > 22 + 65535 ? size - 22 - 65535 : 0;
    std::vector<std::uint8_t> search(static_cast<std::size_t>(size - search_floor));
    if (!pread_exact(archive.fd, search_floor, search.data(), search.size())) {
      *error = "short read on zip archive";
      return false;
    }
    std::uint64_t eocd = 0;
    bool found = false;
    for (std::size_t pos = search.size() - 22 + 1; pos-- > 0;) {
      if (rd32(search.data() + pos) != 0x06054b50u)
        continue;
      const std::uint16_t comment_len = rd16(search.data() + pos + 20);
      const std::uint64_t candidate = search_floor + pos;
      if (candidate + 22 + comment_len != size)
        continue; // trailing bytes or comment length disagreement
      eocd = candidate;
      found = true;
      break;
    }
    if (!found) {
      *error = "no zip directory in archive";
      return false;
    }
    // A ZIP64 end-of-central-directory locator immediately before the EOCD is
    // refused even when the EOCD fields themselves look like ZIP32.
    if (eocd >= 20) {
      std::array<std::uint8_t, 4> loc{};
      if (pread_exact(archive.fd, eocd - 20, loc.data(), loc.size()) &&
          rd32(loc.data()) == 0x07064b50u) {
        *error = "zip64 archives are not supported";
        return false;
      }
    }
    const std::uint8_t* tail = search.data() + static_cast<std::size_t>(eocd - search_floor);
    const std::uint16_t disk = rd16(tail + 4);
    const std::uint16_t cd_disk = rd16(tail + 6);
    const std::uint16_t disk_entries = rd16(tail + 8);
    const std::uint16_t total_entries = rd16(tail + 10);
    const std::uint32_t cd_size = rd32(tail + 12);
    const std::uint32_t cd_offset = rd32(tail + 16);
    if (disk != 0 || cd_disk != 0 || disk_entries != total_entries) {
      *error = "multi-disk zip archives are not supported";
      return false;
    }
    if (total_entries == 0xFFFFu || cd_size == 0xFFFFFFFFu || cd_offset == 0xFFFFFFFFu) {
      *error = "zip64 archives are not supported";
      return false;
    }
    if (total_entries > kMaxEntries) {
      *error = "zip archive has too many entries";
      return false;
    }
    if (cd_size > kMaxCentralDirectoryBytes) {
      *error = "zip central directory is too large";
      return false;
    }
    if (static_cast<std::uint64_t>(cd_offset) + cd_size != eocd) {
      *error = "zip central directory bounds disagree with end record";
      return false;
    }

    std::vector<std::uint8_t> directory(static_cast<std::size_t>(cd_size));
    if (cd_size != 0 && !pread_exact(archive.fd, cd_offset, directory.data(), directory.size())) {
      *error = "short read on zip central directory";
      return false;
    }

    struct Physical {
      std::uint64_t begin = 0;
      std::uint64_t end = 0;
    };
    std::vector<Physical> physical;
    physical.reserve(total_entries);
    std::size_t pos = 0;
    for (std::uint32_t i = 0; i < total_entries; ++i) {
      if (directory.size() - pos < 46 || rd32(directory.data() + pos) != 0x02014b50u) {
        *error = "truncated or invalid zip central directory entry";
        return false;
      }
      const std::uint8_t* h = directory.data() + pos;
      const std::uint16_t flags = rd16(h + 8);
      const std::uint16_t method = rd16(h + 10);
      const std::uint32_t crc = rd32(h + 16);
      const std::uint32_t compressed = rd32(h + 20);
      const std::uint32_t uncompressed = rd32(h + 24);
      const std::uint16_t name_len = rd16(h + 28);
      const std::uint16_t extra_len = rd16(h + 30);
      const std::uint16_t comment_len = rd16(h + 32);
      const std::uint16_t start_disk = rd16(h + 34);
      const std::uint32_t local_offset = rd32(h + 42);
      const std::uint64_t entry_len = 46ull + name_len + extra_len + comment_len;
      if (directory.size() - pos < entry_len) {
        *error = "zip central directory entry overruns directory";
        return false;
      }
      if (flags & ~(0x0008u | 0x0800u)) {
        *error = "unsupported zip entry flags";
        return false;
      }
      if (method != 0 && method != 8) {
        *error = "unsupported zip compression method";
        return false;
      }
      if (start_disk != 0) {
        *error = "multi-disk zip entries are not supported";
        return false;
      }
      if (compressed == 0xFFFFFFFFu || uncompressed == 0xFFFFFFFFu ||
          uncompressed > kMaxEntryBytes || compressed > kMaxArchiveBytes) {
        *error = "zip entry size is out of bounds";
        return false;
      }
      if (method == 0 && compressed != uncompressed) {
        *error = "stored zip entry size mismatch";
        return false;
      }
      if (local_offset == 0xFFFFFFFFu) {
        *error = "zip64 archives are not supported";
        return false;
      }
      if (!detail::zip_extra_valid(h + 46 + name_len, extra_len)) {
        *error = "invalid or zip64 central-directory extra field";
        return false;
      }
      std::string name(reinterpret_cast<const char*>(h + 46), name_len);
      const bool safe = detail::name_safe(name);
      if (!safe && !skip_unsafe_names) {
        *error = "invalid zip entry name";
        return false;
      }
      if (safe && archive.entries.find(name) != archive.entries.end()) {
        *error = "duplicate zip entry name: " + name;
        return false;
      }
      // Local header consistency is checked now for every entry, so a malformed
      // archive cannot be opened and only fail later on a particular read.
      ZipEntry entry;
      entry.method = method;
      entry.flags = flags;
      entry.crc32 = crc;
      entry.compressed = compressed;
      entry.uncompressed = uncompressed;
      entry.offset = local_offset;
      entry.name_len = name_len;
      ZipEntry validated;
      if (!validate_local(archive, name, entry, &validated, error))
        return false;
      physical.push_back({validated.offset, validated.data_offset + validated.compressed +
                                                validated.descriptor_size});
      if (!safe) {
        // Asset-cache callers validate and skip unsafe names themselves; the
        // physical range is still recorded so hidden-gap checks stay exact.
        if (skipped_unsafe != nullptr)
          skipped_unsafe->push_back(name);
        pos += static_cast<std::size_t>(entry_len);
        continue;
      }
      archive.names.push_back(name);
      archive.entries.emplace(std::move(name), validated);
      pos += static_cast<std::size_t>(entry_len);
    }
    if (pos != directory.size()) {
      *error = "zip central directory has trailing bytes";
      return false;
    }
    std::sort(physical.begin(), physical.end(), [](const Physical& a, const Physical& b) {
      return a.begin < b.begin || (a.begin == b.begin && a.end < b.end);
    });
    if (physical.empty()) {
      if (cd_offset != 0) {
        *error = "zip archive has hidden data before its central directory";
        return false;
      }
    } else {
      if (physical.front().begin != 0) {
        *error = "zip archive has hidden data before its first entry";
        return false;
      }
      for (std::size_t i = 0; i < physical.size(); ++i) {
        if (physical[i].begin >= cd_offset ||
            physical[i].end > static_cast<std::uint64_t>(cd_offset)) {
          *error = "zip entry overlaps central directory";
          return false;
        }
        if (i != 0 && physical[i].begin != physical[i - 1].end) {
          *error = "zip entries overlap, share a local header, or leave hidden data";
          return false;
        }
      }
      if (physical.back().end != cd_offset) {
        *error = "zip archive has hidden data before its central directory";
        return false;
      }
    }
    return true;
  }

  static bool validate_local(const Archive& archive, const std::string& name,
                             const ZipEntry& central, ZipEntry* out, std::string* error) {
    if (central.offset + 30 > archive.size) {
      *error = "zip local header is out of bounds";
      return false;
    }
    std::array<std::uint8_t, 30> header{};
    if (!pread_exact(archive.fd, central.offset, header.data(), header.size()) ||
        rd32(header.data()) != 0x04034b50u) {
      *error = "invalid zip local header signature";
      return false;
    }
    const std::uint16_t flags = rd16(header.data() + 6);
    const std::uint16_t method = rd16(header.data() + 8);
    const std::uint32_t crc = rd32(header.data() + 14);
    const std::uint32_t compressed = rd32(header.data() + 18);
    const std::uint32_t uncompressed = rd32(header.data() + 22);
    const std::uint16_t name_len = rd16(header.data() + 26);
    const std::uint16_t extra_len = rd16(header.data() + 28);
    if (flags != central.flags || method != central.method || name_len != name.size()) {
      *error = "zip local header disagrees with central directory";
      return false;
    }
    const std::uint64_t header_size = 30ull + name_len + extra_len;
    if (central.offset + header_size > archive.size) {
      *error = "zip local header fields overrun archive";
      return false;
    }
    thread_local std::vector<std::uint8_t> variable;
    variable.resize(static_cast<std::size_t>(name_len + extra_len));
    if (!variable.empty() &&
        !pread_exact(archive.fd, central.offset + 30, variable.data(), variable.size())) {
      *error = "short read on zip local header";
      return false;
    }
    if (name_len != 0 && std::memcmp(variable.data(), name.data(), name.size()) != 0) {
      *error = "zip local name disagrees with central directory";
      return false;
    }
    if (extra_len != 0 && !detail::zip_extra_valid(variable.data() + name_len, extra_len)) {
      *error = "invalid or zip64 local extra field";
      return false;
    }
    const bool descriptor = (flags & 0x0008u) != 0;
    if (!descriptor) {
      if (crc != central.crc32 || compressed != central.compressed ||
          uncompressed != central.uncompressed) {
        *error = "zip local header size or checksum disagrees with central directory";
        return false;
      }
    } else if (crc != 0 || compressed != 0 || uncompressed != 0) {
      // With a data descriptor the local fields are required to be zero.
      *error = "zip local header must zero descriptor fields";
      return false;
    }
    const std::uint64_t data_offset = central.offset + header_size;
    if (data_offset + central.compressed > archive.size) {
      *error = "zip entry data is out of bounds";
      return false;
    }
    std::uint64_t descriptor_size = 0;
    if (descriptor) {
      const std::uint64_t after_data = data_offset + central.compressed;
      if (after_data + 12 > archive.size) {
        *error = "zip data descriptor is out of bounds";
        return false;
      }
      std::array<std::uint8_t, 16> desc{};
      if (!pread_exact(archive.fd, after_data, desc.data(), desc.size())) {
        *error = "short read on zip data descriptor";
        return false;
      }
      const bool has_sig = rd32(desc.data()) == 0x08074b50u;
      const std::uint8_t* p = desc.data() + (has_sig ? 4 : 0);
      const std::uint32_t desc_crc = rd32(p);
      const std::uint32_t desc_comp = rd32(p + 4);
      const std::uint32_t desc_uncomp = rd32(p + 8);
      if (desc_crc != central.crc32 || desc_comp != central.compressed ||
          desc_uncomp != central.uncompressed) {
        *error = "zip data descriptor disagrees with central directory";
        return false;
      }
      descriptor_size = has_sig ? 16 : 12;
      if (after_data + descriptor_size > archive.size) {
        *error = "zip data descriptor is out of bounds";
        return false;
      }
    }
    ZipEntry validated = central;
    validated.data_offset = data_offset;
    validated.descriptor_size = descriptor_size;
    validated.extra_len = extra_len;
    *out = validated;
    return true;
  }

  static bool check_identity(const Archive& archive, std::string* error) {
    FileIdentity current;
    if (!identity_of(archive.fd, &current) || !(current == archive.identity)) {
      if (error != nullptr)
        *error = "archive changed while reading";
      return false;
    }
    return true;
  }

  static bool read_entry(const Archive& archive, const std::string& name, const ZipEntry& entry,
                         std::vector<std::uint8_t>* out) {
    // Revalidate the local record against the immutable snapshot as well; the
    // archive may have been altered on disk by another process between calls.
    ZipEntry local;
    std::string error;
    if (!validate_local(archive, name, entry, &local, &error))
      return false;
    if (!check_identity(archive, &error))
      return false;
    const std::uint64_t data_offset = local.data_offset;
    const std::uint64_t compressed = entry.compressed;
    const std::uint64_t uncompressed = entry.uncompressed;
    if (data_offset + compressed > archive.size)
      return false;

    if (entry.method == 0) {
      out->resize(static_cast<std::size_t>(uncompressed));
      if (uncompressed != 0 && !pread_exact(archive.fd, data_offset, out->data(),
                                            static_cast<std::size_t>(uncompressed))) {
        out->clear();
        return false;
      }
      uLong crc = crc32(0L, Z_NULL, 0);
      std::size_t done = 0;
      while (done < out->size()) {
        const std::size_t part = std::min<std::size_t>(out->size() - done, 1u << 30);
        crc = crc32(crc, out->data() + done, static_cast<uInt>(part));
        done += part;
      }
      if (static_cast<std::uint32_t>(crc) != entry.crc32 || !check_identity(archive, &error)) {
        out->clear();
        return false;
      }
      return true;
    }

    if (entry.method != 8 || compressed == 0) {
      out->clear();
      return false;
    }
    out->resize(static_cast<std::size_t>(uncompressed));
    z_stream stream{};
    if (inflateInit2(&stream, -MAX_WBITS) != Z_OK) {
      out->clear();
      return false;
    }
    struct InflateGuard {
      z_stream* s;
      ~InflateGuard() {
        inflateEnd(s);
      }
    } guard{&stream};

    std::array<std::uint8_t, 64 * 1024> input;
    std::uint8_t overflow = 0;
    std::uint64_t fed = 0;
    bool ok = false;
    while (true) {
      if (stream.avail_in == 0) {
        if (fed == compressed)
          break;
        const std::size_t want =
            static_cast<std::size_t>(std::min<std::uint64_t>(input.size(), compressed - fed));
        if (!pread_exact(archive.fd, data_offset + fed, input.data(), want)) {
          ok = false;
          break;
        }
        fed += want;
        stream.next_in = input.data();
        stream.avail_in = static_cast<uInt>(want);
      }
      if (stream.total_out < uncompressed) {
        const std::size_t remaining = static_cast<std::size_t>(uncompressed - stream.total_out);
        stream.next_out = out->data() + stream.total_out;
        stream.avail_out = static_cast<uInt>(std::min<std::size_t>(remaining, 1u << 30));
      } else {
        // Give zlib a scratch byte to consume an end marker; any actual output
        // beyond the declared uncompressed size is rejected below.
        stream.next_out = &overflow;
        stream.avail_out = 1;
      }
      const int rc = inflate(&stream, Z_NO_FLUSH);
      if (stream.total_out > uncompressed) {
        ok = false;
        break;
      }
      if (rc == Z_STREAM_END) {
        ok = true;
        break;
      }
      if (rc != Z_OK) {
        ok = false;
        break;
      }
    }
    const uLong produced = stream.total_out;
    const uLong consumed = stream.total_in;
    const uInt leftover = stream.avail_in;
    if (!ok || produced != uncompressed || consumed != compressed || leftover != 0) {
      out->clear();
      return false;
    }
    uLong crc = crc32(0L, Z_NULL, 0);
    std::size_t done = 0;
    while (done < out->size()) {
      const std::size_t part = std::min<std::size_t>(out->size() - done, 1u << 30);
      crc = crc32(crc, out->data() + done, static_cast<uInt>(part));
      done += part;
    }
    if (static_cast<std::uint32_t>(crc) != entry.crc32 || !check_identity(archive, &error)) {
      out->clear();
      return false;
    }
    return true;
  }

public:
  static std::uint32_t crc32_bytes(const std::uint8_t* data, std::size_t size) {
    uLong crc = crc32(0L, Z_NULL, 0);
    std::size_t done = 0;
    while (done < size) {
      const std::size_t part = std::min<std::size_t>(size - done, 1u << 30);
      crc = crc32(crc, data + done, static_cast<uInt>(part));
      done += part;
    }
    return static_cast<std::uint32_t>(crc);
  }

private:
  mutable std::shared_mutex mu_;
  std::shared_ptr<Archive> archive_;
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
