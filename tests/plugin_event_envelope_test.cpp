#include "pluginapi/plugin_host.h"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

namespace {
void require(bool ok, const std::string& message) {
  if (!ok) { std::cerr << "FAIL: " << message << '\n'; std::exit(1); }
}
std::string read(const std::filesystem::path& path) {
  std::ifstream in(path); return {std::istreambuf_iterator<char>(in), {}};
}
void install(const std::filesystem::path& root, const std::filesystem::path& module,
             const char* name) {
  const auto dir = root / name;
  std::filesystem::create_directories(dir);
  std::filesystem::copy_file(module, dir / module.filename(),
                             std::filesystem::copy_options::overwrite_existing);
  std::ofstream(dir / "+mc-plugin.toml") << "name = \"" << name
      << "\"\nversion = \"1.0.0\"\napi = 1\nlibrary = \"" << module.filename().string()
      << "\"\nentry = \"pmc_plugin_entry\"\n";
}
}

int main(int argc, char** argv) {
  if (argc != 4) {
    std::cerr << "usage: plugin_event_envelope_test <mutator> <observer> <run-dir>\n";
    return 2;
  }
  const std::filesystem::path root(argv[3]);
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
  require(!ec, "could not clear run directory");
  install(root, argv[1], "event-envelope-a-mutator");
  install(root, argv[2], "event-envelope-b-observer");

  mc::plugins::Host host;
  std::string error;
  require(host.load_directory(root.string(), &error), "plugin load failed: " + error);
  require(host.plugin_count() == 2 && host.failed_count() == 0, "both fixtures loaded");
  host.enable_all();

  const std::string player = "original-player";
  const std::string message = "original-message";
  const bool chat_cancelled = host.fire(PMC_EVENT_PLAYER_CHAT, &player, &message,
                                        [](const std::string&) {}, true);
  require(chat_cancelled, "later plugin's chat veto was suppressed by cancelable mutation");
  const auto observer = root / "event-envelope-b-observer" / "data";
  require(read(observer / "chat-payload.txt") ==
              std::to_string(PMC_EVENT_PLAYER_CHAT) + "|1|original-player|original-message|1",
          "later listener received mutated chat event fields");

  const std::string joining_player = "joining-player";
  const bool join_cancelled = host.fire(PMC_EVENT_PLAYER_JOIN, &joining_player, nullptr, {}, false);
  require(!join_cancelled, "plugin made a noncancelable join notification cancelable");
  require(read(observer / "join-payload.txt") ==
              std::to_string(PMC_EVENT_PLAYER_JOIN) + "|0|0|joining-player",
          "later listener received mutated noncancelable event fields");

  host.unload_all();
  std::filesystem::remove_all(root, ec);
  require(!ec, "could not clean run directory");
  std::cout << "PASS: listener event payload is isolated and cancellation uses host policy\n";
}
