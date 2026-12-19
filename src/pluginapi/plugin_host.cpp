// SPDX-License-Identifier: GPL-3.0-or-later
//
// The native plugin host (docs/PLUGIN_API.md, docs/PLAN.md §9.2).
//
// Layout: one `LoadedPlugin` per `+mc-plugin.toml`, a registry of listeners,
// commands and scheduled tasks with the owning plugin recorded on each (so
// unload can drop them wholesale), and one mutex over the registries. A
// callback is always invoked with the registries unlocked — a plugin may call
// `schedule`, `reply` or `log` from inside a handler — and with the owning
// plugin on a thread-local so the log and the error paths can name it.
#include "pluginapi/plugin_host.h"
#include "pluginapi/native_worker.h"
#include "pluginapi/config_document.h"

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <sstream>
#include <system_error>
#include <thread>
#include <iterator>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "core/log.h"
#include "json.hpp"
#include "modapi/mod_manifest.h"
#include "modapi/mod_package.h"

#ifndef PLUSMC_VERSION_STRING
#define PLUSMC_VERSION_STRING "0.1.0"
#endif

// The opaque handle a plugin is given, defined on this side of the ABI. It is
// a thin wrapper over "send this text to whoever the interaction came from";
// the host decides what that means (a player's feedback line, usually).
struct pmc_reply {
  std::function<void(const std::string&)> send;
};

namespace mc::plugins {
namespace {

constexpr const char* kManifestName = "+mc-plugin.toml";

// The dynamic loader's handle and symbol slots. Unix spells them `void*`
// (dlopen/dlsym); Windows spells them HMODULE/FARPROC
// (LoadLibrary/GetProcAddress). The functions that operate on them live below
// `library_suffix`, next to the spelling that differs.
#if defined(_WIN32)
using LibraryHandle = HMODULE;
using LibrarySymbol = FARPROC;
#else
using LibraryHandle = void*;
using LibrarySymbol = void*;
#endif

using ConfigValue = config::Value;
using ConfigValues = std::map<std::string, ConfigValue>;

struct Manifest {
  std::string name;
  std::string version;
  std::string library;
  std::string entry = "pmc_plugin_entry";
  std::string author;
  std::string description;
  uint32_t api = PMC_PLUGIN_MANIFEST_API;
  // Dependencies are written as `name` (legacy) or `name >=1.0 <2.0`.
  struct Dependency {
    std::string name;
    std::string range;
  };
  std::vector<Dependency> depends;
  struct Variant {
    std::string base, label;
  };
  std::map<std::string, Variant> variants;
};

struct SealedPluginInfo {
  bool sealed = false;
  std::string package_id;
  std::string package_version;
  std::string archive_sha256;
  std::string engine_range;
  std::string signature;
  std::string signed_library;
  std::string module_sha256;
  uint64_t module_size = 0;
  std::vector<Manifest::Dependency> package_depends;
};

struct LoadedPlugin {
  std::string name;
  std::string version;
  // Authoritative package identity for sealed (extracted .pmcmod) plugins.
  // Development plugins leave these empty and use runtime name/descriptor
  // version for dependency checks. Never fall back between the two.
  bool sealed = false;
  std::string package_id;
  std::string package_version;
  // The plugin's ABI descriptor version is the compatibility contract used by
  // dependency ranges. Keep the manifest version separately for operator
  // reporting and legacy metadata.
  std::string descriptor_version;
  std::string dir;
  std::string library;
  LibraryHandle handle = nullptr;
  std::unique_ptr<worker::Worker> process;
  pmc_plugin descriptor_storage{};
  const pmc_plugin* descriptor = nullptr;
  void* data = nullptr;
  // `<plugin directory>/data`, absolute and created before on_load runs.
  std::string data_dir;
  // The selected config.toml or config.json document, read before on_load and
  // rewritten by the config writers. Every handler thread may read or write
  // it, so the root map is behind
  // `config_mutex`; `retired_config_strings` keeps replaced strings alive until
  // unload so a pointer already handed to the plugin never dangles.
  ConfigValues config;
  std::filesystem::path config_path;
  bool config_is_json = false;
  std::mutex config_mutex;
  std::vector<std::shared_ptr<const std::string>> retired_config_strings;
  // The manifest's dependency names, kept for the runtime-unload rule: a
  // plugin that another loaded plugin depends on cannot be closed.
  std::vector<std::string> depends;
  // Keep the validated manifest in memory for dependency and lifecycle metadata.
  Manifest manifest;
  std::atomic<bool> enabled{false};
  std::atomic<bool> disabled{false};
  // Runtime lifecycle (slice 21). `active` counts callbacks currently on a
  // stack, and `retiring` refuses new ones; unload sets it, then waits on
  // `idle_cv` for `active` to reach zero before disabling or closing anything.
  // `state_mutex` is only ever held for the counter, never while a callback
  // runs, so a handler that takes its time delays a reload rather than
  // deadlocking it.
  std::mutex state_mutex;
  std::condition_variable idle_cv;
  int active = 0;
  bool retiring = false;
  // Replacement registrations cannot dispatch until enable succeeds.
  std::atomic<bool> dispatch_ready{true};
  std::atomic<bool> worker_failed{false};
  LoadedPlugin* replaces = nullptr;
  std::filesystem::path temporary_library;
  // Retired owners remain as tombstones for callback snapshots that have not
  // reached CallGuard yet. Once callbacks and lifecycle cleanup have finished
  // and the module is closed, their borrowed config strings have expired.
  // Keep the tombstone small instead of retaining every prior config value
  // until the entire host shuts down.
  void release_retired_config() {
    process.reset();
    std::lock_guard<std::mutex> lock(config_mutex);
    ConfigValues{}.swap(config);
    std::vector<std::shared_ptr<const std::string>>{}.swap(retired_config_strings);
  }
  void remove_temporary_library() {
    if (!temporary_library.empty()) {
      std::error_code ec;
      std::filesystem::remove(temporary_library, ec);
      if (!ec)
        temporary_library.clear();
    }
  }
  ~LoadedPlugin() {
    // A Windows worker process keeps its module mapped until it is stopped.
    process.reset();
    remove_temporary_library();
  }
};

struct Listener {
  uint32_t type = 0;
  pmc_event_fn fn = nullptr;
  void* data = nullptr;
  LoadedPlugin* owner = nullptr;
};

struct Command {
  std::string name;
  std::string usage;
  int op_level = 0;
  std::string permission;
  pmc_command_fn fn = nullptr;
  void* data = nullptr;
  pmc_command_suggestions_fn suggestions_fn = nullptr;
  void* suggestions_data = nullptr;
  LoadedPlugin* owner = nullptr;
  std::shared_ptr<const NativeCommandTree> tree;
};

struct Permission {
  std::string node;
  int default_value = PMC_PERMISSION_DEFAULT_DENY;
  LoadedPlugin* owner = nullptr;
};

struct Task {
  uint64_t id = 0;
  uint64_t due = 0;
  uint32_t repeat = 0;
  pmc_task_fn fn = nullptr;
  void* data = nullptr;
  LoadedPlugin* owner = nullptr;
  bool cancelled = false;
};

struct AsyncTask {
  uint64_t id = 0;
  pmc_task_fn fn = nullptr;
  void* data = nullptr;
  LoadedPlugin* owner = nullptr;
  bool cancelled = false;
};

std::string trim(std::string s) {
  const auto not_space = [](unsigned char c) { return !std::isspace(c); };
  s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
  s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
  return s;
}

std::string unquote(std::string value) {
  if (value.size() >= 2 && ((value.front() == '"' && value.back() == '"') ||
                            (value.front() == '\'' && value.back() == '\'')))
    return value.substr(1, value.size() - 2);
  return value;
}

// `["a", "b"]`: the one array shape the manifest subset accepts. Quoted
// names, optional whitespace, no escapes or trailing commas.
bool parse_string_array(const std::string& text, std::vector<std::string>* out,
                        std::string* error) {
  if (text.size() < 2 || text.front() != '[' || text.back() != ']') {
    *error = "expected an array of quoted names";
    return false;
  }
  const std::size_t end = text.size() - 1;
  std::size_t i = 1;
  while (i < end) {
    while (i < end && std::isspace(static_cast<unsigned char>(text[i])))
      ++i;
    if (i == end)
      break;
    if (text[i] != '"' && text[i] != '\'') {
      *error = "expected a quoted dependency name";
      return false;
    }
    const char quote = text[i++];
    const std::size_t close = text.find(quote, i);
    if (close == std::string::npos || close > end) {
      *error = "unterminated dependency name";
      return false;
    }
    std::string name = text.substr(i, close - i);
    if (name.empty()) {
      *error = "empty dependency name";
      return false;
    }
    out->push_back(std::move(name));
    i = close + 1;
    while (i < end && std::isspace(static_cast<unsigned char>(text[i])))
      ++i;
    if (i < end) {
      if (text[i] != ',') {
        *error = "expected ',' between dependency names";
        return false;
      }
      ++i;
    }
  }
  return true;
}

bool version_satisfies(const std::string& actual_text, const std::string& range,
                       std::string* error) {
  std::string why;
  if (!mc::modapi::manifest_version_in_range(range, actual_text, true, &why)) {
    if (error != nullptr)
      *error = "version " + actual_text + " is outside '" + range + "': " + why;
    return false;
  }
  return true;
}

bool validate_version_range(const std::string& range, std::string* error) {
  std::string why;
  if (!mc::modapi::manifest_valid_version_range(range, &why)) {
    if (error != nullptr)
      *error = "bad dependency range '" + range + "': " + why;
    return false;
  }
  return true;
}

bool parse_dependency_specs(const std::vector<std::string>& raw,
                            std::vector<Manifest::Dependency>* out,
                            std::string* error) {
  out->clear();
  for (const std::string& item : raw) {
    const std::string value = trim(item);
    const std::size_t split = value.find_first_of(" \t");
    Manifest::Dependency dependency;
    if (split == std::string::npos) {
      dependency.name = value;
    } else {
      dependency.name = value.substr(0, split);
      dependency.range = trim(value.substr(split + 1));
      if (dependency.range.empty()) {
        *error = "dependency '" + value + "' has an empty version range";
        return false;
      }
      std::string why;
      if (!validate_version_range(dependency.range, &why)) {
        *error = why;
        return false;
      }
    }
    if (dependency.name.empty()) {
      *error = "dependency name is empty";
      return false;
    }
    out->push_back(std::move(dependency));
  }
  return true;
}

// The manifest is deliberately a tiny TOML subset: `key = "value"`, a
// `["a", "b"]` array for `depends`, `#` comments and no tables. A plugin that
// needs more reads its own config; the manifest is what the *host* has to
// understand.
std::string plugin_host_target() {
#if defined(__APPLE__)
#if defined(__aarch64__) || defined(__arm64__)
  return "macos-aarch64";
#elif defined(__x86_64__) || defined(_M_X64)
  return "macos-x86_64";
#endif
#elif defined(__linux__)
#if defined(__aarch64__) || defined(__arm64__)
  return "linux-aarch64";
#elif defined(__x86_64__) || defined(_M_X64)
  return "linux-x86_64";
#endif
#elif defined(_WIN32)
#if defined(_M_ARM64) || defined(__aarch64__)
  return "windows-aarch64";
#elif defined(_M_X64) || defined(__x86_64__)
  return "windows-x86_64";
#endif
#endif
  return "unsupported";
}

std::string plugin_sha256_hex(const std::vector<uint8_t>& bytes) {
  EVP_MD_CTX* ctx = EVP_MD_CTX_new();
  if (ctx == nullptr)
    return {};
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int length = 0;
  const void* input = bytes.empty() ? static_cast<const void*>("")
                                    : static_cast<const void*>(bytes.data());
  const bool ok = EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) == 1 &&
                  EVP_DigestUpdate(ctx, input, bytes.size()) == 1 &&
                  EVP_DigestFinal_ex(ctx, digest, &length) == 1;
  EVP_MD_CTX_free(ctx);
  if (!ok || length != 32)
    return {};
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(64);
  for (unsigned int i = 0; i < length; ++i) {
    out.push_back(kHex[digest[i] >> 4]);
    out.push_back(kHex[digest[i] & 0x0f]);
  }
  return out;
}

#if defined(_WIN32)
std::string windows_error_text(DWORD error);
#endif

// Read one regular file without following a symlink at the final component.
// The bytes come from a single open handle; a path replacement after open
// cannot change what was read. Used to bind module loading to verified bytes.
bool read_module_no_follow(const std::filesystem::path& path, std::size_t limit,
                           std::vector<uint8_t>* out, std::string* error) {
  out->clear();
#if defined(_WIN32)
  const std::filesystem::path absolute = std::filesystem::absolute(path);
  const std::wstring wide = absolute.wstring();
  HANDLE handle = CreateFileW(wide.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN,
                              nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    *error = "cannot open module " + path.string() + ": " + windows_error_text(GetLastError());
    return false;
  }
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(handle, &info)) {
    *error = "cannot inspect module " + path.string() + ": " +
             windows_error_text(GetLastError());
    CloseHandle(handle);
    return false;
  }
  if ((info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0 ||
      GetFileType(handle) != FILE_TYPE_DISK) {
    *error = "plugin module is a symlink, directory or special file: " + path.string();
    CloseHandle(handle);
    return false;
  }
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(handle, &size) || size.QuadPart < 0 ||
      static_cast<uint64_t>(size.QuadPart) > limit) {
    *error = "plugin module is too large or unreadable: " + path.string();
    CloseHandle(handle);
    return false;
  }
  out->reserve(static_cast<std::size_t>(size.QuadPart));
  std::array<uint8_t, 65536> buffer{};
  for (;;) {
    DWORD got = 0;
    if (!ReadFile(handle, buffer.data(), static_cast<DWORD>(buffer.size()), &got, nullptr)) {
      *error = "cannot read module " + path.string() + ": " +
               windows_error_text(GetLastError());
      CloseHandle(handle);
      out->clear();
      return false;
    }
    if (got == 0)
      break;
    out->insert(out->end(), buffer.begin(), buffer.begin() + got);
    if (out->size() > limit) {
      *error = "plugin module is too large: " + path.string();
      CloseHandle(handle);
      out->clear();
      return false;
    }
  }
  CloseHandle(handle);
  return true;
#else
  int flags = O_RDONLY | O_CLOEXEC;
#if defined(O_NOFOLLOW)
  flags |= O_NOFOLLOW;
#endif
  const int fd = ::open(path.c_str(), flags);
  if (fd < 0) {
    *error = "cannot open module " + path.string() + ": " + std::strerror(errno);
    return false;
  }
  struct stat before {};
  if (::fstat(fd, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size < 0 ||
      static_cast<uint64_t>(before.st_size) > limit) {
    *error = "plugin module is a symlink, directory, special file or too large: " +
             path.string();
    ::close(fd);
    return false;
  }
  out->reserve(static_cast<std::size_t>(before.st_size));
  std::array<uint8_t, 65536> buffer{};
  for (;;) {
    const ssize_t got = ::read(fd, buffer.data(), buffer.size());
    if (got < 0) {
      if (errno == EINTR)
        continue;
      *error = "cannot read module " + path.string() + ": " + std::strerror(errno);
      ::close(fd);
      out->clear();
      return false;
    }
    if (got == 0)
      break;
    out->insert(out->end(), buffer.begin(), buffer.begin() + got);
    if (out->size() > limit) {
      *error = "plugin module is too large: " + path.string();
      ::close(fd);
      out->clear();
      return false;
    }
  }
  struct stat after {};
  if (::fstat(fd, &after) != 0 || after.st_dev != before.st_dev || after.st_ino != before.st_ino ||
      after.st_size != before.st_size) {
    *error = "plugin module changed while being read: " + path.string();
    ::close(fd);
    out->clear();
    return false;
  }
  ::close(fd);
  return true;
#endif
}

bool parse_manifest_text(const std::string& text, const std::string& source, Manifest* out,
                         std::string* error);

// Validate the signed package identity of an extracted .pmcmod directory.
// A directory with any sealed-package metadata (mod.json, .plusmc-verified or
// .plusmc-archive) is sealed: all of them must be present, regular, matching,
// signed, and compatible with this engine. Any failure refuses the plugin
// instead of silently treating it as a dev plugin. The signed runtime manifest
// is parsed from the verified archive snapshot, not from disk, so mutable
// files cannot change which plugin is loaded after verification.
bool read_sealed_info(const std::filesystem::path& dir, Manifest* manifest,
                      SealedPluginInfo* out, std::string* error,
                      const std::vector<std::filesystem::path>& trusted_keys) {
  *out = SealedPluginInfo{};
  std::error_code ec;
  const auto exists_any = [&](const char* name, bool* exists, bool* bad) {
    ec.clear();
    const auto status = std::filesystem::symlink_status(dir / name, ec);
    *bad = false;
    if (ec == std::errc::no_such_file_or_directory) {
      ec.clear();
      *exists = false;
      return true;
    }
    if (ec) {
      *error = "cannot inspect sealed package entry " + std::string(name) + ": " + ec.message();
      return false;
    }
    *exists = status.type() != std::filesystem::file_type::not_found;
    if (*exists && (!std::filesystem::is_regular_file(status) ||
                    std::filesystem::is_symlink(status)))
      *bad = true;
    return true;
  };
  bool has_manifest = false, has_marker = false, has_archive = false;
  bool bad_manifest = false, bad_marker = false, bad_archive = false;
  if (!exists_any("mod.json", &has_manifest, &bad_manifest) ||
      !exists_any(".plusmc-verified", &has_marker, &bad_marker) ||
      !exists_any(".plusmc-archive", &has_archive, &bad_archive)) {
    return false;
  }
  if (!has_manifest && !has_marker && !has_archive) {
    out->sealed = false;
    return true;
  }
  if (!has_manifest) {
    *error = "sealed package metadata present without mod.json in " + dir.string();
    return false;
  }
  if (!has_marker) {
    *error = "sealed package mod.json present without .plusmc-verified marker in " + dir.string();
    return false;
  }
  if (!has_archive) {
    *error = "sealed package is missing its retained .plusmc-archive in " + dir.string();
    return false;
  }
  if (bad_manifest || bad_marker || bad_archive) {
    *error = "sealed package metadata contains a symlink or non-regular file in " + dir.string();
    return false;
  }
  if (trusted_keys.empty()) {
    *error = "sealed package requires at least one trusted mod key";
    return false;
  }
  mc::modapi::VerifyOptions verify_options;
  verify_options.trusted_keys = trusted_keys;
  verify_options.allow_unsigned = false;
  verify_options.host_target = plugin_host_target();
  verify_options.engine_version = PLUSMC_VERSION_STRING;
  verify_options.abi_version = std::to_string(PMC_PLUGIN_ABI_VERSION);
  mc::modapi::VerifyReport verified;
  std::string verification_error;
  std::string runtime_manifest_text;
  if (!mc::modapi::verify_extracted_package(dir, verify_options, &verified,
                                            &verification_error, &runtime_manifest_text)) {
    *error = "sealed package verification failed: " + verification_error;
    return false;
  }
  if (verified.signature != "signed" || verified.module.path.empty() ||
      verified.module.sha256.empty()) {
    *error = "sealed package verification did not produce a signed module identity";
    return false;
  }
  Manifest signed_manifest;
  std::string manifest_error;
  if (!parse_manifest_text(runtime_manifest_text, (dir / kManifestName).string(), &signed_manifest,
                           &manifest_error)) {
    *error = "sealed package runtime manifest is invalid: " + manifest_error;
    return false;
  }
  if (signed_manifest.api != PMC_PLUGIN_ABI_VERSION) {
    *error = "sealed package runtime manifest wants ABI " +
             std::to_string(signed_manifest.api) + " but this engine is ABI " +
             std::to_string(PMC_PLUGIN_ABI_VERSION);
    return false;
  }
  if (signed_manifest.library != verified.runtime_library) {
    *error = "sealed package runtime manifest library does not match the verified archive";
    return false;
  }
  out->sealed = true;
  out->package_id = verified.id;
  out->package_version = verified.version;
  out->archive_sha256 = verified.archive_sha256;
  out->engine_range = verified.engine_range;
  out->signature = verified.signature;
  out->signed_library = verified.module.path;
  out->module_sha256 = verified.module.sha256;
  out->module_size = verified.module.size;
  std::vector<Manifest::Dependency> package_depends;
  package_depends.reserve(verified.dependencies.size());
  for (const auto& dependency : verified.dependencies)
    package_depends.push_back(Manifest::Dependency{dependency.id, dependency.range});
  out->package_depends = package_depends;
  // Load the module through the signed host-target path, not the runtime
  // library alias (which may be a bare stem).
  signed_manifest.library = verified.module.path;
  signed_manifest.depends = std::move(package_depends);
  *manifest = std::move(signed_manifest);
  return true;
}

bool plugin_depends_on_identity(const LoadedPlugin& plugin, bool target_sealed,
                                const std::string& target_runtime_name,
                                const std::string& target_package_id) {
  if (plugin.sealed) {
    if (!target_sealed)
      return false;
    return std::find(plugin.depends.begin(), plugin.depends.end(), target_package_id) !=
           plugin.depends.end();
  }
  if (target_sealed)
    return false;
  return std::find(plugin.depends.begin(), plugin.depends.end(), target_runtime_name) !=
         plugin.depends.end();
}

bool parse_manifest_text(const std::string& text, const std::string& source, Manifest* out,
                         std::string* error) {
  *out = Manifest{};
  std::istringstream in(text);
  std::string line;
  int number = 0;
  while (std::getline(in, line)) {
    ++number;
    if (const auto hash = line.find('#'); hash != std::string::npos)
      line = line.substr(0, hash);
    line = trim(line);
    if (line.empty())
      continue;
    const auto eq = line.find('=');
    if (eq == std::string::npos) {
      *error = source + ":" + std::to_string(number) + ": expected key = value";
      return false;
    }
    const std::string key = trim(line.substr(0, eq));
    const std::string value = unquote(trim(line.substr(eq + 1)));
    if (key == "name")
      out->name = value;
    else if (key == "version")
      out->version = value;
    else if (key == "library")
      out->library = value;
    else if (key == "entry")
      out->entry = value;
    else if (key == "author")
      out->author = value;
    else if (key == "description")
      out->description = value;
    else if (key.starts_with("item.")) {
      const auto id = key.substr(5);
      std::vector<std::string> fields;
      std::string why;
      if (id.empty() || id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") !=
                            std::string::npos ||
          !parse_string_array(trim(line.substr(eq + 1)), &fields, &why) || fields.size() != 2 ||
          !fields[0].starts_with("minecraft:") || fields[0].size() >= sizeof(pmc_item_stack::name) ||
          fields[1].size() > 64 || !std::all_of(fields[1].begin(), fields[1].end(),
              [](unsigned char c) { return c >= 32 && c < 127; }) ||
          out->variants.size() >= 128 ||
          !out->variants.emplace(id, Manifest::Variant{fields[0], fields[1]}).second) {
        *error = source + ":" + std::to_string(number) + ": invalid item variant " + id;
        return false;
      }
    } else if (key == "depends") {
      std::string why;
      std::vector<std::string> raw;
      if (!parse_string_array(trim(line.substr(eq + 1)), &raw, &why) ||
          !parse_dependency_specs(raw, &out->depends, &why)) {
        *error = source + ":" + std::to_string(number) + ": depends: " + why;
        return false;
      }
    } else if (key == "api") {
      char* end = nullptr;
      errno = 0;
      const unsigned long parsed = std::strtoul(value.c_str(), &end, 10);
      if (end == value.c_str() || *end != '\0' || errno == ERANGE ||
          parsed > std::numeric_limits<uint32_t>::max()) {
        *error = source + ":" + std::to_string(number) +
                 ": api must be a 32-bit unsigned integer";
        return false;
      }
      out->api = static_cast<uint32_t>(parsed);
    }
    // Unknown keys are ignored on purpose: a newer manifest can carry keys an
    // older host does not read yet.
  }
  for (const auto& entry : out->variants) {
    if (out->name == "minecraft" || out->name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-.") !=
            std::string::npos || out->name.size() + 1 + entry.first.size() >= sizeof(pmc_item_stack::name)) {
      *error = source + ": invalid item namespace or oversized item identifier";
      return false;
    }
  }
  if (out->name.empty() || out->version.empty() || out->library.empty()) {
    *error = source + ": name, version and library are required";
    return false;
  }
  return true;
}


bool read_manifest(const std::filesystem::path& path, Manifest* out, std::string* error) {
  std::error_code manifest_ec;
  const auto manifest_status = std::filesystem::symlink_status(path, manifest_ec);
  if (manifest_ec || !std::filesystem::is_regular_file(manifest_status) ||
      std::filesystem::is_symlink(manifest_status)) {
    *error = path.string() + " is missing, symlinked or not a regular file";
    return false;
  }
  std::ifstream in(path);
  if (!in) {
    *error = "cannot read " + path.string();
    return false;
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  if (in.bad()) {
    *error = "cannot read " + path.string();
    return false;
  }
  return parse_manifest_text(buffer.str(), path.string(), out, error);
}

// Choose one format before callbacks and read a bounded immutable snapshot.
bool read_config(const std::filesystem::path& directory, ConfigValues* out, std::string* error,
                 std::filesystem::path* selected = nullptr, bool* is_json = nullptr) {
  const auto toml_path = directory / "config.toml";
  const auto json_path = directory / "config.json";
  std::error_code ec;
  const auto exists = [&](const std::filesystem::path& path, bool* present) {
    const auto status = std::filesystem::symlink_status(path, ec);
    if (ec == std::errc::no_such_file_or_directory) {
      ec.clear();
      *present = false;
      return true;
    }
    if (ec) {
      *error = "cannot inspect " + path.string() + ": " + ec.message();
      return false;
    }
    *present = status.type() != std::filesystem::file_type::not_found;
    return true;
  };
  bool has_toml = false, has_json = false;
  if (!exists(toml_path, &has_toml) || !exists(json_path, &has_json))
    return false;
  if (has_toml && has_json) {
    *error = "config.toml and config.json are mutually exclusive";
    return false;
  }
  const auto path = has_json ? json_path : toml_path;
  if (selected)
    *selected = path;
  if (is_json)
    *is_json = has_json;
  if (!has_toml && !has_json) {
    out->clear();
    return true;
  }
  if (!std::filesystem::is_regular_file(path, ec)) {
    *error = path.string() + ": config path is not a readable regular file";
    return false;
  }
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    *error = "cannot read " + path.string();
    return false;
  }
  std::string text;
  std::array<char, 8192> buffer;
  while (in) {
    in.read(buffer.data(), buffer.size());
    text.append(buffer.data(), static_cast<std::size_t>(in.gcount()));
    if (text.size() > config::kMaxBytes) {
      *error = path.string() + ": configuration byte limit exceeded";
      return false;
    }
  }
  if (!in.eof()) {
    *error = "cannot read " + path.string();
    return false;
  }
  ConfigValue root;
  std::size_t error_line = 0;
  if (!(has_json ? config::parse_json(text, &root, error)
                 : config::parse_toml(text, &root, error, &error_line)) ||
      root.type != ConfigValue::Type::kObject) {
    if (root.type != ConfigValue::Type::kObject && error->empty())
      *error = "configuration root must be an object";
    *error = path.string() + (error_line ? ":" + std::to_string(error_line) : "") + ": " + *error;
    return false;
  }
  *out = std::move(root.object);
  return true;
}

// A legacy scalar key: non-empty, at most 64 bytes, and ASCII [A-Za-z0-9_.-].
bool config_key_ok(const char* key) {
  if (key == nullptr)
    return false;
  const std::size_t size = std::strlen(key);
  if (size == 0 || size > 64)
    return false;
  for (std::size_t i = 0; i < size; ++i) {
    const unsigned char c = static_cast<unsigned char>(key[i]);
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
      return false;
  }
  return true;
}

// Publish validated candidate bytes with an atomic file replacement.
bool write_config(const std::filesystem::path& path, const std::string& serialized,
                  std::string* error) {
  // Create an exclusive temporary directory beside the destination, then
  // write inside it. Opening a predictable `config.toml.tmp` with truncation
  // followed symlinks and could overwrite a path outside the plugin's data
  // directory. Directory creation is exclusive, so a pre-existing file or
  // symlink can never be followed; the sequence also skips stale directories
  // left behind by an interrupted process.
  static std::atomic<uint64_t> next_temporary_id{0};
  std::filesystem::path temporary_directory;
  bool temporary_directory_created = false;
  for (int attempt = 0; attempt < 128; ++attempt) {
    temporary_directory = path;
    temporary_directory +=
        ".tmp-dir-" + std::to_string(next_temporary_id.fetch_add(1, std::memory_order_relaxed));
    std::error_code create_ec;
    if (std::filesystem::create_directory(temporary_directory, create_ec)) {
      temporary_directory_created = true;
      break;
    }
    if (create_ec && create_ec != std::errc::file_exists) {
      *error =
          "cannot create temporary directory for " + path.string() + ": " + create_ec.message();
      return false;
    }
  }
  if (!temporary_directory_created) {
    *error = "cannot create a unique temporary directory for " + path.string();
    return false;
  }
  const std::filesystem::path temporary = temporary_directory / path.filename();
  bool written = false;
  {
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    if (!out) {
      *error = "cannot open " + temporary.string() + " for writing";
    } else {
      out.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));
      out.flush();
      if (out) {
        out.close();
        written = !out.fail();
      }
      if (!written)
        *error = "cannot write " + temporary.string();
    }
  }
  if (!written) {
    std::error_code ignored;
    std::filesystem::remove_all(temporary_directory, ignored);
    return false;
  }

  std::error_code ec;
