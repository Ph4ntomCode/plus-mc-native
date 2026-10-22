// The plugin host: discovery, loading, lifecycle and dispatch for the native
// plugin API (docs/PLUGIN_API.md, docs/PLAN.md §9.2).
//
// The ABI a plugin compiles against is `pluginapi/plugin.h`; this header is the
// engine side. A server owns one Host (`mc::plugins::host()`), loads a
// directory of plugins into it, pumps its scheduler from the tick loop, and
// routes the two session-side interactions through it:
//
//   * a chat line, before it is relayed (`fire_player_chat`);
//   * a command line no built-in accepted (`dispatch_command`).
//
// Nothing here throws: a plugin that fails to load is logged and skipped, and
// an exception escaping a plugin callback is caught, logged and contained.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "pluginapi/plugin.h"

namespace mc::plugins {

// What the engine answers a plugin's `player_get` with. The host copies these
// fields into the plugin's `pmc_player`, so a lookup can hand back a local
// without worrying about lifetime.
struct PlayerView {
  std::string name;
  double x = 0;
  double y = 0;
  double z = 0;
  float yaw = 0;
  float pitch = 0;
  int gamemode = 0;
  float health = 20.0f;
  int32_t entity_id = 0;
};

// The engine-side lookups behind `world_block` / `world_biome`. `state` is the
// canonical name plus its sorted property list; `biome` may be left empty when
// the engine can answer only the block. Returning false means "no world" and
// reaches the plugin as -1.
using PlayerLookup = std::function<bool(const std::string& name, PlayerView* out)>;
using BlockLookup = std::function<bool(int32_t x, int32_t y, int32_t z, std::string* state,
                                      std::string* biome)>;

class Host {
public:
  // Defined in plugin_host.cpp. Public only so the C callback thunks (which
  // cannot be members of a C ABI table) can name it.
  struct Impl;

  Host();
  ~Host();
  Host(const Host&) = delete;
  Host& operator=(const Host&) = delete;

  // Load every plugin under `dir`: each immediate subdirectory holding a
  // `+mc-plugin.toml`, or `dir` itself when it is one plugin. A directory that
  // does not exist or cannot be read is an error (false + `*error`); a single
  // plugin that fails to load is logged, counted in `failed_count()` and
  // skipped, because one broken plugin must not keep a server from starting.
  // Calling it twice replaces nothing: a second load adds to what is there.
  bool load_directory(const std::string& dir, std::string* error);

  // Call every loaded plugin's on_enable (once, in load order). The server
  // fires PMC_EVENT_SERVER_START after this returns.
  void enable_all();

  // Disable and unload every plugin in reverse load order. Idempotent.
  void unload_all();

  std::size_t plugin_count() const;
  std::size_t failed_count() const;

  // The server's tick counter as plugins see it.
  uint64_t tick_count() const;

  // Advance the scheduler by `ticks` and deliver PMC_EVENT_TICK. Called from
  // the fixed-timestep loop; safe with no plugins and no listeners.
  void tick(uint64_t ticks);

  // Deliver one event. Returns true when a cancelable event was cancelled.
  // `reply` may be empty; `player`/`message` may be null.
  bool fire(uint32_t type, const std::string* player, const std::string* message,
            const std::function<void(const std::string&)>& reply, bool cancelable);

  // Offer a tokenized command line to the plugins. Returns true when one
  // handled it. Built-in commands are not routed here (they keep precedence).
  bool dispatch_command(const std::string& player, const std::vector<std::string>& tokens,
                        const std::function<void(const std::string&)>& reply);

  // Wire the engine's read-only player/world lookups into the ABI's accessors
  // (`pmc_host_api::player_get` / `world_block` / `world_biome`). main.cpp
  // registers these after the world exists and before plugins load; leaving
  // them unset makes every accessor answer "unavailable" rather than lie. The
  // callbacks run on whichever handler thread asks, so the engine side owns
  // its own synchronisation (the player registry and the world already do).
  void set_accessors(PlayerLookup player, BlockLookup block);

private:
  std::unique_ptr<Impl> impl_;
};

// The process-wide host the server wires into the tick loop and the session
// path. Constructed on first use; empty until load_directory is called.
Host& host();

// Session-side helpers (what src/server/session.cpp calls).
bool fire_player_chat(const std::string& player, const std::string& message,
                      const std::function<void(const std::string&)>& reply);
bool dispatch_command(const std::string& player, const std::vector<std::string>& tokens,
                      const std::function<void(const std::string&)>& reply);

} // namespace mc::plugins
