// SPDX-License-Identifier: GPL-3.0-or-later
//
// Phase 8 slice 4: WASM plugins in a live server.
//
// `--wasm-plugins <dir>` discovers WASM packages (a `+mc-wasm.toml` beside
// their module), builds the same bounded gate and pinned runtime the CLI uses,
// and runs each package before the listener opens. A core module uses
// `pmc_wasm_load` / `pmc_wasm_enable`; a component uses its linked `on-load`,
// including Pumpkin v0.2's `init-plugin` and async `on-load`/`on-unload`.
// Shutdown runs `pmc_wasm_disable` or `on-unload` in reverse load order. Every
// effect the module can have goes through the server-side `Host`: log lines to
// the server log, broadcast/player messages through the live player registry,
// block and clock reads/writes through the engine's own paths, the entity
// registry, and a per-plugin key/value config file under `<config-dir>/wasm/`.
//
// A package that fails the gate or exceeds a budget is logged and skipped; one
// broken package never prevents the server from starting. Only an unreadable
// `--wasm-plugins` directory is a startup error.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "wasm/runtime.h"

namespace mc::net {
struct ComponentNode;
}

namespace mc::server {

struct SessionSettings;

struct WasmPluginInfo {
  std::string name;
  std::string version;
  std::string module;
  bool enabled = false;
  std::uint64_t steps = 0;
  std::uint64_t millis = 0;
};

// The invoker a live plugin command receives. It is a value snapshot, not a
// session handle, so a plugin cannot outlive the player who typed the command.
struct WasmCommandSender {
  std::string name;
  std::string player_name;
  bool is_player = true;
  std::int32_t permission_level = 0;
  std::uint32_t locale = 25;
  bool has_position = false;
  double x = 0.0;
  double y = 0.0;
  double z = 0.0;
};

// The result of one dispatch. `handled` distinguishes a plugin command from an
// unknown command; `ok` is the guest's own result, and `error` is a host or
// guest refusal suitable for the sender.
struct WasmCommandOutcome {
  bool handled = false;
  bool ok = false;
  std::int32_t success = 0;
  std::string error;
};

// One live tab-completion result from a plugin command node. `handled` is true
// when the input named a loaded plugin command and a suggestion handler ran;
// `error` is a host or guest refusal for the session log.
struct WasmCommandSuggestion {
  bool handled = false;
  std::uint32_t start = 0;
  std::uint32_t length = 0;
  std::vector<std::string> values;
  std::vector<std::optional<mc::wasm::TextComponent>> tooltips;
  std::string error;
};

// The packet encoder needs the same component tree plugin messages use. The
// runtime keeps the text as a resource value; this converts it for the wire.
mc::net::ComponentNode wasm_text_node(const mc::wasm::TextComponent& text);

class WasmPlugins {
public:
  WasmPlugins();
  ~WasmPlugins();
  WasmPlugins(const WasmPlugins&) = delete;
  WasmPlugins& operator=(const WasmPlugins&) = delete;

  // Loads every package under `dir` (or `dir` itself when it is one package)
  // and starts each one. Config files live under `<config_dir>/wasm/`.
  // Returns false only when `dir` cannot be read; per-package refusals are
  // logged, counted and skipped.
  bool load_directory(const std::filesystem::path& dir, const std::filesystem::path& config_dir,
                      const SessionSettings& settings, std::string* error);

  // Dispatches the server-tick-start event to every package with a
  // registered tick handler. `ticks` is the number of ticks this batch
  // advanced; the plugin sees a cumulative tick count.
  void tick(std::uint64_t ticks);

  // Runs a command registered by a loaded component. The registration tree is
  // matched against `args`; a matched command with bad arguments is still
  // handled, so the session does not fall through to an unknown-command reply.
  bool run_command(std::string_view name, const std::vector<std::string>& args,
                   const WasmCommandSender& sender, WasmCommandOutcome* outcome);

  // Resolves a tab-completion prefix against a loaded plugin command tree and
  // invokes the matched node's suggestion handler. `input` is the command text
  // without its leading slash; `cursor` is a byte offset into it.
  bool suggest(std::string_view input, std::uint32_t cursor, const WasmCommandSender& sender,
               WasmCommandSuggestion* suggestion);

  // Disable every running package, in reverse load order. Idempotent.
  void unload_all();

  // The command trees loaded packages registered, copied under the lock. The
  // session advertises them in the client's command packet so the client
  // highlights and completes them instead of treating them as unknown input.
  std::vector<mc::wasm::CommandRegistration> command_registrations() const;

  // Bumped whenever the registered command set changes (load / unload), so a
  // cached encoding of the command packet knows when to rebuild.
  std::uint64_t command_generation() const;

  std::size_t count() const;
  std::size_t failed_count() const;
  const std::vector<WasmPluginInfo>& plugins() const;

private:
  struct Loaded;
  struct CommandRoute;
  std::vector<std::unique_ptr<Loaded>> plugins_;
  std::vector<std::unique_ptr<CommandRoute>> command_routes_;
  std::vector<WasmPluginInfo> info_;
  std::size_t failed_ = 0;
  std::uint64_t ticks_ = 0;
  // Guarded by `mutex_`: bumped when a package adds or drops command routes.
  std::uint64_t command_generation_ = 0;
  // Serialises command execution, tick callbacks and shutdown against the one
  // mutable interpreter instance each package owns.
  mutable std::mutex mutex_;
};

// The process-wide instance main.cpp wires into boot and shutdown.
WasmPlugins& wasm_plugins();

} // namespace mc::server
