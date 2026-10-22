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

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#error "+MC's plugin loader is POSIX-only for now (dlopen/dlsym); see docs/WINDOWS_PORT.md"
#else
#include <dlfcn.h>
#endif

#include "core/log.h"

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

struct Manifest {
  std::string name;
  std::string version;
  std::string library;
  std::string entry = "pmc_plugin_entry";
  std::string author;
  std::string description;
  uint32_t api = PMC_PLUGIN_MANIFEST_API;
};

struct LoadedPlugin {
  std::string name;
  std::string version;
  std::string dir;
  std::string library;
  void* handle = nullptr;
  const pmc_plugin* descriptor = nullptr;
  void* data = nullptr;
  bool enabled = false;
  bool disabled = false;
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
  pmc_command_fn fn = nullptr;
  void* data = nullptr;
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

// The manifest is deliberately a tiny TOML subset: `key = "value"`, `#`
// comments, no tables or arrays. A plugin that needs more reads its own
// config; the manifest is what the *host* has to understand.
bool read_manifest(const std::filesystem::path& path, Manifest* out, std::string* error) {
  std::ifstream in(path);
  if (!in) {
    *error = "cannot read " + path.string();
    return false;
  }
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
      *error = path.string() + ":" + std::to_string(number) + ": expected key = value";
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
    else if (key == "api") {
      char* end = nullptr;
      const unsigned long parsed = std::strtoul(value.c_str(), &end, 10);
      if (end == value.c_str() || *end != '\0') {
        *error = path.string() + ":" + std::to_string(number) + ": api must be an integer";
        return false;
      }
      out->api = static_cast<uint32_t>(parsed);
    }
    // Unknown keys are ignored on purpose: a newer manifest can carry keys an
    // older host does not read yet.
  }
  if (out->name.empty() || out->version.empty() || out->library.empty()) {
    *error = path.string() + ": name, version and library are required";
    return false;
  }
  return true;
}

std::string library_suffix() {
#if defined(__APPLE__)
  return ".dylib";
#else
  return ".so";
#endif
}

std::filesystem::path resolve_library(const std::filesystem::path& dir, const std::string& name) {
  const std::filesystem::path exact = dir / name;
  std::error_code ec;
  if (std::filesystem::is_regular_file(exact, ec))
    return exact;
  for (const std::string& candidate : {name + library_suffix(), "lib" + name + library_suffix(),
                                       name + ".so", name + ".dylib", name + ".dll"}) {
    const std::filesystem::path path = dir / candidate;
    if (std::filesystem::is_regular_file(path, ec))
      return path;
  }
  return {};
}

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

// The plugin whose callback is running on this thread, for log attribution.
thread_local const LoadedPlugin* tls_current = nullptr;

} // namespace

struct Host::Impl {
  pmc_host_api api{};
  mutable std::mutex mutex;
  std::vector<std::unique_ptr<LoadedPlugin>> plugins;
  std::vector<Listener> listeners;
  std::vector<Command> commands;
  std::vector<Task> tasks;
  std::size_t failed = 0;
  std::atomic<uint64_t> now{0};
  uint64_t next_task_id = 1;
  // The engine's read-only lookups (Host::set_accessors). Copied out under
  // `mutex` before they are called, so a plugin's query never runs engine code
  // while the host's registries are locked.
  PlayerLookup player_lookup;
  BlockLookup block_lookup;
  // Only non-null while a lifecycle callback runs. Atomic because a handler on
  // a session thread may call the host table concurrently with on_enable.
  std::atomic<LoadedPlugin*> current{nullptr};
  bool unloaded = false;

  LoadedPlugin* load_one(const std::filesystem::path& dir);
  void enable_one(LoadedPlugin& plugin);
  void pump(uint64_t ticks);
};

// ---- the C host table -------------------------------------------------------

