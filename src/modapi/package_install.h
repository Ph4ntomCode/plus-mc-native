// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <chrono>
#include <filesystem>
#include <string>
#include <system_error>

namespace mc::modapi::detail {

// Reserve scratch space without deleting or borrowing another writer's path.
inline bool reserve_package_directory(const std::filesystem::path& destination,
                                      const char* suffix, std::filesystem::path* reserved,
                                      std::string* error) {
  namespace fs = std::filesystem;
  const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
  for (unsigned int attempt = 0; attempt != 100; ++attempt) {
    *reserved = destination;
    *reserved += std::string(suffix) + std::to_string(nonce) + "-" + std::to_string(attempt);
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

struct PackageRename {
  void operator()(const std::filesystem::path& source, const std::filesystem::path& target,
                  std::error_code& error) const {
    std::filesystem::rename(source, target, error);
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
