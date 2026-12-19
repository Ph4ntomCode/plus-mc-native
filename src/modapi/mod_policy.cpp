// SPDX-License-Identifier: GPL-3.0-or-later

#include "modapi/mod_policy.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <unordered_map>
#include <unordered_set>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "json.hpp"

namespace mc::modapi {
namespace {

namespace fs = std::filesystem;

bool all_digits(std::string_view text) {
  if (text.empty())
    return false;
  return std::all_of(text.begin(), text.end(),
                     [](unsigned char c) { return std::isdigit(c) != 0; });
}

bool parse_uint64(std::string_view text, std::uint64_t* out) {
  if (!all_digits(text))
    return false;
  std::uint64_t value = 0;
  for (const char ch : text) {
    const std::uint64_t digit = static_cast<std::uint64_t>(ch - '0');
    if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / 10)
      return false;
    value = value * 10 + digit;
  }
  *out = value;
  return true;
}

bool valid_digest(const std::string& value) {
  return value.size() == 64 && value.find_first_not_of("0123456789abcdef") == std::string::npos;
}

bool safe_id(const std::string& value) {
  if (value.empty() || value.size() > 256)
    return false;
  for (const unsigned char c : value) {
    if (c < 0x20 || c == 0x7f)
      return false;
  }
  return true;
}

std::string json_quote(std::string_view value) {
  std::string out = "\"";
  for (const unsigned char ch : value) {
    switch (ch) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      if (ch < 0x20)
        out += ' ';
      else
        out += static_cast<char>(ch);
    }
  }
  out += '"';
  return out;
}

bool read_file(const fs::path& path, std::string* out, std::string* error) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    *error = "cannot read " + path.string();
    return false;
  }
  out->assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  if (in.bad()) {
    *error = "cannot finish reading " + path.string();
    return false;
  }
  return true;
}

bool validate_state(const TrustPolicyState& state, std::string* error) {
  std::unordered_map<std::string, const PolicyPackageFloor*> floors;
  for (const PolicyPackageFloor& floor : state.floors) {
    if (!safe_id(floor.id)) {
      *error = "policy state has an invalid package id";
      return false;
    }
    SemanticVersion parsed;
    std::string why;
    if (!parse_semantic_version(floor.version, &parsed, &why)) {
      *error = "policy state has an invalid version for " + floor.id + ": " + why;
      return false;
    }
    if (!valid_digest(floor.signer_sha256) || !valid_digest(floor.archive_sha256)) {
      *error = "policy state has an invalid digest for " + floor.id;
      return false;
    }
    if (!floors.emplace(floor.id, &floor).second) {
      *error = "policy state has duplicate package id " + floor.id;
      return false;
    }
  }
  if (state.floors.empty() || state.members.empty()) {
    *error = "policy state must contain at least one accepted package";
    return false;
  }
  std::unordered_set<std::string> seen;
  for (const std::string& id : state.members) {
    if (!floors.count(id)) {
      *error = "policy state member is missing a floor: " + id;
      return false;
    }
    if (!seen.insert(id).second) {
      *error = "policy state has duplicate member " + id;
      return false;
    }
  }
  return true;
}

bool sync_file_path(const fs::path& path, std::string* error) {
#if defined(_WIN32)
  HANDLE handle = CreateFileW(path.wstring().c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    *error = "cannot open " + path.string() + " for flush: Win32 error " +
             std::to_string(GetLastError());
    return false;
  }
  const BOOL flushed = FlushFileBuffers(handle);
  const DWORD code = flushed ? 0 : GetLastError();
  CloseHandle(handle);
  if (!flushed) {
    *error = "cannot flush " + path.string() + ": Win32 error " + std::to_string(code);
    return false;
  }
  return true;
#else
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    *error = "cannot open " + path.string() + " for sync: " + std::strerror(errno);
    return false;
  }
  bool synced = false;
