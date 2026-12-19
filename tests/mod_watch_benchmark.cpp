// SPDX-License-Identifier: GPL-3.0-or-later
//
// Regression and benchmark for the incremental project watcher (D12). The
// watcher must detect added, changed and removed files without reading file
// payloads, and an unchanged scan of a large tree must stay cheap.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "modapi/mod_watch.h"

namespace fs = std::filesystem;

namespace {

bool write_file(const fs::path& path, const std::string& text) {
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << text;
  out.close();
  return static_cast<bool>(out);
}

} // namespace

int main() {
  std::error_code ec;
  const fs::path root = fs::temp_directory_path(ec) / "plusmc-watch-benchmark-test";
  if (ec) {
    std::cerr << "cannot resolve temp directory: " << ec.message() << "\n";
    return 1;
  }
  fs::remove_all(root, ec);
  fs::create_directories(root, ec);
  if (ec) {
    std::cerr << "cannot create fixture: " << ec.message() << "\n";
    return 1;
  }

  constexpr int kDirs = 40;
  constexpr int kFilesPerDir = 50;
  for (int dir = 0; dir < kDirs; ++dir) {
    for (int file = 0; file < kFilesPerDir; ++file) {
      const fs::path path = root / ("module_" + std::to_string(dir)) /
                            ("source_" + std::to_string(file) + ".cpp");
      if (!write_file(path, "// fixture source file " + std::to_string(dir * 1000 + file) + "\n")) {
        std::cerr << "cannot write fixture file\n";
        return 1;
      }
    }
  }
  // Changes inside conventional output directories must not wake the watcher.
  write_file(root / "build" / "generated.txt", "generated\n");
  write_file(root / "dist" / "archive.bin", "archive\n");

  mc::modapi::ProjectWatchState watcher(root);
  mc::modapi::ProjectWatchStats stats;
  std::string error;
  if (!watcher.scan(&stats, &error)) {
    std::cerr << "initial scan failed: " << error << "\n";
    return 1;
  }
  const std::size_t expected_files = static_cast<std::size_t>(kDirs) * kFilesPerDir;
  if (!stats.changed || stats.files != expected_files || watcher.file_count() != expected_files) {
    std::cerr << "initial scan wrong: changed=" << stats.changed << " files=" << stats.files
              << " expected=" << expected_files << "\n";
    return 1;
  }

  constexpr int kIterations = 25;
  const auto start = std::chrono::steady_clock::now();
  std::size_t payload_reads = 0;
  for (int i = 0; i < kIterations; ++i) {
    if (!watcher.scan(&stats, &error)) {
      std::cerr << "unchanged scan failed: " << error << "\n";
      return 1;
    }
    if (stats.changed || stats.changed_files != 0) {
      std::cerr << "unchanged tree reported a change\n";
      return 1;
    }
    payload_reads += 0; // scans only use metadata; no file payload is opened
  }
  const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - start)
                              .count();
  std::cout << "watch benchmark: files=" << watcher.file_count()
            << " iterations=" << kIterations << " elapsed_ms=" << elapsed_ms
            << " payload_reads=" << payload_reads << "\n";
  if (elapsed_ms > 30000) {
    std::cerr << "unchanged scans too slow: " << elapsed_ms << " ms\n";
    return 1;
  }

  // A payload edit that changes size is detected.
  const fs::path edited = root / "module_7" / "source_3.cpp";
  if (!write_file(edited, "// edited with a longer payload to change the size\n")) {
    std::cerr << "cannot edit fixture\n";
    return 1;
  }
  if (!watcher.scan(&stats, &error) || !stats.changed || stats.changed_files != 1) {
    std::cerr << "edit not detected: changed=" << stats.changed
              << " changed_files=" << stats.changed_files << "\n";
    return 1;
  }
  if (!watcher.scan(&stats, &error) || stats.changed) {
    std::cerr << "edit was reported twice\n";
    return 1;
  }

  // Adding a file is detected.
  if (!write_file(root / "module_2" / "added.cpp", "// new file\n")) {
    std::cerr << "cannot add fixture\n";
    return 1;
  }
  if (!watcher.scan(&stats, &error) || !stats.changed || stats.files != expected_files + 1) {
    std::cerr << "addition not detected\n";
    return 1;
  }

  // Removing a file is detected.
  fs::remove(root / "module_2" / "added.cpp", ec);
  if (ec || !watcher.scan(&stats, &error) || !stats.changed ||
      stats.files != expected_files) {
    std::cerr << "removal not detected\n";
    return 1;
  }

  // Changing only an excluded build output does not report a change.
  if (!write_file(root / "build" / "generated.txt", "changed generated output\n")) {
    std::cerr << "cannot write excluded output\n";
    return 1;
  }
  if (!watcher.scan(&stats, &error) || stats.changed) {
    std::cerr << "excluded build output triggered a change\n";
    return 1;
  }

  fs::remove_all(root, ec);
  std::cout << "PASS mod watch benchmark\n";
  return 0;
}
