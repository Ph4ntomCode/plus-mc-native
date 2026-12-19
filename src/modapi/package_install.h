// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace mc::modapi::detail {

// Windows file APIs still enforce MAX_PATH unless the path uses an extended
// prefix. Public package operations accept ordinary paths and extend them at
// the boundary so cache extraction, locking and atomic publish work for deep
// destinations as well as short ones.
inline std::filesystem::path windows_extended_path(const std::filesystem::path& path) {
#if defined(_WIN32)
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path absolute = path.is_absolute() ? path : fs::absolute(path, ec);
  if (ec)
    absolute = path;
  std::wstring text = absolute.lexically_normal().wstring();
  for (wchar_t& c : text)
    if (c == L'/')
      c = L'\\';
  if (text.rfind(LR"(\\?\)", 0) == 0 || text.rfind(LR"(\\.\)", 0) == 0)
    return fs::path(text);
  if (text.rfind(LR"(\\)", 0) == 0)
    return fs::path(LR"(\\?\UNC\)" + text.substr(2));
  if (text.size() >= 2 && text[1] == L':')
    return fs::path(LR"(\\?\)" + text);
  return absolute;
#else
  return path;
#endif
}

inline void rename_package_path(const std::filesystem::path& source,
                                const std::filesystem::path& target,
                                std::error_code& error) {
#if defined(_WIN32)
  const std::wstring from = windows_extended_path(source).wstring();
  const std::wstring to = windows_extended_path(target).wstring();
  // MOVEFILE_WRITE_THROUGH makes the directory rename durable before the
  // transaction deletes its backup; no replace flag keeps the no-overwrite
  // contract used by rollback-safe publication.
  if (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH))
    error = std::error_code(static_cast<int>(GetLastError()), std::system_category());
#else
  std::filesystem::rename(source, target, error);
#endif
}

inline std::string destination_lock_identity(const std::string& key) {
  // Two independent 64-bit FNV-1a lanes avoid std::hash's implementation-defined
  // per-process value and make accidental cross-key collisions negligible.
  uint64_t first = 1469598103934665603ull;
  uint64_t second = 1099511628211ull;
  for (const unsigned char byte : key) {
    first = (first ^ byte) * 1099511628211ull;
    second = (second ^ byte) * 1469598103934665603ull;
    second = (second << 13) | (second >> 51);
  }
  char buffer[80];
  std::snprintf(buffer, sizeof(buffer), "%016llx%016llx%016zx",
                static_cast<unsigned long long>(first),
                static_cast<unsigned long long>(second), key.size());
  return buffer;
}

// Reserve scratch space without deleting or borrowing another writer's path.
inline bool reserve_package_directory(const std::filesystem::path& destination,
                                      const char* suffix, std::filesystem::path* reserved,
                                      std::string* error) {
  namespace fs = std::filesystem;
  static std::atomic<uint64_t> sequence{0};
#if defined(_WIN32)
  const fs::path extended_destination = windows_extended_path(destination);
#else
  const fs::path& extended_destination = destination;
#endif
  if (extended_destination.has_parent_path()) {
    std::error_code parent_ec;
    fs::create_directories(extended_destination.parent_path(), parent_ec);
    if (parent_ec) {
      *error = "cannot create " + destination.parent_path().string() + ": " +
               parent_ec.message();
      return false;
    }
  }
  const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
  for (unsigned int attempt = 0; attempt != 100; ++attempt) {
    *reserved = extended_destination;
    *reserved += std::string(suffix) + std::to_string(nonce) + "-" +
                 std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)) + "-" +
                 std::to_string(attempt);
    std::error_code ec;
    if (fs::create_directory(*reserved, ec))
      return true;
    if (ec && ec != std::errc::file_exists) {
      *error = "cannot reserve package directory: " + ec.message();
      return false;
    }
  }
  *error = "cannot reserve package directory";
  return false;
}