#if defined(_WIN32)
  // The temp directory is beside the destination, so this stays on one volume.
  // Replacing in one OS operation avoids deleting the last good config before
  // discovering that a follow-up rename cannot install the new one.
  if (!MoveFileExW(temporary.c_str(), path.c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    ec = std::error_code(static_cast<int>(GetLastError()), std::system_category());
#else
  std::filesystem::rename(temporary, path, ec);
#endif
  if (ec) {
    std::error_code ignored;
    std::filesystem::remove_all(temporary_directory, ignored);
    *error = "cannot replace " + path.string() + ": " + ec.message();
    return false;
  }
  std::error_code ignored;
  std::filesystem::remove(temporary_directory, ignored);
  return true;
}

std::string library_suffix() {
#if defined(_WIN32)
  return ".dll";
#elif defined(__APPLE__)
  return ".dylib";
#else
  return ".so";
#endif
}

// ---- the dynamic loader -----------------------------------------------------
//
// Unix spells the loader dlopen/dlsym/dlclose and returns a `void*` symbol;
// Windows spells it LoadLibrary/GetProcAddress/FreeLibrary and returns a
// FARPROC. Both are hidden below so `load_one` has one shape everywhere.
//
// LoadLibraryExW is given an absolute path and LOAD_WITH_ALTERED_SEARCH_PATH:
// a plugin that ships a sibling DLL (its own dependency) resolves it next to
// itself instead of depending on the server's working directory, and an
// absolute path keeps the bare-name search order out of the decision.

#if defined(_WIN32)
std::string utf8_from_wide(const wchar_t* text, int length) {
  if (text == nullptr || length <= 0)
    return {};
  const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, length, nullptr, 0, nullptr, nullptr);
  if (bytes <= 0)
    return {};
  std::string out(static_cast<std::size_t>(bytes), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text, length, out.data(), bytes, nullptr, nullptr);
  return out;
}

// FormatMessage text for a Win32 error, without the trailing CRLF. The
// fallback names the number when the system has no message for it, which is
// what a plugin author needs to search for.
std::string windows_error_text(DWORD error) {
  wchar_t buffer[512];
  const DWORD length =
      FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, error, 0,
                     buffer, static_cast<DWORD>(sizeof(buffer) / sizeof(buffer[0])), nullptr);
  std::size_t used = length != 0 ? static_cast<std::size_t>(length) : 0;
  while (used > 0 &&
         (buffer[used - 1] == L'\r' || buffer[used - 1] == L'\n' || buffer[used - 1] == L' '))
    --used;
  std::string message = utf8_from_wide(buffer, static_cast<int>(used));
  if (message.empty())
    message = "Windows error " + std::to_string(static_cast<unsigned long>(error));
  return message;
}
#endif

LibraryHandle open_library(const std::filesystem::path& path, std::string* error) {
#if defined(_WIN32)
  std::error_code ec;
  std::filesystem::path absolute = std::filesystem::absolute(path, ec);
  if (ec)
    absolute = path;
  HMODULE module = LoadLibraryExW(absolute.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (module == nullptr) {
    *error = windows_error_text(GetLastError());
    return nullptr;
  }
  return module;
#else
  // dlsym's failure is a thread-local error that is only meaningful when it
  // was cleared first; dlopen clears it too, but saying so here keeps the two
  // lookups' contracts the same.
  dlerror();
  void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (handle == nullptr) {
    const char* message = dlerror();
    *error = message != nullptr ? message : "unknown error";
  }
  return handle;
#endif
}

LibrarySymbol library_symbol(LibraryHandle handle, const char* name, std::string* error) {
#if defined(_WIN32)
  FARPROC symbol = GetProcAddress(handle, name);
  if (symbol == nullptr)
    *error = windows_error_text(GetLastError());
  return symbol;
#else
  dlerror();
  void* symbol = dlsym(handle, name);
  if (symbol == nullptr) {
    const char* message = dlerror();
    *error = message != nullptr ? message : "unknown error";
  }
  return symbol;
#endif
}

void close_library(LibraryHandle handle) {
  if (!handle)
    return;
#if defined(_WIN32)
  FreeLibrary(handle);
#else
  dlclose(handle);
#endif
}

// The loader hands back a function-pointer-shaped slot (FARPROC on Windows,
// `void*` on Unix). Copying between the two function-pointer types keeps MSVC's
// conversion checks and clang's -Wpedantic quiet; `symbol_as<EntryFn>` is the
// only place the entry's type is named.
template <typename Fn> Fn symbol_as(LibrarySymbol symbol) {
  static_assert(sizeof(Fn) == sizeof(symbol), "function pointer size mismatch");
  Fn fn = nullptr;
  std::memcpy(&fn, &symbol, sizeof(fn));
  return fn;
}

bool inspect_library_candidate(const std::filesystem::path& dir,
                               const std::filesystem::path& relative,
                               std::filesystem::path* out, bool* found, std::string* error) {
  namespace fs = std::filesystem;
  *found = false;
  if (relative.empty() || relative.is_absolute() || relative.has_root_name() ||
      relative.has_root_directory()) {
    *error = "plugin module path is not a safe relative path";
    return false;
  }
  std::error_code ec;
  const auto root_status = fs::symlink_status(dir, ec);
  if (ec || fs::is_symlink(root_status) || !fs::is_directory(root_status)) {
    *error = "plugin directory is a symlink or not a directory: " + dir.string();
    return false;
  }
  std::size_t count = 0;
  for (const auto& part : relative) {
    (void)part;
    ++count;
  }
  fs::path current = dir;
  std::size_t index = 0;
  for (const auto& part : relative) {
    const std::string segment = part.string();
    if (segment.empty() || segment == "." || segment == "..") {
      *error = "plugin module path has an unsafe segment";
      return false;
    }
    current /= part;
    ++index;
    const bool last = index == count;
    const auto status = fs::symlink_status(current, ec);
    if (ec == std::errc::no_such_file_or_directory) {
      ec.clear();
      return true;
    }
    if (ec) {
      *error = "cannot inspect plugin module path " + current.string() + ": " + ec.message();
      return false;
    }
    if (fs::is_symlink(status)) {
      *error = "refusing symlinked plugin module path component: " + current.string();
      return false;
    }
    if (!last) {
      if (!fs::is_directory(status)) {
        return true;
      }
      continue;
    }
    if (!fs::is_regular_file(status)) {
      *error = "plugin module is not a regular file: " + current.string();
      return false;
    }
    *out = current;
    *found = true;
    return true;
  }
  return true;
}

std::filesystem::path resolve_library(const std::filesystem::path& dir, const std::string& name,
                                      std::string* error = nullptr) {
  namespace fs = std::filesystem;
  const auto reject = [&](std::string message) {
    if (error != nullptr)
      *error = std::move(message);
    return fs::path{};
  };
  if (name.empty()) {
    if (error != nullptr)
      *error = "plugin module library name is empty";
    return {};
  }
  std::vector<fs::path> candidates;
  candidates.push_back(fs::path(name));
  for (const std::string& candidate :
       {name + library_suffix(), "lib" + name + library_suffix(), name + ".so", name + ".dylib",
        name + ".dll"}) {
    candidates.emplace_back(candidate);
  }
  for (const fs::path& candidate : candidates) {
    fs::path found_path;
    bool found = false;
    std::string why;
    if (!inspect_library_candidate(dir, candidate, &found_path, &found, &why))
      return reject(why);
    if (found)
      return found_path;
  }
  if (error != nullptr)
    *error = "cannot find a regular, non-symlinked module '" + name + "' in " + dir.string();
  return {};
}

#if defined(_WIN32)
using StagedFileHandle = HANDLE;
const StagedFileHandle kInvalidStagedFileHandle = INVALID_HANDLE_VALUE;
#else
using StagedFileHandle = int;
const StagedFileHandle kInvalidStagedFileHandle = -1;
#endif

bool write_private_module_copy(const std::filesystem::path& source,
                               const std::vector<uint8_t>& bytes,
                               std::filesystem::path* staged, std::string* error,
                               StagedFileHandle* module_handle) {
  namespace fs = std::filesystem;
  static std::atomic<uint64_t> sequence{0};
  const fs::path parent = source.parent_path().empty() ? fs::path(".") : source.parent_path();
  const std::string extension = source.extension().string();
  const auto nonce = static_cast<unsigned long long>(
      std::chrono::steady_clock::now().time_since_epoch().count());
  for (unsigned int attempt = 0; attempt != 128; ++attempt) {
    const std::string name = ".pmc-load-" + std::to_string(nonce) + "-" +
                             std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)) +
                             "-" + std::to_string(attempt) + extension;
    const fs::path target = parent / name;
#if defined(_WIN32)
    const std::wstring wide = fs::absolute(target).wstring();
    // Share read access so the loader can open the file while this handle
    // stays held; no write/delete sharing so no other handle can replace it.
    HANDLE handle = CreateFileW(wide.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
      const DWORD code = GetLastError();
      if (code == ERROR_FILE_EXISTS)
        continue;
      *error = "cannot create private module staging file: " + windows_error_text(code);
      return false;
    }
    std::size_t offset = 0;
    bool ok = true;
    while (offset < bytes.size()) {
      const DWORD chunk =
          static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1u << 20));
      DWORD wrote = 0;
      if (!WriteFile(handle, bytes.data() + offset, chunk, &wrote, nullptr) || wrote == 0) {
        *error = "cannot write private module staging file: " +
                 windows_error_text(GetLastError());
        ok = false;
        break;
      }
      offset += wrote;
    }
    if (!ok) {
      CloseHandle(handle);
      std::error_code ignore;
      fs::remove(target, ignore);
      return false;
    }
    *module_handle = handle;
    *staged = target;
    return true;
#else
    int flags = O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC;
#if defined(O_NOFOLLOW)
    flags |= O_NOFOLLOW;
#endif
    const int fd = ::open(target.c_str(), flags, 0600);
    if (fd < 0) {
      if (errno == EEXIST)
        continue;
      *error = "cannot create private module staging file: " + std::string(std::strerror(errno));
      return false;
    }
    std::size_t offset = 0;
    bool ok = true;
    while (offset < bytes.size()) {
      const ssize_t wrote = ::write(fd, bytes.data() + offset, bytes.size() - offset);
      if (wrote < 0) {
        if (errno == EINTR)
          continue;
        *error = "cannot write private module staging file: " + std::string(std::strerror(errno));
        ok = false;
        break;
      }
      if (wrote == 0) {
        *error = "short write to private module staging file";
        ok = false;
        break;
      }
      offset += static_cast<std::size_t>(wrote);
    }
    ::close(fd);
    *module_handle = kInvalidStagedFileHandle;
#endif
    if (!ok) {
      std::error_code ignore;
      fs::remove(target, ignore);
      return false;
    }
    *staged = target;
    return true;
  }
  *error = "cannot create a unique private module staging file";
  return false;
}

struct StagedModuleCleanup {
  std::filesystem::path path;
  StagedFileHandle handle = kInvalidStagedFileHandle;
  bool keep = false;
  ~StagedModuleCleanup() {
#if defined(_WIN32)
    if (handle != INVALID_HANDLE_VALUE)
      CloseHandle(handle);
#endif
    if (!keep && !path.empty()) {
      std::error_code ignore;
      std::filesystem::remove(path, ignore);
    }
  }
};

mc::log::Level log_level(int level) {
  switch (level) {
  case PMC_LOG_DEBUG:
    return mc::log::Level::Debug;
  case PMC_LOG_WARN:
    return mc::log::Level::Warn;
  case PMC_LOG_ERROR:
    return mc::log::Level::Error;
  default:
    return mc::log::Level::Info;
  }
}

// The plugin whose callback is running on this thread, for log attribution and
// for the config writers that update its live values.
thread_local LoadedPlugin* tls_current = nullptr;

// Registration is deliberately narrower than the general callback context.
// Only the thread currently executing on_load may add listeners, commands,
// permissions, or command suggestions.  A worker callback spawned from
// on_load still gets tls_current for ownership of scheduling, but must not be
// mistaken for the lifecycle callback itself.
thread_local LoadedPlugin* tls_registration_owner = nullptr;

// Saves and restores `tls_current` across a callback. A handler can make the
// host dispatch a nested event (a command that resolves a death, for example),
// and the nested dispatch must leave the outer plugin's attribution in place
// when it returns — otherwise the rest of the outer handler logs as "[plugin]"
// and `schedule_async` loses its owner.
struct ScopedCurrent {
  LoadedPlugin* previous;
  LoadedPlugin* previous_registration;
  explicit ScopedCurrent(LoadedPlugin* plugin)
      : previous(tls_current), previous_registration(tls_registration_owner) {
    tls_current = plugin;
    // A nested dispatch remains a regular callback even when on_load is on
    // the outer stack. Only its explicit ScopedRegistration grants access.
    tls_registration_owner = nullptr;
  }
  ~ScopedCurrent() {
    tls_current = previous;
    tls_registration_owner = previous_registration;
  }
  ScopedCurrent(const ScopedCurrent&) = delete;
  ScopedCurrent& operator=(const ScopedCurrent&) = delete;
};

struct ScopedRegistration {
  LoadedPlugin* previous;
  explicit ScopedRegistration(LoadedPlugin* plugin) : previous(tls_registration_owner) {
    tls_registration_owner = plugin;
  }
  ~ScopedRegistration() {
    tls_registration_owner = previous;
  }
  ScopedRegistration(const ScopedRegistration&) = delete;
  ScopedRegistration& operator=(const ScopedRegistration&) = delete;
};

// Marks one plugin callback as in flight, or refuses to start when that
// plugin is being unloaded. Every dispatch site (event listeners, commands,
// scheduled and async tasks) takes one before calling into a module, so an
// unload can wait for the callbacks already running and skip the ones a
// copied listener list would otherwise start after the module closed.
class CallGuard {
public:
  explicit CallGuard(LoadedPlugin* plugin) : plugin_(plugin) {
    std::lock_guard<std::mutex> lock(plugin_->state_mutex);
    entered_ = !plugin_->retiring && plugin_->dispatch_ready.load();
    if (entered_)
      ++plugin_->active;
  }
  ~CallGuard() {
    if (!entered_)
      return;
    std::lock_guard<std::mutex> lock(plugin_->state_mutex);
    if (--plugin_->active == 0)
      plugin_->idle_cv.notify_all();
  }
  CallGuard(const CallGuard&) = delete;
  CallGuard& operator=(const CallGuard&) = delete;
  bool entered() const {
    return entered_;
  }

private:
  LoadedPlugin* plugin_;
  bool entered_ = false;
};

// Shared persistence for scalar and subtree setters. The caller is the plugin whose
// callback is running (`tls_current`), exactly like the getters. The write is
// serialized per plugin and updates memory only after the file replacement
// succeeded, so a failed call changes neither.
void retire_config_strings(const ConfigValue& value, LoadedPlugin* owner) {
  if (value.text)
    owner->retired_config_strings.push_back(value.text);
  for (const auto& child : value.array)
    retire_config_strings(child, owner);
  for (const auto& child : value.object)
    retire_config_strings(child.second, owner);
}

int publish_config(LoadedPlugin* owner, ConfigValue candidate) {
  std::string why;
  const std::string json = config::json(candidate);
  ConfigValue checked;
  if (!config::parse_json(json, &checked, &why) || checked.type != ConfigValue::Type::kObject)
    return PMC_CONFIG_INVALID;
  std::string serialized;
  if (owner->config_is_json)
    serialized = json + char(10);
  else if (!config::toml(candidate, &serialized, &why))
    return PMC_CONFIG_INVALID;
  if (serialized.size() > config::kMaxBytes)
    return PMC_CONFIG_INVALID;
  const auto alternate =
      owner->config_path.parent_path() / (owner->config_is_json ? "config.toml" : "config.json");
  std::error_code ec;
  const auto status = std::filesystem::symlink_status(alternate, ec);
  if ((ec && ec != std::errc::no_such_file_or_directory) ||
      (!ec && status.type() != std::filesystem::file_type::not_found)) {
    mc::log::error("plugins: ", owner->name, ": conflicting config format appeared");
    return PMC_CONFIG_IO;
  }
  if (!write_config(owner->config_path, serialized, &why)) {
    mc::log::error("plugins: ", owner->name, ": ", why);
    return PMC_CONFIG_IO;
  }
  for (const auto& entry : owner->config)
    retire_config_strings(entry.second, owner);
  owner->config = std::move(candidate.object);
  return PMC_CONFIG_OK;
}

int set_config_value(const char* key, ConfigValue value) {
  LoadedPlugin* owner = tls_current;
  if (owner == nullptr || !config_key_ok(key))
    return PMC_CONFIG_INVALID;
  std::lock_guard<std::mutex> lock(owner->config_mutex);
  ConfigValue candidate;
  candidate.type = ConfigValue::Type::kObject;
  candidate.object = owner->config;
  candidate.object[key] = std::move(value);
  return publish_config(owner, std::move(candidate));
}

} // namespace

