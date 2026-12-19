// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin_host.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

namespace {
void require(bool condition, const std::string& message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
  }
}
std::string read(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}
} // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::cerr << "usage: plugin_config_roundtrip_test <module> <run-dir>\n";
    return 2;
  }
  const std::filesystem::path module(argv[1]);
  const std::filesystem::path root(argv[2]);
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
  require(!ec, "could not clear config round-trip directory");
  const auto plugin_dir = root / "plugins" / "config-roundtrip";
  std::filesystem::create_directories(plugin_dir);
  std::filesystem::copy_file(module, plugin_dir / module.filename(),
                             std::filesystem::copy_options::overwrite_existing);
  {
    std::ofstream manifest(plugin_dir / "+mc-plugin.toml");
    manifest << "name = \"config-roundtrip\"\nversion = \"1.0.0\"\napi = 1\n"
                "library = \"config-roundtrip\"\n";
  }
  const std::string expected = "hash # quote \" slash \\\nline";
  {
    mc::plugins::Host host;
    std::string error;
    require(host.load_directory((root / "plugins").string(), &error), error);
    require(host.failed_count() == 0, "config fixture failed on initial load");
    host.enable_all();
    host.unload_all();
  }
  const auto data = plugin_dir / "data";
  const std::string config = read(data / "config.toml");
  require(config.find("hash # quote") != std::string::npos &&
              config.find("\\\"") != std::string::npos &&
              config.find("\\\\") != std::string::npos &&
              config.find("\\nline") != std::string::npos &&
              config.find("write_probe = 7") != std::string::npos,
          "serialized config did not contain escaped special characters and the replacement value");
  require(read(data / "observed.bin") == expected,
          "config fixture did not observe its initial value");
  {
    mc::plugins::Host host;
    std::string error;
    require(host.load_directory((root / "plugins").string(), &error), error);
    require(host.failed_count() == 0, "config fixture failed after restart");
    host.enable_all();
    host.unload_all();
  }
  require(read(data / "observed.bin") == expected,
          "special config value did not round-trip through restart");

  // A directory at the config path is a malformed installation, not a missing
  // config. The loader must reject it without replacing the operator's path.
  const auto invalid_plugin_dir = root / "invalid-config" / "plugins" / "config-roundtrip";
  std::filesystem::create_directories(invalid_plugin_dir);
  std::filesystem::copy_file(module, invalid_plugin_dir / module.filename(),
                             std::filesystem::copy_options::overwrite_existing);
  {
    std::ofstream manifest(invalid_plugin_dir / "+mc-plugin.toml");
    manifest << "name = \"config-roundtrip\"\nversion = \"1.0.0\"\napi = 1\n"
                "library = \"config-roundtrip\"\n";
  }
  const auto invalid_config = invalid_plugin_dir / "data" / "config.toml";
  std::filesystem::create_directories(invalid_config);
  {
    mc::plugins::Host host;
    std::string error;
    require(host.load_directory((root / "invalid-config" / "plugins").string(), &error), error);
    require(host.failed_count() == 1, "directory at config path did not fail plugin load");
  }
  require(std::filesystem::is_directory(invalid_config),
          "invalid config directory was replaced by the config writer");
  require(!std::filesystem::exists(invalid_plugin_dir / "data" / "observed.bin"),
          "plugin on_load ran despite invalid config path");

