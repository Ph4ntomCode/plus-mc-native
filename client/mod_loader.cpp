// SPDX-License-Identifier: GPL-3.0-or-later
#include "mod_loader.h"

#include <plusmc/generated/client_abi.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include "pixel_font.h"

// The ABI deliberately makes this type opaque to mods. The loader owns its
// layout and only hands a pointer to it to a frame callback while that callback
// is running. The generated ABI header forward-declares this global tag.
struct pmc_client_frame {
  std::uint32_t* pixels = nullptr;
  int width = 0;
  int height = 0;
};

namespace mc::client {

namespace {

namespace fs = std::filesystem;

#if !defined(_WIN32)
using LibraryHandle = void*;
#else
using LibraryHandle = HMODULE;
#endif

std::string trim(std::string_view input) {
  std::size_t begin = 0;
  while (begin < input.size() && std::isspace(static_cast<unsigned char>(input[begin])))
    ++begin;
  std::size_t end = input.size();
  while (end > begin && std::isspace(static_cast<unsigned char>(input[end - 1])))
    --end;
  return std::string(input.substr(begin, end - begin));
}

std::string lower_ascii(std::string_view input) {
  std::string out(input);
  for (char& c : out)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

bool read_text_file(const fs::path& path, std::string* out, std::string* error) {
  std::error_code ec;
  const auto size = fs::file_size(path, ec);
  if (ec) {
    *error = "cannot stat " + path.string() + ": " + ec.message();
    return false;
  }
  if (size > 64 * 1024) {
    *error = path.string() + " is larger than 64 KiB";
    return false;
  }
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    *error = "cannot read " + path.string();
    return false;
  }
  out->assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  if (!in.good() && !in.eof()) {
    *error = "cannot read " + path.string();
    return false;
  }
  return true;
}

std::string parse_toml_string(const std::string& raw, bool* ok) {
  *ok = true;
  if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') {
    std::string out;
    for (std::size_t i = 1; i + 1 < raw.size(); ++i) {
      char c = raw[i];
      if (c != '\\') {
        out.push_back(c);
        continue;
      }
      if (i + 2 >= raw.size()) {
        *ok = false;
        return {};
      }
      const char escaped = raw[++i];
      switch (escaped) {
      case '"':
        out.push_back('"');
        break;
      case '\\':
        out.push_back('\\');
        break;
      case 'n':
        out.push_back('\n');
        break;
      case 'r':
        out.push_back('\r');
        break;
      case 't':
        out.push_back('\t');
        break;
      default:
        *ok = false;
        return {};
      }
    }
    return out;
  }
  if (raw.size() >= 2 && raw.front() == '\'' && raw.back() == '\'') {
    if (raw.find('\'', 1) != raw.size() - 1) {
      *ok = false;
      return {};
    }
    return raw.substr(1, raw.size() - 2);
  }
  if (raw.empty() || raw.front() == '"' || raw.back() == '"' || raw.front() == '\'' ||
      raw.back() == '\'') {
    *ok = false;
    return {};
  }
  for (char c : raw) {
    if (std::isspace(static_cast<unsigned char>(c)) || c == '#') {
      *ok = false;
      return {};
    }
  }
  return raw;
}

struct Manifest {
  std::string name;
  std::string version;
  std::string kind;
  std::string entry;
  std::string library;
  std::string author;
  std::string description;
  std::uint32_t api = 0;
};

bool parse_manifest(const fs::path& path, Manifest* out, std::string* error) {
  std::string text;
  if (!read_text_file(path, &text, error))
    return false;
  Manifest value;
  std::unordered_set<std::string> seen;
  int line_number = 0;
  std::size_t start = 0;
  while (start <= text.size()) {
    const std::size_t end = text.find('\n', start);
    std::string line =
        text.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    ++line_number;
    start = end == std::string::npos ? text.size() + 1 : end + 1;
    // Strip comments only outside quotes (both TOML string forms).
    char quote = 0;
    for (std::size_t i = 0; i < line.size(); ++i) {
      const char c = line[i];
      if (quote != 0) {
        if (c == '\\' && quote == '"' && i + 1 < line.size())
          ++i;
        else if (c == quote)
          quote = 0;
        continue;
      }
      if (c == '"' || c == '\'') {
        quote = c;
        continue;
      }
      if (c == '#') {
        line.resize(i);
        break;
      }
    }
    line = trim(line);
    if (line.empty())
      continue;
    const std::size_t equal = line.find('=');
    if (equal == std::string::npos) {
      *error = path.filename().string() + ": line " + std::to_string(line_number) +
               ": expected key = value";
      return false;
    }
    const std::string key = trim(line.substr(0, equal));
    const std::string raw = trim(line.substr(equal + 1));
    if (key.empty() || raw.empty()) {
      *error = path.filename().string() + ": line " + std::to_string(line_number) +
               ": empty key or value";
      return false;
    }
    if (!seen.insert(key).second) {
      *error = path.filename().string() + ": duplicate key '" + key + "'";
      return false;
    }
    bool ok = true;
    if (key == "api") {
      if (raw.empty() || !std::all_of(raw.begin(), raw.end(), [](unsigned char c) {
            return std::isdigit(c) != 0;
          })) {
        *error = path.filename().string() + ": api must be a positive integer";
        return false;
      }
      try {
        const auto parsed = std::stoul(raw);
        if (parsed > 0xFFFFFFFFul) {
          *error = path.filename().string() + ": api is out of range";
          return false;
        }
        value.api = static_cast<std::uint32_t>(parsed);
      } catch (...) {
        *error = path.filename().string() + ": api is not a valid integer";
        return false;
      }
      continue;
    }
    const std::string parsed = parse_toml_string(raw, &ok);
    if (!ok) {
      *error = path.filename().string() + ": line " + std::to_string(line_number) +
               ": invalid string value for '" + key + "'";
      return false;
    }
    if (key == "name")
      value.name = parsed;
    else if (key == "version")
      value.version = parsed;
    else if (key == "kind")
      value.kind = parsed;
    else if (key == "entry")
      value.entry = parsed;
    else if (key == "library")
      value.library = parsed;
    else if (key == "author")
      value.author = parsed;
    else if (key == "description")
      value.description = parsed;
    // Unknown keys are ignored so later compatible manifest additions do not
    // break older clients.
  }
  if (value.name.empty() || value.version.empty() || value.api == 0 || value.kind.empty() ||
      value.entry.empty() || value.library.empty()) {
    *error = path.filename().string() +
             ": manifest needs name, version, api, kind, entry and library";
    return false;
  }
  if (value.kind != "client") {
    *error = path.filename().string() + ": kind must be \"client\"";
    return false;
  }
  if (value.api != PMC_CLIENT_MANIFEST_API) {
    *error = path.filename().string() + ": api " + std::to_string(value.api) +
             " is not supported (expected " + std::to_string(PMC_CLIENT_MANIFEST_API) + ")";
    return false;
  }
  if (value.entry != "pmc_client_mod_entry") {
    *error = path.filename().string() + ": entry must be \"pmc_client_mod_entry\"";
    return false;
  }
  if (value.name.size() > 128 || value.version.size() > 128 || value.library.size() > 128) {
    *error = path.filename().string() + ": name, version and library are limited to 128 bytes";
    return false;
  }
  if (value.library.find('/') != std::string::npos ||
      value.library.find('\\') != std::string::npos || value.library.find('.') != std::string::npos ||
      value.library == "." || value.library == "..") {
    *error = path.filename().string() + ": library must be a plain file stem without an extension";
    return false;
  }
  *out = std::move(value);
  return true;
}

std::vector<std::string> library_suffixes() {
#if defined(_WIN32)
  return {".dll"};
#elif defined(__APPLE__)
  return {".dylib", ".so"};
#else
  return {".so", ".dylib"};
#endif
}

bool resolve_library(const fs::path& directory, const std::string& library, fs::path* out,
                     std::string* error) {
  const std::string suffix = fs::path(library).extension().string();
  if (suffix == ".so" || suffix == ".dylib" || suffix == ".dll") {
    const fs::path exact = directory / library;
    std::error_code ec;
    if (fs::is_regular_file(exact, ec)) {
      *out = exact;
      return true;
    }
    *error = "module library '" + library + "' is missing in " + directory.string();
    return false;
  }
  for (const std::string& extension : library_suffixes()) {
    const fs::path candidate = directory / (library + extension);
    std::error_code ec;
    if (fs::is_regular_file(candidate, ec)) {
      *out = candidate;
      return true;
    }
  }
  *error = "module library '" + library + "' is missing in " + directory.string();
  return false;
}

#if defined(_WIN32)
std::string windows_error_text(DWORD code) {
  wchar_t buffer[512]{};
  const DWORD length =
      FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0,
                     buffer, static_cast<DWORD>(std::size(buffer)), nullptr);
  std::size_t used = length ? static_cast<std::size_t>(length) : 0;
  while (used && (buffer[used - 1] == L'\r' || buffer[used - 1] == L'\n' || buffer[used - 1] == L' '))
    --used;
  if (!used)
    return "Windows error " + std::to_string(static_cast<unsigned long>(code));
  const int bytes = WideCharToMultiByte(CP_UTF8, 0, buffer, static_cast<int>(used), nullptr, 0,
                                        nullptr, nullptr);
  std::string text(bytes > 0 ? static_cast<std::size_t>(bytes) : 0, '\0');
  if (bytes > 0)
    WideCharToMultiByte(CP_UTF8, 0, buffer, static_cast<int>(used), text.data(), bytes, nullptr,
                        nullptr);
  return text;
}
#endif

