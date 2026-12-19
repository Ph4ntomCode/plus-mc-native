// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin_host.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {
void require(bool condition, const std::string& message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
  }
}

void stage_plugin(const std::filesystem::path& module, const std::filesystem::path& root,
                  const std::string& api) {
  const auto plugin = root / "plugins" / "greeter";
  std::filesystem::create_directories(plugin);
  std::filesystem::copy_file(module, plugin / module.filename(),
                             std::filesystem::copy_options::overwrite_existing);
  std::ofstream manifest(plugin / "+mc-plugin.toml");
  manifest << "name = \"greeter\"\nversion = \"1.13.0\"\napi = " << api
           << "\nlibrary = \"greeter\"\n";
  require(static_cast<bool>(manifest), "could not write manifest fixture");
}
} // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::cerr << "usage: plugin_manifest_api_test <module> <run-dir>\n";
    return 2;
  }
  const std::filesystem::path module(argv[1]);
  const std::filesystem::path root(argv[2]);
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
  require(!ec, "could not clear manifest API test directory");

  // These values overflow the ABI field's uint32_t width and include values
  // that wrap exactly to the current ABI version on 64-bit platforms.
  const std::vector<std::string> invalid_api_values = {"4294967297", "8589934593",
                                                       "18446744073709551616", "-1"};
  for (std::size_t i = 0; i < invalid_api_values.size(); ++i) {
    const auto case_root = root / ("overflow-" + std::to_string(i));
    stage_plugin(module, case_root, invalid_api_values[i]);
    mc::plugins::Host host;
    std::string error;
    require(host.load_directory((case_root / "plugins").string(), &error),
            "plugin discovery failed for api=" + invalid_api_values[i] + ": " + error);
    require(host.plugin_count() == 0 && host.failed_count() == 1,
            "overflowing manifest api=" + invalid_api_values[i] +
                " was not rejected before loading its module");
    host.unload_all();
  }

  const std::vector<std::string> invalid_items = {
      "item.a=['minecraft:stone','Ice']\nitem.a=['minecraft:stone','Snow']",
      "item.a=['other:stone','Ice']", "item.Bad=['minecraft:stone','Ice']",
      "item.a=['minecraft:stone']", "item.a=['minecraft:stone','']"};
  for (std::size_t i = 0; i < invalid_items.size(); ++i) {
    const auto dir = root / ("item-" + std::to_string(i));
    stage_plugin(module, dir, "1");
    std::ofstream(dir / "plugins/greeter/+mc-plugin.toml", std::ios::app)
        << invalid_items[i] << '\n';
    mc::plugins::Host host;
    std::string error;
    require(host.load_directory((dir / "plugins").string(), &error) && host.plugin_count() == 0 &&
                host.failed_count() == 1,
            "accepted malformed item declaration: " + invalid_items[i]);
  }
  const auto valid_root = root / "valid";
  stage_plugin(module, valid_root, "1");
  {
    mc::plugins::Host host;
    std::string error;
    require(host.load_directory((valid_root / "plugins").string(), &error),
            "valid plugin discovery failed: " + error);
    require(host.plugin_count() == 1 && host.failed_count() == 0,
            "api=1 did not load as a valid manifest");
    host.unload_all();
  }

  std::filesystem::remove_all(root, ec);
  require(!ec, "could not clean manifest API test directory");
  std::cout << "PASS: native plugin manifests reject overflowing and negative ABI versions\n";
  return 0;
}
