// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin_host.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace {
void require(bool condition, const std::string& message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
  }
}

void write_manifest(const std::filesystem::path& path, const char* name, const char* library,
                    const char* dependency = nullptr) {
  std::ofstream manifest(path / "+mc-plugin.toml");
  manifest << "name = \"" << name << "\"\n"
           << "version = \"1.0.0\"\n"
           << "api = 1\n"
           << "library = \"" << library << "\"\n";
  if (dependency != nullptr)
    manifest << "depends = [\"" << dependency << "\"]\n";
  require(static_cast<bool>(manifest), "failed to write native plugin manifest");
}

std::string read_text(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}
} // namespace

int main(int argc, char** argv) {
  if (argc != 4) {
    std::cerr << "usage: plugin_async_context_test <plugin-a-module> <plugin-b-module> <run-dir>\n";
    return 2;
  }

  const std::filesystem::path module_a(argv[1]);
  const std::filesystem::path module_b(argv[2]);
  const std::filesystem::path run_dir(argv[3]);
  std::error_code ec;
  std::filesystem::remove_all(run_dir, ec);
  require(!ec, "could not clear the isolated async-context run directory");
  const auto plugins = run_dir / "plugins";
  const auto plugin_a = plugins / "native-async-a";
  const auto plugin_b = plugins / "native-async-b";
  std::filesystem::create_directories(plugin_a);
  std::filesystem::create_directories(plugin_b);
  std::filesystem::create_directories(plugins / ".async-context");
  std::filesystem::copy_file(module_a, plugin_a / module_a.filename(),
                             std::filesystem::copy_options::overwrite_existing);
  std::filesystem::copy_file(module_b, plugin_b / module_b.filename(),
                             std::filesystem::copy_options::overwrite_existing);
  write_manifest(plugin_a, "native-async-a", "native-async-a");
  write_manifest(plugin_b, "native-async-b", "native-async-b", "native-async-a");

  mc::plugins::Host host;
  std::string error;
  require(host.load_directory(plugins.string(), &error), "native plugins failed to load: " + error);
  require(host.plugin_count() == 2 && host.failed_count() == 0,
          "both native async-context fixtures should load successfully");
  host.enable_all();

  const auto marker_dir = plugins / ".async-context";
  require(!std::filesystem::exists(marker_dir / "error.txt"),
          "async-context fixture error: " + read_text(marker_dir / "error.txt"));
  const std::string owner = read_text(marker_dir / "owner.txt");
  require(owner == "native-async-a",
          "A's async callback was attributed to '" + owner + "' while B was enabling");

  host.unload_all();
  std::filesystem::remove_all(run_dir, ec);
  require(!ec, "could not clean the isolated async-context run directory");
  std::cout << "PASS: async callbacks retain their originating plugin during another plugin's "
               "lifecycle\n";
  return 0;
}