LibraryHandle open_library(const fs::path& path, std::string* error) {
  std::error_code ec;
  fs::path absolute = fs::absolute(path, ec);
  if (ec)
    absolute = path;
  absolute = absolute.lexically_normal();
#if defined(_WIN32)
  HMODULE handle = LoadLibraryExW(absolute.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (handle == nullptr)
    *error = "cannot load " + absolute.string() + ": " +
             windows_error_text(GetLastError());
  return handle;
#else
  dlerror();
  void* handle = dlopen(absolute.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (handle == nullptr) {
    const char* message = dlerror();
    *error = "cannot load " + absolute.string() + ": " +
             (message != nullptr ? message : "unknown dynamic loader error");
  }
  return handle;
#endif
}

void close_library(LibraryHandle handle) {
  if (handle == nullptr)
    return;
#if defined(_WIN32)
  FreeLibrary(handle);
#else
  dlclose(handle);
#endif
}

const pmc_client_module* module_symbol(LibraryHandle handle, const std::string& entry,
                                       std::string* error) {
#if defined(_WIN32)
  FARPROC symbol = GetProcAddress(handle, entry.c_str());
  if (symbol == nullptr) {
    *error = "missing entry symbol '" + entry + "': " + windows_error_text(GetLastError());
    return nullptr;
  }
  using EntryFn = const pmc_client_module* (*)();
  static_assert(sizeof(EntryFn) == sizeof(symbol));
  EntryFn fn = nullptr;
  std::memcpy(&fn, &symbol, sizeof(fn));
#else
  dlerror();
  void* symbol = dlsym(handle, entry.c_str());
  if (symbol == nullptr) {
    const char* message = dlerror();
    *error = "missing entry symbol '" + entry + "': " +
             (message != nullptr ? message : "unknown dynamic loader error");
    return nullptr;
  }
  using EntryFn = const pmc_client_module* (*)();
  EntryFn fn = nullptr;
  std::memcpy(&fn, &symbol, sizeof(fn));
#endif
  const pmc_client_module* descriptor = fn();
  if (descriptor == nullptr) {
    *error = "entry symbol '" + entry + "' returned null";
    return nullptr;
  }
  return descriptor;
}

} // namespace

struct Module;
struct HostHandle {
  ClientModHost::Impl* impl = nullptr;
  Module* module = nullptr;
};
struct ClientModHost::Impl {
  struct Listener {
    std::uint32_t type = 0;
    pmc_client_event_fn function = nullptr;
    void* data = nullptr;
  };
  struct Task {
    std::uint64_t id = 0;
    std::uint32_t repeat = 0;
    std::uint64_t due = 0;
    pmc_client_task_fn function = nullptr;
    void* data = nullptr;
    bool cancelled = false;
  };
  std::mutex mutex;
  std::vector<std::unique_ptr<Module>> modules;
  std::uint64_t tick_count = 0;
  std::uint64_t frame_count = 0;
  std::uint64_t next_task_id = 1;
  std::string player;
  bool server_active = false;
  bool enabled = false;
  bool enabling = false;
  std::mutex log_mutex;
  static constexpr const char* kVersion =
#if defined(PLUSMC_VERSION_STRING)
      PLUSMC_VERSION_STRING;
#else
      "0.1.0";
#endif

  void log_line(const std::string& name, const char* level, const char* message) {
    std::lock_guard<std::mutex> lock(log_mutex);
    std::fprintf(stderr, "client-mods: [%s] %s: %s\n", name.c_str(), level,
                 message != nullptr ? message : "");
    std::fflush(stderr);
  }
};

struct Module {
  Manifest manifest;
  fs::path directory;
  fs::path library_path;
  LibraryHandle handle = nullptr;
  pmc_client_module descriptor{}; // copied scalar fields and callbacks
  std::string module_name, module_version;
  HostHandle host;
  pmc_client_api api{};
  void* data = nullptr;
  bool loaded = false;
  bool enabled = false;
  std::vector<ClientModHost::Impl::Listener> listeners;
  std::vector<ClientModHost::Impl::Task> tasks;
};

namespace {

void dispatch_client_event(ClientModHost::Impl& impl, std::uint32_t type,
                           const std::string& player, pmc_client_frame* frame) {
  pmc_client_event event{};
  event.struct_size = sizeof(event);
  event.event_type = type;
  event.tick = impl.tick_count;
  event.player = player.c_str();
  event.frame = frame;
  std::vector<std::pair<Module*, ClientModHost::Impl::Listener>> snapshot;
  {
    std::lock_guard<std::mutex> lock(impl.mutex);
    for (auto& module : impl.modules) {
      if (!module->enabled)
        continue;
      for (const auto& listener : module->listeners)
        if (listener.type == type)
          snapshot.emplace_back(module.get(), listener);
    }
  }
  const bool frame_event =
      type == PMC_CLIENT_EVENT_WORLD_FRAME || type == PMC_CLIENT_EVENT_MENU_FRAME;
  for (auto& [module, listener] : snapshot) {
    try {
      listener.function(listener.data, &event);
    } catch (const std::exception& exception) {
      impl.log_line(module->manifest.name, "error",
                    (std::string(frame_event ? "frame callback threw: "
                                              : "event callback threw: ") +
                     exception.what())
                        .c_str());
    } catch (...) {
      impl.log_line(module->manifest.name, "error",
                    frame_event ? "frame callback threw an unknown exception"
                                : "event callback threw an unknown exception");
    }
  }
}

std::string level_name(int level) {
  switch (level) {
  case PMC_CLIENT_LOG_DEBUG:
    return "debug";
  case PMC_CLIENT_LOG_INFO:
    return "info";
  case PMC_CLIENT_LOG_WARN:
    return "warn";
  case PMC_CLIENT_LOG_ERROR:
    return "error";
  default:
    return "log";
  }
}

// Host callbacks receive an opaque HostHandle. Every function validates the
// handle before touching module state so a stale host pointer is refused rather
// than dereferenced.
Module* module_of(void* host) {
  if (host == nullptr)
    return nullptr;
  auto* handle = static_cast<HostHandle*>(host);
  if (handle->impl == nullptr || handle->module == nullptr)
    return nullptr;
  if (handle->module->host.impl != handle->impl || !handle->module->loaded)
    return nullptr;
  return handle->module;
}

void host_log(void* host, int level, const char* message) {
  auto* module = module_of(host);
  if (module == nullptr || module->host.impl == nullptr)
    return;
  module->host.impl->log_line(module->manifest.name, level_name(level).c_str(), message);
}

int host_on(void* host, std::uint32_t event_type, pmc_client_event_fn function, void* data) {
  auto* module = module_of(host);
  if (module == nullptr || function == nullptr || !module->loaded ||
      (module->enabled && module->host.impl->enabled))
    return -1;
  if (event_type < PMC_CLIENT_EVENT_TICK || event_type > PMC_CLIENT_EVENT_SERVER_LEAVE)
    return -1;
  auto& impl = *module->host.impl;
  // Registration is accepted during on_load and on_enable only. After enable()
  // finishes, `enabled` is true while `enabling` is false.
  if (impl.enabled && !impl.enabling)
    return -1;
  std::lock_guard<std::mutex> lock(impl.mutex);
  module->listeners.push_back(ClientModHost::Impl::Listener{event_type, function, data});
  return 0;
}

std::uint64_t host_schedule(void* host, std::uint32_t delay, std::uint32_t repeat,
                            pmc_client_task_fn function, void* data) {
  auto* module = module_of(host);
  if (module == nullptr || function == nullptr || module->host.impl == nullptr)
    return 0;
  auto& impl = *module->host.impl;
  std::lock_guard<std::mutex> lock(impl.mutex);
  if (!module->loaded)
    return 0;
  const std::uint64_t id = impl.next_task_id++;
  module->tasks.push_back(
      ClientModHost::Impl::Task{id, repeat, impl.tick_count + delay, function, data, false});
  return id;
}

int host_cancel(void* host, std::uint64_t task_id) {
  auto* module = module_of(host);
  if (module == nullptr || module->host.impl == nullptr || task_id == 0)
    return -1;
  auto& impl = *module->host.impl;
  std::lock_guard<std::mutex> lock(impl.mutex);
  for (auto& task : module->tasks) {
    if (task.id == task_id && !task.cancelled) {
      task.cancelled = true;
      return 0;
    }
  }
  return -1;
}

std::uint64_t host_ticks(void* host) {
  auto* module = module_of(host);
  if (module == nullptr || module->host.impl == nullptr)
    return 0;
  return module->host.impl->tick_count;
}

const char* host_version(void* host) {
  auto* module = module_of(host);
  if (module == nullptr || module->host.impl == nullptr)
    return nullptr;
  return ClientModHost::Impl::kVersion;
}

bool valid_frame(const pmc_client_frame* frame) {
  return frame != nullptr && frame->pixels != nullptr && frame->width > 0 && frame->height > 0;
}

std::int32_t host_frame_width(pmc_client_frame* frame) {
  return valid_frame(frame) ? frame->width : 0;
}

std::int32_t host_frame_height(pmc_client_frame* frame) {
  return valid_frame(frame) ? frame->height : 0;
}

void blend_pixel(pmc_client_frame* frame, int x, int y, std::uint32_t argb) {
  if (x < 0 || y < 0 || x >= frame->width || y >= frame->height)
    return;
  const std::uint32_t alpha = (argb >> 24) & 0xFFu;
  if (alpha == 0)
    return;
  std::uint32_t& destination =
      frame->pixels[static_cast<std::size_t>(y) * static_cast<std::size_t>(frame->width) +
                    static_cast<std::size_t>(x)];
  const std::uint32_t source = argb & 0x00FFFFFFu;
  if (alpha == 0xFFu) {
    destination = source;
    return;
  }
  const auto channel = [alpha](std::uint32_t dst, std::uint32_t src) {
    return (dst * (255u - alpha) + src * alpha + 127u) / 255u;
  };
  const std::uint32_t r = channel((destination >> 16) & 0xFFu, (source >> 16) & 0xFFu);
  const std::uint32_t g = channel((destination >> 8) & 0xFFu, (source >> 8) & 0xFFu);
  const std::uint32_t b = channel(destination & 0xFFu, source & 0xFFu);
  destination = (r << 16) | (g << 8) | b;
}

void host_frame_rect(pmc_client_frame* frame, std::int32_t x, std::int32_t y, std::int32_t width,
                     std::int32_t height, std::uint32_t argb) {
  if (!valid_frame(frame) || width == 0 || height == 0)
    return;
  std::int64_t x0 = x;
  std::int64_t y0 = y;
  std::int64_t x1 = static_cast<std::int64_t>(x) + width;
  std::int64_t y1 = static_cast<std::int64_t>(y) + height;
  if (x1 < x0)
    std::swap(x0, x1);
  if (y1 < y0)
    std::swap(y0, y1);
  x0 = std::clamp<std::int64_t>(x0, 0, frame->width);
  y0 = std::clamp<std::int64_t>(y0, 0, frame->height);
  x1 = std::clamp<std::int64_t>(x1, 0, frame->width);
  y1 = std::clamp<std::int64_t>(y1, 0, frame->height);
  if (x0 >= x1 || y0 >= y1)
    return;
  for (std::int64_t py = y0; py < y1; ++py)
    for (std::int64_t px = x0; px < x1; ++px)
      blend_pixel(frame, static_cast<int>(px), static_cast<int>(py), argb);
}

void host_frame_text(pmc_client_frame* frame, std::int32_t x, std::int32_t y, const char* utf8,
                     std::uint32_t argb) {
  if (!valid_frame(frame) || utf8 == nullptr)
    return;
  constexpr int kScale = 2;
  constexpr int kAdvance = 6 * kScale;
  constexpr int kHeight = 7 * kScale;
  int cursor = x;
  std::size_t count = 0;
  for (const char* p = utf8; *p != '\0' && count < 1024; ++p, ++count) {
    const unsigned char ch = static_cast<unsigned char>(*p);
    if (ch == '\n') {
      x = cursor;
      y += kHeight + 2;
      cursor = x;
      continue;
    }
    const std::uint8_t* rows = glyph_rows(static_cast<char>(ch));
    if (rows != nullptr) {
      for (int row = 0; row < 7; ++row) {
        for (int column = 0; column < 5; ++column) {
          if ((rows[row] & (16u >> column)) == 0)
            continue;
          for (int sy = 0; sy < kScale; ++sy)
            for (int sx = 0; sx < kScale; ++sx) {
              const int px = cursor + column * kScale + sx;
              const int py = y + row * kScale + sy;
              blend_pixel(frame, px + 1, py + 1, 0xFF303030u);
              blend_pixel(frame, px, py, argb);
            }
        }
      }
    }
    cursor += kAdvance;
  }
}

} // namespace

ClientModHost::ClientModHost() : impl_(std::make_unique<Impl>()) {}
ClientModHost::~ClientModHost() { unload(); }

bool ClientModHost::load(const std::string& mods_dir, std::string* error) {
  if (error != nullptr)
    error->clear();
  unload();
  impl_->tick_count = 0;
  impl_->frame_count = 0;
  impl_->next_task_id = 1;
  impl_->player.clear();
  impl_->server_active = false;
  if (mods_dir.empty()) {
    if (error != nullptr)
      *error = "a client mods directory is required";
    return false;
  }
  std::error_code ec;
  const fs::path root(mods_dir);
  if (!fs::is_directory(root, ec)) {
    if (error != nullptr)
      *error = "mods directory does not exist or is not a directory: " + mods_dir;
    return false;
  }
  std::vector<fs::path> directories;
  for (const auto& entry : fs::directory_iterator(root, ec)) {
    if (ec)
      break;
    std::error_code type_ec;
    if (entry.is_directory(type_ec))
      directories.push_back(entry.path());
    else if (entry.is_regular_file(type_ec) && entry.path().filename() == "+mc-client.toml") {
      if (error != nullptr)
        *error = "manifest must be inside a module directory, not at the mods root: " +
                 entry.path().string();
      return false;
    }
  }
  if (ec) {
    if (error != nullptr)
      *error = "cannot read mods directory " + mods_dir + ": " + ec.message();
    return false;
  }
  std::sort(directories.begin(), directories.end(), [](const fs::path& a, const fs::path& b) {
    return a.filename().string() < b.filename().string();
  });
  if (directories.empty()) {
    if (error != nullptr)
      *error = "no client mods found in " + mods_dir;
    return false;
  }
  std::unordered_set<std::string> names;
  for (const fs::path& directory : directories) {
    const fs::path manifest_path = directory / "+mc-client.toml";
    if (!fs::is_regular_file(manifest_path, ec)) {
      if (error != nullptr)
        *error = directory.filename().string() + ": missing +mc-client.toml";
      unload();
      return false;
    }
    Manifest manifest;
    std::string manifest_error;
    if (!parse_manifest(manifest_path, &manifest, &manifest_error)) {
      if (error != nullptr)
        *error = directory.filename().string() + ": " + manifest_error;
      unload();
      return false;
    }
    if (!names.insert(lower_ascii(manifest.name)).second) {
      if (error != nullptr)
        *error = "duplicate client mod name '" + manifest.name + "'";
      unload();
      return false;
    }
    fs::path library_path;
    std::string library_error;
    if (!resolve_library(directory, manifest.library, &library_path, &library_error)) {
      if (error != nullptr)
        *error = manifest.name + ": " + library_error;
      unload();
      return false;
    }
    auto module = std::make_unique<Module>();
    module->manifest = manifest;
    module->directory = directory;
    module->library_path = library_path;
    module->host.impl = impl_.get();
    module->host.module = module.get();
    std::string open_error;
    module->handle = open_library(library_path, &open_error);
    if (module->handle == nullptr) {
      if (error != nullptr)
        *error = manifest.name + ": " + open_error;
      unload();
      return false;
    }
    const pmc_client_module* descriptor =
        module_symbol(module->handle, manifest.entry, &open_error);
    if (descriptor == nullptr) {
      if (error != nullptr)
        *error = manifest.name + ": " + open_error;
      close_library(module->handle);
      unload();
      return false;
    }
    if (descriptor->struct_size < offsetof(pmc_client_module, on_unload) +
                                     sizeof(descriptor->on_unload)) {
      if (error != nullptr)
        *error = manifest.name + ": module descriptor is too small for client ABI 1";
      close_library(module->handle);
      unload();
      return false;
    }
    if (descriptor->abi_version != PMC_CLIENT_ABI_VERSION) {
      if (error != nullptr)
        *error = manifest.name + ": module ABI " + std::to_string(descriptor->abi_version) +
                 " does not match client ABI " + std::to_string(PMC_CLIENT_ABI_VERSION);
      close_library(module->handle);
      unload();
      return false;
    }
    if (descriptor->name == nullptr || descriptor->version == nullptr ||
        descriptor->on_load == nullptr || descriptor->on_enable == nullptr ||
        descriptor->on_disable == nullptr || descriptor->on_unload == nullptr) {
      if (error != nullptr)
        *error = manifest.name + ": module descriptor has a null name, version or lifecycle callback";
      close_library(module->handle);
      unload();
      return false;
    }
    module->module_name = descriptor->name;
    module->module_version = descriptor->version;
    if (module->module_name.empty() || module->module_version.empty() ||
        module->module_name != manifest.name) {
      if (error != nullptr)
        *error = manifest.name + ": module descriptor identity '" + module->module_name +
                 "' does not match the manifest";
      close_library(module->handle);
      unload();
      return false;
    }
    module->descriptor.struct_size = sizeof(pmc_client_module);
    module->descriptor.abi_version = descriptor->abi_version;
    module->descriptor.name = module->module_name.c_str();
    module->descriptor.version = module->module_version.c_str();
    module->descriptor.on_load = descriptor->on_load;
    module->descriptor.on_enable = descriptor->on_enable;
    module->descriptor.on_disable = descriptor->on_disable;
    module->descriptor.on_unload = descriptor->on_unload;
    module->api.struct_size = sizeof(pmc_client_api);
    module->api.abi_version = PMC_CLIENT_ABI_VERSION;
    module->api.host = &module->host;
    module->api.log = &host_log;
    module->api.on = &host_on;
    module->api.schedule = &host_schedule;
    module->api.cancel = &host_cancel;
    module->api.tick_count = &host_ticks;
    module->api.client_version = &host_version;
    module->api.frame_width = &host_frame_width;
    module->api.frame_height = &host_frame_height;
    module->api.frame_rect = &host_frame_rect;
    module->api.frame_text = &host_frame_text;

    int result = 0;
    Module* raw = module.get();
    impl_->modules.push_back(std::move(module));
    try {
      raw->loaded = true;
      result = raw->descriptor.on_load(&raw->api, &raw->data);
    } catch (const std::exception& exception) {
      if (error != nullptr)
        *error = manifest.name + ": on_load threw: " + exception.what();
      const LibraryHandle handle = raw->handle;
      raw->handle = nullptr;
      raw->loaded = false;
      try {
        raw->descriptor.on_unload(raw->data);
      } catch (...) {
      }
      impl_->modules.pop_back();
      close_library(handle);
      unload();
      return false;
    } catch (...) {
      if (error != nullptr)
        *error = manifest.name + ": on_load threw an unknown exception";
      const LibraryHandle handle = raw->handle;
      raw->handle = nullptr;
      raw->loaded = false;
      try {
        raw->descriptor.on_unload(raw->data);
      } catch (...) {
      }
      impl_->modules.pop_back();
      close_library(handle);
      unload();
      return false;
    }
    if (result != 0) {
      if (error != nullptr)
        *error = manifest.name + ": on_load refused with status " + std::to_string(result);
      const LibraryHandle handle = raw->handle;
      raw->handle = nullptr;
      raw->loaded = false;
      try {
        raw->descriptor.on_unload(raw->data);
      } catch (...) {
      }
      impl_->modules.pop_back();
      close_library(handle);
      unload();
      return false;
    }
  }
  return true;
}

bool ClientModHost::enable(std::string* error) {
  if (error != nullptr)
    error->clear();
  if (impl_->modules.empty()) {
    if (error != nullptr)
      *error = "no client mods are loaded";
    return false;
  }
  if (impl_->enabled)
    return true;
  impl_->enabling = true;
  bool ok = true;
  std::string failure;
  for (auto& module : impl_->modules) {
    try {
      module->enabled = true;
      module->descriptor.on_enable(module->data);
    } catch (const std::exception& exception) {
      ok = false;
      failure = module->manifest.name + ": on_enable threw: " + exception.what();
      break;
    } catch (...) {
      ok = false;
      failure = module->manifest.name + ": on_enable threw an unknown exception";
      break;
    }
  }
  impl_->enabling = false;
  if (!ok) {
    if (error != nullptr)
      *error = failure;
    unload();
    return false;
  }
  impl_->enabled = true;
  return true;
}

void ClientModHost::tick() {
  if (!impl_->enabled)
    return;
  ++impl_->tick_count;
  dispatch_client_event(*impl_, PMC_CLIENT_EVENT_TICK, impl_->player, nullptr);

  // Snapshot due task identities, invoke them outside the lock, then keep or
  // drop each task. A task can cancel itself or another task during its
  // callback; erase happens only after every callback returns.
  struct Pending {
    Module* module;
    std::uint64_t id;
    pmc_client_task_fn function;
    void* data;
    std::uint32_t repeat;
  };
  std::vector<Pending> due;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (auto& module : impl_->modules) {
      if (!module->enabled)
        continue;
      for (const auto& task : module->tasks) {
        if (!task.cancelled && task.due <= impl_->tick_count)
          due.push_back(Pending{module.get(), task.id, task.function, task.data, task.repeat});
      }
    }
  }
  for (const Pending& pending : due) {
    bool active = false;
    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      for (const auto& task : pending.module->tasks)
        if (task.id == pending.id) {
          active = !task.cancelled;
          break;
        }
    }
    if (!active)
      continue;
    try {
      pending.function(pending.data);
    } catch (const std::exception& exception) {
      impl_->log_line(pending.module->manifest.name, "error",
                      (std::string("scheduled task threw: ") + exception.what()).c_str());
    } catch (...) {
      impl_->log_line(pending.module->manifest.name, "error",
                      "scheduled task threw an unknown exception");
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (auto& task : pending.module->tasks) {
      if (task.id != pending.id)
        continue;
      if (pending.repeat == 0 || task.cancelled)
        task.cancelled = true;
      else
        task.due = impl_->tick_count + std::max<std::uint32_t>(1, pending.repeat);
      break;
    }
  }
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (auto& module : impl_->modules)
      module->tasks.erase(std::remove_if(module->tasks.begin(), module->tasks.end(),
                                         [](const auto& task) { return task.cancelled; }),
                          module->tasks.end());
  }
}

