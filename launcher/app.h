// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <string>

namespace mc::launcher {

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
  bool open_add_server = false;
};

// Runs the native launcher shell. `screenshot` is a PPM path and is only used
// by the headless render-smoke path. Returns 0 on success, 1 for a runtime
// error and 2 for an invalid command line.
int run_launcher(const LauncherOptions& options, std::string* error);

} // namespace mc::launcher
