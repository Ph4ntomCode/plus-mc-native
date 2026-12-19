// SPDX-License-Identifier: GPL-3.0-or-later
#include "modapi/package_install.h"
#include "modapi/zip_archive.h"
#include "modapi/zip_writer.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;

static void require(bool condition, const std::string& message) {
  if (!condition)
    throw std::runtime_error(message);
}

static std::string read(const fs::path& path) {
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

int main() {
  using mc::modapi::detail::install_package_path;
  fs::path root;
  std::string error;
  require(mc::modapi::detail::reserve_package_directory(fs::temp_directory_path() / "plusmc-install",
                                                       "-", &root, &error), error);
  try {
    // Mutating the on-disk archive after verification must not change the
    // bytes subsequently extracted from the verified in-memory snapshot.
    const fs::path archive = root / "snapshot.zip";
    require(mc::modapi::detail::write_zip(archive, {{"payload", {'o', 'l', 'd'}}}, &error), error);
    mc::modapi::detail::ZipArchive snapshot;
    require(snapshot.open(archive, &error), error);
    const auto verified_bytes = snapshot.bytes();
    require(mc::modapi::detail::write_zip(archive, {{"payload", {'n', 'e', 'w'}}}, &error), error);
    const auto* entry = snapshot.find("payload");
    require(entry != nullptr, "snapshot lost entry");
    std::vector<uint8_t> extracted;
    require(snapshot.read(*entry, &extracted, &error), error);
    require(std::string(extracted.begin(), extracted.end()) == "old",
            "snapshot read changed bytes from rewritten archive");
    require(snapshot.bytes() == verified_bytes, "snapshot changed after filesystem rewrite");
    mc::modapi::detail::ZipArchive replacement;
    require(replacement.open(archive, &error), error);
    require(replacement.bytes() != verified_bytes, "fixture did not rewrite the on-disk archive");
    fs::remove(archive);

    // Exercise both file archives (pack) and directory caches (extract).
    for (bool directory : {false, true}) {
      const fs::path destination = root / (directory ? "cache" : "archive.pmcmod");
      const fs::path staged = root / (directory ? "staged-cache" : "staged.pmcmod");
      const auto payload = [directory](const fs::path& path) {
        return directory ? path / "module" : path;
      };
      if (directory) {
        fs::create_directory(destination);
        fs::create_directory(staged);
        fs::create_directory(destination / "data");
        std::ofstream(destination / "data" / "state") << "private-state";
      }
      std::ofstream(payload(destination)) << "old-package";
      std::ofstream(payload(staged)) << "new-package";

      error.clear();
      require(!install_package_path(staged, destination, false, &error),
              "replacement without authorization unexpectedly succeeded");
      require(read(payload(destination)) == "old-package", "no-replace changed prior install");

      unsigned backup_calls = 0;
      const auto fail_backup = [&](const fs::path&, const fs::path&, std::error_code& ec) {
        ++backup_calls;
        ec = std::make_error_code(std::errc::permission_denied);
      };
      error.clear();
      require(!install_package_path(staged, destination, true, &error, fail_backup),
              "injected backup failure unexpectedly succeeded");
      require(backup_calls == 1, "backup failure attempted to install new bytes");
      require(read(payload(destination)) == "old-package", "backup failure changed prior install");
      require(read(payload(staged)) == "new-package", "backup failure discarded staged bytes");
      for (const auto& entry : fs::directory_iterator(root))
        require(entry.path().filename().string().find(".previous-") == std::string::npos,
                "backup failure leaked scratch directory");

      for (bool fail_rollback : {false, true}) {
        unsigned calls = 0;
        auto injected = [&](const fs::path& source, const fs::path& target, std::error_code& ec) {
          ++calls;
          if (source == staged || (fail_rollback && calls == 3))
            ec = std::make_error_code(std::errc::permission_denied);
          else
            fs::rename(source, target, ec);
        };
        error.clear();
        require(!install_package_path(staged, destination, true, &error, injected),
                "injected install failure unexpectedly succeeded");
        require(calls == 3, "did not exercise backup, install and rollback");
        require(read(payload(staged)) == "new-package", "failed install discarded staged bytes");
        if (fail_rollback) {
          require(error.find("rollback failed:") != std::string::npos, error);
          require(!fs::exists(destination), "rollback failure unexpectedly installed a package");
          fs::path recovery;
          for (const auto& entry : fs::directory_iterator(root))
            if (entry.path().filename().string().starts_with(destination.filename().string() + ".previous-"))
              recovery = entry.path() / "package";
          require(!recovery.empty(), "rollback failure lost the recovery backup");
          require(error.find(recovery.string()) != std::string::npos, "recovery location missing from error");
          require(read(payload(recovery)) == "old-package", "backup lost prior package bytes");
          if (directory)
            require(read(recovery / "data" / "state") == "private-state", "backup lost private data");
          fs::rename(recovery, destination);
          fs::remove(recovery.parent_path());
        } else {
          require(error.find("previous package restored") != std::string::npos, error);
          require(read(payload(destination)) == "old-package", "rollback did not restore prior bytes");
          if (directory)
            require(read(destination / "data" / "state") == "private-state", "rollback lost private data");
        }
      }
      error.clear();
      require(install_package_path(staged, destination, true, &error), error);
      require(read(payload(destination)) == "new-package", "normal retry did not install new package");
      require(!fs::exists(staged), "successful install retained staged path");
      for (const auto& entry : fs::directory_iterator(root))
        require(entry.path().filename().string().find(".previous-") == std::string::npos,
                "successful install leaked backup scratch path");
    }
    // Interrupted directory-cache replacement: the previous package was
    // renamed into `<destination>.previous-.../package` (a directory) and the
    // process stopped before publishing the new tree. Recovery must restore
    // the directory backup, not ignore it because it is not a regular file.
    {
      const fs::path recover_root = root / "recover-directory";
      fs::create_directories(recover_root);
      const fs::path destination = recover_root / "cache";
      const fs::path backup = recover_root / "cache.previous-4242-0" / "package";
      fs::create_directories(backup / "data");
      std::ofstream(backup / "module") << "old-directory";
      std::ofstream(backup / "data" / "state") << "private-state";
      error.clear();
      require(mc::modapi::detail::recover_interrupted_install(destination, &error), error);
      require(fs::is_directory(destination), "interrupted directory backup was not restored");
      require(read(destination / "module") == "old-directory",
              "recovered directory backup lost package bytes");
      require(read(destination / "data" / "state") == "private-state",
              "recovered directory backup lost private data");
      require(!fs::exists(backup.parent_path()), "directory recovery leaked backup container");

      // The full transaction sees the recovered destination, replaces it
      // cleanly, and leaves no scratch directories behind.
      const fs::path install_root = root / "recover-install";
      fs::create_directories(install_root);
      const fs::path cached = install_root / "cache";
      const fs::path interrupted = install_root / "cache.previous-4242-1" / "package";
      fs::create_directories(interrupted / "data");
      std::ofstream(interrupted / "module") << "old-directory";
      std::ofstream(interrupted / "data" / "state") << "private-state";
      const fs::path staged = install_root / "staged-cache";
      fs::create_directory(staged);
      std::ofstream(staged / "module") << "new-directory";
      error.clear();
      require(install_package_path(staged, cached, true, &error), error);
      require(read(cached / "module") == "new-directory",
              "replacement after directory recovery installed wrong bytes");
      require(!fs::exists(interrupted.parent_path()),
              "replacement after directory recovery leaked backup");
      for (const auto& entry : fs::directory_iterator(install_root))
        require(entry.path().filename().string().find(".previous-") == std::string::npos,
                "replacement after directory recovery leaked scratch");
    }
    fs::remove_all(root);
    std::cout << "PASS: archive/cache replacement failures restore prior bytes and private data; "
                 "failed rollback retains a named recoverable backup; retry succeeds; "
                 "ZIP snapshot survives on-disk archive rewrite\n";
    return 0;
  } catch (const std::exception& failure) {
    fs::remove_all(root);
    std::cerr << failure.what() << "\n";
    return 1;
  }
}
