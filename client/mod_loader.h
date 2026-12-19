// SPDX-License-Identifier: GPL-3.0-or-later
//
// The native client's mandatory mod loader (client mod ABI 1).
//
// Native client mods are trusted shared libraries described by a
// `+mc-client.toml` manifest. Every module exports `pmc_client_mod_entry` and
// receives only the opaque C ABI from `<plusmc/generated/client_abi.h>`; all
// operating-system loading, object lifetimes, scheduler state and software
// frame handling stay behind this C++ boundary. The public SDK headers never
// include an OS header.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace mc::client {

class ClientModHost {
public:
  struct Impl;
  ClientModHost();
  ~ClientModHost();
  ClientModHost(const ClientModHost&) = delete;
  ClientModHost& operator=(const ClientModHost&) = delete;

  // Scan `mods_dir` (one manifest directory per mod), validate every manifest,
  // load every library and call each module's on_load. Fails atomically with a
  // readable error and leaves no loaded modules behind on any refusal.
  bool load(const std::string& mods_dir, std::string* error);
  // Enable all loaded modules (on_enable). Failure unloads everything.
  bool enable(std::string* error);
  // Advance one client tick, dispatch TICK and run due scheduled tasks.
  void tick();
  // Report the local player's server session. SERVER_JOIN fires after the
  // session opens; SERVER_LEAVE fires before it closes. Tick and frame events
  // carry the same local player name between join and leave.
  void server_join(const std::string& player);
  void server_leave();
  // Dispatch a MENU_FRAME or WORLD_FRAME event with an opaque frame that draws
  // directly into `pixels` (0x00RRGGBB, row-major, width * height).
  void begin_frame(std::uint32_t* pixels, int width, int height, bool world,
                   const std::string& player);
  // Disable and unload every module, then close its library. Idempotent.
  void unload();

  int loaded() const;
  std::uint64_t ticks() const;
  std::uint64_t frames() const;

private:
  std::unique_ptr<Impl> impl_;
};

} // namespace mc::client
