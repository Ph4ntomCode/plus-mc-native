// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin_host.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

namespace {
void require(bool condition, const std::string& message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
  }
}

void stage_plugin(const std::filesystem::path& module, const std::filesystem::path& directory,
                  const char* name, const char* library, const char* dependency = nullptr) {
  std::filesystem::create_directories(directory);
  std::filesystem::copy_file(module, directory / module.filename(),
                             std::filesystem::copy_options::overwrite_existing);
  std::ofstream manifest(directory / "+mc-plugin.toml");
  manifest << "name = \"" << name << "\"\nversion = \"1.0.0\"\napi = 1\n"
              "library = \"" << library << "\"\n";
  if (dependency != nullptr)
    manifest << "depends = [\"" << dependency << "\"]\n";
  require(static_cast<bool>(manifest), "could not write plugin manifest");
}
} // namespace

int main(int argc, char** argv) {
  if (argc != 5) {
    std::cerr << "usage: plugin_enable_failure_test <failing-module> <healthy-module> "
                 "<dependent-module> <run-dir>\n";
    return 2;
  }
  const std::filesystem::path failing_module(argv[1]);
  const std::filesystem::path healthy_module(argv[2]);
  const std::filesystem::path dependent_module(argv[3]);
  const std::filesystem::path root(argv[4]);
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
  require(!ec, "could not clear isolated enable-failure run directory");
  const auto plugins = root / "plugins";
  stage_plugin(failing_module, plugins / "a-enable-failure", "enable-failure", "enable-failure");
  stage_plugin(dependent_module, plugins / "m-dependent-control", "dependent-control",
               "dependent-control", "enable-failure");
  stage_plugin(healthy_module, plugins / "z-healthy-control", "healthy-control", "healthy-control");

  mc::plugins::Host host;
  std::string error;
  require(host.load_directory(plugins.string(), &error), "plugin discovery failed: " + error);
  require(host.plugin_count() == 3 && host.failed_count() == 0,
          "all plugins must load before the enable failure");
  host.enable_all();

  require(host.plugin_count() == 1 && host.failed_count() == 2,
          "failed plugin and its dependent were not both refused and counted");
  const auto remaining = host.loaded_plugins();
  require(remaining.size() == 1 && remaining.front().name == "healthy-control" &&
              remaining.front().enabled,
          "unrelated healthy plugin did not remain enabled");

  const auto dependent_data = plugins / "m-dependent-control" / "data";
  require(std::filesystem::exists(dependent_data / "dependent-unloaded"),
          "dependent plugin did not receive on_unload after activation was refused");
  require(!std::filesystem::exists(dependent_data / "dependent-enabled") &&
              !std::filesystem::exists(dependent_data / "dependent-disabled"),
          "dependent plugin lifecycle ran despite its dependency failing to enable");
  require(!std::filesystem::exists(dependent_data / "dependent-chat-ran") &&
              !std::filesystem::exists(dependent_data / "dependent-command-ran"),
          "dependent plugin registrations survived dependency activation refusal");

  const auto failed_data = plugins / "a-enable-failure" / "data";
  require(std::filesystem::exists(failed_data / "on-disable-ran"),
          "partial enable cleanup did not call on_disable");
  require(std::filesystem::exists(failed_data / "on-unload-ran"),
          "failed plugin was not unloaded");
  require(!std::filesystem::exists(failed_data / "failed-chat-ran") &&
              !std::filesystem::exists(failed_data / "failed-command-ran"),
          "failed plugin callback ran after its enable failure");

  for (const std::string& command : {"rollback-load", "rollback-enable"}) {
    const bool handled = host.dispatch_command("Guest", {command}, [](const std::string&) {});
    require(!handled, "failed plugin command remained registered: " + command);
  }
  require(!host.dispatch_command("Guest", {"dependent-command"},
                                 [](const std::string&) {}),
          "dependent plugin command remained registered after dependency activation failed");
  std::vector<std::string> replies;
  require(host.dispatch_command("Guest", {"healthy-command"},
                                [&](const std::string& line) { replies.push_back(line); }),
          "healthy plugin command stopped working after the other plugin failed");
  require(replies == std::vector<std::string>{"healthy command ran"},
          "healthy plugin command returned an unexpected reply");

  const std::string player = "Guest";
  const std::string message = "hello";
  host.fire(PMC_EVENT_PLAYER_CHAT, &player, &message,
            [&](const std::string& line) { replies.push_back(line); }, false);
  require(std::filesystem::exists(plugins / "z-healthy-control" / "data" / "healthy-chat-ran"),
          "healthy plugin event listener stopped working");
  require(!std::filesystem::exists(failed_data / "failed-chat-ran"),
          "failed plugin event listener remained registered");
  require(!std::filesystem::exists(dependent_data / "dependent-chat-ran"),
          "dependent plugin event listener remained registered");

  host.unload_all();
  std::filesystem::remove_all(root, ec);
  require(!ec, "could not clean isolated enable-failure run directory");
  std::cout << "PASS: failed activation rolled back registrations, refused its dependent, and kept "
               "an unrelated plugin live\n";
  return 0;
}