struct Host::Impl {
  pmc_host_api api{};
  mutable std::mutex mutex;
  std::condition_variable operations_idle_cv;
  std::size_t active_operations = 0;
  std::vector<std::unique_ptr<LoadedPlugin>> plugins;
  std::vector<std::filesystem::path> trusted_mod_keys;
  // Bucket by the sparse ABI event number so firing an event only copies its
  // own callbacks, rather than scanning every plugin registration.  Keep the
  // bucket ordered: plugin callbacks observe registration order.
  static constexpr std::size_t kEventBucketCount = PMC_EVENT_PLAYER_DAMAGE + 1;
  std::array<std::vector<Listener>, kEventBucketCount> listener_buckets;
  // Immutable snapshots let the dispatch path retain a bucket without
  // copying every listener on every event. Registrations and purges are rare
  // lifecycle operations, so they refresh the corresponding snapshot under
  // `mutex`; a firing event keeps its shared ownership while callbacks run.
  std::array<std::shared_ptr<const std::vector<Listener>>, kEventBucketCount>
      listener_snapshots;
  std::vector<Command> commands;
  std::atomic<uint64_t> command_generation{0};
  std::vector<Permission> permissions;
  std::vector<Task> tasks;
  std::atomic<std::size_t> failed{0};
  std::atomic<uint64_t> now{0};
  std::atomic<uint64_t> next_task_id{1};
  // One worker thread for `schedule_async`, started on first use. Retirement
  // waits for the owner's active callbacks and purges its pending work;
  // shutdown drains all owners. Both condition variables share `async_mutex`.
  std::thread async_worker;
  std::mutex async_mutex;
  std::condition_variable async_cv;
  std::condition_variable async_idle_cv;
  std::deque<AsyncTask> async_tasks;
  bool async_accepting = true;
  bool async_stop = false;
  bool async_running = false;
  // The engine's read-only lookups (Host::set_accessors). Copied out under
  // `mutex` before they are called, so a plugin's query never runs engine code
  // while the host's registries are locked.
  PlayerLookup player_lookup;
  BlockLookup block_lookup;
  // The engine's block write (Host::set_writer), copied out under `mutex` for
  // the same reason as the lookups.
  BlockWriter block_writer;
  // The entity registry and the player inventory (Host::set_entities /
  // set_inventory), copied out under `mutex` for the same reason.
  EntityLookup entity_lookup;
  EntityGetter entity_get;
  EntityFinder entity_find;
  EntityDespawner entity_despawn;
  EntityDamager entity_damage;
  EntityTeleporter entity_teleport;
  InventoryReader inventory_read;
  InventoryWriter inventory_write;
  StackReader inventory_stack_read;
  StackWriter inventory_stack_write;
  struct OwnedStackReceipt {
    uint64_t id;
    LoadedPlugin* owner;
    std::shared_ptr<StackReceipt> receipt;
  };
  std::vector<OwnedStackReceipt> stack_receipts;
  uint64_t next_stack_receipt = 1;
  OpLevelLookup op_level;
  PermissionProvider permission_provider;
  // Slice 16: the world clock and weather, copied out under `mutex` before
  // they are called like every other engine callback.
  WorldTime world_time;
  WorldTimeSetter world_time_setter;
  WeatherReader weather_reader;
  WeatherSetter weather_setter;
  // Slice 17: player messaging, copied out under `mutex` like every other
  // engine callback.
  PlayerMessenger message_player;
  Broadcaster broadcast_message;
  PlayerCounter player_counter;
  // Slice 18: the player-state writes, copied out under `mutex` like every
  // other engine callback.
  PlayerGamemodeSetter player_gamemode;
  PlayerHealthSetter player_health;
  PlayerFoodSetter player_food;
  // Only non-null while a lifecycle callback runs. Atomic because a handler on
  // a session thread may call the host table concurrently with on_enable.
  std::atomic<LoadedPlugin*> current{nullptr};
  bool unloaded = false;
  bool shutdown_in_progress = false;

  // Public operations that can retain raw plugin owners across a callback
  // lookup take a lease before reading a registry. Shutdown closes the gate
  // under the same mutex and waits for these leases before closing modules or
  // destroying their owner records. Per-plugin CallGuard still protects the
  // callback itself; this lease also covers the lookup-to-CallGuard interval.
  struct OperationLease {
    explicit OperationLease(Impl& host, bool reopen = false) : host(&host) {
      std::lock_guard<std::mutex> lock(host.mutex);
      if (host.shutdown_in_progress)
        return;
      ++host.active_operations;
      if (reopen)
        host.unloaded = false;
      entered = true;
    }

    ~OperationLease() {
      if (!entered)
        return;
      std::lock_guard<std::mutex> lock(host->mutex);
      if (--host->active_operations == 0)
        host->operations_idle_cv.notify_all();
    }

    OperationLease(const OperationLease&) = delete;
    OperationLease& operator=(const OperationLease&) = delete;

    bool entered = false;
    Impl* host;
  };

  // Runtime lifecycle (slice 21). Requests are queued by the command path and
  // applied by `process_lifecycle_requests` on the tick thread, where no plugin
  // callback is on the stack. `retired_plugins` keeps a closed plugin's
  // bookkeeping alive: a dispatch that copied a listener or command before the
  // purge still holds that pointer and must be able to read `retiring`.
  enum class LifecycleKind { kReload, kUnload };
  struct LifecycleRequest {
    LifecycleKind kind = LifecycleKind::kReload;
    std::string name;
  };
  std::vector<LifecycleRequest> pending_lifecycle;
  std::vector<std::unique_ptr<LoadedPlugin>> retired_plugins;

  // `manifest` has already been read and ABI-checked by load_directory, which
  // also decided the order dependencies require.
  LoadedPlugin* load_one(const std::filesystem::path& dir, const Manifest& manifest,
                         LoadedPlugin* replaces = nullptr,
                         const std::filesystem::path& replacement_library = {},
                         const SealedPluginInfo* sealed = nullptr);
  // Drops every listener, command and scheduled task a plugin registered. A
  // plugin that refuses (or throws out of) `on_load` after registering would
  // otherwise leave callbacks pointing into a module that is about to be
  // closed — a crash on the next event, not a refused plugin.
  void purge_owner(LoadedPlugin* owner);
  void purge_owner_locked(LoadedPlugin* owner);
  void purge_async_owner(LoadedPlugin* owner);
  bool enable_one(LoadedPlugin& plugin);
  // on_disable then on_unload, in the plugin's own context. Shared by the
  // shutdown path and one-plugin unload.
  void disable_and_unload(LoadedPlugin& plugin);
  bool request_lifecycle(const std::string& name, bool reload, std::string* error);
  void process_lifecycle_requests();
  bool unload_one(const std::string& name, std::string* error);
  void reload_one(const std::string& name);
  void pump(uint64_t ticks);
  // The async worker loop and its two shutdown phases: `drain_async` waits for
  // the queue and the current callback (used before unloading plugins), while
  // `stop_async` additionally joins the thread (used when the host dies).
  void async_loop();
  void drain_async();
  void stop_async();
  ~Impl();
};

// ---- the C host table -------------------------------------------------------

namespace {

Host::Impl& impl_of(void* host) {
  return *static_cast<Host::Impl*>(host);
}

// Registry creation is valid only while that same plugin is in a lifecycle
// callback. `Impl::current` is host-wide, while `tls_current` identifies the
// plugin whose callback is actually executing on this thread. A worker
// callback can overlap another plugin's lifecycle callback, so consulting the
// host-wide pointer alone can attach the worker's registrations to the wrong
// plugin.
LoadedPlugin* lifecycle_owner(Host::Impl& impl) {
  LoadedPlugin* const lifecycle = impl.current.load();
  if (lifecycle == nullptr || lifecycle != tls_current || lifecycle != tls_registration_owner)
    return nullptr;
  std::lock_guard<std::mutex> lock(lifecycle->state_mutex);
  return lifecycle->retiring ? nullptr : lifecycle;
}

const char* current_name() {
  return tls_current != nullptr ? tls_current->name.c_str() : "plugin";
}

bool valid_permission_node(const char* node) {
  if (node == nullptr)
    return false;
  const std::string value(node);
  if (value.empty() || value.size() > 128)
    return false;
  return std::all_of(value.begin(), value.end(), [](unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
  });
}

int resolve_permission(Host::Impl& impl, const std::string& player, const std::string& node) {
  Permission registered;
  PermissionProvider provider;
  OpLevelLookup op_lookup;
  {
    std::lock_guard<std::mutex> lock(impl.mutex);
    // A staged replacement can inspect its own registrations from lifecycle
    // hooks, while concurrent sessions and other plugins keep seeing the
    // predecessor until commit. Prefer its private node over the old node.
    auto found = impl.permissions.end();
    if (tls_current != nullptr && !tls_current->dispatch_ready.load())
      found = std::find_if(impl.permissions.begin(), impl.permissions.end(),
                          [&node](const Permission& permission) {
                            return permission.node == node && permission.owner == tls_current;
                          });
    if (found == impl.permissions.end())
      found = std::find_if(impl.permissions.begin(), impl.permissions.end(),
                          [&node](const Permission& permission) {
                            return permission.node == node && permission.owner->dispatch_ready.load();
                          });
    if (found == impl.permissions.end())
      return -1;
    registered = *found;
    provider = impl.permission_provider;
    if (registered.default_value == PMC_PERMISSION_DEFAULT_OPERATOR)
      op_lookup = impl.op_level;
  }

  int decision = PMC_PERMISSION_DEFER;
  if (provider) {
    try {
      decision = provider(player, node);
    } catch (...) {
      mc::log::error("plugins: permission provider threw for '", node, "'");
      return 0;
    }
    if (decision == PMC_PERMISSION_ALLOW || decision == PMC_PERMISSION_DENY)
      return decision;
    if (decision != PMC_PERMISSION_DEFER)
      return 0;
  }
  switch (registered.default_value) {
  case PMC_PERMISSION_DEFAULT_ALLOW:
    return 1;
  case PMC_PERMISSION_DEFAULT_OPERATOR:
    if (!op_lookup)
      return 0;
    try {
      return op_lookup(player) > 0 ? 1 : 0;
    } catch (...) {
      mc::log::error("plugins: operator lookup threw for permission '", node, "'");
      return 0;
    }
  case PMC_PERMISSION_DEFAULT_DENY:
  default:
    return 0;
  }
}

void api_log(void* host, int level, const char* message) {
  (void)host;
  mc::log::detail::compose(log_level(level), "plugins: [", current_name(), "] ",
                           message != nullptr ? message : "");
}

int api_on(void* host, uint32_t event_type, pmc_event_fn fn, void* data) {
  if (host == nullptr)
    return -1;
  Host::Impl& impl = impl_of(host);
  if (fn == nullptr) {
    mc::log::warn("plugins: [", current_name(), "] listener registration with no callback");
    return -1;
  }
  switch (event_type) {
  case PMC_EVENT_SERVER_START:
  case PMC_EVENT_SERVER_STOP:
  case PMC_EVENT_TICK:
  case PMC_EVENT_PLAYER_CHAT:
  case PMC_EVENT_PLAYER_JOIN:
  case PMC_EVENT_PLAYER_LEAVE:
  case PMC_EVENT_BLOCK_PLACE:
  case PMC_EVENT_BLOCK_BREAK:
  case PMC_EVENT_ITEM_USE_ON:
  case PMC_EVENT_ITEM_USE:
  case PMC_EVENT_ENTITY_DEATH:
  case PMC_EVENT_PLAYER_DEATH:
  case PMC_EVENT_PLAYER_DAMAGE:
    break;
  default:
    mc::log::warn("plugins: [", current_name(), "] unknown event type ", event_type);
    return -1;
  }
  LoadedPlugin* const owner = lifecycle_owner(impl);
  if (owner == nullptr) {
    mc::log::warn("plugins: [", current_name(),
                  "] listeners can only be registered during on_load");
    return -1;
  }
  std::lock_guard<std::mutex> lock(impl.mutex);
  impl.listener_buckets[event_type].push_back(Listener{event_type, fn, data, owner});
  impl.listener_snapshots[event_type] =
      std::make_shared<const std::vector<Listener>>(impl.listener_buckets[event_type]);
  return 0;
}

int api_permission_register(void* host, const char* node, int default_value) {
  if (host == nullptr)
    return -1;
  Host::Impl& impl = impl_of(host);
  if (!valid_permission_node(node) || default_value < PMC_PERMISSION_DEFAULT_DENY ||
      default_value > PMC_PERMISSION_DEFAULT_OPERATOR) {
    mc::log::warn("plugins: [", current_name(), "] invalid permission node or default");
    return -1;
  }
  LoadedPlugin* const owner = lifecycle_owner(impl);
  if (owner == nullptr) {
    mc::log::warn("plugins: [", current_name(),
                  "] permissions can only be registered during on_load");
    return -1;
  }
  std::lock_guard<std::mutex> lock(impl.mutex);
  for (const Permission& existing : impl.permissions) {
    if (existing.node == node && existing.owner != owner->replaces) {
      mc::log::warn("plugins: [", current_name(), "] permission '", node,
                    "' is already registered (by ", existing.owner->name, ")");
      return -1;
    }
  }
  impl.permissions.push_back(Permission{node, default_value, owner});
  return 0;
}

int api_player_has_permission(void* host, const char* player, const char* node) {
  if (host == nullptr || player == nullptr || *player == '\0' || !valid_permission_node(node))
    return -1;
  return resolve_permission(impl_of(host), player, node);
}

int api_command_impl(void* host, const char* name, const char* usage, int op_level,
                     const char* permission, pmc_command_fn fn, void* data) {
  if (host == nullptr)
    return -1;
  Host::Impl& impl = impl_of(host);
  if (fn == nullptr || name == nullptr || *name == '\0') {
    mc::log::warn("plugins: [", current_name(), "] command registration with no name or callback");
    return -1;
  }
  std::string command = name;
  if (command.front() == '/')
    command.erase(command.begin());
  for (char& c : command)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  // Command roots are single client literals. Whitespace and control bytes
  // cannot be entered or completed as one token, even when they are not a
  // literal space. Refuse them before publishing an unusable command tree.
  if (command.empty() || std::any_of(command.begin(), command.end(), [](unsigned char c) {
        return c <= 0x20 || c == 0x7f;
      })) {
    mc::log::warn("plugins: [", current_name(), "] invalid command name '", name, "'");
    return -1;
  }
  if (op_level < 0 || op_level > 4) {
    mc::log::warn("plugins: [", current_name(), "] command '", command,
                  "' needs an operator level between 0 and 4, got ", op_level);
    return -1;
  }
  if (permission != nullptr && !valid_permission_node(permission)) {
    mc::log::warn("plugins: [", current_name(), "] command '", command,
                  "' has an invalid permission node");
    return -1;
  }
  LoadedPlugin* const owner = lifecycle_owner(impl);
  if (owner == nullptr) {
    mc::log::warn("plugins: [", current_name(),
                  "] commands can only be registered during on_load");
    return -1;
  }
  std::lock_guard<std::mutex> lock(impl.mutex);
  for (const Command& existing : impl.commands) {
    if (existing.name == command && existing.owner != owner->replaces) {
      mc::log::warn("plugins: [", current_name(), "] command '", command,
                    "' is already registered (by ", existing.owner->name, ")");
      return -1;
    }
  }
  if (permission != nullptr) {
    const auto registered = std::find_if(impl.permissions.begin(), impl.permissions.end(),
                                         [permission, owner](const Permission& item) {
                                           return item.node == permission && item.owner == owner;
                                         });
    if (registered == impl.permissions.end()) {
      mc::log::warn("plugins: [", current_name(), "] command '", command,
                    "' must use a permission registered by this plugin");
      return -1;
    }
  }
  impl.commands.push_back(
      Command{command, usage != nullptr ? usage : "", op_level,
              permission != nullptr ? permission : "", fn, data, nullptr, nullptr, owner, nullptr});
  impl.command_generation.fetch_add(1, std::memory_order_relaxed);
  return 0;
}

int api_command_level(void* host, const char* name, const char* usage, int op_level,
                      pmc_command_fn fn, void* data) {
  return api_command_impl(host, name, usage, op_level, nullptr, fn, data);
}

int api_command_permission(void* host, const char* name, const char* usage, const char* permission,
                           pmc_command_fn fn, void* data) {
  if (permission == nullptr)
    return -1;
  return api_command_impl(host, name, usage, 0, permission, fn, data);
}

int api_command_suggestions(void* host, const char* name, pmc_command_suggestions_fn fn,
                            void* data) {
  if (host == nullptr || name == nullptr || *name == '\0' || fn == nullptr)
    return -1;
  Host::Impl& impl = impl_of(host);
  LoadedPlugin* const owner = lifecycle_owner(impl);
  if (owner == nullptr) {
    mc::log::warn("plugins: [", current_name(),
                  "] command suggestions can only be registered during on_load");
    return -1;
  }
  std::string command = name;
  if (command.front() == '/')
    command.erase(command.begin());
  for (char& c : command)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  std::lock_guard<std::mutex> lock(impl.mutex);
  for (Command& existing : impl.commands) {
    if (existing.name != command || existing.owner == owner->replaces)
      continue;
    if (existing.owner != owner || existing.suggestions_fn != nullptr) {
      mc::log::warn("plugins: [", current_name(), "] cannot attach suggestions to command '",
                    command, "'");
      return -1;
    }
    existing.suggestions_fn = fn;
    existing.suggestions_data = data;
    if (existing.tree)
      for (Command& alias : impl.commands)
        if (alias.tree == existing.tree) {
          alias.suggestions_fn = fn;
          alias.suggestions_data = data;
        }
    impl.command_generation.fetch_add(1, std::memory_order_relaxed);
    return 0;
  }
  mc::log::warn("plugins: [", current_name(), "] cannot attach suggestions to unknown command '",
                command, "'");
  return -1;
}

int api_command(void* host, const char* name, const char* usage, pmc_command_fn fn, void* data) {
  return api_command_level(host, name, usage, 0, fn, data);
}

int api_command_tree(void* host, const pmc_command_tree* source) {
  if (host == nullptr || source == nullptr ||
      source->struct_size < sizeof(pmc_command_tree) || source->callback == nullptr ||
      source->node_count > 256 || source->alias_count > 16 ||
      (source->node_count != 0 && source->nodes == nullptr) ||
      (source->alias_count != 0 && source->aliases == nullptr) ||
      (source->flags & ~PMC_COMMAND_EXECUTABLE) != 0 ||
      source->op_level < 0 || source->op_level > 4)
    return -1;
  Host::Impl& impl = impl_of(host);
  LoadedPlugin* const owner = lifecycle_owner(impl);
  if (owner == nullptr)
    return -1;
  const auto name_copy = [](const char* text, bool root, std::string* result) {
    if (text == nullptr || std::strlen(text) > 128)
      return false;
    *result = text;
    if (root && !result->empty() && result->front() == '/')
      result->erase(result->begin());
    if (result->empty())
      return false;
    for (char& c : *result) {
      if (static_cast<unsigned char>(c) <= 0x20 ||
          static_cast<unsigned char>(c) == 0x7f || c == 34 || c == 39)
        return false;
      if (root)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return true;
  };
  std::vector<std::string> names(source->alias_count + 1);
  if (!name_copy(source->name, true, &names[0]))
    return -1;
  for (uint32_t i = 0; i < source->alias_count; ++i) {
    if (!name_copy(source->aliases[i], true, &names[i + 1]) ||
        std::find(names.begin(), names.begin() + i + 1, names[i + 1]) !=
            names.begin() + i + 1)
      return -1;
  }
  auto tree = std::make_shared<NativeCommandTree>();
  tree->executable = (source->flags & PMC_COMMAND_EXECUTABLE) != 0;
  bool executable = tree->executable;
  std::vector<uint32_t> depths;
  const auto* next_node = reinterpret_cast<const unsigned char*>(source->nodes);
  for (uint32_t i = 0; i < source->node_count; ++i) {
    uint32_t node_size = 0;
    std::memcpy(&node_size, next_node, sizeof(node_size));
    // Elements carry their stride so a later header may append node fields
    // without making an older host index that larger array incorrectly.
    if (node_size < sizeof(pmc_command_node) || node_size > 4096)
      return -1;
    pmc_command_node node{};
    std::memcpy(&node, next_node, sizeof(node));
    next_node += node_size;
    if ((node.parent != UINT32_MAX && node.parent >= i) ||
        node.type > PMC_COMMAND_GREEDY || (node.flags & ~7u) != 0)
      return -1;
    const uint32_t depth = node.parent == UINT32_MAX ? 1 : depths[node.parent] + 1;
    if (depth > 32 || (node.parent != UINT32_MAX &&
                      tree->nodes[node.parent].type == PMC_COMMAND_GREEDY))
      return -1;
    const bool bounded = (node.flags & (PMC_COMMAND_HAS_MIN | PMC_COMMAND_HAS_MAX)) != 0;
    const bool integer = node.type == PMC_COMMAND_INT32 || node.type == PMC_COMMAND_INT64;
    const bool decimal = node.type == PMC_COMMAND_FLOAT || node.type == PMC_COMMAND_DOUBLE;
    if (bounded && !integer && !decimal)
      return -1;
    const bool has_min = (node.flags & PMC_COMMAND_HAS_MIN) != 0;
    const bool has_max = (node.flags & PMC_COMMAND_HAS_MAX) != 0;
    if (integer && ((has_min && has_max && node.min_integer > node.max_integer) ||
        (node.type == PMC_COMMAND_INT32 &&
         ((has_min && (node.min_integer < INT32_MIN || node.min_integer > INT32_MAX)) ||
          (has_max && (node.max_integer < INT32_MIN || node.max_integer > INT32_MAX))))))
      return -1;
    if (decimal && ((has_min && !std::isfinite(node.min_decimal)) ||
                   (has_max && !std::isfinite(node.max_decimal)) ||
                   (has_min && has_max && node.min_decimal > node.max_decimal) ||
                   (node.type == PMC_COMMAND_FLOAT &&
                    ((has_min && std::abs(node.min_decimal) > std::numeric_limits<float>::max()) ||
                     (has_max && std::abs(node.max_decimal) > std::numeric_limits<float>::max())))))
      return -1;
    NativeCommandNode copied;
    if (!name_copy(node.name, false, &copied.name))
      return -1;
    for (const auto& sibling : tree->nodes)
      if (sibling.parent == node.parent &&
          (sibling.name == copied.name ||
           (sibling.type != PMC_COMMAND_LITERAL && node.type != PMC_COMMAND_LITERAL)))
        return -1;
    copied.parent = node.parent;
    copied.type = node.type;
    copied.flags = node.flags;
    copied.min_integer = node.min_integer;
    copied.max_integer = node.max_integer;
    // Float bounds are rounded once and shared by parsing and advertisement.
    copied.min_decimal = node.type == PMC_COMMAND_FLOAT
        ? static_cast<double>(static_cast<float>(node.min_decimal)) : node.min_decimal;
    copied.max_decimal = node.type == PMC_COMMAND_FLOAT
        ? static_cast<double>(static_cast<float>(node.max_decimal)) : node.max_decimal;
    executable = executable || (node.flags & PMC_COMMAND_EXECUTABLE) != 0;
    tree->nodes.push_back(std::move(copied));
    depths.push_back(depth);
  }
  if (!executable || (source->permission != nullptr &&
                      !valid_permission_node(source->permission)))
    return -1;
  std::lock_guard<std::mutex> lock(impl.mutex);
  if (source->permission != nullptr &&
      std::none_of(impl.permissions.begin(), impl.permissions.end(), [&](const Permission& item) {
        return item.owner == owner && item.node == source->permission;
      }))
    return -1;
  for (const auto& existing : impl.commands)
    if (existing.owner != owner->replaces &&
        std::find(names.begin(), names.end(), existing.name) != names.end())
      return -1;
  for (const std::string& name : names) {
    Command command{name, "", source->op_level,
                    source->permission != nullptr ? source->permission : "",
                    source->callback, source->plugin_data, nullptr, nullptr, owner, tree};
    impl.commands.push_back(std::move(command));
  }
  impl.command_generation.fetch_add(1, std::memory_order_relaxed);
  return 0;
}

// Brigadier's supported scalar subset. Consume exactly the same spelling as
// the advertised parser, retaining decoded quoted/greedy values for argv.
bool native_node_value(const NativeCommandNode& node, std::string_view input,
                       std::size_t* cursor, std::string* value) {
  std::size_t pos = *cursor;
  const std::size_t begin = pos;
  if (node.type == PMC_COMMAND_GREEDY) {
    *value = input.substr(pos);
    *cursor = input.size();
    return !value->empty();
  }
  if ((node.type == PMC_COMMAND_QUOTED || node.type == PMC_COMMAND_BOOL) && pos < input.size() &&
      (input[pos] == 34 || input[pos] == 39)) {
    const char quote = input[pos++];
    value->clear();
    bool closed = false;
    while (pos < input.size()) {
      char c = input[pos++];
      if (c == quote) {
        closed = true;
        break;
      }
      if (c == 92) {
        if (pos == input.size() || (input[pos] != quote && input[pos] != 92))
          return false;
        c = input[pos++];
      }
      value->push_back(c);
    }
    if (!closed || (pos < input.size() && input[pos] != ' ') ||
        (node.type == PMC_COMMAND_BOOL && *value != "true" && *value != "false"))
      return false;
    *cursor = pos;
    return true;
  }
  while (pos < input.size() && input[pos] != ' ')
    ++pos;
  *value = input.substr(begin, pos - begin);
  if (value->empty())
    return false;
  if (node.type == PMC_COMMAND_LITERAL) {
    if (*value != node.name)
      return false;
  } else if (node.type == PMC_COMMAND_BOOL) {
    if (*value != "true" && *value != "false")
      return false;
  } else if (node.type == PMC_COMMAND_WORD || node.type == PMC_COMMAND_QUOTED) {
    for (const unsigned char c : *value)
      if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' || c == '+'))
        return false;
  } else {
    for (char c : *value)
      if ((c < '0' || c > '9') && c != '-' && c != '.')
        return false;
    if (node.type == PMC_COMMAND_INT32 || node.type == PMC_COMMAND_INT64) {
      int64_t parsed = 0;
      const auto result = std::from_chars(value->data(), value->data() + value->size(), parsed);
      if (result.ec != std::errc{} || result.ptr != value->data() + value->size() ||
          (node.type == PMC_COMMAND_INT32 && (parsed < INT32_MIN || parsed > INT32_MAX)) ||
          ((node.flags & PMC_COMMAND_HAS_MIN) && parsed < node.min_integer) ||
          ((node.flags & PMC_COMMAND_HAS_MAX) && parsed > node.max_integer))
        return false;
    } else {
      char* end = nullptr;
      errno = 0;
      const double parsed = node.type == PMC_COMMAND_FLOAT
          ? static_cast<double>(std::strtof(value->c_str(), &end))
          : std::strtod(value->c_str(), &end);
      if (end != value->data() + value->size() || !std::isfinite(parsed) ||
          ((node.flags & PMC_COMMAND_HAS_MIN) && parsed < node.min_decimal) ||
          ((node.flags & PMC_COMMAND_HAS_MAX) && parsed > node.max_decimal))
        return false;
    }
  }
  *cursor = pos;
  return true;
}

bool native_tree_walk(const NativeCommandTree& tree, uint32_t parent, std::string_view input,
                      std::size_t cursor, std::vector<std::string>* values,
                      std::vector<uint32_t>* frontier = nullptr) {
  if (cursor == input.size()) {
    if (frontier != nullptr) {
      for (uint32_t i = 0; i < tree.nodes.size(); ++i)
        if (tree.nodes[i].parent == parent)
          frontier->push_back(i);
      return true;
    }
    return parent == UINT32_MAX ? tree.executable
        : (tree.nodes[parent].flags & PMC_COMMAND_EXECUTABLE) != 0;
  }
  // Literal branches take precedence, matching Brigadier and the client.
  for (int pass = 0; pass < 2; ++pass) {
    for (uint32_t i = 0; i < tree.nodes.size(); ++i) {
      const auto& node = tree.nodes[i];
      if (node.parent != parent || (node.type == PMC_COMMAND_LITERAL) != (pass == 0))
        continue;
      std::size_t next = cursor;
      std::string value;
      if (!native_node_value(node, input, &next, &value))
        continue;
      values->push_back(std::move(value));
      // Brigadier consumes one separator between nodes. Repeated separators
      // are then part of the next parser's input; a trailing separator is
      // incomplete execution, but is valid when finding a completion frontier.
      const bool trailing_separator = next < input.size() && next + 1 == input.size();
      if (next < input.size())
        ++next;
      if ((!trailing_separator || frontier != nullptr) &&
          native_tree_walk(tree, i, input, next, values, frontier))
        return true;
      values->pop_back();
      // Brigadier selects an exact literal before considering any argument
      // siblings, even when that literal's descendants reject the remainder.
      if (node.type == PMC_COMMAND_LITERAL)
        return false;
    }
  }
  return false;
}

void api_reply(void* host, pmc_reply* reply, const char* message) {
  (void)host;
  if (reply == nullptr || !reply->send || message == nullptr)
    return;
  const std::string text = message;
  try {
    reply->send(text);
  } catch (...) {
    // The session-side callback is engine code; a throw from it would already
    // be a bug, but answering a plugin must never unwind through C frames.
    mc::log::error("plugins: [", current_name(), "] reply delivery failed");
  }
}

uint64_t api_schedule(void* host, uint32_t delay_ticks, uint32_t repeat_ticks, pmc_task_fn fn,
                      void* data) {
  if (host == nullptr)
    return 0;
  Host::Impl& impl = impl_of(host);
  // Scheduling is a callback-safe operation, unlike registration of a new
  // listener or command. Use the executing callback's TLS owner so commands,
  // events, and async work can all queue tick-thread tasks. The lifecycle
  // pointer is intentionally not used here: a session callback may overlap a
  // plugin's on_enable callback for another plugin.
  LoadedPlugin* const owner = tls_current;
  if (fn == nullptr || owner == nullptr) {
    mc::log::warn("plugins: [", current_name(),
                  "] tasks need a callback and a plugin callback context");
    return 0;
  }
  {
    std::lock_guard<std::mutex> lock(owner->state_mutex);
    if (owner->retiring)
      return 0;
  }
  std::lock_guard<std::mutex> lock(impl.mutex);
  const uint64_t id = impl.next_task_id.fetch_add(1);
  const uint64_t due = impl.now.load() + (delay_ticks == 0 ? 1 : delay_ticks);
  impl.tasks.push_back(Task{id, due, repeat_ticks, fn, data, owner, false});
  return id;
}

uint64_t api_schedule_async(void* host, pmc_task_fn fn, void* data) {
  if (host == nullptr)
    return 0;
  Host::Impl& impl = impl_of(host);
  // Async work may be submitted from any plugin callback, including a worker
  // callback running concurrently with another plugin's on_enable. The TLS
  // owner follows the executing callback; the host-wide lifecycle pointer is
  // only suitable for registrations made by that lifecycle callback itself.
  LoadedPlugin* const owner = tls_current;
  if (fn == nullptr || owner == nullptr) {
    mc::log::warn("plugins: [", current_name(),
                  "] async work needs a callback and a plugin callback context");
    return 0;
  }
  {
    std::lock_guard<std::mutex> lock(owner->state_mutex);
    if (owner->retiring)
      return 0;
  }
  std::lock_guard<std::mutex> lock(impl.async_mutex);
  if (!impl.async_accepting)
    return 0;
  if (!impl.async_worker.joinable())
    impl.async_worker = std::thread([&impl] { impl.async_loop(); });
  const uint64_t id = impl.next_task_id.fetch_add(1);
  impl.async_tasks.push_back(AsyncTask{id, fn, data, owner, false});
  impl.async_cv.notify_one();
  return id;
}

int api_cancel(void* host, uint64_t task_id) {
  if (host == nullptr || task_id == 0 || tls_current == nullptr)
    return -1;
  Host::Impl& impl = impl_of(host);
  LoadedPlugin* const caller = tls_current;
  {
    std::lock_guard<std::mutex> lock(impl.mutex);
    for (Task& task : impl.tasks) {
      if (task.id == task_id) {
        // Task identifiers are host-global, but cancellation is deliberately
        // owner-scoped. A plugin must not be able to suppress another plugin's
        // scheduled work merely by learning its numeric id.
        if (task.owner != caller)
          return -1;
        task.cancelled = true;
        return 0;
      }
    }
  }
  // A queued async task can be dropped; one already running is no longer in
  // the queue and cannot be interrupted. Apply the same owner check here.
  std::lock_guard<std::mutex> lock(impl.async_mutex);
  for (AsyncTask& task : impl.async_tasks) {
    if (task.id == task_id) {
      if (task.owner != caller)
        return -1;
      task.cancelled = true;
      return 0;
    }
  }
  return -1;
}

int api_player_op_level(void* host, const char* name) {
  if (host == nullptr || name == nullptr)
    return -1;
  OpLevelLookup lookup;
  {
    Host::Impl& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    lookup = impl.op_level;
  }
  if (!lookup)
    return -1;
  try {
    return lookup(name);
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] operator lookup threw");
    return -1;
  }
}

// ---- world clock and weather (slice 16) ------------------------------------

int64_t api_world_time(void* host) {
  if (host == nullptr)
    return PMC_WORLD_NO_WORLD;
  WorldTime read;
  {
    Host::Impl& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    read = impl.world_time;
  }
  if (!read)
    return -1;
  try {
    return read();
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] world clock read threw");
    return -1;
  }
}

