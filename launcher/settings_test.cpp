// SPDX-License-Identifier: GPL-3.0-or-later
//
// Headless checks for the launcher's preferences model. The GUI smoke test
// covers rendering; this covers the round trip that makes a theme survive a
// restart.

#include "settings.h"

#include <filesystem>
#include <iostream>
#include <string>

namespace {

int failures = 0;

void expect(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << "\n";
    ++failures;
  }
}

} // namespace

int main() {
  using namespace mc::launcher;

  expect(theme_name(Theme::Default) == "default", "default theme name");
  expect(theme_name(Theme::ShallowBlue) == "shallow-blue", "shallow theme name");
  expect(parse_theme("horizon") == Theme::ShallowBlue, "prototype horizon alias");
  expect(parse_theme("dawn") == Theme::Default, "prototype dawn alias");
  expect(!parse_theme("unknown").has_value(), "unknown theme rejected");
  expect(normalize_accent("#E58A61") == "#e58a61", "hex is lower-case");
  expect(normalize_accent("abc") == "#aabbcc", "short hex expands");
  expect(normalize_accent("not-a-colour").empty(), "invalid hex rejected");
  expect(valid_accent(""), "empty accent means theme default");
  expect(!valid_accent("12345"), "five digits rejected");

  const std::filesystem::path root =
      std::filesystem::temp_directory_path() / "plusmc-launcher-settings-test";
  std::error_code ignored;
  std::filesystem::remove_all(root, ignored);
  std::filesystem::create_directories(root);

  const std::filesystem::path path = root / "launcher.toml";
  Settings missing;
  std::string error;
  expect(load_settings(path, &missing, &error), "missing file loads defaults");
  expect(missing.theme == Theme::Default, "missing file keeps default theme");
  expect(missing.offline_name == "Alex", "missing file keeps default name");
  expect(!missing.cache_path.empty(), "missing file has a cache path");

  Settings saved;
  saved.theme = Theme::ShallowBlue;
  saved.accent = "#B49AD9";
  saved.offline_name = "Nova";
  saved.microsoft_client_id = "12345678-abcd-4567-abcd-0123456789ab";
  saved.client_executable = "/tmp/plusmc \"quoted\" client";
  saved.cache_path = "/tmp/cache path";
  expect(save_settings(path, saved, &error), "settings save succeeds");
  Settings loaded;
  expect(load_settings(path, &loaded, &error), "settings load succeeds");
  expect(loaded.theme == Theme::ShallowBlue, "theme round trips");
  expect(loaded.accent == "#b49ad9", "accent round trips");
  expect(loaded.offline_name == "Nova", "offline name round trips");
  expect(loaded.microsoft_client_id == saved.microsoft_client_id, "public app ID round trips");
  expect(loaded.client_executable == "/tmp/plusmc \"quoted\" client",
         "client path with quotes round trips");
  expect(loaded.cache_path == "/tmp/cache path", "cache path round trips");
  expect(effective_accent(loaded) == "#b49ad9", "custom accent is effective");

  loaded.accent.clear();
  expect(effective_accent(loaded) == "#6fc6d8", "theme accent is the fallback");

  Settings defaults = default_settings();
  defaults.theme = Theme::Default;
  defaults.accent.clear();
  expect(save_settings(path, defaults, &error), "theme-default save succeeds");
  Settings reread;
  expect(load_settings(path, &reread, &error), "theme-default reload succeeds");
  expect(reread.accent.empty(), "theme default removes the custom accent");
  expect(reread.microsoft_client_id.empty(), "clearing sign-in setup removes the app ID");

  std::filesystem::remove_all(root, ignored);
  if (failures != 0) {
    std::cerr << failures << " launcher settings check(s) failed\n";
    return 1;
  }
  std::cout << "launcher settings: all checks passed\n";
  return 0;
}