#if defined(__APPLE__) && defined(F_FULLFSYNC)
  if (::fcntl(fd, F_FULLFSYNC) == 0) {
    synced = true;
  } else if (errno == EINVAL || errno == ENOTSUP || errno == ENOSYS) {
    // Some filesystems do not implement F_FULLFSYNC; fall back to fsync and
    // record no stronger guarantee than the directory fsync below.
    synced = ::fsync(fd) == 0;
  }
#else
  synced = ::fsync(fd) == 0;
#endif
  const int code = synced ? 0 : errno;
  ::close(fd);
  if (!synced) {
    *error = "cannot sync " + path.string() + ": " + std::strerror(code);
    return false;
  }
  return true;
#endif
}

bool copy_atomic(const fs::path& path, const std::string& text, std::string* error) {
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
  if (ec) {
    *error = "cannot create " + path.parent_path().string() + ": " + ec.message();
    return false;
  }
  const fs::file_status status = fs::symlink_status(path, ec);
  if (ec != std::errc::no_such_file_or_directory && ec) {
    *error = "cannot inspect " + path.string() + ": " + ec.message();
    return false;
  }
  if (!ec && fs::exists(status) && (fs::is_symlink(status) || !fs::is_regular_file(status))) {
    *error = "refusing non-regular policy state path " + path.string();
    return false;
  }
  static std::atomic<std::uint64_t> sequence{0};
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path temporary =
      path.parent_path() / (path.filename().string() + ".tmp-" + std::to_string(stamp) + "-" +
                            std::to_string(sequence.fetch_add(1)));
  {
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    if (!out) {
      *error = "cannot write " + temporary.string();
      return false;
    }
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.close();
    if (!out) {
      fs::remove(temporary, ec);
      *error = "cannot finish writing " + temporary.string();
      return false;
    }
  }
  std::string sync_error;
  if (!sync_file_path(temporary, &sync_error)) {
    fs::remove(temporary, ec);
    *error = sync_error;
    return false;
  }
#if defined(_WIN32)
  if (!MoveFileExW(temporary.wstring().c_str(), path.wstring().c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    const DWORD code = GetLastError();
    std::error_code ignored;
    fs::remove(temporary, ignored);
    *error = "cannot replace " + path.string() + ": Win32 error " + std::to_string(code);
    return false;
  }
#else
  fs::rename(temporary, path, ec);
  if (ec) {
    std::error_code ignored;
    fs::remove(temporary, ignored);
    *error = "cannot replace " + path.string() + ": " + ec.message();
    return false;
  }
#endif
  if (!mc::modapi::sync_directory(path.parent_path(), &sync_error)) {
    *error = "cannot sync directory after replacing " + path.string() + ": " + sync_error;
    return false;
  }
  return true;
}

bool get_floor(const pj::J& object, PolicyPackageFloor* out, std::string* error) {
  if (!object.is_object() || object.object_items().size() != 4) {
    *error = "policy floor must have exactly four fields";
    return false;
  }
  const auto string_field = [&](const char* name, std::string* value) {
    const pj::J* field = object.find(name);
    if (field == nullptr || !field->is_string())
      return false;
    *value = field->as_string();
    return true;
  };
  if (!string_field("id", &out->id) || !string_field("version", &out->version) ||
      !string_field("signer", &out->signer_sha256) ||
      !string_field("sha256", &out->archive_sha256)) {
    *error = "policy floor has a missing or non-string field";
    return false;
  }
  return true;
}

} // namespace

