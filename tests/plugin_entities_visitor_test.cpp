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

mc::plugins::EntityView entity(int32_t id, const char* type, const char* name) {
  mc::plugins::EntityView view;
  view.entity_id = id;
  view.type_id = id;
  view.type = type;
  view.name = name;
  view.x = static_cast<double>(id);
  view.health = 20.0f;
  return view;
}
} // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::cerr << "usage: plugin_entities_visitor_test <module> <run-dir>\n";
    return 2;
  }

  const std::filesystem::path module(argv[1]);
  const std::filesystem::path root(argv[2]);
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
  require(!ec, "could not clear isolated entity visitor test directory");
  const auto plugin_dir = root / "plugins" / "entity-visitor-contract";
  std::filesystem::create_directories(plugin_dir);
  std::filesystem::copy_file(module, plugin_dir / module.filename(),
                             std::filesystem::copy_options::overwrite_existing);
  {
    std::ofstream manifest(plugin_dir / "+mc-plugin.toml");
    manifest << "name = \"entity-visitor-contract\"\nversion = \"1.0.0\"\napi = 1\n"
                "library = \""
             << module.stem().string() << "\"\n";
    require(static_cast<bool>(manifest), "could not write entity visitor fixture manifest");
  }

  bool world_available = true;
  mc::plugins::Host host;
  host.set_entities([&](std::vector<mc::plugins::EntityView>* out) {
    if (!world_available || out == nullptr)
      return false;
    *out = {entity(101, "minecraft:pig", "Pig"), entity(102, "minecraft:sheep", "Sheep"),
            entity(103, "minecraft:cow", "Cow")};
    return true;
  });

  std::string error;
  require(host.load_directory((root / "plugins").string(), &error),
          "plugin discovery failed: " + error);
  require(host.plugin_count() == 1 && host.failed_count() == 0,
          "visitor contract plugin failed its on_load assertions");

  // on_enable asks the same ABI API with the world lookup unavailable. The
  // plugin fails activation if the host invokes a visitor or returns success.
  world_available = false;
  host.enable_all();
  world_available = true;
  const auto loaded = host.loaded_plugins();
  require(host.plugin_count() == 1 && host.failed_count() == 0 && loaded.size() == 1 &&
              loaded.front().enabled,
          "no-world enumeration did not return safely during on_enable");

  host.unload_all();
  std::filesystem::remove_all(root, ec);
  require(!ec, "could not clean isolated entity visitor test directory");
  std::cout << "PASS: entity visitors reject null callbacks, contain exceptions, stop safely, "
               "and recover for later calls\n";
  return 0;
}
