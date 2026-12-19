// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "servers.h"
#include <filesystem>
#include <memory>
#include <string>

namespace mc::launcher {

// The game uses only the join engine. All rendering and event handling stay in the client.
class ServerSession {
public:
  explicit ServerSession(const std::filesystem::path& settings);
  ~ServerSession();
  bool reload(std::string& error);
  const ServerStore& list() const;
  bool save(ServerStore updated, std::string& error);
  // Commit results staged by Refresh (consuming action).
  bool commit(std::string& error);
  void connect(const ServerProfile& server, bool direct);
  void refresh();
  void cancel_probe();
  bool probing() const;
  bool busy() const;
  std::string poll();
  bool optional_offer() const;
  void join_without_pack();

private:
  struct Impl;
  std::unique_ptr<Impl> impl;
};

struct LauncherOptions {
  int width = 1120;
  int height = 760;
  int frames = 0;
  bool open_window = true;
  std::string screenshot;
  std::filesystem::path settings_path;
  // argv[0] of the shell. The bundled app uses it to find plusmc-launch and the
  // client executable next to itself.
  std::filesystem::path program_path;
  // Development/screenshot helpers. The normal launch starts on Home.
  std::string initial_view;
};

// Runs the native launcher shell. `screenshot` is a PPM path and is only used
// by the headless render-smoke path. Returns 0 on success, 1 for a runtime
// error and 2 for an invalid command line.
int run_launcher(const LauncherOptions& options, std::string* error);

} // namespace mc::launcher