namespace {

Host::Impl& impl_of(void* host) {
  return *static_cast<Host::Impl*>(host);
}

const char* current_name() {
  return tls_current != nullptr ? tls_current->name.c_str() : "plugin";
}

void api_log(void* host, int level, const char* message) {
  (void)host;
  mc::log::detail::compose(log_level(level), "plugins: [", current_name(), "] ",
                           message != nullptr ? message : "");
}

int api_on(void* host, uint32_t event_type, pmc_event_fn fn, void* data) {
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
    break;
  default:
    mc::log::warn("plugins: [", current_name(), "] unknown event type ", event_type);
    return -1;
  }
  LoadedPlugin* const owner = impl.current.load();
  if (owner == nullptr) {
    mc::log::warn("plugins: [", current_name(),
                  "] listeners can only be registered while the plugin is loading");
    return -1;
  }
  std::lock_guard<std::mutex> lock(impl.mutex);
  impl.listeners.push_back(Listener{event_type, fn, data, owner});
  return 0;
}

int api_command(void* host, const char* name, const char* usage, pmc_command_fn fn, void* data) {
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
  if (command.empty() || command.find(' ') != std::string::npos) {
    mc::log::warn("plugins: [", current_name(), "] invalid command name '", name, "'");
    return -1;
  }
  LoadedPlugin* const owner = impl.current.load();
  if (owner == nullptr) {
    mc::log::warn("plugins: [", current_name(),
                  "] commands can only be registered while the plugin is loading");
    return -1;
  }
  std::lock_guard<std::mutex> lock(impl.mutex);
  for (const Command& existing : impl.commands) {
    if (existing.name == command) {
      mc::log::warn("plugins: [", current_name(), "] command '", command,
                    "' is already registered (by ", existing.owner->name, ")");
      return -1;
    }
  }
  impl.commands.push_back(Command{command, usage != nullptr ? usage : "", fn, data, owner});
  return 0;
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
  Host::Impl& impl = impl_of(host);
  LoadedPlugin* const owner = impl.current.load();
  if (fn == nullptr || owner == nullptr) {
    mc::log::warn("plugins: [", current_name(),
                  "] tasks need a callback and must be scheduled from a lifecycle callback");
    return 0;
  }
  std::lock_guard<std::mutex> lock(impl.mutex);
  const uint64_t id = impl.next_task_id++;
  const uint64_t due = impl.now.load() + (delay_ticks == 0 ? 1 : delay_ticks);
  impl.tasks.push_back(Task{id, due, repeat_ticks, fn, data, owner, false});
  return id;
}

int api_cancel(void* host, uint64_t task_id) {
  Host::Impl& impl = impl_of(host);
  std::lock_guard<std::mutex> lock(impl.mutex);
  for (Task& task : impl.tasks) {
    if (task.id == task_id) {
      task.cancelled = true;
      return 0;
    }
  }
  return -1;
}

uint64_t api_tick_count(void* host) {
  return impl_of(host).now.load();
}

const char* api_server_version(void* host) {
  (void)host;
  static const std::string version =
      std::string("plusmc ") + PLUSMC_VERSION_STRING + " (protocol 776)";
  return version.c_str();
}

int api_player_get(void* host, const char* name, pmc_player* out) {
  if (host == nullptr || name == nullptr || out == nullptr ||
      out->struct_size < sizeof(pmc_player))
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
  std::strncpy(out->name, view.name.c_str(), sizeof(out->name) - 1);
  out->name[sizeof(out->name) - 1] = '\0';
  out->x = view.x;
  out->y = view.y;
  out->z = view.z;
  out->yaw = view.yaw;
  out->pitch = view.pitch;
  out->gamemode = view.gamemode;
  out->health = view.health;
  out->entity_id = view.entity_id;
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

} // namespace

// ---- loading ----------------------------------------------------------------

