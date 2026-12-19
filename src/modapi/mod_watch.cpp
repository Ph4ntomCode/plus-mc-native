// SPDX-License-Identifier: GPL-3.0-or-later
#include "modapi/mod_watch.h"

#include <algorithm>
#include <system_error>

namespace mc::modapi {
namespace fs = std::filesystem;

namespace {
// Resolve the project and output roots once, through symlinks when they exist.
// This makes a symlinked root and an output directory reached through another
// spelling compare equal during exclusion, and keeps the cache keyed by the
// canonical tree rather than the spelling that happened to be passed in.
fs::path canonical_root(const fs::path& path) {
  std::error_code ec;
  fs::path resolved = fs::weakly_canonical(path, ec);
  if (ec) {
    ec.clear();
    resolved = fs::absolute(path, ec);
  }
  return (ec ? path : resolved).lexically_normal();
}
} // namespace

ProjectWatchState::ProjectWatchState(fs::path root, std::vector<fs::path> excluded)
    : root_(canonical_root(root)) {
  for (const fs::path& path : excluded)
    excluded_.push_back(canonical_root(path));
}

std::string ProjectWatchState::cache_key(const std::string& relative) {
  // Remote/Windows-style separators become '/', but case is preserved: two
  // distinct files that differ only by case on a case-sensitive filesystem
  // must remain distinct entries in the scan cache.
  std::string key = relative;
  for (char& c : key) {
    if (c == '\\')
      c = '/';
  }
  return key;
}

bool ProjectWatchState::scan(ProjectWatchStats* stats, std::string* error) {
  if (stats != nullptr)
    *stats = ProjectWatchStats{};
  std::error_code ec;
  if (!fs::is_directory(root_, ec)) {
    if (error != nullptr)
      *error = "watch root is not a directory: " + root_.string();
    return false;
  }
  std::map<std::string, Stamp> next;
  const auto excluded = [&](const fs::path& path) {
    for (const fs::path& item : excluded_) {
      const fs::path relative = path.lexically_relative(item);
      if (relative.empty())
        continue;
      const std::string native = relative.native();
      const std::string parent = std::string("..") + fs::path::preferred_separator;
      if (native != ".." && native.rfind(parent, 0) != 0)
        return true;
    }
    const fs::path relative = path.lexically_relative(root_);
    if (!relative.empty()) {
      const std::string first = relative.begin()->string();
      // Generated and VCS directories are never inputs. This matches the
      // project scanner's exclusion list, including build* and hidden dirs.
      if (first == ".git" || first == "dist" || first == "target" || first == "__pycache__" ||
          first == ".cache" || first.rfind("build", 0) == 0 ||
          (!first.empty() && first.front() == '.'))
        return true;
    }
    return false;
  };
  fs::recursive_directory_iterator it(root_, fs::directory_options::skip_permission_denied, ec);
  if (ec) {
    if (error != nullptr)
      *error = "cannot scan watch root: " + ec.message();
    return false;
  }
  for (const fs::recursive_directory_iterator end; it != end; it.increment(ec)) {
    if (ec) {
      if (error != nullptr)
        *error = "cannot scan watch root: " + ec.message();
      return false;
    }
    const fs::path path = it->path().lexically_normal();
    if (excluded(path)) {
      if (it->is_directory(ec) && !it->is_symlink(ec))
        it.disable_recursion_pending();
      continue;
    }
    const fs::file_status status = it->symlink_status(ec);
    if (ec || fs::is_symlink(status))
      continue;
    if (fs::is_directory(status)) {
      if (stats != nullptr)
        ++stats->stat_calls;
      continue;
    }
    if (!fs::is_regular_file(status))
      continue;
    const auto mtime = fs::last_write_time(path, ec);
    if (ec)
      continue;
    const std::uint64_t size = fs::file_size(path, ec);
    if (ec)
      continue;
    if (stats != nullptr)
      ++stats->stat_calls;
    const std::string relative = path.lexically_relative(root_).generic_string();
    Stamp stamp;
    stamp.mtime = static_cast<int64_t>(mtime.time_since_epoch().count());
    stamp.size = size;
    next.emplace(cache_key(relative), stamp);
  }
  bool changed = !baseline_;
  for (const auto& [key, stamp] : next) {
    const auto previous = current_.find(key);
    if (previous == current_.end() || !(previous->second == stamp)) {
      changed = true;
      if (stats != nullptr)
        ++stats->changed_files;
    }
  }
  for (const auto& [key, stamp] : current_) {
    (void)stamp;
    if (next.find(key) == next.end()) {
      changed = true;
      if (stats != nullptr)
        ++stats->changed_files;
    }
  }
  current_ = std::move(next);
  baseline_ = true;
  if (stats != nullptr) {
    stats->files = current_.size();
    stats->changed = changed;
  }
  return true;
}

} // namespace mc::modapi