bool sync_directory(const std::filesystem::path& directory, std::string* error) {
#if defined(_WIN32)
  HANDLE handle = CreateFileW(directory.wstring().c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    const DWORD code = GetLastError();
    // MoveFileExW(MOVEFILE_WRITE_THROUGH) already flushes the rename record;
    // Windows has no portable directory fsync, and some filesystems reject
    // opening or flushing a directory handle. Keep those documented codes as
    // platform limitations instead of hiding unrelated I/O failures.
    if (code == ERROR_ACCESS_DENIED || code == ERROR_INVALID_FUNCTION ||
        code == ERROR_NOT_SUPPORTED || code == ERROR_INVALID_HANDLE)
      return true;
    if (error != nullptr)
      *error = "cannot open directory " + directory.string() + " for sync: Win32 error " +
               std::to_string(code);
    return false;
  }
  const BOOL flushed = FlushFileBuffers(handle);
  const DWORD code = flushed ? 0 : GetLastError();
  CloseHandle(handle);
  if (!flushed && code != ERROR_ACCESS_DENIED && code != ERROR_INVALID_FUNCTION &&
      code != ERROR_NOT_SUPPORTED && code != ERROR_INVALID_HANDLE) {
    if (error != nullptr)
      *error =
          "cannot sync directory " + directory.string() + ": Win32 error " + std::to_string(code);
    return false;
  }
  return true;
#else
  int flags = O_RDONLY | O_CLOEXEC;
#ifdef O_DIRECTORY
  flags |= O_DIRECTORY;
#endif
  const int fd = ::open(directory.c_str(), flags);
  if (fd < 0) {
    if (error != nullptr)
      *error = "cannot open directory " + directory.string() + " for sync: " + std::strerror(errno);
    return false;
  }
  const bool synced = ::fsync(fd) == 0;
  const int code = synced ? 0 : errno;
  ::close(fd);
  if (!synced) {
    if (error != nullptr)
      *error = "cannot sync directory " + directory.string() + ": " + std::strerror(code);
    return false;
  }
  return true;
#endif
}

bool parse_semantic_version(std::string_view text, SemanticVersion* out, std::string* error) {
  auto fail = [&](const std::string& why) {
    if (error != nullptr)
      *error = why;
    return false;
  };
  if (out == nullptr)
    return fail("missing version destination");
  *out = SemanticVersion{};
  if (text.empty())
    return fail("version is empty");
  std::string_view core = text;
  const std::size_t plus = core.find('+');
  if (plus != std::string_view::npos) {
    const std::string_view build = core.substr(plus + 1);
    core = core.substr(0, plus);
    if (build.empty())
      return fail("build metadata is empty");
    bool segment_start = true;
    for (const unsigned char c : build) {
      if (c == '.') {
        if (segment_start)
          return fail("build metadata has an empty identifier");
        segment_start = true;
      } else if (std::isalnum(c) != 0 || c == '-') {
        segment_start = false;
      } else {
        return fail("build metadata has an invalid character");
      }
    }
    if (segment_start)
      return fail("build metadata has an empty identifier");
    out->build = std::string(build);
  }
  const std::size_t dash = core.find('-');
  std::string_view prerelease;
  if (dash != std::string_view::npos) {
    prerelease = core.substr(dash + 1);
    core = core.substr(0, dash);
    if (prerelease.empty())
      return fail("prerelease is empty");
    std::size_t start = 0;
    while (start <= prerelease.size()) {
      const std::size_t dot = prerelease.find('.', start);
      const std::string_view part = prerelease.substr(
          start, dot == std::string_view::npos ? std::string_view::npos : dot - start);
      if (part.empty())
        return fail("prerelease has an empty identifier");
      const bool numeric = all_digits(part);
      if (numeric && part.size() > 1 && part.front() == '0')
        return fail("numeric prerelease identifier has a leading zero");
      for (const unsigned char c : part) {
        if (!(std::isalnum(c) != 0 || c == '-'))
          return fail("prerelease has an invalid character");
      }
      out->prerelease.emplace_back(part);
      if (dot == std::string_view::npos)
        break;
      start = dot + 1;
    }
  }
  std::uint64_t* parts[] = {&out->major, &out->minor, &out->patch};
  std::size_t start = 0;
  for (std::size_t index = 0; index < 3; ++index) {
    const std::size_t dot = core.find('.', start);
    if (index < 2 && dot == std::string_view::npos)
      return fail("version needs MAJOR.MINOR.PATCH");
    if (index == 2 && dot != std::string_view::npos)
      return fail("version has too many components");
    const std::string_view part =
        core.substr(start, index == 2 ? std::string_view::npos : dot - start);
    if (!all_digits(part))
      return fail("version component is not numeric");
    if (part.size() > 1 && part.front() == '0')
      return fail("numeric version component has a leading zero");
    if (part.size() > 20 || !parse_uint64(part, parts[index]))
      return fail("version component is out of range");
    if (index < 2)
      start = dot + 1;
  }
  return true;
}