void ClientModHost::server_join(const std::string& player) {
  if (!impl_->enabled)
    return;
  impl_->player = player;
  impl_->server_active = true;
  dispatch_client_event(*impl_, PMC_CLIENT_EVENT_SERVER_JOIN, impl_->player, nullptr);
}

void ClientModHost::server_leave() {
  if (!impl_->enabled || !impl_->server_active)
    return;
  dispatch_client_event(*impl_, PMC_CLIENT_EVENT_SERVER_LEAVE, impl_->player, nullptr);
  impl_->player.clear();
  impl_->server_active = false;
}

void ClientModHost::begin_frame(std::uint32_t* pixels, int width, int height, bool world,
                                const std::string& player) {
  if (!impl_->enabled)
    return;
  pmc_client_frame frame{pixels, width, height};
  ++impl_->frame_count;
  dispatch_client_event(*impl_,
                        world ? PMC_CLIENT_EVENT_WORLD_FRAME : PMC_CLIENT_EVENT_MENU_FRAME,
                        player, &frame);
}

void ClientModHost::unload() {
  for (auto it = impl_->modules.rbegin(); it != impl_->modules.rend(); ++it) {
    Module& module = **it;
    if (module.handle == nullptr)
      continue;
    if (module.enabled) {
      try {
        module.descriptor.on_disable(module.data);
      } catch (...) {
      }
      module.enabled = false;
    }
    if (module.loaded) {
      try {
        module.descriptor.on_unload(module.data);
      } catch (...) {
      }
      module.loaded = false;
    }
    close_library(module.handle);
    module.handle = nullptr;
  }
  impl_->modules.clear();
  impl_->enabled = false;
  impl_->enabling = false;
  impl_->player.clear();
  impl_->server_active = false;
}

int ClientModHost::loaded() const { return static_cast<int>(impl_->modules.size()); }
std::uint64_t ClientModHost::ticks() const { return impl_->tick_count; }
std::uint64_t ClientModHost::frames() const { return impl_->frame_count; }

} // namespace mc::client
