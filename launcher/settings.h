// SPDX-License-Identifier: GPL-3.0-or-later
//
// The launcher's saved preferences. This is deliberately independent of SDL:
// the headless launcher core, the GUI shell and the tests all read the same
// file, and a machine without a display can still verify persistence.

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace mc::launcher {

enum class Theme {
  Default,
  ShallowBlue,
};

struct Settings {
  Theme theme = Theme::Default;
  // Empty means "use the selected theme's accent".
  std::string accent;
  std::string offline_name = "Alex";
  std::string microsoft_client_id; // Public application ID only.
  std::string client_executable = "plusmc-client";
  std::string cache_path;
};

std::filesystem::path default_settings_path();
std::filesystem::path default_cache_path();
Settings default_settings();

std::string theme_name(Theme theme);
std::optional<Theme> parse_theme(std::string_view value);
std::string default_accent(Theme theme);

// Accepts `#abc`, `abc`, `#aabbcc`, `aabbcc` and returns lower-case `#aabbcc`.
// An empty input returns an empty string. Anything else returns empty as well;
// use valid_accent() when an invalid value needs to be distinguished from a
// request to clear the custom accent.
std::string normalize_accent(std::string_view value);
bool valid_accent(std::string_view value);

// The custom accent when one is set, otherwise the theme's accent.
std::string effective_accent(const Settings& settings);

// Missing files load the defaults and succeed. Malformed files fail with a
// message; the caller should keep the defaults rather than overwrite the file
// until the user makes a change.
bool load_settings(const std::filesystem::path& path, Settings* settings,
                   std::string* error);
bool save_settings(const std::filesystem::path& path, const Settings& settings,
                   std::string* error);

} // namespace mc::launcher
