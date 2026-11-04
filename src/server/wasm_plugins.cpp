// SPDX-License-Identifier: GPL-3.0-or-later
//
// The live-session half of Phase 8: a `plusmc:host` implementation over the
// running server, and a loader that owns one persistent `mc::wasm::Instance`
// per package. The runtime executes the module; this file decides what its
// calls mean in a live world.

#include "server/wasm_plugins.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <map>
#include <optional>
#include <system_error>
#include <utility>

#include "core/log.h"
#include "server/session.h"
#include "wasm/component.h"
#include "wasm/module.h"
#include "wasm/runtime.h"
#include "world/registry.h"

namespace mc::server {

namespace {

namespace fs = std::filesystem;

constexpr const char* kManifestName = "+mc-wasm.toml";
constexpr std::size_t kMaxConfigBytes = 64u * 1024u;

std::string trim(std::string text) {
  std::size_t begin = 0;
  while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin])))
    ++begin;
  std::size_t end = text.size();
  while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])))
    --end;
  return text.substr(begin, end - begin);
}

std::string sanitize_name(const std::string& name) {
  std::string out;
  out.reserve(name.size());
  for (char c : name) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (std::isalnum(byte) || c == '-' || c == '_' || c == '.')
      out.push_back(c);
    else
      out.push_back('-');
  }
  return out.empty() ? std::string("plugin") : out;
}

std::string quote_value(const std::string& value) {
  std::string out = "\"";
  for (char c : value) {
    switch (c) {
    case '\\':
      out += "\\\\";
      break;
    case '"':
      out += "\\\"";
      break;
    case '\n':
      out += "\\n";
      break;
    default:
      out.push_back(c);
      break;
    }
  }
  out += "\"";
  return out;
}

std::string unquote_value(std::string value) {
  if (value.size() < 2 || value.front() != '"' || value.back() != '"')
    return value;
  std::string out;
  out.reserve(value.size() - 2);
  for (std::size_t i = 1; i + 1 < value.size(); ++i) {
    if (value[i] == '\\' && i + 2 < value.size()) {
      const char next = value[++i];
      out.push_back(next == 'n' ? '\n' : next);
    } else {
      out.push_back(value[i]);
    }
  }
  return out;
}

// One plugin's key/value store, persisted as `<config-dir>/wasm/<name>.toml`.
// The format is deliberately the same line-oriented one the native plugin host
// writes (`key = "value"`), so an operator can edit it by hand.
class ConfigStore {
public:
  ConfigStore(std::string name, fs::path path) : name_(std::move(name)), path_(std::move(path)) {
    load();
  }

  std::int32_t get(std::string_view key, std::string* value) const {
    if (value == nullptr)
      return -1;
    const auto it = values_.find(std::string(key));
    if (it == values_.end())
      return -1;
    *value = it->second;
    return static_cast<std::int32_t>(value->size());
  }

  std::int32_t set(std::string_view key, std::string_view value) {
    if (key.empty())
      return 0;
    values_[std::string(key)] = std::string(value);
    return write() ? 1 : 0;
  }

private:
  void load() {
    std::error_code ec;
    if (!fs::is_regular_file(path_, ec))
      return;
    const auto size = fs::file_size(path_, ec);
    if (ec || size > kMaxConfigBytes) {
      mc::log::warn("wasm: [", name_, "] ignoring an unreadable config ", path_.string());
      return;
    }
    std::ifstream in(path_);
    if (!in)
      return;
    std::string line;
    while (std::getline(in, line)) {
      line = trim(line);
      if (line.empty() || line.front() == '#')
        continue;
      const std::size_t equals = line.find('=');
      if (equals == std::string::npos)
        continue;
      const std::string key = trim(line.substr(0, equals));
      if (key.empty())
        continue;
      values_[key] = unquote_value(trim(line.substr(equals + 1)));
    }
  }