int api_world_set_time(void* host, int64_t ticks) {
  if (host == nullptr)
    return PMC_WORLD_NO_WORLD;
  if (ticks < 0)
    return PMC_WORLD_INVALID;
  WorldTimeSetter set;
  {
    Host::Impl& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    set = impl.world_time_setter;
  }
  if (!set)
    return PMC_WORLD_NO_WORLD;
  try {
    return set(ticks);
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] world clock write threw");
    return PMC_WORLD_NO_WORLD;
  }
}

int api_world_weather(void* host) {
  if (host == nullptr)
    return PMC_WORLD_NO_WORLD;
  WeatherReader read;
  {
    Host::Impl& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    read = impl.weather_reader;
  }
  if (!read)
    return PMC_WORLD_NO_WORLD;
  try {
    return read();
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] weather read threw");
    return PMC_WORLD_NO_WORLD;
  }
}

int api_world_set_weather(void* host, int weather, int32_t duration_ticks) {
  if (host == nullptr)
    return PMC_WORLD_NO_WORLD;
  if (weather < PMC_WEATHER_CLEAR || weather > PMC_WEATHER_THUNDER)
    return PMC_WORLD_INVALID;
  WeatherSetter set;
  {
    Host::Impl& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    set = impl.weather_setter;
  }
  if (!set)
    return PMC_WORLD_NO_WORLD;
  try {
    return set(weather, duration_ticks);
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] weather write threw");
    return PMC_WORLD_NO_WORLD;
  }
}

// ---- player messaging (slice 17) -------------------------------------------

// `plugin.h` promises 1..4096 UTF-8 bytes; a longer line is refused rather
// than cut, because a truncated sentence is worse than an error the plugin can
// report.
constexpr std::size_t kMaxPluginMessageBytes = 4096;

bool message_line_ok(const char* message) {
  return message != nullptr && message[0] != '\0' &&
         std::string_view(message).size() <= kMaxPluginMessageBytes;
}

int api_player_message(void* host, const char* player, const char* message) {
  if (host == nullptr || player == nullptr || player[0] == '\0' || !message_line_ok(message))
    return PMC_MESSAGE_INVALID;
  PlayerMessenger send;
  {
    Host::Impl& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    send = impl.message_player;
  }
  if (!send)
    return PMC_MESSAGE_NO_PLAYER;
  try {
    return send(player, message);
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] player message threw");
    return PMC_MESSAGE_NO_PLAYER;
  }
}

int api_broadcast(void* host, const char* message) {
  if (host == nullptr || !message_line_ok(message))
    return PMC_MESSAGE_INVALID;
  Broadcaster send;
  {
    Host::Impl& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    send = impl.broadcast_message;
  }
  if (!send)
    return 0;
  try {
    return send(message);
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] broadcast threw");
    return 0;
  }
}

int api_player_count(void* host) {
  if (host == nullptr)
    return -1;
  PlayerCounter count;
  {
    Host::Impl& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    count = impl.player_counter;
  }
  if (!count)
    return -1;
  try {
    return count();
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] player count threw");
    return -1;
  }
}

// ---- player state writes (slice 18) ---------------------------------------

// `plugin.h` promises 20 is the base maximum health; a value above it is
// refused rather than silently clamped, so the plugin can tell the write did
// not happen. The engine clamps again to the target's own attribute maximum.
constexpr float kMaxPluginHealth = 20.0f;

int api_player_set_gamemode(void* host, const char* player, int gamemode) {
  if (host == nullptr || player == nullptr || player[0] == '\0' || gamemode < 0 || gamemode > 3)
    return PMC_PLAYER_INVALID;
  PlayerGamemodeSetter set;
  {
    Host::Impl& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    set = impl.player_gamemode;
  }
  if (!set)
    return PMC_PLAYER_UNSUPPORTED;
  try {
    return set(player, gamemode);
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] game mode write threw");
    return PMC_PLAYER_REFUSED;
  }
}

int api_player_set_health(void* host, const char* player, float health) {
  if (host == nullptr || player == nullptr || player[0] == '\0' || !std::isfinite(health) ||
      health <= 0.0f || health > kMaxPluginHealth)
    return PMC_PLAYER_INVALID;
  PlayerHealthSetter set;
  {
    Host::Impl& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    set = impl.player_health;
  }
  if (!set)
    return PMC_PLAYER_UNSUPPORTED;
  try {
    return set(player, health);
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] health write threw");
    return PMC_PLAYER_REFUSED;
  }
}

int api_player_set_food(void* host, const char* player, int food, float saturation) {
  if (host == nullptr || player == nullptr || player[0] == '\0' || food < 0 || food > 20 ||
      !std::isfinite(saturation) || saturation < 0.0f)
    return PMC_PLAYER_INVALID;
  PlayerFoodSetter set;
  {
    Host::Impl& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    set = impl.player_food;
  }
  if (!set)
    return PMC_PLAYER_UNSUPPORTED;
  try {
    return set(player, food, saturation);
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] food write threw");
    return PMC_PLAYER_REFUSED;
  }
}

uint64_t api_tick_count(void* host) {
  if (host == nullptr)
    return 0;
  return impl_of(host).now.load();
}

const char* api_server_version(void* host) {
  (void)host;
  static const std::string version =
      std::string("plusmc ") + PLUSMC_VERSION_STRING + " (protocol 777)";
  return version.c_str();
}

// The per-plugin directory. `tls_current` is the plugin whose callback is on
// this thread, so the answer follows the caller without a lookup by name.
const char* api_data_dir(void* host) {
  (void)host;
  if (tls_current == nullptr || tls_current->data_dir.empty())
    return nullptr;
  return tls_current->data_dir.c_str();
}

const char* api_config_string(void* host, const char* key) {
  (void)host;
  if (tls_current == nullptr || key == nullptr)
    return nullptr;
  std::lock_guard<std::mutex> lock(tls_current->config_mutex);
  const auto found = tls_current->config.find(key);
  if (found == tls_current->config.end() || found->second.type != ConfigValue::Type::kString ||
      found->second.text == nullptr || found->second.text->find('\0') != std::string::npos)
    return nullptr;
  return found->second.text->c_str();
}

int64_t api_config_int(void* host, const char* key, int64_t fallback) {
  (void)host;
  if (tls_current == nullptr || key == nullptr)
    return fallback;
  std::lock_guard<std::mutex> lock(tls_current->config_mutex);
  const auto found = tls_current->config.find(key);
  if (found == tls_current->config.end() || found->second.type != ConfigValue::Type::kInteger)
    return fallback;
  return found->second.integer;
}

int api_config_bool(void* host, const char* key, int fallback) {
  (void)host;
  if (tls_current == nullptr || key == nullptr)
    return fallback;
  std::lock_guard<std::mutex> lock(tls_current->config_mutex);
  const auto found = tls_current->config.find(key);
  if (found == tls_current->config.end() || found->second.type != ConfigValue::Type::kBoolean)
    return fallback;
  return found->second.boolean ? 1 : 0;
}

int api_config_set_string(void* host, const char* key, const char* value) {
  (void)host;
  if (value == nullptr)
    return PMC_CONFIG_INVALID;
  std::string text(value);
  ConfigValue entry;
  entry.type = ConfigValue::Type::kString;
  entry.text = std::make_shared<const std::string>(std::move(text));
  return set_config_value(key, std::move(entry));
}

int api_config_set_int(void* host, const char* key, int64_t value) {
  (void)host;
  ConfigValue entry;
  entry.type = ConfigValue::Type::kInteger;
  entry.integer = static_cast<long long>(value);
  return set_config_value(key, std::move(entry));
}

int api_config_set_bool(void* host, const char* key, int value) {
  (void)host;
  if (value != 0 && value != 1)
    return PMC_CONFIG_INVALID;
  ConfigValue entry;
  entry.type = ConfigValue::Type::kBoolean;
  entry.boolean = value != 0;
  return set_config_value(key, std::move(entry));
}

const char* api_config_json(void* host, const char* path) {
  (void)host;
  LoadedPlugin* owner = tls_current;
  if (!owner || !path || std::strlen(path) > config::kMaxBytes)
    return nullptr;
  std::lock_guard<std::mutex> lock(owner->config_mutex);
  ConfigValue root;
  root.type = ConfigValue::Type::kObject;
  root.object = owner->config;
  const auto* value = config::pointer(root, path);
  if (!value)
    return nullptr;
  auto text = std::make_shared<const std::string>(config::json(*value));
  owner->retired_config_strings.push_back(text);
  return text->c_str();
}

int api_config_set_json(void* host, const char* path, const char* json) {
  (void)host;
  LoadedPlugin* owner = tls_current;
  if (!owner || !path || !json || std::strlen(path) > config::kMaxBytes ||
      std::strlen(json) > config::kMaxBytes)
    return PMC_CONFIG_INVALID;
  ConfigValue value;
  std::string why;
  if (!config::parse_json(json, &value, &why))
    return PMC_CONFIG_INVALID;
  std::lock_guard<std::mutex> lock(owner->config_mutex);
  ConfigValue root; root.type = ConfigValue::Type::kObject; root.object = owner->config;
  if (!config::set_pointer(&root, path, std::move(value))) return PMC_CONFIG_INVALID;
  return publish_config(owner, std::move(root));
}

int api_player_get(void* host, const char* name, pmc_player* out) {
  // The original struct's size (through `entity_id`, trailing padding
  // included) is the floor: a plugin built against the header before velocity
  // was appended has that struct, and the copy below never writes past what
  // the caller declared.
  if (host == nullptr || name == nullptr || out == nullptr ||
      out->struct_size < offsetof(pmc_player, vx))
    return -1;
  PlayerLookup lookup;
  {
    Host::Impl& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    lookup = impl.player_lookup;
  }
  if (!lookup)
    return -1;
  PlayerView view;
  try {
    if (!lookup(name, &view))
      return -1;
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] player lookup threw");
    return -1;
  }
  pmc_player player{};
  std::strncpy(player.name, view.name.c_str(), sizeof(player.name) - 1);
  player.x = view.x;
  player.y = view.y;
  player.z = view.z;
  player.yaw = view.yaw;
  player.pitch = view.pitch;
  player.gamemode = view.gamemode;
  player.health = view.health;
  player.entity_id = view.entity_id;
  player.vx = view.vx;
  player.vy = view.vy;
  player.vz = view.vz;
  // Report the bytes this host actually filled, not the caller's larger
  // declaration: an older caller gets its original prefix, and a caller built
  // against a newer header can see that this host stopped at its own sizeof.
  const std::size_t filled = std::min<std::size_t>(out->struct_size, sizeof(player));
  player.struct_size = static_cast<uint32_t>(filled);
  std::memcpy(out, &player, filled);
  return 0;
}

// The shared half of `world_block` / `world_biome`: one engine lookup, one
// bounded copy. `want_biome` selects which of the two strings is delivered;
// the lookup still fills both because it is one world read.
int world_string(void* host, int32_t x, int32_t y, int32_t z, char* out, uint32_t capacity,
                 bool want_biome) {
  if (host == nullptr || out == nullptr)
    return -2;
  BlockLookup lookup;
  {
    Host::Impl& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    lookup = impl.block_lookup;
  }
  if (!lookup)
    return -1;
  std::string state;
  std::string biome;
  try {
    if (!lookup(x, y, z, &state, &biome))
      return -1;
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] world lookup threw");
    return -1;
  }
  const std::string& text = want_biome ? biome : state;
  if (capacity < text.size() + 1)
    return -2;
  std::memcpy(out, text.c_str(), text.size() + 1);
  return 0;
}

int api_world_block(void* host, int32_t x, int32_t y, int32_t z, char* out, uint32_t capacity) {
  return world_string(host, x, y, z, out, capacity, false);
}

int api_world_biome(void* host, int32_t x, int32_t y, int32_t z, char* out, uint32_t capacity) {
  return world_string(host, x, y, z, out, capacity, true);
}

int api_world_set_block(void* host, int32_t x, int32_t y, int32_t z, const char* state) {
  if (host == nullptr || state == nullptr)
    return PMC_BLOCK_UNKNOWN_STATE;
  BlockWriter writer;
  {
    Host::Impl& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    writer = impl.block_writer;
  }
  if (!writer)
    return PMC_BLOCK_NO_WORLD;
  try {
    return writer(x, y, z, state);
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] block write threw");
    return PMC_BLOCK_WRITE_FAILED;
  }
}

// Bounded copy into one of the ABI's fixed-size string fields. `strncpy`
// alone does not guarantee the terminator when the source is long, and a
// plugin walking the struct assumes there is one.
void copy_text(char* out, size_t capacity, const std::string& text) {
  if (out == nullptr || capacity == 0)
    return;
  const size_t n = std::min(text.size(), capacity - 1);
  std::memcpy(out, text.data(), n);
  out[n] = '\0';
}

