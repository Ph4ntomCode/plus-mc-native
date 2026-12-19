// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin_host.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono_literals;

void require(bool condition, const std::string& message) {
  if (!condition)
    throw std::runtime_error(message);
}

class CallbackGate {
public:
  int write(int32_t x) {
    if (x == 7)
      probe_calls.fetch_add(1, std::memory_order_relaxed);
    if (x != 1)
      return PMC_BLOCK_OK;
    std::unique_lock<std::mutex> lock(mutex);
    entered = true;
    changed.notify_all();
    if (!changed.wait_for(lock, 10s, [this] { return released; }))
      return PMC_BLOCK_WRITE_FAILED;
    return PMC_BLOCK_OK;
  }

  bool wait_until_entered() {
    std::unique_lock<std::mutex> lock(mutex);
    return changed.wait_for(lock, 5s, [this] { return entered; });
  }

  void release() {
    std::lock_guard<std::mutex> lock(mutex);
    released = true;
    changed.notify_all();
  }

  std::atomic<unsigned> probe_calls{0};

private:
  std::mutex mutex;
  std::condition_variable changed;
  bool entered = false;
  bool released = false;
};

std::string read_file(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::vector<std::string> lines(const std::string& text) {
  std::vector<std::string> out;
  std::size_t start = 0;
  while (start < text.size()) {
    const std::size_t end = text.find('\n', start);
    out.push_back(text.substr(start, end == std::string::npos ? end : end - start));
    if (end == std::string::npos)
      break;
    start = end + 1;
  }
  return out;
}

void stage(const std::filesystem::path& module, const std::filesystem::path& root) {
  const auto dir = root / "plugins" / "inflight-lifecycle";
  std::filesystem::create_directories(dir);
  std::filesystem::copy_file(module, dir / module.filename(),
                             std::filesystem::copy_options::overwrite_existing);
  std::ofstream manifest(dir / "+mc-plugin.toml");
  manifest << "name = \"inflight-lifecycle\"\nversion = \"1.0.0\"\napi = 1\n"
              "library = \"inflight-lifecycle\"\n";
  require(static_cast<bool>(manifest), "could not write in-flight lifecycle manifest");
}

void run_case(const std::filesystem::path& module, const std::filesystem::path& root, bool reload) {
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
  require(!ec, "could not clear in-flight lifecycle run directory");
  stage(module, root);
  const auto data = root / "plugins" / "inflight-lifecycle" / "data";

  mc::plugins::Host host;
  CallbackGate gate;
  host.set_writer(
      [&gate](int32_t x, int32_t, int32_t, const std::string&) { return gate.write(x); });
  std::string error;
  require(host.load_directory((root / "plugins").string(), &error),
          "in-flight lifecycle plugin did not load: " + error);
  require(host.plugin_count() == 1 && host.failed_count() == 0,
          "in-flight lifecycle plugin was not loaded");
  host.enable_all();

  std::thread callback([&host] { host.fire(PMC_EVENT_TICK, nullptr, nullptr, {}, false); });
  std::thread lifecycle;
  try {
    require(gate.wait_until_entered(), "plugin callback did not reach the controlled barrier");
    const bool accepted = reload ? host.request_reload("inflight-lifecycle", &error)
                                 : host.request_unload("inflight-lifecycle", &error);
    require(accepted, "could not queue lifecycle operation: " + error);
    lifecycle = std::thread([&host] { host.tick(0); });

    // The command remains in the registry while teardown waits for the held
    // event. dispatch_command returns true for a matched command even when its
    // CallGuard refuses entry; the synchronous writer counter distinguishes
    // that retirement result from an ordinary command invocation.
    bool saw_retirement = false;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
      const unsigned before = gate.probe_calls.load(std::memory_order_relaxed);
      const bool matched = host.dispatch_command("Guest", {"inflight-probe"}, {});
      const unsigned after = gate.probe_calls.load(std::memory_order_relaxed);
      require(matched, "probe command disappeared before the held callback was released");
      if (before == after) {
        saw_retirement = true;
        break;
      }
      std::this_thread::yield();
    }
    require(saw_retirement, "new command callbacks were not refused during retirement");
    const std::vector<std::string> before_release =
        reload ? std::vector<std::string>{"load", "callback-enter", "load"}
               : std::vector<std::string>{"load", "callback-enter"};
    require(lines(read_file(data / "lifecycle.log")) == before_release,
            "disable/unload/module close ran before the in-flight callback completed");
  } catch (...) {
    gate.release();
    if (callback.joinable())
      callback.join();
    if (lifecycle.joinable())
      lifecycle.join();
    throw;
  }

  gate.release();
  callback.join();
  lifecycle.join();

  if (reload) {
    require(host.plugin_count() == 1 && host.failed_count() == 0,
            "reload did not install a fresh plugin instance");
    const unsigned before = gate.probe_calls.load(std::memory_order_relaxed);
    require(host.dispatch_command("Guest", {"inflight-probe"}, {}),
            "reloaded plugin command was not registered");
    require(gate.probe_calls.load(std::memory_order_relaxed) == before + 1,
            "reloaded plugin callback did not execute");
  } else {
    require(!host.dispatch_command("Guest", {"inflight-probe"}, {}),
            "unloaded plugin command remained registered");
  }
  host.unload_all();

  const std::vector<std::string> expected =
      reload
          ? std::vector<std::string>{"load",    "callback-enter", "load",         "callback-return",
                                     "disable", "unload",         "module-close", "disable",
                                     "unload",  "module-close"}
          : std::vector<std::string>{"load",    "callback-enter", "callback-return",
                                     "disable", "unload",         "module-close"};
  require(lines(read_file(data / "lifecycle.log")) == expected,
          "callback completion, teardown, reload, or module-close order was incorrect");
  std::filesystem::remove_all(root, ec);
  require(!ec, "could not clean in-flight lifecycle run directory");
}

} // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::cerr << "usage: plugin_inflight_lifecycle_test <module> <run-dir>\n";
    return 2;
  }
  try {
    const std::filesystem::path module(argv[1]);
    const std::filesystem::path root(argv[2]);
    run_case(module, root / "unload", false);
    run_case(module, root / "reload", true);
    std::cout << "PASS: unload and reload retire callbacks before teardown and module close\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
  }
}