  bool write() const {
    std::error_code ec;
    if (!path_.parent_path().empty())
      fs::create_directories(path_.parent_path(), ec);
    fs::path temporary = path_;
    temporary += ".tmp";
    {
      std::ofstream out(temporary, std::ios::trunc);
      if (!out)
        return false;
      out << "# +MC WASM plugin config; rewritten by config_set (comments are lost).\n";
      for (const auto& [key, value] : values_)
        out << key << " = " << quote_value(value) << "\n";
      out.close();
      if (!out)
        return false;
    }
    fs::rename(temporary, path_, ec);
    if (ec) {
      fs::remove(path_, ec);
      fs::rename(temporary, path_, ec);
      if (ec) {
        fs::remove(temporary, ec);
        return false;
      }
    }
    return true;
  }

  std::string name_;
  fs::path path_;
  std::map<std::string, std::string> values_;
};

// The server's `plusmc:host`. Every method has a live engine behind it; the
// only contextual piece is `message`, which broadcasts when no event player is
// set (the lifecycle has no sender) and addresses that player when one is.
class ServerHost final : public mc::wasm::Host {
public:
  ServerHost(std::string name, fs::path config_path)
      : name_(std::move(name)), config_(name_, std::move(config_path)) {}

  void log(std::string_view text) override {
    mc::log::info("wasm: [", name_, "] ", text);
  }

  void log_level(std::int32_t level, std::string_view text) override {
    if (level >= 4)
      mc::log::error("wasm: [", name_, "] ", text);
    else if (level == 3)
      mc::log::warn("wasm: [", name_, "] ", text);
    else
      mc::log::info("wasm: [", name_, "] ", text);
  }

  void message(std::string_view text) override {
    if (context_player_.empty()) {
      const int sent = plugin_broadcast_message(std::string(text));
      if (sent < 0)
        mc::log::warn("wasm: [", name_, "] broadcast refused (", sent, ")");
    } else {
      const MessageResult result = plugin_player_message(context_player_, std::string(text));
      if (result != MessageResult::Ok)
        mc::log::warn("wasm: [", name_, "] message to ", context_player_, " refused (",
                      static_cast<int>(result), ")");
    }
  }

  std::int32_t player_count() override {
    return online_player_count();
  }

  std::int32_t world_get_block(std::int32_t x, std::int32_t y, std::int32_t z) override {
    return plugin_get_block(x, y, z);
  }

  std::int32_t world_set_block(std::int32_t x, std::int32_t y, std::int32_t z,
                               std::int32_t state) override {
    const std::optional<mc::world::BlockStateKey> key = mc::world::block_state_by_id(state);
    if (!key)
      return 0;
    std::string token = key->name;
    if (!key->properties.empty())
      token += "[" + key->properties + "]";
    return plugin_set_block(x, y, z, token) == BlockWriteResult::Ok ? 1 : 0;
  }

  std::int64_t world_time() override {
    return world_time_ticks();
  }
  std::int32_t world_weather() override {
    return plugin_world_weather();
  }

  std::int32_t entity_find(std::string_view name) override {
    PluginEntity entity;
    if (plugin_find_entity(std::string(name), &entity) != EntityResult::Ok)
      return -1;
    return entity.entity_id;
  }

  std::int32_t config_get(std::string_view key, std::string* value) override {
    return config_.get(key, value);
  }
  std::int32_t config_set(std::string_view key, std::string_view value) override {
    return config_.set(key, value);
  }

  void set_context_player(std::string player) {
    context_player_ = std::move(player);
  }

private:
  std::string name_;
  ConfigStore config_;
  std::string context_player_;
};

mc::wasm::Limits server_limits() {
  mc::wasm::Limits limits;
  limits.max_steps = 10'000'000;
  limits.max_memory_pages = 256; // 16 MiB
  limits.max_call_depth = 64;
  limits.max_millis = 2000;
  limits.max_host_bytes = 4u * 1024u * 1024u;
  return limits;
}

std::string refusal_reasons(const mc::wasm::PackageReport& gate) {
  std::string reason;
  for (const std::string& entry : gate.reasons)
    reason += reason.empty() ? entry : "; " + entry;
  return reason.empty() ? std::string("not hostable") : reason;
}

} // namespace

struct WasmPlugins::Loaded {
  std::string name;
  std::string version;
  std::string module;
  std::unique_ptr<ServerHost> host;
  std::unique_ptr<mc::wasm::Instance> instance;
};

WasmPlugins::WasmPlugins() = default;
WasmPlugins::~WasmPlugins() {
  unload_all();
}