LoadedPlugin* Host::Impl::load_one(const std::filesystem::path& dir) {
  const std::filesystem::path manifest_path = dir / kManifestName;
  Manifest manifest;
  std::string why;
  if (!read_manifest(manifest_path, &manifest, &why)) {
    mc::log::error("plugins: ", why);
    ++failed;
    return nullptr;
  }
  if (manifest.api != PMC_PLUGIN_ABI_VERSION) {
    mc::log::error("plugins: ", manifest.name, " wants ABI ", manifest.api,
                   " but this engine is ABI ", PMC_PLUGIN_ABI_VERSION);
    ++failed;
    return nullptr;
  }
  const std::filesystem::path library = resolve_library(dir, manifest.library);
  if (library.empty()) {
    mc::log::error("plugins: ", manifest.name, ": cannot find library '", manifest.library, "' in ",
                   dir.string());
    ++failed;
    return nullptr;
  }
  void* handle = dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (handle == nullptr) {
    const char* message = dlerror();
    mc::log::error("plugins: ", manifest.name,
                   ": dlopen failed: ", message != nullptr ? message : "unknown error");
    ++failed;
    return nullptr;
  }
  using EntryFn = const pmc_plugin* (*)();
  EntryFn entry = reinterpret_cast<EntryFn>(dlsym(handle, manifest.entry.c_str()));
  if (entry == nullptr) {
    mc::log::error("plugins: ", manifest.name, ": no '", manifest.entry, "' symbol in ",
                   library.string());
    dlclose(handle);
    ++failed;
    return nullptr;
  }
  const pmc_plugin* descriptor = nullptr;
  try {
    descriptor = entry();
  } catch (...) {
    mc::log::error("plugins: ", manifest.name, ": ", manifest.entry, " threw");
    dlclose(handle);
    ++failed;
    return nullptr;
  }
  if (descriptor == nullptr) {
    mc::log::error("plugins: ", manifest.name, ": ", manifest.entry, " returned null");
    dlclose(handle);
    ++failed;
    return nullptr;
  }
  if (descriptor->abi_version != PMC_PLUGIN_ABI_VERSION) {
    mc::log::error("plugins: ", manifest.name, ": descriptor says ABI ", descriptor->abi_version,
                   " but this engine is ABI ", PMC_PLUGIN_ABI_VERSION);
    dlclose(handle);
    ++failed;
    return nullptr;
  }
  if (descriptor->struct_size < offsetof(pmc_plugin, on_unload)) {
    mc::log::error("plugins: ", manifest.name, ": descriptor struct_size ", descriptor->struct_size,
                   " is smaller than ABI 1's layout");
    dlclose(handle);
    ++failed;
    return nullptr;
  }
  if (descriptor->name == nullptr || manifest.name != descriptor->name) {
    mc::log::error("plugins: ", manifest.name, ": descriptor name '",
                   descriptor->name != nullptr ? descriptor->name : "(null)",
                   "' does not match the manifest");
    dlclose(handle);
    ++failed;
    return nullptr;
  }
  {
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto& existing : plugins) {
      if (existing->name == descriptor->name) {
        mc::log::error("plugins: ", manifest.name, ": already loaded from ", existing->dir);
        dlclose(handle);
        ++failed;
        return nullptr;
      }
    }
  }

  auto plugin = std::make_unique<LoadedPlugin>();
  plugin->name = manifest.name;
  plugin->version = manifest.version;
  plugin->dir = dir.string();
  plugin->library = library.string();
  plugin->handle = handle;
  plugin->descriptor = descriptor;

  if (descriptor->on_load != nullptr) {
    current.store(plugin.get());
    tls_current = plugin.get();
    int rc = 0;
    try {
      rc = descriptor->on_load(&api, &plugin->data);
    } catch (const std::exception& e) {
      mc::log::error("plugins: ", plugin->name, ": on_load threw: ", e.what());
      rc = 1;
    } catch (...) {
      mc::log::error("plugins: ", plugin->name, ": on_load threw");
      rc = 1;
    }
    tls_current = nullptr;
    current.store(nullptr);
    if (rc != 0) {
      mc::log::error("plugins: ", plugin->name, ": on_load refused the plugin (", rc, ")");
      dlclose(handle);
      ++failed;
      return nullptr;
    }
  }

  std::size_t listeners = 0;
  std::size_t commands = 0;
  {
    std::lock_guard<std::mutex> lock(mutex);
    for (const Listener& listener : this->listeners)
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

void Host::Impl::enable_one(LoadedPlugin& plugin) {
  if (plugin.enabled || plugin.descriptor == nullptr || plugin.descriptor->on_enable == nullptr)
    return;
  current.store(&plugin);
  tls_current = &plugin;
  try {
    plugin.descriptor->on_enable(plugin.data);
  } catch (const std::exception& e) {
    mc::log::error("plugins: ", plugin.name, ": on_enable threw: ", e.what());
  } catch (...) {
    mc::log::error("plugins: ", plugin.name, ": on_enable threw");
  }
  tls_current = nullptr;
  current.store(nullptr);
  plugin.enabled = true;
  mc::log::info("plugins: enabled ", plugin.name);
}

void Host::Impl::pump(uint64_t ticks) {
  const uint64_t at = now.fetch_add(ticks) + ticks;
  struct Due {
    pmc_task_fn fn;
    void* data;
    LoadedPlugin* owner;
  };
  std::vector<Due> due;
  {
    std::lock_guard<std::mutex> lock(mutex);
    for (Task& task : tasks) {
      if (task.cancelled || task.due > at)
        continue;
      due.push_back(Due{task.fn, task.data, task.owner});
      if (task.repeat > 0)
        task.due += task.repeat;
      else
        task.cancelled = true; // one-shot: removed below, after it runs
    }
  }
  for (const Due& run : due) {
    tls_current = run.owner;
    try {
      run.fn(run.data);
    } catch (const std::exception& e) {
      mc::log::error("plugins: [", current_name(), "] task threw: ", e.what());
    } catch (...) {
      mc::log::error("plugins: [", current_name(), "] task threw");
    }
    tls_current = nullptr;
  }
  {
    std::lock_guard<std::mutex> lock(mutex);
    tasks.erase(
        std::remove_if(tasks.begin(), tasks.end(), [](const Task& task) { return task.cancelled; }),
        tasks.end());
  }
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
}

void Host::set_accessors(PlayerLookup player, BlockLookup block) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->player_lookup = std::move(player);
  impl_->block_lookup = std::move(block);
}