int compare_semantic_versions(const SemanticVersion& left, const SemanticVersion& right) {
  if (left.major != right.major)
    return left.major < right.major ? -1 : 1;
  if (left.minor != right.minor)
    return left.minor < right.minor ? -1 : 1;
  if (left.patch != right.patch)
    return left.patch < right.patch ? -1 : 1;
  if (left.prerelease.empty() && right.prerelease.empty())
    return 0;
  if (left.prerelease.empty())
    return 1;
  if (right.prerelease.empty())
    return -1;
  const std::size_t count = std::min(left.prerelease.size(), right.prerelease.size());
  for (std::size_t i = 0; i < count; ++i) {
    const std::string& a = left.prerelease[i];
    const std::string& b = right.prerelease[i];
    if (a == b)
      continue;
    const bool a_numeric = all_digits(a);
    const bool b_numeric = all_digits(b);
    if (a_numeric && b_numeric) {
      if (a.size() != b.size())
        return a.size() < b.size() ? -1 : 1;
      return a < b ? -1 : 1;
    }
    if (a_numeric != b_numeric)
      return a_numeric ? -1 : 1;
    return a < b ? -1 : 1;
  }
  if (left.prerelease.size() == right.prerelease.size())
    return 0;
  return left.prerelease.size() < right.prerelease.size() ? -1 : 1;
}

bool policy_has_baseline(const TrustPolicyState& state) {
  return !state.floors.empty() || !state.members.empty();
}

TrustPolicyState policy_state_from_reports(const std::vector<VerifyReport>& reports) {
  TrustPolicyState state;
  for (const VerifyReport& report : reports) {
    PolicyPackageFloor floor;
    floor.id = report.id;
    floor.version = report.version;
    floor.signer_sha256 = report.signer_sha256;
    floor.archive_sha256 = report.archive_sha256;
    state.floors.push_back(std::move(floor));
    state.members.push_back(report.id);
  }
  std::sort(state.floors.begin(), state.floors.end(),
            [](const PolicyPackageFloor& a, const PolicyPackageFloor& b) { return a.id < b.id; });
  std::sort(state.members.begin(), state.members.end());
  return state;
}

bool read_trust_policy(const fs::path& path, TrustPolicyState* state, bool* exists,
                       std::string* error) {
  if (state == nullptr || exists == nullptr) {
    if (error != nullptr)
      *error = "missing policy state destination";
    return false;
  }
  *state = TrustPolicyState{};
  *exists = false;
  std::error_code ec;
  const fs::file_status status = fs::symlink_status(path, ec);
  if (ec == std::errc::no_such_file_or_directory)
    return true;
  if (ec) {
    if (error != nullptr)
      *error = "cannot inspect " + path.string() + ": " + ec.message();
    return false;
  }
  if (fs::is_symlink(status) || !fs::is_regular_file(status)) {
    if (error != nullptr)
      *error = "policy state is not a regular file: " + path.string();
    return false;
  }
  if (fs::file_size(path, ec) > 1024 * 1024 || ec) {
    if (error != nullptr)
      *error = "policy state is too large or unreadable";
    return false;
  }
  std::string bytes;
  if (!read_file(path, &bytes, error))
    return false;
  try {
    const pj::J doc = pj::J::parse(bytes);
    if (!doc.is_object() || doc.object_items().size() != 3 || doc.find("schema") == nullptr ||
        !doc.find("schema")->is_number() || doc.find("schema")->as_number() != 1.0) {
      if (error != nullptr)
        *error = "invalid policy state schema";
      return false;
    }
    const pj::J* floors = doc.find("floors");
    const pj::J* members = doc.find("members");
    if (floors == nullptr || !floors->is_array() || members == nullptr || !members->is_array()) {
      if (error != nullptr)
        *error = "invalid policy state fields";
      return false;
    }
    TrustPolicyState loaded;
    for (const pj::J& entry : floors->array_items()) {
      PolicyPackageFloor floor;
      std::string why;
      if (!get_floor(entry, &floor, &why)) {
        if (error != nullptr)
          *error = why;
        return false;
      }
      loaded.floors.push_back(std::move(floor));
    }
    for (const pj::J& member : members->array_items()) {
      if (!member.is_string() || !safe_id(member.as_string())) {
        if (error != nullptr)
          *error = "invalid policy state member";
        return false;
      }
      loaded.members.push_back(member.as_string());
    }
    std::string why;
    if (!validate_state(loaded, &why)) {
      if (error != nullptr)
        *error = why;
      return false;
    }
    *state = std::move(loaded);
    *exists = true;
    return true;
  } catch (const std::exception& e) {
    if (error != nullptr)
      *error = std::string("invalid policy state JSON: ") + e.what();
    return false;
  }
}

