// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin_host.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
void require(bool condition, const std::string& message) {
  if (!condition)
    throw std::runtime_error(message);
}

void stage(const std::filesystem::path& module, const std::filesystem::path& directory,
           const std::string& name, const std::string& dependency = {}) {
  std::filesystem::create_directories(directory);
  std::filesystem::copy_file(module, directory / module.filename(),
                             std::filesystem::copy_options::overwrite_existing);
  std::ofstream manifest(directory / "+mc-plugin.toml");
  manifest << "name = \"" << name << "\"\nversion = \"1.0.0\"\napi = 1\n"
           << "library = \"" << module.stem().string() << "\"\n";
  if (!dependency.empty())
    manifest << "depends = [\"" << dependency << "\"]\n";
  require(static_cast<bool>(manifest), "cannot write lifecycle dependency manifest");
}

void run_case(const std::filesystem::path& healthy, const std::filesystem::path& dependent,
              const std::filesystem::path& root, bool reload) {
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
  require(!ec, "cannot clear dependency recheck directory");
  const auto original = root / "healthy";
  const auto later = root / "later";
  stage(healthy, original, "healthy-control");
  stage(dependent, later, "dependent-control", "healthy-control");

  mc::plugins::Host host;
  std::string error;
  require(host.load_directory(original.string(), &error), "cannot load original: " + error);
  host.enable_all();
  const auto enabled_marker = original / "data" / "healthy-enabled";
  require(std::filesystem::exists(enabled_marker), "original never enabled");
  std::filesystem::remove(enabled_marker);
  require(reload ? host.request_reload("healthy-control", &error)
                 : host.request_unload("healthy-control", &error),
          "initial lifecycle request was refused: " + error);

  // A legitimate controller sequence can change the dependency tree after
  // acceptance but before the queued operation runs at the end of a tick.
  require(host.load_directory(later.string(), &error), "cannot load later dependent: " + error);
  host.enable_all();
  require(host.plugin_count() == 2 && host.failed_count() == 0,
          "later dependent did not load and enable");
  host.tick(0);
  require(host.plugin_count() == 2 && host.failed_count() == 0,
          "queued lifecycle operation removed a dependency after its tree changed");
  require(!std::filesystem::exists(enabled_marker),
          "queued reload replaced the original despite its new dependent");
  std::vector<std::string> replies;
  require(host.dispatch_command("Guest", {"healthy-command"},
                                [&replies](const std::string& text) { replies.push_back(text); }),
          "original command was lost after refused queued operation");
  require(replies == std::vector<std::string>{"healthy command ran"},
          "original command stopped executing after refused queued operation");
  require(host.dispatch_command("Guest", {"dependent-command"}, {}),
          "dependent command was lost after refused queued operation");
  require(std::filesystem::exists(later / "data" / "dependent-command-ran"),
          "dependent callback stopped executing");
  require(!host.request_reload("healthy-control", &error) &&
              error.find("dependent-control depends on it") != std::string::npos,
          "new requests did not report the dependent");
  host.unload_all();
  std::filesystem::remove_all(root, ec);
  require(!ec, "cannot clean dependency recheck directory");
}
} // namespace

int main(int argc, char** argv) {
  if (argc != 4) {
    std::cerr << "usage: plugin_lifecycle_dependency_recheck_test <healthy-module> "
                 "<dependent-module> <run-dir>\n";
    return 2;
  }
  try {
    const std::filesystem::path root(argv[3]);
    run_case(argv[1], argv[2], root / "reload", true);
    run_case(argv[1], argv[2], root / "unload", false);
    std::cout << "PASS: queued reload and unload recheck dependencies when applied\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
  }
}