Host::~Host() {
  unload_all();
}

bool Host::load_directory(const std::string& dir, std::string* error) {
  if (dir.empty())
    return true;
  const std::filesystem::path root(dir);
  std::error_code ec;
  impl_->unloaded = false;
  if (!std::filesystem::is_directory(root, ec)) {
    if (error != nullptr)
      *error = "plugins: " + dir + " is not a directory";
    return false;
  }
  std::vector<std::filesystem::path> candidates;
  if (std::filesystem::is_regular_file(root / kManifestName, ec)) {
    // `--plugins` may point straight at one plugin instead of a directory of
    // them, which is what a development loop wants.
    candidates.push_back(root);
  } else {
    for (const auto& entry : std::filesystem::directory_iterator(root, ec))
      if (entry.is_directory())
        candidates.push_back(entry.path());
    std::sort(candidates.begin(), candidates.end());
  }
  std::size_t loaded = 0;
  for (const std::filesystem::path& candidate : candidates) {
    if (!std::filesystem::is_regular_file(candidate / kManifestName, ec))
      continue; // an ordinary directory in the plugins root is not an error
    if (impl_->load_one(candidate) != nullptr)
      ++loaded;
  }
  mc::log::info("plugins: ", loaded, " loaded, ", impl_->failed, " failed from ", root.string());
  return true;
}

void Host::enable_all() {
  std::vector<LoadedPlugin*> loaded;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (const auto& plugin : impl_->plugins)
      loaded.push_back(plugin.get());
  }
  for (LoadedPlugin* plugin : loaded)
    impl_->enable_one(*plugin);
}