// One engine snapshot in the ABI's fixed layout. Shared by the listing and the
// single-entity read so both report an entity the same way.
pmc_entity to_abi_entity(const EntityView& view) {
  pmc_entity entity{};
  entity.struct_size = sizeof(pmc_entity);
  entity.entity_id = view.entity_id;
  entity.type_id = view.type_id;
  copy_text(entity.type, sizeof(entity.type), view.type);
  copy_text(entity.name, sizeof(entity.name), view.name);
  entity.x = view.x;
  entity.y = view.y;
  entity.z = view.z;
  entity.health = view.health;
  entity.age = view.age;
  entity.vx = view.vx;
  entity.vy = view.vy;
  entity.vz = view.vz;
  entity.yaw = view.yaw;
  entity.pitch = view.pitch;
  return entity;
}

int api_entities(void* host, pmc_entity_fn fn, void* data) {
  if (host == nullptr || fn == nullptr)
    return -1;
  EntityLookup lookup;
  {
    Host::Impl& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    lookup = impl.entity_lookup;
  }
  if (!lookup)
    return -1;
  std::vector<EntityView> views;
  try {
    if (!lookup(&views))
      return -1;
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] entity lookup threw");
    return -1;
  }
  int visited = 0;
  for (const EntityView& view : views) {
    pmc_entity entity = to_abi_entity(view);
    try {
      fn(data, &entity);
    } catch (...) {
      // Contained like every other callback. The visit stops rather than
      // calling a callback that just threw once per remaining entity.
      mc::log::error("plugins: [", current_name(), "] entity visitor threw");
      break;
    }
    ++visited;
  }
  return visited;
}

int api_entity_get(void* host, int32_t entity_id, pmc_entity* out) {
  // The original fields through `age` are the floor: a plugin built against the
  // header before velocity and facing were appended has that struct, and the
  // copy below never writes past what the caller declared.
  if (host == nullptr || entity_id <= 0 || out == nullptr ||
      out->struct_size < offsetof(pmc_entity, vx))
    return PMC_ENTITY_INVALID;
  EntityGetter getter;
  {
    Host::Impl& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    getter = impl.entity_get;
  }
  if (!getter)
    return PMC_ENTITY_UNSUPPORTED;
  EntityView view;
  try {
    const int rc = getter(entity_id, &view);
    if (rc != PMC_ENTITY_OK)
      return rc;
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] entity lookup threw");
    return PMC_ENTITY_NOT_FOUND;
  }
  pmc_entity entity = to_abi_entity(view);
  // Report the bytes this host actually filled, not the caller's larger
  // declaration: an older caller gets its original prefix, and a caller built
  // against a newer header can see that this host stopped at its own sizeof.
  const std::size_t filled = std::min<std::size_t>(out->struct_size, sizeof(entity));
  entity.struct_size = static_cast<uint32_t>(filled);
  std::memcpy(out, &entity, filled);
  return PMC_ENTITY_OK;
}

int api_entity_find(void* host, const char* name, pmc_entity* out) {
  // Same floor as `entity_get`: the original fields through `age` are what a
  // plugin built against the pre-velocity header declares.
  if (host == nullptr || name == nullptr || name[0] == '\0' || out == nullptr ||
      out->struct_size < offsetof(pmc_entity, vx))
    return PMC_ENTITY_INVALID;
  EntityFinder finder;
  {
    Host::Impl& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    finder = impl.entity_find;
  }
  if (!finder)
    return PMC_ENTITY_UNSUPPORTED;
  EntityView view;
  try {
    const int rc = finder(name, &view);
    if (rc != PMC_ENTITY_OK)
      return rc;
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] entity find threw");
    return PMC_ENTITY_NOT_FOUND;
  }
  pmc_entity entity = to_abi_entity(view);
  const std::size_t filled = std::min<std::size_t>(out->struct_size, sizeof(entity));
  entity.struct_size = static_cast<uint32_t>(filled);
  std::memcpy(out, &entity, filled);
  return PMC_ENTITY_OK;
}

int api_entity_despawn(void* host, int32_t entity_id) {
  if (host == nullptr || entity_id <= 0)
    return PMC_ENTITY_INVALID;
  EntityDespawner write;
  {
    Host::Impl& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    write = impl.entity_despawn;
  }
  if (!write)
    return PMC_ENTITY_UNSUPPORTED;
  try {
    return write(entity_id);
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] entity despawn threw");
    return PMC_ENTITY_REFUSED;
  }
}

int api_entity_damage(void* host, int32_t entity_id, float amount) {
  if (host == nullptr || entity_id <= 0 || !std::isfinite(amount) || amount <= 0.0f)
    return PMC_ENTITY_INVALID;
  EntityDamager write;
  {
    Host::Impl& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    write = impl.entity_damage;
  }
  if (!write)
    return PMC_ENTITY_UNSUPPORTED;
  try {
    return write(entity_id, amount);
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] entity damage threw");
    return PMC_ENTITY_REFUSED;
  }
}

int api_entity_teleport(void* host, int32_t entity_id, double x, double y, double z) {
  if (host == nullptr || entity_id <= 0 || !std::isfinite(x) || !std::isfinite(y) ||
      !std::isfinite(z))
    return PMC_ENTITY_INVALID;
  EntityTeleporter write;
  {
    Host::Impl& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    write = impl.entity_teleport;
  }
  if (!write)
    return PMC_ENTITY_UNSUPPORTED;
  try {
    return write(entity_id, x, y, z);
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] entity teleport threw");
    return PMC_ENTITY_REFUSED;
  }
}

int api_inventory_get(void* host, const char* player, int32_t slot, pmc_item* out) {
  if (host == nullptr || out == nullptr || out->struct_size < sizeof(pmc_item))
    return PMC_INVENTORY_OUT_OF_RANGE;
  if (player == nullptr)
    return PMC_INVENTORY_NO_PLAYER;
  InventoryReader read;
  {
    Host::Impl& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    read = impl.inventory_read;
  }
  if (!read)
    return PMC_INVENTORY_NO_PLAYER;
  ItemView view;
  int result = PMC_INVENTORY_NO_PLAYER;
  try {
    result = read(player, slot, &view);
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] inventory read threw");
    return PMC_INVENTORY_NO_PLAYER;
  }
  if (result != PMC_INVENTORY_OK)
    return result;
  out->item = view.item;
  out->count = view.count;
  out->damage = view.damage;
  out->max_stack_size = view.max_stack_size;
  copy_text(out->name, sizeof(out->name), view.name);
  return PMC_INVENTORY_OK;
}

int api_inventory_set(void* host, const char* player, int32_t slot, const char* item,
                      int32_t count) {
  if (host == nullptr || player == nullptr)
    return PMC_INVENTORY_NO_PLAYER;
  InventoryWriter write;
  {
    Host::Impl& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    write = impl.inventory_write;
  }
  if (!write)
    return PMC_INVENTORY_NO_PLAYER;
  try {
    // A null item is only meaningful for a clear (count 0); the engine rejects
    // it for a real stack the same way it rejects an unknown name.
    return write(player, slot, item != nullptr ? item : "", count);
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] inventory write threw");
    return PMC_INVENTORY_WRITE_FAILED;
  }
}

int api_inventory_stack_get(void* host, const char* player, int32_t slot,
                            pmc_item_stack* out, pmc_item_enchantment* enchantments,
                            uint32_t capacity) {
  if (!host || !player || !*player || !out || out->struct_size < sizeof(*out) ||
      capacity > 32 || (capacity && !enchantments) || slot < 0 || slot > 40)
    return PMC_STACK_INVALID;
  StackReader read;
  {
    auto& impl = impl_of(host);
    std::lock_guard<std::mutex> lock(impl.mutex);
    read = impl.inventory_stack_read;
  }
  if (!read)
    return PMC_STACK_NO_PLAYER;
  StackView view;
  try {
    const int result = read(player, slot, &view);
    if (result != PMC_STACK_APPLIED)
      return result;
  } catch (...) {
    return PMC_STACK_FAILED;
  }
  if (view.enchantments.size() > 32 || view.name.size() >= sizeof(out->name))
    return PMC_STACK_FAILED;
  for (const auto& entry : view.enchantments)
    if (entry.name.size() >= sizeof(pmc_item_enchantment::name))
      return PMC_STACK_FAILED;
  pmc_item_stack result{};
  result.struct_size = sizeof(result);
  result.item = view.item;
  result.count = view.count;
  result.damage = view.damage;
  result.max_stack_size = view.max_stack_size;
  // Other plugins continue to see the canonical vanilla item.
  if (tls_current && !view.variant_id.empty()) {
    const auto prefix = tls_current->name + ":";
    if (view.variant_id.starts_with(prefix)) {
      const auto& variants = tls_current->manifest.variants;
      const auto it = variants.find(view.variant_id.substr(prefix.size()));
      if (it != variants.end() && it->second.base == view.name)
        view.name = view.variant_id;
    }
  }
  copy_text(result.name, sizeof(result.name), view.name);
  result.revision = view.revision;
  result.enchantment_count = static_cast<uint32_t>(view.enchantments.size());
  *out = result;
  if (capacity < view.enchantments.size())
    return PMC_STACK_BUFFER_TOO_SMALL;
  for (size_t i = 0; i < view.enchantments.size(); ++i) {
    pmc_item_enchantment entry{};
    copy_text(entry.name, sizeof(entry.name), view.enchantments[i].name);
    entry.level = view.enchantments[i].level;
    enchantments[i] = entry;
  }
  return PMC_STACK_APPLIED;
}

int api_inventory_stack_replace(void* host, const char* player, int32_t slot,
                                const pmc_item_stack* stack,
                                const pmc_item_enchantment* enchantments,
                                uint32_t count, uint64_t* receipt_id) {
  if (!host || !player || !*player || !stack || stack->struct_size < sizeof(*stack) ||
      !receipt_id || slot < 0 || slot > 40 || count > 32 || (count && !enchantments) ||
      stack->enchantment_count != count || !std::memchr(stack->name, 0, sizeof(stack->name)))
    return PMC_STACK_INVALID;
  if (!tls_current || !tls_current->enabled.load() || !tls_current->dispatch_ready.load())
    return PMC_STACK_FAILED;
  StackView view;
  view.name = stack->name;
  const auto prefix = tls_current->name + ":";
  if (view.name.starts_with(prefix)) {
    const auto& variants = tls_current->manifest.variants;
    const auto it = variants.find(view.name.substr(prefix.size()));
    if (it != variants.end()) {
      view.variant_id = view.name;
      view.variant_label = it->second.label;
      view.name = it->second.base;
    }
  }
  view.count = stack->count;
  view.damage = stack->damage;
  view.revision = stack->revision;
  for (uint32_t i = 0; i < count; ++i) {
    if (!std::memchr(enchantments[i].name, 0, sizeof(enchantments[i].name)))
      return PMC_STACK_INVALID;
    view.enchantments.push_back({enchantments[i].name, enchantments[i].level});
  }
  auto& impl = impl_of(host);
  StackWriter write;
  auto receipt = std::make_shared<StackReceipt>();
  uint64_t id;
  {
    std::lock_guard<std::mutex> lock(impl.mutex);
    const auto owned = std::count_if(impl.stack_receipts.begin(), impl.stack_receipts.end(),
                                    [](const auto& entry) { return entry.owner == tls_current; });
    if (owned >= 128)
      return PMC_STACK_LIMIT;
    write = impl.inventory_stack_write;
    if (!write)
      return PMC_STACK_NO_PLAYER;
    id = impl.next_stack_receipt++;
    impl.stack_receipts.push_back({id, tls_current, receipt});
  }
  int result;
  try {
    result = write(player, slot, view, receipt);
  } catch (...) {
    result = PMC_STACK_FAILED;
  }
  if (result != PMC_STACK_PENDING) {
    {
      std::lock_guard<std::mutex> receipt_lock(receipt->mutex);
      receipt->status.store(PMC_STACK_CANCELLED);
    }
    std::lock_guard<std::mutex> lock(impl.mutex);
    impl.stack_receipts.erase(std::remove_if(impl.stack_receipts.begin(), impl.stack_receipts.end(),
                                           [id](const auto& entry) { return entry.id == id; }),
                              impl.stack_receipts.end());
    return result;
  }
  *receipt_id = id;
  return PMC_STACK_PENDING;
}

int api_inventory_stack_status(void* host, uint64_t id, int consume) {
  if (!host || !tls_current || (consume != 0 && consume != 1))
    return PMC_STACK_INVALID;
  auto& impl = impl_of(host);
  std::lock_guard<std::mutex> lock(impl.mutex);
  const auto found = std::find_if(impl.stack_receipts.begin(), impl.stack_receipts.end(),
                                 [id](const auto& entry) {
                                   return entry.id == id && entry.owner == tls_current;
                                 });
  if (found == impl.stack_receipts.end())
    return PMC_STACK_UNKNOWN_RECEIPT;
  const auto receipt = found->receipt;
  std::lock_guard<std::mutex> receipt_lock(receipt->mutex);
  int status = receipt->status.load();
  if (status == PMC_STACK_PENDING) {
    const auto session = receipt->session.lock();
    if (!session || !session->load())
      status = PMC_STACK_NO_PLAYER;
  }
  if (consume && status != PMC_STACK_PENDING)
    impl.stack_receipts.erase(found);
  return status;
}

} // namespace

// ---- loading ----------------------------------------------------------------

LoadedPlugin* Host::Impl::load_one(const std::filesystem::path& dir, const Manifest& manifest,
                                    LoadedPlugin* replaces,
                                    const std::filesystem::path& replacement_library,
                                    const SealedPluginInfo* sealed) {
  std::string resolve_error;
  const std::filesystem::path source_library =
      replacement_library.empty() ? resolve_library(dir, manifest.library, &resolve_error)
                                  : replacement_library;
  if (source_library.empty()) {
    mc::log::error("plugins: ", manifest.name, ": ",
                   resolve_error.empty()
                       ? "cannot find library '" + manifest.library + "' in " + dir.string()
                       : resolve_error);
    ++failed;
    return nullptr;
  }
  std::vector<uint8_t> module_bytes;
  std::string module_error;
  constexpr std::size_t kMaxModuleBytes = 256ull * 1024 * 1024;
  if (!read_module_no_follow(source_library, kMaxModuleBytes, &module_bytes, &module_error)) {
    mc::log::error("plugins: ", manifest.name, ": ", module_error);
    ++failed;
    return nullptr;
  }
  if (sealed != nullptr && sealed->sealed) {
    if (sealed->module_sha256.empty() || module_bytes.size() != sealed->module_size ||
        plugin_sha256_hex(module_bytes) != sealed->module_sha256) {
      mc::log::error("plugins: ", manifest.name,
                     ": sealed module content changed after package verification");
      ++failed;
      return nullptr;
    }
  }
  std::filesystem::path staged_library;
  StagedFileHandle staged_handle = kInvalidStagedFileHandle;
  if (!write_private_module_copy(source_library, module_bytes, &staged_library, &module_error,
                                 &staged_handle)) {
    mc::log::error("plugins: ", manifest.name, ": ", module_error);
    ++failed;
    return nullptr;
  }
  StagedModuleCleanup staged_cleanup{staged_library, staged_handle};
  const std::filesystem::path library = staged_library;
  auto process = worker::create(api);
  LibraryHandle handle = nullptr;
  const pmc_plugin* descriptor = nullptr;
  if (process) {
    try {
      descriptor = process->open(library, manifest.entry);
    } catch (const std::exception& e) {
      mc::log::error("plugins: ", manifest.name, ": load failed: ", e.what());
      ++failed;
      return nullptr;
    }
  } else {
    std::string why_load;
    handle = open_library(library, &why_load);
    if (handle == nullptr) {
      mc::log::error("plugins: ", manifest.name, ": load failed: ", why_load);
      ++failed;
      return nullptr;
    }
    using EntryFn = const pmc_plugin* (*)();
    std::string why_symbol;
    const LibrarySymbol raw = library_symbol(handle, manifest.entry.c_str(), &why_symbol);
    const EntryFn entry = raw != nullptr ? symbol_as<EntryFn>(raw) : nullptr;
    if (entry == nullptr) {
      mc::log::error("plugins: ", manifest.name, ": no '", manifest.entry, "' symbol in ",
                     library.string(), ": ", why_symbol);
      close_library(handle);
      ++failed;
      return nullptr;
    }
    try {
      descriptor = entry();
    } catch (...) {
      mc::log::error("plugins: ", manifest.name, ": ", manifest.entry, " threw");
      close_library(handle);
      ++failed;
      return nullptr;
    }
  }
  if (descriptor == nullptr) {
    mc::log::error("plugins: ", manifest.name, ": ", manifest.entry, " returned null");
    close_library(handle);
    ++failed;
    return nullptr;
  }
  // `struct_size` is the only field that can be read before validating the
  // descriptor. In particular, do not read `abi_version` or `name` before
  // confirming those bytes are present.
  uint32_t descriptor_size = 0;
  std::memcpy(&descriptor_size, descriptor, sizeof(descriptor_size));
  constexpr std::size_t descriptor_header_size =
      offsetof(pmc_plugin, name) + sizeof(((pmc_plugin*)nullptr)->name);
  if (descriptor_size < descriptor_header_size) {
    mc::log::error("plugins: ", manifest.name, ": descriptor struct_size ", descriptor_size,
                   " is too small to contain the ABI version and plugin name");
    close_library(handle);
    ++failed;
    return nullptr;
  }

  // Older ABI-compatible descriptors may end before newer optional lifecycle
  // callbacks. Copy only the declared prefix into zero-initialized storage, so
  // absent trailing callbacks read as null and no access extends beyond the
  // plugin's descriptor object. A prefix ending inside a pointer must leave
  // that entire field null rather than manufacture a partial address. Ignore
  // any future appended fields.
  pmc_plugin descriptor_snapshot{};
  std::size_t complete_prefix = descriptor_header_size;
#define PMC_DESCRIPTOR_COMPLETE_FIELD(field)                                  \
  if (descriptor_size >= offsetof(pmc_plugin, field) +                         \
                             sizeof(descriptor_snapshot.field))              \
    complete_prefix = offsetof(pmc_plugin, field) +                           \
                      sizeof(descriptor_snapshot.field)
  PMC_DESCRIPTOR_COMPLETE_FIELD(version);
  PMC_DESCRIPTOR_COMPLETE_FIELD(author);
  PMC_DESCRIPTOR_COMPLETE_FIELD(description);
  PMC_DESCRIPTOR_COMPLETE_FIELD(on_load);
  PMC_DESCRIPTOR_COMPLETE_FIELD(on_enable);
  PMC_DESCRIPTOR_COMPLETE_FIELD(on_disable);
  PMC_DESCRIPTOR_COMPLETE_FIELD(on_unload);
#undef PMC_DESCRIPTOR_COMPLETE_FIELD
  std::memcpy(&descriptor_snapshot, descriptor, complete_prefix);
  descriptor = &descriptor_snapshot;
  if (descriptor->abi_version != PMC_PLUGIN_ABI_VERSION) {
    mc::log::error("plugins: ", manifest.name, ": descriptor says ABI ", descriptor->abi_version,
                   " but this engine is ABI ", PMC_PLUGIN_ABI_VERSION);
    close_library(handle);
    ++failed;
    return nullptr;
  }
  if (descriptor->name == nullptr || manifest.name != descriptor->name) {
    mc::log::error("plugins: ", manifest.name, ": descriptor name '",
                   descriptor->name != nullptr ? descriptor->name : "(null)",
                   "' does not match the manifest");
    close_library(handle);
    ++failed;
    return nullptr;
  }
  {
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto& existing : plugins) {
      if (existing.get() != replaces && existing->name == descriptor->name) {
        mc::log::error("plugins: ", manifest.name, ": already loaded from ", existing->dir);
        close_library(handle);
        ++failed;
        return nullptr;
      }
    }
  }

  auto plugin = std::make_unique<LoadedPlugin>();
  plugin->replaces = replaces;
  plugin->dispatch_ready.store(replaces == nullptr);
  plugin->temporary_library = staged_library;
  staged_cleanup.keep = true;
  plugin->name = manifest.name;
  plugin->version = manifest.version;
  if (sealed != nullptr && sealed->sealed) {
    plugin->sealed = true;
    plugin->package_id = sealed->package_id;
    plugin->package_version = sealed->package_version;
  }
  plugin->descriptor_version = descriptor->version != nullptr ? descriptor->version : "";
  plugin->dir = dir.string();
  plugin->library = library.string();
  plugin->handle = handle;
  plugin->data = process.get();
  plugin->process = std::move(process);
  if (plugin->process) {
    plugin->process->on_failure = [this, owner = plugin.get()] {
      owner->worker_failed.store(true);
      owner->dispatch_ready.store(false);
      async_cv.notify_all();
    };
  }
  plugin->descriptor_storage = descriptor_snapshot;
  plugin->descriptor = &plugin->descriptor_storage;
  plugin->manifest = manifest;
  for (const auto& dependency : manifest.depends)
    plugin->depends.push_back(dependency.name);

  // The ABI's `data_dir` promise: a real directory, absolute, before on_load
  // can ask for it. A plugin that cannot get one is refused rather than handed
  // a path it cannot use.
  std::error_code abs_ec;
  const std::filesystem::path absolute_data = std::filesystem::absolute(dir / "data", abs_ec);
  plugin->data_dir = (abs_ec ? dir / "data" : absolute_data).string();
  std::error_code data_ec;
  std::filesystem::create_directories(plugin->data_dir, data_ec);
  if (data_ec) {
    mc::log::error("plugins: ", plugin->name, ": cannot create data directory ", plugin->data_dir,
                   ": ", data_ec.message());
    close_library(handle);
    ++failed;
    return nullptr;
  }

  std::string config_why;
  if (!read_config(std::filesystem::path(plugin->data_dir), &plugin->config,
                   &config_why, &plugin->config_path, &plugin->config_is_json)) {
    mc::log::error("plugins: ", plugin->name, ": ", config_why);
    close_library(handle);
    ++failed;
    return nullptr;
  }

  if (descriptor->on_load != nullptr) {
    current.store(plugin.get());
    int rc = 0;
    {
      ScopedCurrent scope(plugin.get());
      ScopedRegistration registration_scope(plugin.get());
      try {
        rc = descriptor->on_load(&api, &plugin->data);
      } catch (const std::exception& e) {
        mc::log::error("plugins: ", plugin->name, ": on_load threw: ", e.what());
        rc = 1;
      } catch (...) {
        mc::log::error("plugins: ", plugin->name, ": on_load threw");
        rc = 1;
      }
    }
    current.store(nullptr);
    if (rc != 0) {
      mc::log::error("plugins: ", plugin->name, ": on_load refused the plugin (", rc, ")");
      // on_load may have registered listeners, commands or scheduled work
      // before it refused (or threw). Refuse new callbacks first, then wait
      // only for this owner's active calls while its module is still mapped.
      {
        std::lock_guard<std::mutex> lock(plugin->state_mutex);
        plugin->retiring = true;
      }
      {
        std::unique_lock<std::mutex> lock(plugin->state_mutex);
        plugin->idle_cv.wait(lock, [&] { return plugin->active == 0; });
      }
      purge_async_owner(plugin.get());
      // Registrations must be gone before the module is closed, or the next
      // event would call into unmapped code.
      purge_owner(plugin.get());
      close_library(handle);
      plugin->handle = nullptr;
      plugin->release_retired_config();
      plugin->remove_temporary_library();
      // A callback snapshot or dequeued async task may still be about to
      // inspect retiring. Preserve bookkeeping after closing the module.
      {
        std::lock_guard<std::mutex> lock(mutex);
        retired_plugins.push_back(std::move(plugin));
      }
      ++failed;
      return nullptr;
    }
  }

  std::size_t listeners = 0;
  std::size_t commands = 0;
  {
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto& bucket : this->listener_buckets)
      for (const Listener& listener : bucket)
        if (listener.owner == plugin.get())
          ++listeners;
    for (const Command& command : this->commands)
      if (command.owner == plugin.get())
        ++commands;
    plugins.push_back(std::move(plugin));
  }
  const LoadedPlugin& loaded = *plugins.back();
  mc::log::info("plugins: loaded ", loaded.name, " ", loaded.version, " (", commands, " command",
                commands == 1 ? "" : "s", ", ", listeners, " listener", listeners == 1 ? "" : "s",
                ") from ", loaded.library);
  return plugins.back().get();
}

