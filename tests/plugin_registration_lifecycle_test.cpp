// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin_host.h"

#include <cstdlib>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>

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

void stage(const std::filesystem::path& module, const std::filesystem::path& root) {
  const auto dir = root / "plugins" / "registration-lifecycle";
  std::filesystem::create_directories(dir);
  std::filesystem::copy_file(module, dir / module.filename(),
                             std::filesystem::copy_options::overwrite_existing);
  std::ofstream manifest(dir / "+mc-plugin.toml");
  manifest << "name = \"registration-lifecycle\"\nversion = \"1.0.0\"\napi = 1\n"
              "library = \"registration-lifecycle\"\n";
  require(static_cast<bool>(manifest), "could not write registration lifecycle manifest");
}
} // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::cerr << "usage: plugin_registration_lifecycle_test <module> <run-dir>\n";
    return 2;
  }
  const std::filesystem::path module(argv[1]);
  const std::filesystem::path root(argv[2]);
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
  require(!ec, "could not clear registration lifecycle run directory");
  stage(module, root);
  const auto data = root / "plugins" / "registration-lifecycle" / "data";

  mc::plugins::Host host;
  std::mutex reload_mutex;
  std::condition_variable reload_cv;
  bool candidate_enabling = false;
  bool release_candidate = false;
  host.set_writer([&](int32_t x, int32_t, int32_t, const std::string&) {
    if (x == 1) {
      std::unique_lock<std::mutex> lock(reload_mutex);
      candidate_enabling = true;
      reload_cv.notify_all();
      reload_cv.wait(lock, [&] { return release_candidate; });
      return PMC_BLOCK_OK;
    }
    host.fire(PMC_EVENT_TICK, nullptr, nullptr, {}, false);
    return PMC_BLOCK_OK;
  });
  std::string error;
  require(host.load_directory((root / "plugins").string(), &error),
          "registration lifecycle plugin did not load: " + error);
  require(host.plugin_count() == 1 && host.failed_count() == 0,
          "registration lifecycle plugin was not loaded");
  require(read(data / "nested-on-load.txt") ==
              "on=-1 command=-1 permission=-1 suggestions=-1\n",
          "nested event callback inherited on_load registration rights");
  host.enable_all();
  require(host.dispatch_command("Guest", {"lifecycle-probe"}, [](const std::string&) {}),
          "on_load command was not kept after rejecting later registrations");
  host.fire(PMC_EVENT_TICK, nullptr, nullptr, {}, false);
  require(read(data / "on-load-listener-ran") == "ok",
          "on_load listener was not kept after rejecting later registrations");
  require(read(data / "runtime-event.txt") ==
              "on=-1 command=-1 permission=-1 suggestions=-1\n",
          "runtime event callback was allowed to register callbacks");
  require(read(data / "on-enable.txt") ==
              "on=-1 command=-1 permission=-1 suggestions=-1\n",
          "on_enable was allowed to register callbacks");
  require(read(data / "on-load-permissions.txt") == "shared=1 new=-1\n" &&
              read(data / "on-enable-permissions.txt") == "shared=1 new=-1\n",
          "initial lifecycle callbacks could not query their registered permission");

  {
    std::ofstream(data / "replacement-marker") << "replace";
  }
  require(host.request_reload("registration-lifecycle", &error),
          "could not request registration lifecycle reload: " + error);
  std::thread reload_thread([&] { host.tick(0); });
  {
    std::unique_lock<std::mutex> lock(reload_mutex);
    require(reload_cv.wait_for(lock, std::chrono::seconds(5),
                              [&] { return candidate_enabling; }),
            "replacement did not reach staged enable barrier");
  }
  require(read(data / "on-load-permissions.txt") == "shared=0 new=1\n" &&
              read(data / "on-enable-permissions.txt") == "shared=0 new=1\n",
          "replacement lifecycle queries did not use its own staged permission defaults");
  const auto staged_names = host.command_names_for_player("Guest");
  require(std::find(staged_names.begin(), staged_names.end(), "lifecycle-guarded") !=
              staged_names.end(),
          "candidate permission default leaked into predecessor command visibility");
  std::string staged_reply;
  require(host.dispatch_command("Guest", {"lifecycle-guarded"},
                                [&](const std::string& line) { staged_reply = line; }) &&
              staged_reply == "registration command ran",
          "predecessor permission command stopped serving during staged replacement");
  {
    std::lock_guard<std::mutex> lock(reload_mutex);
    release_candidate = true;
    reload_cv.notify_all();
  }
  reload_thread.join();
  require(host.plugin_count() == 1 && host.failed_count() == 0,
          "registration lifecycle replacement did not commit");
  const auto committed_names = host.command_names_for_player("Guest");
  require(std::find(committed_names.begin(), committed_names.end(), "lifecycle-guarded") ==
              committed_names.end(),
          "replacement permission default did not take effect after commit");
  std::string committed_reply;
  require(host.dispatch_command("Guest", {"lifecycle-guarded"},
                                [&](const std::string& line) { committed_reply = line; }) &&
              committed_reply.find("requires registration.on-load") != std::string::npos,
          "replacement deny default did not guard command dispatch after commit");
  host.unload_all();
  require(read(data / "on-disable.txt") ==
              "on=-1 command=-1 permission=-1 suggestions=-1\n",
          "on_disable was allowed to register callbacks");
  require(read(data / "on-unload.txt") ==
              "on=-1 command=-1 permission=-1 suggestions=-1\n",
          "on_unload was allowed to register callbacks");
  std::filesystem::remove_all(root, ec);
  require(!ec, "could not clean registration lifecycle run directory");
  std::cout << "PASS: native registration lifecycle and isolated replacement permission queries\n";
  return 0;
}
