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
  if (condition)
    return;
  std::cerr << "FAIL: " << message << "\n";
  std::exit(1);
}

std::string read_text(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}
} // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::cerr << "usage: plugin_scheduler_command_test <plugin-module> <run-dir>\n";
    return 2;
  }

  const std::filesystem::path module(argv[1]);
  const std::filesystem::path run_dir(argv[2]);
  std::error_code ec;
  std::filesystem::remove_all(run_dir, ec);
  require(!ec, "could not clear the isolated command-scheduler run directory");

  const auto plugins = run_dir / "plugins";
  const auto plugin_dir = plugins / "scheduler-command";
  std::filesystem::create_directories(plugin_dir);
  std::filesystem::copy_file(module, plugin_dir / module.filename(),
                             std::filesystem::copy_options::overwrite_existing);
  {
    std::ofstream manifest(plugin_dir / "+mc-plugin.toml");
    manifest << "name = \"scheduler-command\"\nversion = \"1.0.0\"\n"
                "api = 1\nlibrary = \"scheduler-command\"\n"
                "entry = \"pmc_plugin_entry\"\n";
    require(static_cast<bool>(manifest), "could not write command-scheduler manifest");
  }

  mc::plugins::Host host;
  std::string error;
  require(host.load_directory(plugins.string(), &error), "plugin failed to load: " + error);
  require(host.plugin_count() == 1 && host.failed_count() == 0,
          "command-scheduler fixture should load");
  host.enable_all();

  const auto data = plugin_dir / "data";
  std::vector<std::string> replies;
  require(host.dispatch_command("Tester", {"queue"},
                                [&](const std::string& line) { replies.push_back(line); }),
          "runtime command was not dispatched");
  require(replies.size() == 1 && replies[0] == "queued",
          "command did not report its scheduled task");
  require(read_text(data / "schedule-result.txt") == "queued",
          "schedule from command callback was rejected");
  host.tick(1);
  require(std::filesystem::exists(data / "ran.txt"),
          "task queued by command did not run on the tick loop");

  std::filesystem::remove(data / "ran.txt", ec);
  require(!ec, "could not clear the first scheduler marker");
  replies.clear();
  require(host.dispatch_command("Tester", {"queue"},
                                [&](const std::string& line) { replies.push_back(line); }),
          "second runtime command was not dispatched");
  require(replies.size() == 1 && replies[0] == "queued",
          "second command did not report its scheduled task");
  host.unload_all();
  require(!std::filesystem::exists(data / "ran.txt"),
          "unloading a plugin left its queued task able to call unmapped code");

  std::filesystem::remove_all(run_dir, ec);
  require(!ec, "could not clean the isolated command-scheduler run directory");
  std::cout << "PASS: runtime command scheduling runs on tick and is purged on unload\n";
  return 0;
}