#if !defined(_WIN32)
  // The host must never follow a pre-created predictable temporary path when
  // persisting config: a shipped data-directory symlink must not redirect the
  // host's write outside the plugin's data directory.
  const auto symlink_root = root / "symlink-config";
  const auto symlink_plugin_dir = symlink_root / "plugins" / "config-roundtrip";
  const auto symlink_data_dir = symlink_plugin_dir / "data";
  std::filesystem::create_directories(symlink_data_dir);
  std::filesystem::copy_file(module, symlink_plugin_dir / module.filename(),
                             std::filesystem::copy_options::overwrite_existing);
  {
    std::ofstream manifest(symlink_plugin_dir / "+mc-plugin.toml");
    manifest << "name = \"config-roundtrip\"\nversion = \"1.0.0\"\napi = 1\n"
                "library = \"config-roundtrip\"\n";
  }
  const auto sentinel = symlink_root / "outside.txt";
  {
    std::ofstream output(sentinel, std::ios::binary);
    output << "preserve this file";
  }
  std::filesystem::create_symlink(sentinel, symlink_data_dir / "config.toml.tmp", ec);
  require(!ec, "could not create config-temp symlink fixture: " + ec.message());
  {
    mc::plugins::Host host;
    std::string error;
    require(host.load_directory((symlink_root / "plugins").string(), &error), error);
    require(host.failed_count() == 0,
            "config write through a pre-existing temp-path symlink failed plugin load");
    host.enable_all();
    host.unload_all();
  }
  require(read(sentinel) == "preserve this file",
          "config writer followed a pre-existing temp-path symlink outside data_dir");
  require(read(symlink_data_dir / "observed.bin") == expected,
          "config fixture did not complete its write with a pre-existing temp-path symlink");
#endif
  // Both formats retain nested values and exact integers through restart and
  // hot reload. A malformed replacement is refused before stopping the owner.
  for (bool json_format : {false, true}) {
    const auto scenario = root / (json_format ? "nested-json" : "nested-toml");
    const auto dir = scenario / "plugins" / "config-roundtrip";
    const auto nested_data = dir / "data";
    std::filesystem::create_directories(nested_data);
    std::filesystem::copy_file(module, dir / module.filename());
    {
      std::ofstream manifest(dir / "+mc-plugin.toml");
      manifest << "name = \"config-roundtrip\"\nversion = \"1.0.0\"\napi = 1\nlibrary = "
                  "\"config-roundtrip\"\n";
    }
    const auto path = nested_data / (json_format ? "config.json" : "config.toml");
    {
      std::ofstream output(path);
      output << (json_format ? "{\"legacy.dot\":42,\"seed\":{\"value\":1.25}}"
                             : "legacy.dot = 42\n[seed]\nvalue = 1.25\n");
    }
    std::string good;
    for (int start = 0; start < 2; ++start) {
      mc::plugins::Host host;
      std::string error;
      require(host.load_directory((scenario / "plugins").string(), &error), error);
      require(host.failed_count() == 0 && host.plugin_count() == 1, "nested config load failed");
      host.enable_all();
      good = read(path);
      require(good.find("9223372036854775807") != std::string::npos,
              "exact integer missing on disk");
      require(read(nested_data / "load_count") == std::to_string(start * 2 + 1),
              "restart did not run fixture");
      {
        std::ofstream output(path);
        output << (json_format ? "{\"duplicate\":1,\"duplicate\":2}" : "duplicate=1\nduplicate=2");
      }
      require(host.request_reload("config-roundtrip", &error), error);
      host.tick(1);
      require(host.plugin_count() == 1 &&
                  read(nested_data / "load_count") == std::to_string(start * 2 + 1),
              "malformed config reload stopped owner or ran replacement callback");
      {
        std::ofstream output(path);
        output << good;
      }
      require(host.request_reload("config-roundtrip", &error), error);
      host.tick(1);
      require(host.plugin_count() == 1 &&
                  read(nested_data / "load_count") == std::to_string(start * 2 + 2),
              "config recovery reload failed");
      host.unload_all();
    }
    const auto alternate = nested_data / (json_format ? "config.toml" : "config.json");
    {
      std::ofstream output(alternate);
      output << (json_format ? "x=1" : "{}");
    }
    {
      mc::plugins::Host host;
      std::string error;
      require(host.load_directory((scenario / "plugins").string(), &error), error);
      require(host.failed_count() == 1 && host.plugin_count() == 0, "dual config formats accepted");
    }
    require(read(nested_data / "load_count") == "4", "dual config formats ran callback");
  }

  std::filesystem::remove_all(root, ec);
  require(!ec, "could not clean config round-trip directory");
  std::cout
      << "PASS: native plugin config escapes #, quotes, backslashes and newlines across restart\n";
  return 0;
}