void Host::unload_all() {
  if (impl_->unloaded)
    return;
  impl_->unloaded = true;
  std::vector<LoadedPlugin*> loaded;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (const auto& plugin : impl_->plugins)
      loaded.push_back(plugin.get());
  }
  for (auto it = loaded.rbegin(); it != loaded.rend(); ++it) {
    LoadedPlugin& plugin = **it;
    if (plugin.enabled && !plugin.disabled && plugin.descriptor != nullptr &&
        plugin.descriptor->on_disable != nullptr) {
      impl_->current.store(&plugin);
      tls_current = &plugin;
      try {
        plugin.descriptor->on_disable(plugin.data);
      } catch (...) {
        mc::log::error("plugins: ", plugin.name, ": on_disable threw");
      }
      tls_current = nullptr;
      impl_->current.store(nullptr);
      plugin.disabled = true;
      mc::log::info("plugins: disabled ", plugin.name);
    }
    if (plugin.descriptor != nullptr && plugin.descriptor->on_unload != nullptr) {
      impl_->current.store(&plugin);
      tls_current = &plugin;
      try {
        plugin.descriptor->on_unload(plugin.data);
      } catch (...) {
        mc::log::error("plugins: ", plugin.name, ": on_unload threw");
      }
      tls_current = nullptr;
      impl_->current.store(nullptr);
    }
    if (plugin.handle != nullptr)
      dlclose(plugin.handle);
    plugin.handle = nullptr;
    mc::log::info("plugins: unloaded ", plugin.name);
  }
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->listeners.clear();
  impl_->commands.clear();
  impl_->tasks.clear();
  impl_->plugins.clear();
}

std::size_t Host::plugin_count() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->plugins.size();
}

std::size_t Host::failed_count() const {
  return impl_->failed;
}

uint64_t Host::tick_count() const {
  return impl_->now.load();
}

void Host::tick(uint64_t ticks) {
  if (ticks == 0)
    return;
  impl_->pump(ticks);
  fire(PMC_EVENT_TICK, nullptr, nullptr, {}, false);
}

bool Host::fire(uint32_t type, const std::string* player, const std::string* message,
                const std::function<void(const std::string&)>& reply, bool cancelable) {
  std::vector<Listener> copy;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (const Listener& listener : impl_->listeners)
      if (listener.type == type)
        copy.push_back(listener);
  }
  if (copy.empty())
    return false;
  pmc_reply handle{reply};
  pmc_event event{};
  event.struct_size = sizeof(pmc_event);
  event.type = type;
  event.cancelable = cancelable ? 1 : 0;
  event.player = player != nullptr ? player->c_str() : nullptr;
  event.message = message != nullptr ? message->c_str() : nullptr;
  event.tick = impl_->now.load();
  event.reply = reply ? &handle : nullptr;
  for (const Listener& listener : copy) {
    tls_current = listener.owner;
    event.cancel = 0;
    try {
      listener.fn(listener.data, &event);
    } catch (const std::exception& e) {
      mc::log::error("plugins: [", current_name(), "] event ", type, " threw: ", e.what());
    } catch (...) {
      mc::log::error("plugins: [", current_name(), "] event ", type, " threw");
    }
    if (event.cancelable != 0 && event.cancel != 0) {
      tls_current = nullptr;
      return true;
    }
  }
  tls_current = nullptr;
  return false;
}

bool Host::dispatch_command(const std::string& player, const std::vector<std::string>& tokens,
                            const std::function<void(const std::string&)>& reply) {
  if (tokens.empty())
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
      if (command.name == name) {
        found = command;
        break;
      }
    }
  }
  if (found.fn == nullptr)
    return false;
  std::vector<const char*> argv;
  argv.reserve(tokens.size());
  for (const std::string& token : tokens)
    argv.push_back(token.c_str());
  pmc_reply handle{reply};
  pmc_command command{};
  command.struct_size = sizeof(pmc_command);
  command.name = found.name.c_str();
  command.argc = static_cast<int>(argv.size());
  command.argv = argv.data();
  command.player = player.c_str();
  command.reply = reply ? &handle : nullptr;
  tls_current = found.owner;
  try {
    found.fn(found.data, &command);
  } catch (const std::exception& e) {
    mc::log::error("plugins: [", current_name(), "] command '", name, "' threw: ", e.what());
  } catch (...) {
    mc::log::error("plugins: [", current_name(), "] command '", name, "' threw");
  }
  tls_current = nullptr;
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

bool dispatch_command(const std::string& player, const std::vector<std::string>& tokens,
                      const std::function<void(const std::string&)>& reply) {
  return host().dispatch_command(player, tokens, reply);
}

} // namespace mc::plugins