bool write_trust_policy(const fs::path& path, const TrustPolicyState& state, std::string* error) {
  std::string why;
  if (!validate_state(state, &why)) {
    if (error != nullptr)
      *error = why;
    return false;
  }
  std::string out = "{\"schema\":1,\"floors\":[";
  for (std::size_t i = 0; i < state.floors.size(); ++i) {
    if (i != 0)
      out += ',';
    const PolicyPackageFloor& floor = state.floors[i];
    out += "{\"id\":" + json_quote(floor.id) + ",\"version\":" + json_quote(floor.version) +
           ",\"signer\":" + json_quote(floor.signer_sha256) +
           ",\"sha256\":" + json_quote(floor.archive_sha256) + "}";
  }
  out += "],\"members\":[";
  for (std::size_t i = 0; i < state.members.size(); ++i) {
    if (i != 0)
      out += ',';
    out += json_quote(state.members[i]);
  }
  out += "]}\n";
  return copy_atomic(path, out, error);
}

bool write_atomic_file(const fs::path& path, const std::string& text, std::string* error) {
  return copy_atomic(path, text, error);
}

PolicyTransition evaluate_policy_transition(const TrustPolicyState& current,
                                            const std::vector<VerifyReport>& verified,
                                            bool approve_identity,
                                            const std::string& offered_revision,
                                            const std::string& active_revision) {
  PolicyTransition result;
  const auto refuse = [&](const std::string& code, const std::string& reason) {
    result.allowed = false;
    result.approval_required = false;
    result.code = code;
    result.reason = reason;
    return result;
  };
  if (verified.empty())
    return refuse("invalid_policy_input", "no verified package was supplied");

  // Locate each verified package by id. Duplicate ids are ambiguous.
  std::unordered_map<std::string, const VerifyReport*> reports;
  std::vector<std::string> offered_ids;
  std::unordered_map<std::string, SemanticVersion> offered_versions;
  for (const VerifyReport& report : verified) {
    if (!report.ready || report.signature != "signed" || report.signer_sha256.empty())
      return refuse("invalid_policy_input", "policy requires a verified signed package");
    if (!safe_id(report.id) || !reports.emplace(report.id, &report).second)
      return refuse("invalid_policy_input", "duplicate or invalid package id '" + report.id + "'");
    SemanticVersion parsed;
    std::string why;
    if (!parse_semantic_version(report.version, &parsed, &why))
      return refuse("invalid_version", "invalid package version '" + report.version + "': " + why);
    offered_ids.push_back(report.id);
    offered_versions.emplace(report.id, std::move(parsed));
  }
  std::sort(offered_ids.begin(), offered_ids.end());

  // Re-launching the already active, previously approved revision is allowed
  // even after an explicit rollback left the floor above it. The floor is
  // preserved; it is not lowered.
  if (!active_revision.empty() && offered_revision == active_revision &&
      policy_has_baseline(current)) {
    result.allowed = true;
    result.next = current;
    return result;
  }

  if (!policy_has_baseline(current)) {
    result.allowed = true;
    result.next = policy_state_from_reports(verified);
    return result;
  }

  if (current.floors.empty() || current.members.empty())
    return refuse("policy_corrupt", "saved trust policy is empty or corrupt");
  std::unordered_map<std::string, PolicyPackageFloor> floors;
  for (const PolicyPackageFloor& floor : current.floors)
    floors.emplace(floor.id, floor);

  std::string refusal_code;
  std::string refusal_reason;
  std::vector<std::string> approval_reasons;
  TrustPolicyState next = current;
  std::unordered_set<std::string> next_floor_ids;
  for (const PolicyPackageFloor& floor : next.floors)
    next_floor_ids.insert(floor.id);

  for (const VerifyReport& report : verified) {
    const auto floor_it = floors.find(report.id);
    if (floor_it == floors.end()) {
      approval_reasons.push_back("unexpected package id '" + report.id + "'");
      PolicyPackageFloor added;
      added.id = report.id;
      added.version = report.version;
      added.signer_sha256 = report.signer_sha256;
      added.archive_sha256 = report.archive_sha256;
      if (next_floor_ids.insert(report.id).second)
        next.floors.push_back(std::move(added));
      continue;
    }
    const PolicyPackageFloor& floor = floor_it->second;
    SemanticVersion floor_version;
    std::string why;
    if (!parse_semantic_version(floor.version, &floor_version, &why)) {
      refusal_code = "policy_corrupt";
      refusal_reason = "saved version for package '" + report.id + "' is invalid: " + why;
      break;
    }
    const int comparison = compare_semantic_versions(offered_versions.at(report.id), floor_version);
    if (comparison < 0) {
      refusal_code = "downgrade_blocked";
      refusal_reason = "package '" + report.id + "' version " + report.version +
                       " is lower than the accepted version " + floor.version;
      break;
    }
    if (comparison == 0) {
      if (report.signer_sha256 != floor.signer_sha256) {
        approval_reasons.push_back("package '" + report.id + "' signer changed at version " +
                                   report.version);
      } else if (report.archive_sha256 != floor.archive_sha256) {
        approval_reasons.push_back("package '" + report.id + "' content changed at version " +
                                   report.version);
      }
    } else if (report.signer_sha256 != floor.signer_sha256) {
      approval_reasons.push_back("package '" + report.id + "' signer changed for version " +
                                 report.version);
    }
    if (comparison > 0 || report.signer_sha256 != floor.signer_sha256 ||
        report.archive_sha256 != floor.archive_sha256) {
      for (PolicyPackageFloor& entry : next.floors) {
        if (entry.id != report.id)
          continue;
        entry.version = report.version;
        entry.signer_sha256 = report.signer_sha256;
        entry.archive_sha256 = report.archive_sha256;
        break;
      }
    }
  }

  std::vector<std::string> current_members = current.members;
  std::sort(current_members.begin(), current_members.end());
  if (current_members != offered_ids)
    approval_reasons.push_back("package set membership changed");
  if (refusal_code.empty() && !approval_reasons.empty() && !approve_identity) {
    result.allowed = false;
    result.approval_required = true;
    result.code = "identity_change_required";
    result.reason.clear();
    for (const std::string& reason : approval_reasons) {
      if (!result.reason.empty())
        result.reason += "; ";
      result.reason += reason;
    }
    result.reason += ". Explicit approval is required.";
    return result;
  }
  if (!refusal_code.empty())
    return refuse(refusal_code, refusal_reason);
  result.allowed = true;
  result.next = std::move(next);
  result.next.members = offered_ids;
  std::sort(result.next.floors.begin(), result.next.floors.end(),
            [](const PolicyPackageFloor& a, const PolicyPackageFloor& b) { return a.id < b.id; });
  return result;
}

} // namespace mc::modapi