bool Host::Impl::enable_one(LoadedPlugin& plugin) {
  if (plugin.enabled)
    return true;
  if (plugin.descriptor == nullptr || plugin.descriptor->on_enable == nullptr) {
    // A missing optional callback is a successful no-op. Mark the plugin as
    // enabled so dependents and loaded_plugins() observe the same lifecycle
    // state as plugins whose callback returned normally.
    plugin.enabled = true;
    mc::log::info("plugins: enabled ", plugin.name);
    return true;
  }
  bool enable_failed = false;
  current.store(&plugin);
  {
    ScopedCurrent scope(&plugin);
    try {
      plugin.descriptor->on_enable(plugin.data);
    } catch (const std::exception& e) {
      mc::log::error("plugins: ", plugin.name, ": on_enable threw: ", e.what());
      enable_failed = true;
    } catch (...) {
      mc::log::error("plugins: ", plugin.name, ": on_enable threw");
      enable_failed = true;
    }
  }
  current.store(nullptr);
  if (enable_failed) {
    mc::log::error("plugins: ", plugin.name,
                   ": on_enable failed; rolling back registrations and unloading the plugin");
    {
      std::lock_guard<std::mutex> lock(plugin.state_mutex);
      plugin.retiring = true;
    }
    {
      std::unique_lock<std::mutex> lock(plugin.state_mutex);
      plugin.idle_cv.wait(lock, [&plugin] { return plugin.active == 0; });
    }
    purge_async_owner(&plugin);
    // on_enable may have partially initialized resources. Run the matching
    // cleanup callbacks while the module is mapped, then purge every registry
    // entry (including registrations made by cleanup) before closing it.
    plugin.enabled = true;
    disable_and_unload(plugin);
    purge_owner(&plugin);
    if (plugin.handle != nullptr)
      close_library(plugin.handle);
    plugin.handle = nullptr;
    plugin.release_retired_config();
    plugin.remove_temporary_library();
    {
      std::lock_guard<std::mutex> lock(mutex);
      for (auto it = plugins.begin(); it != plugins.end(); ++it) {
        if (it->get() == &plugin) {
          retired_plugins.push_back(std::move(*it));
          plugins.erase(it);
          break;
        }
      }
    }
    ++failed;
    return false;
  }
  plugin.enabled = true;
  mc::log::info("plugins: enabled ", plugin.name);
  return true;
}

void Host::Impl::pump(uint64_t ticks) {
  OperationLease operation(*this);
  if (!operation.entered)
    return;
  const uint64_t at = now.fetch_add(ticks) + ticks;
  struct Due {
    uint64_t id;
    pmc_task_fn fn;
    void* data;
    LoadedPlugin* owner;
  };
  std::vector<Due> due;
  {
    std::lock_guard<std::mutex> lock(mutex);
    for (Task& task : tasks) {
      if (task.cancelled || task.due > at || !task.owner->dispatch_ready.load())
        continue;
      due.push_back(Due{task.id, task.fn, task.data, task.owner});
      if (task.repeat > 0) {
        // A task more than one interval overdue runs once and reschedules from
        // the moment it actually ran, rather than firing on every pump until
        // it catches up (the documented scheduler behavior).
        const uint64_t next = task.due + task.repeat;
        task.due = next <= at ? at + task.repeat : next;
      }
    }
  }
  for (const Due& run : due) {
    // A callback earlier in this same batch may cancel a task that was already
    // copied into `due`. Re-check the live task record immediately before
    // dispatch so cancellation has the documented effect even when both tasks
    // share a tick. Keep the lock out of plugin code and tolerate a task that
    // was removed by a concurrent owner purge.
    {
      std::lock_guard<std::mutex> lock(mutex);
      const auto found = std::find_if(tasks.begin(), tasks.end(),
                                     [&run](const Task& task) { return task.id == run.id; });
      if (found == tasks.end() || found->cancelled)
        continue;
    }
    CallGuard guard(run.owner);
    if (!guard.entered())
      continue;
    ScopedCurrent scope(run.owner);
    try {
      run.fn(run.data);
    } catch (const std::exception& e) {
      mc::log::error("plugins: [", current_name(), "] task threw: ", e.what());
    } catch (...) {
      mc::log::error("plugins: [", current_name(), "] task threw");
    }
    // Retire a one-shot only after its callback has had a chance to run. This
    // leaves a live record for same-tick cancellation checks while preventing
    // it from being dispatched again on a later pump. A callback may already
    // have canceled itself, in which case this is a no-op.
    {
      std::lock_guard<std::mutex> lock(mutex);
      const auto found = std::find_if(tasks.begin(), tasks.end(),
                                     [&run](const Task& task) { return task.id == run.id; });
      if (found != tasks.end() && found->repeat == 0)
        found->cancelled = true;
    }
  }
  {
    std::lock_guard<std::mutex> lock(mutex);
    tasks.erase(
        std::remove_if(tasks.begin(), tasks.end(), [](const Task& task) { return task.cancelled; }),
        tasks.end());
  }
}

void Host::Impl::async_loop() {
  for (;;) {
    AsyncTask task;
    {
      std::unique_lock<std::mutex> lock(async_mutex);
      auto runnable = [](const AsyncTask& queued) {
        if (queued.cancelled || queued.owner->dispatch_ready.load() || queued.owner->worker_failed.load())
          return true;
        std::lock_guard<std::mutex> state_lock(queued.owner->state_mutex);
        return queued.owner->retiring;
      };
      async_cv.wait(lock, [&] {
        return async_stop || std::any_of(async_tasks.begin(), async_tasks.end(), runnable);
      });
      auto next = std::find_if(async_tasks.begin(), async_tasks.end(), runnable);
      if (next == async_tasks.end()) {
        if (async_stop)
          return;
        continue;
      }
      task = std::move(*next);
      async_tasks.erase(next);
      if (task.cancelled) {
        if (async_tasks.empty() && !async_running)
          async_idle_cv.notify_all();
        continue;
      }
      async_running = true;
    }
    {
      CallGuard guard(task.owner);
      if (guard.entered()) {
        ScopedCurrent scope(task.owner);
        try {
          task.fn(task.data);
        } catch (const std::exception& e) {
          mc::log::error("plugins: [", current_name(), "] async task threw: ", e.what());
        } catch (...) {
          mc::log::error("plugins: [", current_name(), "] async task threw");
        }
      }
    }
    {
      std::lock_guard<std::mutex> lock(async_mutex);
      async_running = false;
      if (async_tasks.empty())
        async_idle_cv.notify_all();
    }
  }
}

void Host::Impl::drain_async() {
  {
    std::lock_guard<std::mutex> lock(async_mutex);
    async_accepting = false;
  }
  std::unique_lock<std::mutex> lock(async_mutex);
  async_idle_cv.wait(lock, [&] { return async_tasks.empty() && !async_running; });
  async_accepting = true;
}

void Host::Impl::stop_async() {
  if (!async_worker.joinable())
    return;
  {
    std::lock_guard<std::mutex> lock(async_mutex);
    async_accepting = false;
  }
  {
    std::unique_lock<std::mutex> lock(async_mutex);
    async_idle_cv.wait(lock, [&] { return async_tasks.empty() && !async_running; });
    async_stop = true;
  }
  async_cv.notify_all();
  async_worker.join();
  async_stop = false;
  async_accepting = true;
}

Host::Impl::~Impl() {
  stop_async();
}

// ---- the Host surface -------------------------------------------------------

Host::Host() : impl_(new Impl()) {
  impl_->api.struct_size = sizeof(pmc_host_api);
  impl_->api.abi_version = PMC_PLUGIN_ABI_VERSION;
  impl_->api.host = impl_.get();
  impl_->api.log = &api_log;
  impl_->api.on = &api_on;
  impl_->api.command = &api_command;
  impl_->api.reply = &api_reply;
  impl_->api.schedule = &api_schedule;
  impl_->api.cancel = &api_cancel;
  impl_->api.tick_count = &api_tick_count;
  impl_->api.server_version = &api_server_version;
  impl_->api.player_get = &api_player_get;
  impl_->api.world_block = &api_world_block;
  impl_->api.world_biome = &api_world_biome;
  impl_->api.world_set_block = &api_world_set_block;
  impl_->api.entities = &api_entities;
  impl_->api.inventory_get = &api_inventory_get;
  impl_->api.inventory_set = &api_inventory_set;
  impl_->api.entity_despawn = &api_entity_despawn;
  impl_->api.entity_damage = &api_entity_damage;
  impl_->api.entity_teleport = &api_entity_teleport;
  impl_->api.entity_get = &api_entity_get;
  impl_->api.entity_find = &api_entity_find;
  impl_->api.data_dir = &api_data_dir;
  impl_->api.config_string = &api_config_string;
  impl_->api.config_int = &api_config_int;
  impl_->api.config_bool = &api_config_bool;
  impl_->api.config_set_string = &api_config_set_string;
  impl_->api.config_set_int = &api_config_set_int;
  impl_->api.config_set_bool = &api_config_set_bool;
  impl_->api.config_json = &api_config_json;
  impl_->api.config_set_json = &api_config_set_json;
  impl_->api.schedule_async = &api_schedule_async;
  impl_->api.command_level = &api_command_level;
  impl_->api.player_op_level = &api_player_op_level;
  impl_->api.world_time = &api_world_time;
  impl_->api.world_set_time = &api_world_set_time;
  impl_->api.world_weather = &api_world_weather;
  impl_->api.world_set_weather = &api_world_set_weather;
  impl_->api.player_message = &api_player_message;
  impl_->api.broadcast = &api_broadcast;
  impl_->api.player_count = &api_player_count;
  impl_->api.player_set_gamemode = &api_player_set_gamemode;
  impl_->api.player_set_health = &api_player_set_health;
  impl_->api.player_set_food = &api_player_set_food;
  impl_->api.permission_register = &api_permission_register;
  impl_->api.player_has_permission = &api_player_has_permission;
  impl_->api.command_permission = &api_command_permission;
  impl_->api.command_suggestions = &api_command_suggestions;
  impl_->api.inventory_stack_get = &api_inventory_stack_get;
  impl_->api.inventory_stack_replace = &api_inventory_stack_replace;
  impl_->api.inventory_stack_status = &api_inventory_stack_status;
  impl_->api.command_tree = &api_command_tree;
}

void Host::set_accessors(PlayerLookup player, BlockLookup block) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->player_lookup = std::move(player);
  impl_->block_lookup = std::move(block);
}

void Host::set_writer(BlockWriter block) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->block_writer = std::move(block);
}

void Host::set_entities(EntityLookup entities) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->entity_lookup = std::move(entities);
}

void Host::set_entity_getter(EntityGetter getter) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->entity_get = std::move(getter);
}

void Host::set_entity_finder(EntityFinder finder) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->entity_find = std::move(finder);
}

void Host::set_entity_writes(EntityDespawner despawn, EntityDamager damage,
                             EntityTeleporter teleport) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->entity_despawn = std::move(despawn);
  impl_->entity_damage = std::move(damage);
  impl_->entity_teleport = std::move(teleport);
}

void Host::set_inventory(InventoryReader read, InventoryWriter write) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->inventory_read = std::move(read);
  impl_->inventory_write = std::move(write);
}

void Host::set_inventory_stacks(StackReader read, StackWriter write) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->inventory_stack_read = std::move(read);
  impl_->inventory_stack_write = std::move(write);
}

void Host::set_op_levels(OpLevelLookup levels) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->op_level = std::move(levels);
}

void Host::set_permission_provider(PermissionProvider provider) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->permission_provider = std::move(provider);
}

void Host::set_world_state(WorldTime time, WorldTimeSetter set_time, WeatherReader weather,
                           WeatherSetter set_weather) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->world_time = std::move(time);
  impl_->world_time_setter = std::move(set_time);
  impl_->weather_reader = std::move(weather);
  impl_->weather_setter = std::move(set_weather);
}

void Host::set_messaging(PlayerMessenger message, Broadcaster broadcast, PlayerCounter count) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->message_player = std::move(message);
  impl_->broadcast_message = std::move(broadcast);
  impl_->player_counter = std::move(count);
}

void Host::set_player_state(PlayerGamemodeSetter gamemode, PlayerHealthSetter health,
                            PlayerFoodSetter food) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->player_gamemode = std::move(gamemode);
  impl_->player_health = std::move(health);
  impl_->player_food = std::move(food);
}

void Host::set_trusted_mod_keys(std::vector<std::filesystem::path> keys) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->trusted_mod_keys = std::move(keys);
}

Host::~Host() {
  unload_all();
}

bool Host::load_directory(const std::string& dir, std::string* error) {
  if (dir.empty())
    return true;
  Impl::OperationLease operation(*impl_, true);
  if (!operation.entered) {
    if (error != nullptr)
      *error = "plugins: host is shutting down";
    return false;
  }
  const std::filesystem::path root(dir);
  std::error_code ec;
  const auto root_status = std::filesystem::symlink_status(root, ec);
  if (ec || !std::filesystem::is_directory(root_status) ||
      std::filesystem::is_symlink(root_status)) {
    if (error != nullptr)
      *error = "plugins: " + dir + " is not a regular directory";
    return false;
  }
  std::vector<std::filesystem::path> candidates;
  const auto root_manifest_status =
      std::filesystem::symlink_status(root / kManifestName, ec);
  if (!ec && std::filesystem::is_regular_file(root_manifest_status) &&
      !std::filesystem::is_symlink(root_manifest_status)) {
    candidates.push_back(root);
  } else {
    ec.clear();
    for (const auto& entry : std::filesystem::directory_iterator(root, ec)) {
      std::error_code entry_ec;
      const auto entry_status = entry.symlink_status(entry_ec);
      if (entry_ec || std::filesystem::is_symlink(entry_status) ||
          !std::filesystem::is_directory(entry_status))
        continue;
      candidates.push_back(entry.path());
    }
    if (ec) {
      if (error != nullptr)
        *error = "plugins: cannot read " + dir + ": " + ec.message();
      return false;
    }
    std::sort(candidates.begin(), candidates.end());
  }
  std::vector<std::filesystem::path> trusted_mod_keys;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    trusted_mod_keys = impl_->trusted_mod_keys;
  }

  struct Candidate {
    std::filesystem::path dir;
    Manifest manifest;
    SealedPluginInfo sealed;
  };
  std::vector<Candidate> found;
  std::unordered_map<std::string, std::size_t> by_name;
  std::unordered_map<std::string, std::size_t> by_package;
  std::unordered_map<std::string, std::string> dev_available;
  std::unordered_map<std::string, std::string> sealed_available;
  std::unordered_set<std::string> loaded_runtime_names;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (const auto& plugin : impl_->plugins) {
      loaded_runtime_names.insert(plugin->name);
      if (plugin->sealed)
        sealed_available[plugin->package_id] = plugin->package_version;
      else
        dev_available[plugin->name] = plugin->descriptor_version;
    }
  }
  for (const std::filesystem::path& candidate : candidates) {
    {
      std::error_code manifest_ec;
      const auto manifest_status =
          std::filesystem::symlink_status(candidate / kManifestName, manifest_ec);
      if (manifest_ec || !std::filesystem::is_regular_file(manifest_status) ||
          std::filesystem::is_symlink(manifest_status))
        continue;
    }
    Manifest manifest;
    std::string why;
    if (!read_manifest(candidate / kManifestName, &manifest, &why)) {
      mc::log::error("plugins: ", why);
      ++impl_->failed;
      continue;
    }
    if (manifest.api != PMC_PLUGIN_ABI_VERSION) {
      mc::log::error("plugins: ", manifest.name, " wants ABI ", manifest.api,
                     " but this engine is ABI ", PMC_PLUGIN_ABI_VERSION);
      ++impl_->failed;
      continue;
    }
    SealedPluginInfo sealed;
    if (!read_sealed_info(candidate, &manifest, &sealed, &why, trusted_mod_keys)) {
      mc::log::error("plugins: ", manifest.name, ": ", why);
      ++impl_->failed;
      continue;
    }
    if (loaded_runtime_names.count(manifest.name) != 0) {
      mc::log::error("plugins: ", manifest.name, ": already loaded");
      ++impl_->failed;
      continue;
    }
    if (by_name.count(manifest.name) != 0) {
      mc::log::error("plugins: ", manifest.name, ": another plugin in ", root.string(),
                     " uses the same name");
      ++impl_->failed;
      continue;
    }
    if (sealed.sealed) {
      if (sealed_available.count(sealed.package_id) != 0 || by_package.count(sealed.package_id) != 0) {
        mc::log::error("plugins: ", manifest.name, ": duplicate sealed package id ",
                       sealed.package_id);
        ++impl_->failed;
        continue;
      }
      by_package.emplace(sealed.package_id, found.size());
    }
    by_name.emplace(manifest.name, found.size());
    found.push_back(Candidate{candidate, std::move(manifest), std::move(sealed)});
  }

  // Depth-first topological sort. Sealed plugins resolve dependencies in the
  // sealed package-id map using signed mod.json/marker versions. Development
  // plugins resolve runtime names in the separate descriptor-version map.
  // Neither map falls back to the other.
  std::vector<int> state(found.size(), 0);
  std::vector<int> stack;
  std::vector<std::size_t> order;
  std::function<bool(std::size_t)> visit = [&](std::size_t index) -> bool {
    if (state[index] == 2)
      return true;
    if (state[index] == 3)
      return false;
    if (state[index] == 1) {
      std::string cycle;
      auto at = std::find(stack.begin(), stack.end(), static_cast<int>(index));
      for (; at != stack.end(); ++at)
        cycle += found[static_cast<std::size_t>(*at)].manifest.name + " -> ";
      cycle += found[index].manifest.name;
      mc::log::error("plugins: dependency cycle: ", cycle, " (all refused)");
      state[index] = 3;
      return false;
    }
    state[index] = 1;
    stack.push_back(static_cast<int>(index));
    const bool sealed_plugin = found[index].sealed.sealed;
    for (const auto& dependency : found[index].manifest.depends) {
      if (sealed_plugin) {
        const auto target = by_package.find(dependency.name);
        if (target == by_package.end()) {
          const auto already = sealed_available.find(dependency.name);
          if (already != sealed_available.end()) {
            if (!dependency.range.empty()) {
              std::string why;
              if (!mc::modapi::manifest_version_in_range(dependency.range, already->second, true,
                                                         &why)) {
                mc::log::error("plugins: ", found[index].manifest.name,
                               " depends on sealed package '", dependency.name, " ",
                               dependency.range, "', but loaded package version ",
                               already->second, " is incompatible: ", why);
                state[index] = 3;
                stack.pop_back();
                return false;
              }
            }
            continue;
          }
          mc::log::error("plugins: ", found[index].manifest.name, " depends on sealed package '",
                         dependency.name, "', which is not present");
          state[index] = 3;
          stack.pop_back();
          return false;
        }
        if (!visit(target->second)) {
          mc::log::error("plugins: ", found[index].manifest.name,
                         " depends on sealed package '", dependency.name, "', which was refused");
          state[index] = 3;
          stack.pop_back();
          return false;
        }
      } else {
        auto target = by_name.find(dependency.name);
        if (target != by_name.end() && found[target->second].sealed.sealed)
          target = by_name.end(); // no fallback from dev name to sealed package
        if (target == by_name.end()) {
          const auto already = dev_available.find(dependency.name);
          if (already != dev_available.end()) {
            if (!dependency.range.empty()) {
              std::string why;
              if (!version_satisfies(already->second, dependency.range, &why)) {
                mc::log::error("plugins: ", found[index].manifest.name, " depends on '",
                               dependency.name, " ", dependency.range, "', but loaded version ",
                               already->second, " is incompatible: ", why);
                state[index] = 3;
                stack.pop_back();
                return false;
              }
            }
            continue;
          }
          mc::log::error("plugins: ", found[index].manifest.name, " depends on '",
                         dependency.name, "', which is not present");
          state[index] = 3;
          stack.pop_back();
          return false;
        }
        if (!visit(target->second)) {
          mc::log::error("plugins: ", found[index].manifest.name, " depends on '",
                         dependency.name, "', which was refused");
          state[index] = 3;
          stack.pop_back();
          return false;
        }
      }
    }
    stack.pop_back();
    state[index] = 2;
    order.push_back(index);
    return true;
  };
  for (std::size_t i = 0; i < found.size(); ++i)
    visit(i);
  for (const int state_of : state)
    if (state_of == 3)
      ++impl_->failed;

  std::size_t loaded = 0;
  std::unordered_map<std::string, bool> dev_loaded;
  std::unordered_map<std::string, std::string> dev_versions = dev_available;
  std::unordered_set<std::string> loaded_dev_names(dev_available.size());
  for (const auto& entry : dev_available) {
    dev_loaded[entry.first] = true;
    loaded_dev_names.insert(entry.first);
  }
  std::unordered_map<std::string, std::string> sealed_versions = sealed_available;
  for (const std::size_t index : order) {
    const Candidate& candidate = found[index];
    bool deps_ok = true;
    for (const auto& dependency : candidate.manifest.depends) {
      if (candidate.sealed.sealed) {
        const auto version = sealed_versions.find(dependency.name);
        if (version == sealed_versions.end()) {
          mc::log::error("plugins: ", candidate.manifest.name, " depends on sealed package '",
                         dependency.name, "', which did not load");
          deps_ok = false;
          break;
        }
        if (!dependency.range.empty()) {
          std::string why;
          if (!mc::modapi::manifest_version_in_range(dependency.range, version->second, true,
                                                     &why)) {
            mc::log::error("plugins: ", candidate.manifest.name,
                           " depends on sealed package '", dependency.name, " ", dependency.range,
                           "', but package version ", version->second, " is incompatible: ", why);
            deps_ok = false;
            break;
          }
        }
      } else {
        const auto status = dev_loaded.find(dependency.name);
        if (status == dev_loaded.end() || !status->second ||
            loaded_dev_names.count(dependency.name) == 0) {
          mc::log::error("plugins: ", candidate.manifest.name, " depends on '", dependency.name,
                         "', which did not load");
          deps_ok = false;
          break;
        }
        if (!dependency.range.empty()) {
          std::string why;
          const auto version = dev_versions.find(dependency.name);
          if (version == dev_versions.end() ||
              !version_satisfies(version->second, dependency.range, &why)) {
            mc::log::error("plugins: ", candidate.manifest.name, " depends on '",
                           dependency.name, " ", dependency.range, "', but version ",
                           version == dev_versions.end() ? "(unknown)" : version->second,
                           " is incompatible: ", why);
            deps_ok = false;
            break;
          }
        }
      }
    }
    if (!deps_ok) {
      if (!candidate.sealed.sealed)
        dev_loaded[candidate.manifest.name] = false;
      ++impl_->failed;
      continue;
    }
    LoadedPlugin* loaded_plugin = impl_->load_one(candidate.dir, candidate.manifest, nullptr, {},
                                                  &candidate.sealed);
    if (loaded_plugin != nullptr) {
      if (candidate.sealed.sealed) {
        sealed_versions[candidate.sealed.package_id] = candidate.sealed.package_version;
      } else {
        dev_loaded[candidate.manifest.name] = true;
        loaded_dev_names.insert(candidate.manifest.name);
        dev_versions[candidate.manifest.name] = loaded_plugin->descriptor_version;
      }
      ++loaded;
    } else if (!candidate.sealed.sealed) {
      dev_loaded[candidate.manifest.name] = false;
    }
  }
  mc::log::info("plugins: ", loaded, " loaded, ", impl_->failed, " failed from ", root.string());
  return true;
}