// A per-destination advisory OS lock shared by every process installing into
// the same cache directory. Lock files live in the operating system's
// temporary directory so a normal cache root still contains only package
// entries, while two processes targeting the same destination serialize.
class PackageDestinationLock {
public:
  PackageDestinationLock() = default;
  PackageDestinationLock(const PackageDestinationLock&) = delete;
  PackageDestinationLock& operator=(const PackageDestinationLock&) = delete;
  ~PackageDestinationLock() { release(); }

  bool acquire(const std::filesystem::path& destination, std::string* error,
               int timeout_ms = 120000) {
    namespace fs = std::filesystem;
    release();
    std::error_code ec;
    const fs::path base = windows_extended_path(destination);
    fs::path absolute = fs::weakly_canonical(base.parent_path(), ec);
    if (ec || absolute.empty())
      absolute = base.parent_path();
    std::string key = (absolute / base.filename()).generic_string();
#if defined(_WIN32)
    // Windows paths are case-insensitive: case variants of one cache directory
    // must take the same cross-process lock.
    for (char& c : key)
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
#endif
    const std::string identity = destination_lock_identity(key);
    const fs::path lock_dir = fs::temp_directory_path(ec) / "plusmc-modapi-locks";
    fs::create_directories(lock_dir, ec);
    const fs::path stable_path = lock_dir / ("package-" + identity + ".lock");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
#if defined(_WIN32)
    const std::wstring wide = windows_extended_path(stable_path).wstring();
    handle_ = CreateFileW(wide.c_str(), GENERIC_READ | GENERIC_WRITE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                          OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle_ == INVALID_HANDLE_VALUE) {
      handle_ = nullptr;
      if (error != nullptr)
        *error = "cannot open package lock: Windows error " +
                 std::to_string(static_cast<unsigned long>(GetLastError()));
      return false;
    }
    OVERLAPPED overlapped{};
    for (;;) {
      if (LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0,
                     &overlapped)) {
        locked_ = true;
        return true;
      }
      const DWORD code = GetLastError();
      if (code != ERROR_LOCK_VIOLATION && code != ERROR_IO_PENDING) {
        if (error != nullptr)
          *error = "cannot lock package destination: Windows error " +
                   std::to_string(static_cast<unsigned long>(code));
        release();
        return false;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        if (error != nullptr)
          *error = "timed out waiting for package destination lock";
        release();
        return false;
      }
      Sleep(10);
    }
#else
    fd_ = ::open(stable_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd_ < 0) {
      if (error != nullptr)
        *error = "cannot open package lock: " + std::string(std::strerror(errno));
      return false;
    }
    for (;;) {
      if (::flock(fd_, LOCK_EX | LOCK_NB) == 0) {
        locked_ = true;
        return true;
      }
      if (errno != EWOULDBLOCK && errno != EAGAIN && errno != EINTR) {
        if (error != nullptr)
          *error = "cannot lock package destination: " + std::string(std::strerror(errno));
        release();
        return false;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        if (error != nullptr)
          *error = "timed out waiting for package destination lock";
        release();
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
#endif
  }

  void release() {
#if defined(_WIN32)
    if (handle_ != nullptr) {
      if (locked_) {
        OVERLAPPED overlapped{};
        UnlockFileEx(handle_, 0, 1, 0, &overlapped);
      }
      CloseHandle(handle_);
    }
    handle_ = nullptr;
    locked_ = false;
#else
    if (fd_ >= 0) {
      if (locked_)
        ::flock(fd_, LOCK_UN);
      ::close(fd_);
    }
    fd_ = -1;
    locked_ = false;
#endif
  }

private:
#if defined(_WIN32)
  HANDLE handle_ = nullptr;
#else
  int fd_ = -1;
#endif
  bool locked_ = false;
};

// Recover a package interrupted between backing up the old install and moving
// the staged tree into place. Called with the per-destination lock held.
inline bool recover_interrupted_install(const std::filesystem::path& destination,
                                        std::string* error) {
  namespace fs = std::filesystem;
  const fs::path parent = destination.parent_path().empty() ? fs::path(".")
                                                            : destination.parent_path();
  const std::string prefix = destination.filename().string() + ".previous-";
  std::error_code ec;
  std::vector<fs::path> backups;
  if (!fs::exists(parent, ec)) {
    if (ec && ec != std::errc::no_such_file_or_directory) {
      if (error != nullptr)
        *error = "cannot inspect package destination: " + ec.message();
      return false;
    }
    return true;
  }
  ec.clear();
  for (fs::directory_iterator it(parent, ec), end; !ec && it != end; it.increment(ec)) {
    const std::string name = it->path().filename().string();
    if (name.rfind(prefix, 0) != 0)
      continue;
    if (!it->is_directory(ec))
      continue;
    if (fs::is_regular_file(it->path() / "package", ec))
      backups.push_back(it->path());
  }
  if (ec) {
    if (error != nullptr)
      *error = "cannot inspect package destination: " + ec.message();
    return false;
  }
  if (backups.empty())
    return true;
  std::sort(backups.begin(), backups.end());
  const bool destination_exists = fs::exists(fs::symlink_status(destination, ec));
  if (!destination_exists) {
    const fs::path& backup = backups.front();
    rename_package_path(backup / "package", destination, ec);
    if (ec) {
      if (error != nullptr)
        *error = "cannot recover interrupted package install: " + ec.message();
      return false;
    }
    fs::remove_all(backup, ec);
    backups.erase(backups.begin());
  }
  for (const fs::path& backup : backups) {
    std::error_code cleanup;
    fs::remove_all(backup, cleanup);
  }
  return true;
}

struct PackageRename {
  void operator()(const std::filesystem::path& source, const std::filesystem::path& target,
                  std::error_code& error) const {
    rename_package_path(source, target, error);
  }
};

// The injected operation is used only by the filesystem failure regression.
// Both archive creation and verified extraction use this same transaction.
template <class Rename = PackageRename>
bool install_package_path(const std::filesystem::path& staged,
                          const std::filesystem::path& destination, bool replace,
                          std::string* error, Rename rename = {}) {
  namespace fs = std::filesystem;
  std::error_code ec;
#if defined(_WIN32)
  const fs::path extended_staged = windows_extended_path(staged);
  const fs::path extended_destination = windows_extended_path(destination);
  staged = extended_staged;
  destination = extended_destination;
#endif
  if (!recover_interrupted_install(destination, error))
    return false;
  const fs::file_status status = fs::symlink_status(destination, ec);
  if (ec && ec != std::errc::no_such_file_or_directory) {
    *error = "cannot inspect package destination: " + ec.message();
    return false;
  }
  const bool exists = fs::exists(status); // Includes dangling symlinks.
  if (exists && !replace) {
    *error = "destination already exists: " + destination.string();
    return false;
  }

  fs::path backup;
  if (exists) {
    if (!reserve_package_directory(destination, ".previous-", &backup, error))
      return false;
    rename(destination, backup / "package", ec);
    if (ec) {
      *error = "cannot stage existing package for replacement: " + ec.message();
      fs::remove(backup, ec);
      return false;
    }
  }

  rename(staged, destination, ec);
  if (ec) {
    const std::string install_error = ec.message();
    *error = "cannot install package: " + install_error;
    if (exists) {
      std::error_code rollback_error;
      rename(backup / "package", destination, rollback_error);
      if (rollback_error) {
        *error += "; rollback failed: " + rollback_error.message() +
                  "; previous package retained at " + (backup / "package").string();
      } else {
        *error += "; previous package restored";
        fs::remove(backup, rollback_error);
      }
    }
    return false;
  }

  if (exists) {
    fs::remove_all(backup, ec);
    if (ec)
      *error = "package installed but previous package cleanup failed: " + ec.message() +
               "; previous package retained at " + (backup / "package").string();
  }
  return true;
}

} // namespace mc::modapi::detail
