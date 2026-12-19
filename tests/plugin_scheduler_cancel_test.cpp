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
    std::cerr << "usage: plugin_scheduler_cancel_test <plugin-module> <run-dir>\n";
    return 2;
  }

  const std::filesystem::path module(argv[1]);
  const std::filesystem::path run_dir(argv[2]);
  std::error_code ec;
  std::filesystem::remove_all(run_dir, ec);
  require(!ec, "could not clear the isolated scheduler-cancel run directory");

  const auto plugins = run_dir / "plugins";
  const auto plugin_dir = plugins / "scheduler-cancel";
  std::filesystem::create_directories(plugin_dir);
  std::filesystem::copy_file(module, plugin_dir / module.filename(),
                             std::filesystem::copy_options::overwrite_existing);
  {
    std::ofstream manifest(plugin_dir / "+mc-plugin.toml");
    manifest << "name = \"scheduler-cancel\"\nversion = \"1.0.0\"\n"
                "api = 1\nlibrary = \"scheduler-cancel\"\n"
                "entry = \"pmc_plugin_entry\"\n";
    require(static_cast<bool>(manifest), "could not write scheduler-cancel manifest");
  }

  mc::plugins::Host host;
  std::string error;
  require(host.load_directory(plugins.string(), &error), "plugin failed to load: " + error);
  require(host.plugin_count() == 1 && host.failed_count() == 0,
          "normal scheduler cancellation fixture should load");
  host.enable_all();

  const auto data = plugin_dir / "data";
  const auto cancel_result = data / "cancel-result.txt";
  require(std::filesystem::exists(cancel_result),
          "plugin did not report the result of cancelling its scheduled task");
  require(read_text(cancel_result) == "0", "native cancel did not accept the scheduled task");
  require(!std::filesystem::exists(data / "ran.txt"),
          "cancelled normal scheduled task ran before the next scheduler pump");

  host.tick(3);
  require(!std::filesystem::exists(data / "ran.txt"),
          "cancelled normal scheduled task ran on a later scheduler pump");
  require(read_text(data / "same-tick-cancel.txt") == "0",
          "callback could not cancel other tasks due in the same tick");
  require(!std::filesystem::exists(data / "same-tick-ran.txt"),
          "task canceled by an earlier callback in the same tick still ran");
  require(read_text(data / "self-cancel.txt") == "0",
          "repeating callback could not cancel itself");
  require(read_text(data / "self-runs.txt") == "1", "self-canceling task did not run once");
  require(read_text(data / "control-runs.txt") == "1", "uncanceled one-shot task did not run");
  host.tick(3);
  require(!std::filesystem::exists(data / "same-tick-ran.txt"),
          "canceled repeating task ran in a later tick");
  require(read_text(data / "self-runs.txt") == "1", "self-canceling task ran again");
  require(read_text(data / "control-runs.txt") == "1", "one-shot task ran more than once");

  host.unload_all();
  std::filesystem::remove_all(run_dir, ec);
  require(!ec, "could not clean the isolated scheduler-cancel run directory");
  std::cout << "PASS: native cancellation suppresses queued and same-tick tasks; self-cancel works\n";
  return 0;
}