void Host::enable_all() {
  Impl::OperationLease operation(*impl_);
  if (!operation.entered)
    return;
  std::vector<LoadedPlugin*> loaded;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (const auto& plugin : impl_->plugins)
      loaded.push_back(plugin.get());
  }
  for (LoadedPlugin* plugin : loaded) {
    if (plugin->enabled)
      continue;

    std::string unavailable_dependency;
    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      for (const std::string& dependency : plugin->depends) {
        const auto found = std::find_if(
            impl_->plugins.begin(), impl_->plugins.end(), [&](const auto& candidate) {
              if (plugin->sealed)
                return candidate->sealed && candidate->package_id == dependency;
              return !candidate->sealed && candidate->name == dependency;
            });
        if (found == impl_->plugins.end() || !(*found)->enabled || (*found)->disabled) {
          unavailable_dependency = dependency;
          break;
        }
      }
    }

    if (unavailable_dependency.empty()) {
      impl_->enable_one(*plugin);
      continue;
    }

    mc::log::error("plugins: ", plugin->name, " depends on '", unavailable_dependency,
                   "', which did not enable; refusing the plugin");
    {
      std::lock_guard<std::mutex> lock(plugin->state_mutex);
      plugin->retiring = true;
    }
    {
      std::unique_lock<std::mutex> lock(plugin->state_mutex);
      plugin->idle_cv.wait(lock, [plugin] { return plugin->active == 0; });
    }
    impl_->purge_async_owner(plugin);
    // on_load may have allocated plugin state or registered callbacks even
    // though on_enable must not run. Give it on_unload while its module is
    // mapped, then remove every registration before closing the module.
    impl_->disable_and_unload(*plugin);
    impl_->purge_owner(plugin);
    if (plugin->handle != nullptr)
      close_library(plugin->handle);
    plugin->handle = nullptr;
    plugin->release_retired_config();
    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      for (auto it = impl_->plugins.begin(); it != impl_->plugins.end(); ++it) {
        if (it->get() == plugin) {
          impl_->retired_plugins.push_back(std::move(*it));
          impl_->plugins.erase(it);
          break;
        }
      }
    }
    ++impl_->failed;
  }
}

void Host::Impl::purge_owner(LoadedPlugin* owner) {
  std::lock_guard<std::mutex> lock(mutex);
  purge_owner_locked(owner);
}

void Host::Impl::purge_async_owner(LoadedPlugin* owner) {
  std::lock_guard<std::mutex> lock(async_mutex);
  async_tasks.erase(std::remove_if(async_tasks.begin(), async_tasks.end(),
                                   [owner](const AsyncTask& task) {
                                     return task.owner == owner;
                                   }),
                    async_tasks.end());
  if (async_tasks.empty() && !async_running)
    async_idle_cv.notify_all();
}

void Host::Impl::purge_owner_locked(LoadedPlugin* owner) {
  for (auto it = stack_receipts.begin(); it != stack_receipts.end();) {
    if (it->owner != owner) {
      ++it;
      continue;
    }
    {
      std::lock_guard<std::mutex> lock(it->receipt->mutex);
      if (it->receipt->status.load() == PMC_STACK_PENDING)
        it->receipt->status.store(PMC_STACK_CANCELLED);
    }
    it = stack_receipts.erase(it);
  }
  for (auto& bucket : listener_buckets) {
    bucket.erase(std::remove_if(bucket.begin(), bucket.end(),
                                [owner](const Listener& listener) {
                                  return listener.owner == owner;
                                }),
                 bucket.end());
  }
  for (std::size_t i = 0; i < listener_buckets.size(); ++i)
    listener_snapshots[i] =
        std::make_shared<const std::vector<Listener>>(listener_buckets[i]);
  const auto commands_before = commands.size();
  commands.erase(std::remove_if(commands.begin(), commands.end(),
                                [owner](const Command& command) { return command.owner == owner; }),
                 commands.end());
  if (commands.size() != commands_before)
    command_generation.fetch_add(1, std::memory_order_relaxed);
  permissions.erase(std::remove_if(permissions.begin(), permissions.end(),
                                  [owner](const Permission& permission) {
                                    return permission.owner == owner;
                                  }),
                   permissions.end());
  tasks.erase(std::remove_if(tasks.begin(), tasks.end(),
                             [owner](const Task& task) { return task.owner == owner; }),
              tasks.end());
}

// ---- runtime unload and hot reload (slice 21) --------------------------------

void Host::Impl::disable_and_unload(LoadedPlugin& plugin) {
  if (plugin.enabled && !plugin.disabled && plugin.descriptor != nullptr &&
      plugin.descriptor->on_disable != nullptr) {
    current.store(&plugin);
    {
      ScopedCurrent scope(&plugin);
      try {
        plugin.descriptor->on_disable(plugin.data);
      } catch (const std::exception& e) {
        mc::log::error("plugins: ", plugin.name, ": on_disable threw: ", e.what());
      } catch (...) {
        mc::log::error("plugins: ", plugin.name, ": on_disable threw");
      }
    }
    current.store(nullptr);
    plugin.disabled = true;
    mc::log::info("plugins: disabled ", plugin.name);
  }
  if (plugin.descriptor != nullptr && plugin.descriptor->on_unload != nullptr) {
    current.store(&plugin);
    {
      ScopedCurrent scope(&plugin);
      try {
        plugin.descriptor->on_unload(plugin.data);
      } catch (const std::exception& e) {
        mc::log::error("plugins: ", plugin.name, ": on_unload threw: ", e.what());
      } catch (...) {
        mc::log::error("plugins: ", plugin.name, ": on_unload threw");
      }
    }
    current.store(nullptr);
  }
}

bool Host::Impl::unload_one(const std::string& name, std::string* error) {
  LoadedPlugin* plugin = nullptr;
  std::string dependent;
  {
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto& loaded : plugins)
      if (loaded->name == name) {
        plugin = loaded.get();
        break;
      }
    if (plugin == nullptr) {
      if (error != nullptr)
        *error = "no plugin named '" + name + "'";
      return false;
    }
    for (const auto& loaded : plugins) {
      if (loaded.get() == plugin)
        continue;
      if (plugin_depends_on_identity(*loaded, plugin->sealed, plugin->name, plugin->package_id)) {
        dependent = loaded->name;
        break;
      }
    }
  }
  if (!dependent.empty()) {
    if (error != nullptr)
      *error = dependent + " depends on it";
    return false;
  }
  // Stop new callbacks, then wait for the ones already running. The counter is
  // held only for the increment and the decrement, never across plugin code,
  // so a slow handler delays the unload instead of deadlocking it.
  {
    std::unique_lock<std::mutex> lock(plugin->state_mutex);
    plugin->retiring = true;
    plugin->idle_cv.wait(lock, [plugin] { return plugin->active == 0; });
  }
  // CallGuard counts async callbacks too: the owner-only wait above has
  // finished any callback already executing, and retiring refuses a queued
  // callback even if the worker dequeued it before this purge. Do not drain
  // the shared worker here: unrelated plugins may be doing blocking I/O and
  // must keep accepting work while this plugin is unloaded.
  purge_async_owner(plugin);
  disable_and_unload(*plugin);
  if (plugin->handle != nullptr)
    close_library(plugin->handle);
  plugin->handle = nullptr;
  plugin->release_retired_config();
  plugin->remove_temporary_library();
  {
    // The registrations go, but the plugin object moves to `retired_plugins`
    // instead of being destroyed: a dispatch that copied a listener before the
    // purge still holds this pointer and must read `retiring` from live memory.
    std::lock_guard<std::mutex> lock(mutex);
    purge_owner_locked(plugin);
    for (auto it = plugins.begin(); it != plugins.end(); ++it) {
      if (it->get() == plugin) {
        retired_plugins.push_back(std::move(*it));
        plugins.erase(it);
        break;
      }
    }
  }
  mc::log::info("plugins: unloaded ", plugin->name);
  return true;
}

void Host::Impl::reload_one(const std::string& name) {
  std::string dir;
  LoadedPlugin* original = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto& loaded : plugins)
      if (loaded->name == name) {
        original = loaded.get();
        dir = loaded->dir;
        break;
      }
    // Requests are queued: a dependent may have been loaded after the request
    // passed its initial checks but before this lifecycle operation runs.
    for (const auto& loaded : plugins) {
      if (loaded.get() == original)
        continue;
      if (plugin_depends_on_identity(*loaded, original->sealed, original->name,
                                     original->package_id)) {
        mc::log::error("plugins: cannot reload ", name, ": ", loaded->name,
                       " depends on it");
        return;
      }
    }
  }
  if (dir.empty()) {
    mc::log::error("plugins: cannot reload ", name, ": it is not loaded");
    return;
  }
  std::string why;
  // Validate disk inputs while the current plugin is still available. A typo
  // or a missing build output must not discard the working instance. The
  // candidate remains gated while its predecessor continues to serve callbacks.
  // The manifest is re-read, so a rebuild that changed the version or the
  // dependencies is honoured; only the configuration is expected to be the
  // common edit, but the file on disk is the source of truth either way.
  Manifest manifest;
  if (!read_manifest(std::filesystem::path(dir) / kManifestName, &manifest, &why)) {
    mc::log::error("plugins: reload ", name, " failed: ", why);
    return;
  }
  if (manifest.api != PMC_PLUGIN_ABI_VERSION) {
    mc::log::error("plugins: reload ", name, " failed: the manifest wants ABI ", manifest.api,
                   " but this engine is ABI ", PMC_PLUGIN_ABI_VERSION);
    return;
  }
  std::vector<std::filesystem::path> trusted_mod_keys;
  {
    std::lock_guard<std::mutex> lock(mutex);
    trusted_mod_keys = this->trusted_mod_keys;
  }
  SealedPluginInfo sealed_info;
  if (!read_sealed_info(std::filesystem::path(dir), &manifest, &sealed_info, &why,
                        trusted_mod_keys)) {
    mc::log::error("plugins: reload ", name, " failed: ", why);
    return;
  }
  if (sealed_info.sealed != original->sealed) {
    mc::log::error("plugins: reload ", name,
                   " failed: plugin sealed package identity changed");
    return;
  }
  if (sealed_info.sealed && sealed_info.package_id != original->package_id) {
    mc::log::error("plugins: reload ", name, " failed: sealed package id changed from '",
                   original->package_id, "' to '", sealed_info.package_id, "'");
    return;
  }
  if (manifest.name != name) {
    mc::log::error("plugins: reload ", name, " failed: the manifest now names '", manifest.name,
                   "'");
    return;
  }
  {
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto& dependency : manifest.depends) {
      if (sealed_info.sealed ? dependency.name == sealed_info.package_id
                             : dependency.name == name) {
        mc::log::error("plugins: reload ", name, " failed: a plugin cannot depend on itself");
        return;
      }
      bool present = false;
      for (const auto& loaded : plugins) {
        const bool matches = sealed_info.sealed
                                 ? (loaded->sealed && loaded->package_id == dependency.name)
                                 : (!loaded->sealed && loaded->name == dependency.name);
        if (!matches)
          continue;
        if (!dependency.range.empty()) {
          std::string why_range;
          if (sealed_info.sealed) {
            if (!mc::modapi::manifest_version_in_range(dependency.range, loaded->package_version,
                                                       true, &why_range)) {
              mc::log::error("plugins: reload ", name, " failed: sealed dependency '",
                             dependency.name, " ", dependency.range,
                             "' rejects loaded package version ", loaded->package_version, ": ",
                             why_range);
              return;
            }
          } else if (!version_satisfies(loaded->descriptor_version, dependency.range,
                                        &why_range)) {
            mc::log::error("plugins: reload ", name, " failed: dependency '",
                           dependency.name, " ", dependency.range, "' rejects loaded version ",
                           loaded->descriptor_version, ": ", why_range);
            return;
          }
        }
        present = true;
        break;
      }
      if (!present) {
        mc::log::error("plugins: reload ", name, " failed: it depends on '", dependency.name,
                       "', which is not loaded");
        return;
      }
    }
  }
  std::string resolve_why;
  if (resolve_library(std::filesystem::path(dir), manifest.library, &resolve_why).empty()) {
    mc::log::error("plugins: reload ", name, " failed: ",
                   resolve_why.empty() ? "cannot find module " + manifest.library : resolve_why);
    return;
  }
  ConfigValues config;
  if (!read_config(std::filesystem::path(dir) / "data", &config, &why)) {
    mc::log::error("plugins: reload ", name, " failed: ", why);
    return;
  }
  // load_one re-reads the module without following symlinks, verifies the
  // sealed content digest when present, and stages a unique private copy for
  // the new image so dlopen/LoadLibrary never reuse the still-mapped old one.
  LoadedPlugin* loaded =
      load_one(std::filesystem::path(dir), manifest, original, {}, &sealed_info);
  if (loaded == nullptr) {
    mc::log::error("plugins: reload ", name, " failed: the module did not load");
    return;
  }
  if (!enable_one(*loaded))
    return;
  // Commit: retire exactly the predecessor, wait for its in-flight calls,
  // remove its registries and work, and only then publish the replacement.
  {
    std::unique_lock<std::mutex> lock(original->state_mutex);
    original->retiring = true;
    original->idle_cv.wait(lock, [&] { return original->active == 0; });
  }
  purge_async_owner(original);
  disable_and_unload(*original);
  purge_owner(original);
  if (original->handle != nullptr)
    close_library(original->handle);
  original->handle = nullptr;
  original->release_retired_config();
  original->remove_temporary_library();
  {
    std::lock_guard<std::mutex> lock(mutex);
    for (auto it = plugins.begin(); it != plugins.end(); ++it) {
      if (it->get() == original) {
        retired_plugins.push_back(std::move(*it));
        plugins.erase(it);
        break;
      }
    }
    loaded->replaces = nullptr;
    loaded->dispatch_ready.store(true);
    command_generation.fetch_add(1, std::memory_order_relaxed);
  }
  async_cv.notify_all();
  mc::log::info("plugins: unloaded ", original->name);
  mc::log::info("plugins: reloaded ", loaded->name, " ", loaded->version);
}

bool Host::Impl::request_lifecycle(const std::string& name, bool reload, std::string* error) {
  std::lock_guard<std::mutex> lock(mutex);
  if (shutdown_in_progress || unloaded) {
    if (error != nullptr)
      *error = "plugins: host is shutting down";
    return false;
  }
  LoadedPlugin* found = nullptr;
  for (const auto& plugin : plugins)
    if (plugin->name == name) {
      found = plugin.get();
      break;
    }
  if (found == nullptr) {
    if (error != nullptr)
      *error = "no plugin named '" + name + "'";
    return false;
  }
  // Refused here for an immediate answer, and again when the request runs: the
  // tree may have changed between the two.
  for (const auto& plugin : plugins) {
    if (plugin.get() == found)
      continue;
    if (plugin_depends_on_identity(*plugin, found->sealed, found->name,
                                   found->package_id)) {
      if (error != nullptr)
        *error = plugin->name + " depends on it";
      return false;
    }
  }
  pending_lifecycle.push_back(
      LifecycleRequest{reload ? LifecycleKind::kReload : LifecycleKind::kUnload, name});
  return true;
}

void Host::Impl::process_lifecycle_requests() {
  OperationLease operation(*this);
  if (!operation.entered)
    return;
  // Swapped under the lock and run without it: a reload reads a manifest,
  // waits for callbacks and opens a module, none of which may hold the
  // registries a handler needs.
  std::vector<LifecycleRequest> requests;
  {
    std::lock_guard<std::mutex> lock(mutex);
    requests.swap(pending_lifecycle);
  }
  for (const LifecycleRequest& request : requests) {
    if (request.kind == LifecycleKind::kReload) {
      reload_one(request.name);
    } else {
      std::string why;
      if (!unload_one(request.name, &why))
        mc::log::error("plugins: cannot unload ", request.name, ": ", why);
    }
  }
}

void Host::unload_all() {
  std::vector<LoadedPlugin*> loaded;
  {
    std::unique_lock<std::mutex> lock(impl_->mutex);
    if (impl_->shutdown_in_progress) {
      impl_->operations_idle_cv.wait(lock, [this] { return !impl_->shutdown_in_progress; });
      if (impl_->unloaded)
        return;
    }
    if (impl_->unloaded)
      return;
    impl_->shutdown_in_progress = true;
    impl_->unloaded = true;
    impl_->pending_lifecycle.clear();
    impl_->operations_idle_cv.wait(lock, [this] { return impl_->active_operations == 0; });
    for (const auto& plugin : impl_->plugins)
      loaded.push_back(plugin.get());
  }
  // No callback may be running when its module is closed: first stop new ones
  // and wait for the ones on session threads, then let the async worker finish.
  for (LoadedPlugin* plugin : loaded) {
    std::unique_lock<std::mutex> lock(plugin->state_mutex);
    plugin->retiring = true;
    plugin->idle_cv.wait(lock, [plugin] { return plugin->active == 0; });
  }
  impl_->drain_async();
  for (auto it = loaded.rbegin(); it != loaded.rend(); ++it) {
    LoadedPlugin& plugin = **it;
    impl_->disable_and_unload(plugin);
    if (plugin.handle != nullptr)
      close_library(plugin.handle);
    plugin.handle = nullptr;
    plugin.release_retired_config();
    plugin.remove_temporary_library();
    mc::log::info("plugins: unloaded ", plugin.name);
  }
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (auto& bucket : impl_->listener_buckets)
      bucket.clear();
    for (auto& snapshot : impl_->listener_snapshots)
      snapshot.reset();
    if (!impl_->commands.empty())
      impl_->command_generation.fetch_add(1, std::memory_order_relaxed);
    impl_->commands.clear();
    impl_->permissions.clear();
    impl_->tasks.clear();
    for (const auto& entry : impl_->stack_receipts) {
      std::lock_guard<std::mutex> receipt_lock(entry.receipt->mutex);
      if (entry.receipt->status.load() == PMC_STACK_PENDING)
        entry.receipt->status.store(PMC_STACK_CANCELLED);
    }
    impl_->stack_receipts.clear();
    impl_->plugins.clear();
    impl_->retired_plugins.clear();
    impl_->pending_lifecycle.clear();
    impl_->shutdown_in_progress = false;
    impl_->operations_idle_cv.notify_all();
  }
}

std::vector<Host::PluginInfo> Host::loaded_plugins() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  std::vector<PluginInfo> out;
  out.reserve(impl_->plugins.size());
  for (const auto& plugin : impl_->plugins)
    if (plugin->dispatch_ready.load())
      out.push_back(PluginInfo{plugin->name, plugin->version, plugin->enabled && !plugin->disabled,
                               plugin->depends});
  return out;
}

