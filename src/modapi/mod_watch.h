// SPDX-License-Identifier: GPL-3.0-or-later
//
// Incremental project tree watcher used by `plusmc-mod watch` and its
// benchmark regression. A scan only reads file metadata (size + modification
// time); it never hashes or reads source file contents, so an unchanged tree
// costs one directory walk and no file payload reads.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace mc::modapi {

struct ProjectWatchStats {
  std::size_t files = 0;
  std::size_t stat_calls = 0;
  std::size_t changed_files = 0;
  bool changed = false;
};

class ProjectWatchState {
public:
  explicit ProjectWatchState(std::filesystem::path root,
                             std::vector<std::filesystem::path> excluded = {});

  // Scan the tree and report whether any entry was added, removed, resized or
  // had its mtime changed. The first scan is always a change (baseline).
  // The project root and explicit exclusions are canonicalised once at
  // construction; generated directories (.git, .cache, hidden, build*,
  // dist, target, __pycache__) are never scanned, and symlinks are not followed.
  bool scan(ProjectWatchStats* stats, std::string* error);

  std::size_t file_count() const { return current_.size(); }
  const std::filesystem::path& root() const { return root_; }
  static std::string cache_key(const std::string& relative);

private:
  struct Stamp {
    int64_t mtime = 0;
    std::uint64_t size = 0;
    bool operator==(const Stamp& other) const {
      return mtime == other.mtime && size == other.size;
    }
  };
  std::filesystem::path root_;
  std::vector<std::filesystem::path> excluded_;
  std::map<std::string, Stamp> current_;
  bool baseline_ = false;
};

} // namespace mc::modapi
