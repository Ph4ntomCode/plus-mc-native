// SPDX-License-Identifier: GPL-3.0-or-later
//
// plusmc-launcher — the native launcher shell. The launcher core stays in
// plusmc-launch; this process owns only the window and its saved preferences.

#include "app.h"
#include "settings.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

namespace {

void usage(const char* program) {
  std::printf("usage: %s [--settings PATH] [--size WxH] [--render-smoke PATH] [--frames N]\n"
              "\n"
              "  --settings PATH       preferences file (default: ~/.plusmc/launcher.toml)\n"
              "  --size WxH            window and render size (minimum 900x700)\n"
              "  --render-smoke PATH   render one frame to a PPM without opening a window\n"
              "  --frames N            render N frames and exit (default: run until closed)\n"
              "  --view NAME           start on home, mods, profile, activity or settings\n"
              "  --help                show this message\n",
              program);
}

bool parse_positive(const char* value, int* out) {
  if (value == nullptr || *value == '\0')
    return false;
  errno = 0;
  char* end = nullptr;
  const long parsed = std::strtol(value, &end, 10);
  if (errno != 0 || end == value || *end != '\0' || parsed <= 0 || parsed > 1000000)
    return false;
  *out = static_cast<int>(parsed);
  return true;
}

bool parse_size(const char* value, int* width, int* height) {
  if (value == nullptr)
    return false;
  const std::string text(value);
  const std::size_t separator = text.find('x');
  if (separator == std::string::npos || separator == 0 || separator + 1 >= text.size())
    return false;
  int w = 0;
  int h = 0;
  if (!parse_positive(text.substr(0, separator).c_str(), &w) ||
      !parse_positive(text.substr(separator + 1).c_str(), &h))
    return false;
  *width = w;
  *height = h;
  return true;
}

} // namespace

int main(int argc, char** argv) {
  mc::launcher::LauncherOptions options;
  options.settings_path = mc::launcher::default_settings_path();
  options.program_path = argv[0] != nullptr ? argv[0] : "plusmc-launcher";
  bool show_help = false;

  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--help" || arg == "-h") {
      show_help = true;
    } else if (arg == "--window") {
      options.open_window = true;
    } else if (arg == "--render-smoke") {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "%s: --render-smoke needs a path\n", argv[0]);
        return 2;
      }
      options.screenshot = argv[++i];
      options.open_window = false;
      options.frames = 1;
    } else if (arg == "--settings") {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "%s: --settings needs a path\n", argv[0]);
        return 2;
      }
      options.settings_path = argv[++i];
    } else if (arg == "--size") {
      if (i + 1 >= argc || !parse_size(argv[++i], &options.width, &options.height)) {
        std::fprintf(stderr, "%s: --size needs WxH, for example 1120x760\n", argv[0]);
        return 2;
      }
    } else if (arg == "--frames") {
      if (i + 1 >= argc || !parse_positive(argv[++i], &options.frames)) {
        std::fprintf(stderr, "%s: --frames needs a positive number\n", argv[0]);
        return 2;
      }
    } else if (arg == "--view") {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "%s: --view needs a name\n", argv[0]);
        return 2;
      }
      options.initial_view = argv[++i];
      if (options.initial_view == "mods")
        options.initial_view = "content";
      if (options.initial_view != "home" && options.initial_view != "activity" &&
          options.initial_view != "profile" && options.initial_view != "content" &&
          options.initial_view != "settings") {
        std::fprintf(stderr, "%s: --view needs home, mods, profile, activity or settings\n",
                     argv[0]);
        return 2;
      }
    } else {
      std::fprintf(stderr, "%s: unknown argument %s\n", argv[0], arg.c_str());
      usage(argv[0]);
      return 2;
    }
  }

  if (show_help) {
    usage(argv[0]);
    return 0;
  }

  std::string error;
  const int result = mc::launcher::run_launcher(options, &error);
  if (result != 0) {
    std::fprintf(stderr, "%s: %s\n", argv[0], error.c_str());
    if (result == 2)
      usage(argv[0]);
  }
  return result;
}