std::vector<std::string> Host::command_names() const {
  Impl::OperationLease operation(*impl_);
  if (!operation.entered)
    return {};
  std::vector<Command> commands;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    commands = impl_->commands;
  }
  std::vector<std::string> out;
  out.reserve(commands.size());
  for (const Command& command : commands) {
    std::lock_guard<std::mutex> lock(command.owner->state_mutex);
    if (command.owner->retiring || !command.owner->dispatch_ready.load())
      continue;
    out.push_back(command.name);
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

std::vector<std::string> Host::command_names_for_player(std::string_view player) const {
  Impl::OperationLease operation(*impl_);
  if (!operation.entered)
    return {};
  std::vector<Command> commands;
  OpLevelLookup lookup;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    commands = impl_->commands;
    lookup = impl_->op_level;
  }
  const std::string player_name(player);
  int level = 0;
  if (lookup) {
    try {
      level = lookup(player_name);
    } catch (...) {
      level = 0;
    }
  }
  std::vector<std::string> out;
  out.reserve(commands.size());
  for (const Command& command : commands) {
    if (command.op_level > 0 && level < command.op_level)
      continue;
    if (!command.permission.empty() &&
        resolve_permission(*impl_, player_name, command.permission) != 1)
      continue;
    std::lock_guard<std::mutex> lock(command.owner->state_mutex);
    if (command.owner->retiring || !command.owner->dispatch_ready.load())
      continue;
    out.push_back(command.name);
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

std::vector<NativeCommandTree> Host::command_trees() const {
  Impl::OperationLease operation(*impl_);
  if (!operation.entered)
    return {};
  std::vector<Command> commands;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    commands = impl_->commands;
  }
  std::vector<NativeCommandTree> result;
  for (const auto& command : commands) {
    if (!command.tree || !command.owner->dispatch_ready.load())
      continue;
    std::lock_guard<std::mutex> state(command.owner->state_mutex);
    if (command.owner->retiring)
      continue;
    result.push_back(*command.tree);
    result.back().name = command.name;
    result.back().server_suggestions = command.suggestions_fn != nullptr;
  }
  return result;
}

bool Host::suggest_command(std::string_view player, std::string_view input, uint32_t cursor,
                           NativeCommandSuggestion* suggestion) const {
  Impl::OperationLease operation(*impl_);
  if (!operation.entered || suggestion == nullptr)
    return false;
  *suggestion = NativeCommandSuggestion{};
  cursor = std::min<uint32_t>(cursor, static_cast<uint32_t>(input.size()));
  const std::string_view text = input.substr(0, cursor);

  // Keep the current word separate from completed words. A trailing space
  // starts an empty argument, while a partial word is replaced in-place.
  std::size_t start = text.size();
  if (!text.empty() && !std::isspace(static_cast<unsigned char>(text.back()))) {
    while (start > 0 &&
           !std::isspace(static_cast<unsigned char>(text[start - 1])))
      --start;
  }
  std::vector<std::string> words;
  for (std::size_t i = 0; i < start;) {
    while (i < start && std::isspace(static_cast<unsigned char>(text[i])))
      ++i;
    const std::size_t begin = i;
    while (i < start && !std::isspace(static_cast<unsigned char>(text[i])))
      ++i;
    if (i > begin)
      words.emplace_back(text.substr(begin, i - begin));
  }
  if (words.empty())
    return false;

  std::string name = words.front();
  if (!name.empty() && name.front() == '/')
    name.erase(name.begin());
  for (char& c : name)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

  Command found;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (const Command& command : impl_->commands) {
      if (command.name == name && command.owner->dispatch_ready.load()) {
        found = command;
        break;
      }
    }
  }
  if (found.name.empty())
    return false;

  std::vector<uint32_t> tree_frontier;
  bool tree_prefix_valid = true;
  if (found.tree) {
    const auto root_end = text.find(' ');
    start = root_end == std::string_view::npos ? text.size() : root_end + 1;
    char quote = 0;
    bool escaped = false;
    for (std::size_t i = start; i < text.size(); ++i) {
      const char c = text[i];
      if (escaped) { escaped = false; continue; }
      if (quote != 0) {
        if (c == 92) escaped = true;
        else if (c == quote) quote = 0;
      } else if (c == 34 || c == 39) {
        quote = c;
      } else if (c == ' ') {
        start = i + 1;
      }
    }
    std::vector<std::string> completed;
    const std::size_t arguments_begin = root_end == std::string_view::npos
        ? text.size() : root_end + 1;
    tree_prefix_valid = native_tree_walk(*found.tree, UINT32_MAX,
        text.substr(arguments_begin, start - arguments_begin), 0, &completed, &tree_frontier);
    words.resize(1);
    words.insert(words.end(), completed.begin(), completed.end());
  }

  // A native command owns completion once its root literal has been entered.
  // Even when the current argument is free-form or has no matching static
  // alternative, answer with an empty result instead of leaving the client
  // waiting for a completion packet.
  const std::string_view partial = text.substr(start);
  suggestion->start = static_cast<uint32_t>(start);
  suggestion->length = static_cast<uint32_t>(partial.size());

  // Completion can reveal command arguments, online names, or other private
  // plugin state just as command execution can. Apply the command's access
  // policy before invoking either a dynamic provider or static usage parser.
  if (found.op_level > 0) {
    OpLevelLookup lookup;
    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      lookup = impl_->op_level;
    }
    int level = 0;
    if (lookup) {
      try {
        level = lookup(std::string(player));
      } catch (...) {
        level = 0;
      }
    }
    if (level < found.op_level)
      return true;
  }
  if (!found.permission.empty() &&
      resolve_permission(*impl_, std::string(player), found.permission) != 1)
    return true;

  if (found.tree && !tree_prefix_valid)
    return true;
  if (found.suggestions_fn != nullptr) {
    constexpr std::size_t kMaxSuggestionInput = 4096;
    constexpr std::size_t kMaxSuggestionArguments = 64;
    constexpr std::size_t kMaxSuggestionArgumentBytes = 256;
    const std::string callback_input(text);
    const std::string callback_partial(partial);
    const std::string callback_player(player);
    std::vector<const char*> completed_arguments;
    completed_arguments.reserve(words.size() - 1);
    for (std::size_t i = 1; i < words.size(); ++i)
      completed_arguments.push_back(words[i].c_str());

    pmc_command_suggestion_request request{};
    request.struct_size = sizeof(request);
    request.player = callback_player.c_str();
    request.input = callback_input.c_str();
    request.cursor = static_cast<uint32_t>(callback_input.size());
    request.argument_index = static_cast<uint32_t>(completed_arguments.size());
    request.partial = callback_partial.c_str();
    request.completed_count = static_cast<uint32_t>(completed_arguments.size());
    request.completed_arguments = completed_arguments.data();

    pmc_command_suggestion_list result{};
    result.struct_size = sizeof(result);
    result.capacity = PMC_COMMAND_SUGGESTION_MAX_COUNT;

    bool request_valid = player.size() <= 64 && callback_input.size() <= kMaxSuggestionInput &&
                         callback_partial.size() < kMaxSuggestionArgumentBytes &&
                         completed_arguments.size() <= kMaxSuggestionArguments;
    for (std::size_t i = 0; request_valid && i < completed_arguments.size(); ++i)
      request_valid = words[i + 1].size() <= kMaxSuggestionArgumentBytes;

    if (!request_valid) {
      mc::log::warn("plugins: [", found.owner->name,
                    "] command suggestion request exceeded the ABI bounds");
      return true;
    }

    int callback_status = PMC_COMMAND_SUGGESTIONS_ERROR;
    CallGuard guard(found.owner);
    if (!guard.entered())
      return true;
    ScopedCurrent scope(found.owner);
    try {
      callback_status = found.suggestions_fn(found.suggestions_data, &request, &result);
    } catch (const std::exception& e) {
      mc::log::error("plugins: [", current_name(), "] command suggestions for '", found.name,
                     "' threw: ", e.what());
    } catch (...) {
      mc::log::error("plugins: [", current_name(), "] command suggestions for '", found.name,
                     "' threw");
    }
    if (callback_status == PMC_COMMAND_SUGGESTIONS_ERROR) {
      mc::log::warn("plugins: [", current_name(), "] command suggestions for '", found.name,
                    "' failed");
      return true;
    }
    if (callback_status != PMC_COMMAND_SUGGESTIONS_FALLBACK &&
        callback_status != PMC_COMMAND_SUGGESTIONS_HANDLED) {
      mc::log::warn("plugins: [", current_name(), "] command suggestions for '", found.name,
                    "' returned invalid status ", callback_status);
      return true;
    }
    if (callback_status == PMC_COMMAND_SUGGESTIONS_HANDLED) {
      if (result.struct_size != sizeof(result) ||
          result.capacity != PMC_COMMAND_SUGGESTION_MAX_COUNT ||
          result.count > result.capacity) {
        mc::log::warn("plugins: [", current_name(), "] command suggestions for '", found.name,
                      "' returned an invalid result size or count");
        return true;
      }
      const auto matches_prefix = [](std::string_view value, std::string_view prefix) {
        if (value.size() < prefix.size())
          return false;
        for (std::size_t i = 0; i < prefix.size(); ++i) {
          if (std::tolower(static_cast<unsigned char>(value[i])) !=
              std::tolower(static_cast<unsigned char>(prefix[i])))
            return false;
        }
        return true;
      };
      for (uint32_t i = 0; i < result.count; ++i) {
        const char* const value = result.values +
            static_cast<std::size_t>(i) * PMC_COMMAND_SUGGESTION_MAX_BYTES;
        const void* const terminator = std::memchr(value, '\0', PMC_COMMAND_SUGGESTION_MAX_BYTES);
        if (terminator == nullptr) {
          suggestion->values.clear();
          mc::log::warn("plugins: [", current_name(), "] command suggestions for '", found.name,
                        "' returned an unterminated value");
          return true;
        }
        const std::size_t length = static_cast<const char*>(terminator) - value;
        const std::string_view candidate(value, length);
        if (!candidate.empty() && matches_prefix(candidate, partial))
          suggestion->values.emplace_back(candidate);
      }
      return true;
    }
  }

  if (found.tree) {
    for (uint32_t index : tree_frontier) {
      const auto& node = found.tree->nodes[index];
      if (node.type == PMC_COMMAND_LITERAL && node.name.compare(0, partial.size(), partial) == 0)
        suggestion->values.push_back(node.name);
      if (node.type == PMC_COMMAND_BOOL)
        for (const char* value : {"true", "false"})
          if (std::string_view(value).substr(0, partial.size()) == partial)
            suggestion->values.emplace_back(value);
    }
    std::sort(suggestion->values.begin(), suggestion->values.end());
    suggestion->values.erase(std::unique(suggestion->values.begin(), suggestion->values.end()),
                             suggestion->values.end());
    return true;
  }

  // Usage is human-readable ABI metadata rather than a formal grammar. Only
  // explicit alternatives (`<a|b>` or `[a|b]`) are safe to complete; names
  // such as `<player>` and `<text>` describe arbitrary user input.
  std::vector<std::string> usage_words;
  std::string usage_token;
  unsigned angle_depth = 0;
  unsigned square_depth = 0;
  for (const char c : found.usage) {
    const bool grouped = angle_depth > 0 || square_depth > 0;
    if (!grouped && std::isspace(static_cast<unsigned char>(c))) {
      if (!usage_token.empty()) {
        usage_words.push_back(std::move(usage_token));
        usage_token.clear();
      }
      continue;
    }
    usage_token.push_back(c);
    if (c == '<')
      ++angle_depth;
    else if (c == '>' && angle_depth > 0)
      --angle_depth;
    else if (c == '[')
      ++square_depth;
    else if (c == ']' && square_depth > 0)
      --square_depth;
  }
  if (!usage_token.empty())
    usage_words.push_back(std::move(usage_token));
  const auto equals_ascii_ci = [](std::string_view lhs, std::string_view rhs) {
    if (lhs.size() != rhs.size())
      return false;
    for (std::size_t i = 0; i < lhs.size(); ++i) {
      if (std::tolower(static_cast<unsigned char>(lhs[i])) !=
          std::tolower(static_cast<unsigned char>(rhs[i])))
        return false;
    }
    return true;
  };
  if (!usage_words.empty() && equals_ascii_ci(usage_words.front(), "usage:"))
    usage_words.erase(usage_words.begin());
  if (usage_words.empty())
    return true;
  std::string usage_name = usage_words.front();
  if (!usage_name.empty() && usage_name.front() == '/')
    usage_name.erase(usage_name.begin());
  for (char& c : usage_name)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (usage_name != found.name)
    return true;

  // `words` contains completed tokens before the current partial token. The
  // command name is usage_words[0], so the current argument is at the same
  // index as the number of completed command tokens.
  const std::size_t argument_index = words.size();
  if (argument_index == 0 || argument_index >= usage_words.size())
    return true;
  std::string_view pattern = usage_words[argument_index];
  if (pattern.size() < 3 ||
      !((pattern.front() == '<' && pattern.back() == '>') ||
        (pattern.front() == '[' && pattern.back() == ']')))
    return true;
  pattern.remove_prefix(1);
  pattern.remove_suffix(1);
  if (pattern.find('|') == std::string_view::npos)
    return true;
  const auto equal_prefix = [](std::string_view candidate, std::string_view prefix) {
    if (candidate.size() < prefix.size())
      return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
      if (std::tolower(static_cast<unsigned char>(candidate[i])) !=
          std::tolower(static_cast<unsigned char>(prefix[i])))
        return false;
    }
    return true;
  };
  for (std::size_t begin = 0; begin <= pattern.size();) {
    const std::size_t separator = pattern.find('|', begin);
    const std::size_t end = separator == std::string_view::npos ? pattern.size() : separator;
    std::string candidate(pattern.substr(begin, end - begin));
    while (!candidate.empty() &&
           std::isspace(static_cast<unsigned char>(candidate.front())))
      candidate.erase(candidate.begin());
    while (!candidate.empty() &&
           std::isspace(static_cast<unsigned char>(candidate.back())))
      candidate.pop_back();
    if (!candidate.empty() && equal_prefix(candidate, partial))
      suggestion->values.push_back(std::move(candidate));
    if (separator == std::string_view::npos)
      break;
    begin = separator + 1;
  }
  if (suggestion->values.empty())
    return true;
  return true;
}

uint64_t Host::command_generation() const {
  return impl_->command_generation.load(std::memory_order_relaxed);
}

bool Host::request_reload(const std::string& name, std::string* error) {
  return impl_->request_lifecycle(name, true, error);
}

bool Host::request_unload(const std::string& name, std::string* error) {
  return impl_->request_lifecycle(name, false, error);
}

std::size_t Host::plugin_count() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return static_cast<std::size_t>(std::count_if(impl_->plugins.begin(), impl_->plugins.end(),
      [](const auto& plugin) { return plugin->dispatch_ready.load(); }));
}

std::size_t Host::failed_count() const {
  return impl_->failed.load(std::memory_order_relaxed);
}

uint64_t Host::tick_count() const {
  return impl_->now.load();
}

void Host::tick(uint64_t ticks) {
  if (ticks > 0) {
    impl_->pump(ticks);
    fire(PMC_EVENT_TICK, nullptr, nullptr, {}, false);
  }
  // A reload requested by this tick's own handler, or by a session thread,
  // runs here: the tick thread is outside every plugin callback now, so the
  // module can be closed without unwinding through it.
  impl_->process_lifecycle_requests();
}

bool Host::fire(uint32_t type, const std::string* player, const std::string* message,
                const std::function<void(const std::string&)>& reply, bool cancelable,
                const BlockEvent* block, const ItemUseEvent* item_use,
                const EntityDeathEvent* death, const PlayerDamageEvent* damage) {
  Impl::OperationLease operation(*impl_);
  if (!operation.entered)
    return false;
  std::shared_ptr<const std::vector<Listener>> snapshot;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (type < Host::Impl::kEventBucketCount)
      snapshot = impl_->listener_snapshots[type];
  }
  if (!snapshot || snapshot->empty())
    return false;
  pmc_reply handle{reply};
  pmc_event original{};
  original.struct_size = sizeof(pmc_event);
  original.type = type;
  original.cancelable = cancelable ? 1 : 0;
  original.player = player != nullptr ? player->c_str() : nullptr;
  original.message = message != nullptr ? message->c_str() : nullptr;
  original.tick = impl_->now.load();
  original.reply = reply ? &handle : nullptr;
  if (block != nullptr) {
    original.block_x = block->x;
    original.block_y = block->y;
    original.block_z = block->z;
    original.block = block->block.c_str();
    original.previous = block->previous.c_str();
    original.block_id = block->block_id;
  }
  if (item_use != nullptr) {
    original.block_x = item_use->x;
    original.block_y = item_use->y;
    original.block_z = item_use->z;
    original.block = item_use->block.empty() ? nullptr : item_use->block.c_str();
    original.block_id = item_use->block.empty() ? -1 : item_use->block_id;
    original.item = item_use->item.c_str();
    original.face = item_use->face;
  }
  if (death != nullptr) {
    original.entity_id = death->entity_id;
    original.entity_type = death->type.c_str();
    original.entity_x = death->x;
    original.entity_y = death->y;
    original.entity_z = death->z;
    original.killer_entity_id = death->killer_entity_id;
    original.killer_name = death->killer_name.empty() ? nullptr : death->killer_name.c_str();
  }
  if (damage != nullptr) {
    original.entity_id = damage->entity_id;
    original.entity_type = "minecraft:player";
    original.damage_type = damage->type.c_str();
    original.damage_amount = damage->amount;
    original.damage_attacker_entity_id = damage->attacker_entity_id;
    original.damage_direct_entity_id = damage->direct_entity_id;
  }
  // Every listener runs, even when an earlier one cancels: one chat filter must
  // not starve another plugin's observer, and a cancel means "this handler
  // objects", not "stop delivering". The host honours a cancel from any of
  // them when it returns.
  bool cancelled = false;
  for (const Listener& listener : *snapshot) {
    // A listener copied just before its plugin was unloaded is skipped rather
    // than called into a closed module; one that was already running keeps the
    // unload waiting until it returns.
    CallGuard guard(listener.owner);
    if (!guard.entered())
      continue;
    ScopedCurrent scope(listener.owner);
    // Each listener sees the host-owned payload, not mutations made by a
    // previous module. `cancel` is the sole callback output; cancellation is
    // accumulated below against the host's cancelability decision.
    pmc_event event = original;
    event.cancel = 0;
    try {
      listener.fn(listener.data, &event);
    } catch (const std::exception& e) {
      mc::log::error("plugins: [", current_name(), "] event ", type, " threw: ", e.what());
    } catch (...) {
      mc::log::error("plugins: [", current_name(), "] event ", type, " threw");
    }
    if (cancelable && event.cancel != 0)
      cancelled = true;
  }
  return cancelled;
}

bool Host::dispatch_command(const std::string& player, const std::vector<std::string>& tokens,
                            const std::function<void(const std::string&)>& reply,
                            std::string_view input) {
  Impl::OperationLease operation(*impl_);
  if (!operation.entered || tokens.empty())
    return false;
  std::string name = tokens.front();
  if (!name.empty() && name.front() == '/')
    name.erase(name.begin());
  for (char& c : name)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  Command found;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (const Command& command : impl_->commands) {
      if (command.name == name && command.owner->dispatch_ready.load()) {
        found = command;
        break;
      }
    }
  }
  if (found.fn == nullptr)
    return false;
  if (found.op_level > 0) {
    OpLevelLookup lookup;
    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      lookup = impl_->op_level;
    }
    int level = 0;
    if (lookup) {
      try {
        level = lookup(player);
      } catch (...) {
        level = 0;
      }
    }
    if (level < found.op_level) {
      if (reply)
        reply("You do not have permission to use /" + name + " (requires operator level " +
              std::to_string(found.op_level) + ").");
      mc::log::info("plugins: ", player, " denied /", name, " (operator level ", level, " < ",
                    found.op_level, ")");
      return true;
    }
  }
  if (!found.permission.empty() && resolve_permission(*impl_, player, found.permission) != 1) {
    if (reply)
      reply("You do not have permission to use /" + name + " (requires " + found.permission + ").");
    mc::log::info("plugins: ", player, " denied /", name, " (permission ", found.permission, ")");
    return true;
  }
  std::vector<std::string> parsed;
  if (found.tree) {
    std::string joined;
    if (input.empty()) {
      for (const auto& token : tokens) {
        if (!joined.empty())
          joined += ' ';
        joined += token;
      }
      input = joined;
    }
    const auto root_end = input.find(' ');
    const auto arguments = root_end == std::string_view::npos
        ? std::string_view{} : input.substr(root_end + 1);
    parsed.push_back(tokens.front());
    if ((root_end != std::string_view::npos && arguments.empty()) ||
        !native_tree_walk(*found.tree, UINT32_MAX, arguments, 0, &parsed)) {
      if (reply)
        reply("Invalid arguments for /" + name + ".");
      return true;
    }
  }
  const auto& arguments = found.tree ? parsed : tokens;
  std::vector<const char*> argv;
  argv.reserve(arguments.size());
  for (const std::string& token : arguments)
    argv.push_back(token.c_str());
  pmc_reply handle{reply};
  pmc_command command{};
  command.struct_size = sizeof(pmc_command);
  command.name = found.name.c_str();
  command.argc = static_cast<int>(argv.size());
  command.argv = argv.data();
  command.player = player.c_str();
  command.reply = reply ? &handle : nullptr;
  CallGuard guard(found.owner);
  if (!guard.entered())
    return true; // the owner was unloaded between the lookup and the call
  ScopedCurrent scope(found.owner);
  try {
    found.fn(found.data, &command);
  } catch (const std::exception& e) {
    mc::log::error("plugins: [", current_name(), "] command '", name, "' threw: ", e.what());
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] command '", name, "' threw");
  }
  return true;
}

Host& host() {
  static Host instance;
  return instance;
}

bool fire_player_chat(const std::string& player, const std::string& message,
                      const std::function<void(const std::string&)>& reply) {
  return host().fire(PMC_EVENT_PLAYER_CHAT, &player, &message, reply, true);
}

namespace {
std::mutex player_join_observer_mutex;
PlayerJoinObserver player_join_observer;
std::mutex player_leave_observer_mutex;
PlayerLeaveObserver player_leave_observer;
std::mutex player_command_observer_mutex;
PlayerCommandObserver player_command_observer;
}  // namespace

void set_player_join_observer(PlayerJoinObserver observer) {
  std::lock_guard<std::mutex> lock(player_join_observer_mutex);
  player_join_observer = std::move(observer);
}

void fire_player_join(const std::string& player,
                      const std::function<void(const std::string&)>& reply) {
  host().fire(PMC_EVENT_PLAYER_JOIN, &player, nullptr, reply, false);
  // Native dispatch is done; give the engine-side observer (the Paper bridge)
  // a turn. It runs after the plugin callbacks so a Paper listener sees the
  // join after the same event's native plugins, and it cannot cancel anything.
  PlayerJoinObserver observer;
  {
    std::lock_guard<std::mutex> lock(player_join_observer_mutex);
    observer = player_join_observer;
  }
  if (!observer)
    return;
  try {
    observer(player);
  } catch (const std::exception& e) {
    mc::log::error("plugins: player-join observer threw: ", e.what());
  } catch (...) {
    mc::log::error("plugins: player-join observer threw");
  }
}

void set_player_leave_observer(PlayerLeaveObserver observer) {
  std::lock_guard<std::mutex> lock(player_leave_observer_mutex);
  player_leave_observer = std::move(observer);
}

void set_player_command_observer(PlayerCommandObserver observer) {
  std::lock_guard<std::mutex> lock(player_command_observer_mutex);
  player_command_observer = std::move(observer);
}

bool fire_player_command(const std::string& player, const std::string& line,
                         const std::function<void(const std::string&)>& reply) {
  // Copy under the lock, then call outside it: the observer may queue work and
  // must not hold this mutex, and shutdown may clear it while a command runs.
  PlayerCommandObserver observer;
  {
    std::lock_guard<std::mutex> lock(player_command_observer_mutex);
    observer = player_command_observer;
  }
  if (!observer)
    return false;
  try {
    return observer(player, line, reply);
  } catch (const std::exception& e) {
    mc::log::error("plugins: player-command observer threw: ", e.what());
  } catch (...) {
    mc::log::error("plugins: player-command observer threw");
  }
  return false;
}

void fire_player_leave(const std::string& player) {
  host().fire(PMC_EVENT_PLAYER_LEAVE, &player, nullptr, {}, false);
  // Native dispatch is done; give the engine-side observer (the Paper bridge)
  // a turn. It runs after the plugin callbacks so a Paper listener sees the
  // leave after the same event's native plugins, and it cannot cancel anything.
  PlayerLeaveObserver observer;
  {
    std::lock_guard<std::mutex> lock(player_leave_observer_mutex);
    observer = player_leave_observer;
  }
  if (!observer)
    return;
  try {
    observer(player);
  } catch (const std::exception& e) {
    mc::log::error("plugins: player-leave observer threw: ", e.what());
  } catch (...) {
    mc::log::error("plugins: player-leave observer threw");
  }
}

bool fire_player_damage(const std::string& player, const PlayerDamageEvent& damage) {
  return host().fire(PMC_EVENT_PLAYER_DAMAGE, &player, nullptr, {}, true, nullptr, nullptr,
                     nullptr, &damage);
}

bool fire_block_place(const std::string& player, const BlockEvent& block,
                      const std::function<void(const std::string&)>& reply) {
  return host().fire(PMC_EVENT_BLOCK_PLACE, &player, nullptr, reply, true, &block);
}

bool fire_block_break(const std::string& player, const BlockEvent& block,
                      const std::function<void(const std::string&)>& reply) {
  return host().fire(PMC_EVENT_BLOCK_BREAK, &player, nullptr, reply, true, &block);
}

bool fire_item_use_on(const std::string& player, const ItemUseEvent& use,
                      const std::function<void(const std::string&)>& reply) {
  return host().fire(PMC_EVENT_ITEM_USE_ON, &player, nullptr, reply, true, nullptr, &use);
}

void fire_player_item_use(const std::string& player, const std::string& item) {
  ItemUseEvent use;
  use.item = item;
  host().fire(PMC_EVENT_ITEM_USE, &player, nullptr, {}, false, nullptr, &use);
}

void fire_entity_death(const EntityDeathEvent& death) {
  host().fire(PMC_EVENT_ENTITY_DEATH, nullptr, nullptr, {}, false, nullptr, nullptr, &death);
}

void fire_player_death(const std::string& player, const EntityDeathEvent& death) {
  host().fire(PMC_EVENT_PLAYER_DEATH, &player, nullptr, {}, false, nullptr, nullptr, &death);
}

bool dispatch_command(const std::string& player, const std::vector<std::string>& tokens,
                      const std::function<void(const std::string&)>& reply,
                      std::string_view input) {
  return host().dispatch_command(player, tokens, reply, input);
}

} // namespace mc::plugins