bool WasmPlugins::load_directory(const fs::path& dir, const fs::path& config_dir,
                                 std::string* error) {
  if (!plugins_.empty()) {
    *error = "wasm plugins are already loaded";
    return false;
  }
  std::error_code ec;
  if (!fs::is_directory(dir, ec)) {
    *error = "--wasm-plugins " + dir.string() + " is not a directory";
    return false;
  }

  std::vector<fs::path> packages;
  if (fs::is_regular_file(dir / kManifestName, ec)) {
    packages.push_back(dir);
  } else {
    fs::directory_iterator it(dir, ec);
    if (ec) {
      *error = "--wasm-plugins " + dir.string() + ": " + ec.message();
      return false;
    }
    for (const fs::directory_entry& entry : it) {
      std::error_code type_error;
      if (entry.is_directory(type_error) &&
          fs::is_regular_file(entry.path() / kManifestName, type_error))
        packages.push_back(entry.path());
    }
    std::sort(packages.begin(), packages.end());
  }
  if (packages.empty()) {
    mc::log::info("wasm: no packages in ", dir.string());
    return true;
  }

  for (const fs::path& package : packages) {
    const mc::wasm::PackageReport gate = mc::wasm::inspect_wasm(package);
    if (!gate.ok) {
      mc::log::error("wasm: ", gate.error);
      ++failed_;
      continue;
    }
    const std::string name =
        gate.package.name.empty() ? package.stem().string() : gate.package.name;
    if (gate.status != "component" && gate.status != "hostable") {
      mc::log::warn("wasm: ", name, " refused: ", refusal_reasons(gate));
      ++failed_;
      continue;
    }
    if (gate.status == "hostable" &&
        (gate.module.table_count != 0 || gate.module.memory_count > 1)) {
      mc::log::warn("wasm: ", name, " refused: tables and multiple memories are not hosted");
      ++failed_;
      continue;
    }

    auto host =
        std::make_unique<ServerHost>(name, config_dir / "wasm" / (sanitize_name(name) + ".toml"));
    std::string runtime_error;
    std::unique_ptr<mc::wasm::Instance> instance =
        gate.status == "component"
            ? mc::wasm::Instance::create_component(package, server_limits(), *host,
                                                   &runtime_error)
            : mc::wasm::Instance::create(package, server_limits(), *host, &runtime_error);
    if (!instance) {
      mc::log::error("wasm: ", name, " refused: ", runtime_error);
      ++failed_;
      continue;
    }
    if (!instance->start(&runtime_error)) {
      mc::log::error("wasm: ", name, " failed to start: ", runtime_error);
      ++failed_;
      continue;
    }
    const mc::wasm::RunReport& report = instance->report();
    mc::log::info("wasm: loaded ", name, " ", gate.package.version,
                  gate.status == "component" ? " (component)" : "", " (", report.steps,
                  " steps, ", report.millis, " ms)");

    auto loaded = std::make_unique<Loaded>();
    loaded->name = name;
    loaded->version = gate.package.version;
    loaded->module = gate.module.file;
    loaded->host = std::move(host);
    loaded->instance = std::move(instance);
    plugins_.push_back(std::move(loaded));
    info_.push_back(WasmPluginInfo{name, gate.package.version, gate.module.file, true, report.steps,
                                   report.millis});
  }
  return true;
}

void WasmPlugins::unload_all() {
  for (auto it = plugins_.rbegin(); it != plugins_.rend(); ++it) {
    Loaded& plugin = **it;
    std::string error;
    if (!plugin.instance->stop(&error))
      mc::log::warn("wasm: ", plugin.name, " failed to stop: ", error);
    else
      mc::log::info("wasm: unloaded ", plugin.name);
  }
  plugins_.clear();
  info_.clear();
}

std::size_t WasmPlugins::count() const {
  return plugins_.size();
}

std::size_t WasmPlugins::failed_count() const {
  return failed_;
}

const std::vector<WasmPluginInfo>& WasmPlugins::plugins() const {
  return info_;
}

WasmPlugins& wasm_plugins() {
  static WasmPlugins plugins;
  return plugins;
}

} // namespace mc::server
