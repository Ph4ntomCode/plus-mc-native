#include "pluginapi/plugin_host.h"
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <string>
#include <thread>

namespace {
void require(bool ok, const std::string& message) {
  if (!ok) {
    std::cerr << "FAIL: " << message << '\n';
    std::exit(1);
  }
}
std::string read(const std::filesystem::path& path) {
  std::ifstream in(path);
  return {std::istreambuf_iterator<char>(in), {}};
}
bool wait_for(const std::filesystem::path& path) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (!std::filesystem::exists(path) && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  return std::filesystem::exists(path);
}
void mark(const std::filesystem::path& path) {
  std::ofstream(path) << "ok";
}
std::filesystem::path install(const std::filesystem::path& root, const char* directory,
                              const char* name, const std::filesystem::path& library) {
  const auto dir = root / directory;
  std::filesystem::create_directories(dir / "data");
  std::filesystem::copy_file(library, dir / library.filename(),
                             std::filesystem::copy_options::overwrite_existing);
  std::ofstream(dir / "+mc-plugin.toml")
      << "name = \"" << name << "\"\nversion = \"1.0.0\"\napi = 1\nlibrary = \"" << name
      << "\"\nentry = \"pmc_plugin_entry\"\n";
  return dir / "data";
}
} // namespace
int main(int argc, char** argv) {
  if (argc != 5) {
    std::cerr << "usage: test <owner-module> <peer-module> <dependent-module> <run-dir>\n";
    return 2;
  }
  const std::filesystem::path root(argv[4]);
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
  require(!ec, "clear run directory");
  {
    const auto plugins = root / "unrelated";
    // The peer starts the shared worker and blocks it before the owner queues
    // its work, making owner retirement of a pending callback deterministic.
    const auto peer = install(plugins, "a-peer", "unload-peer", argv[2]);
    const auto owner = install(plugins, "b-owner", "unload-owner", argv[1]);
    mc::plugins::Host host;
    std::string error;
    require(host.load_directory(plugins.string(), &error), "load unrelated case: " + error);
    require(host.plugin_count() == 2 && host.failed_count() == 0, "both modules loaded");
    host.enable_all();
    require(wait_for(peer / "started"), "peer blocking callback started");
    require(read(owner / "scheduled") == "accepted", "owner pending task queued");
    require(host.request_unload("unload-owner", &error), "request unrelated unload: " + error);
    auto unloading = std::async(std::launch::async, [&host] { host.tick(0); });
    const bool owner_reached_unload = wait_for(owner / "unloading");
    bool peer_accepted = false;
    if (owner_reached_unload) {
      require(host.dispatch_command("tester", {"unload-peer-submit"}, {}),
              "dispatch peer submission");
      peer_accepted = read(peer / "submitted") == "accepted";
    }
    mark(owner / "unload-release");
    // Release both callbacks even on regression, so failure cannot hang CTest.
    if (!owner_reached_unload)
      mark(peer / "release");
    require(unloading.wait_for(std::chrono::seconds(3)) == std::future_status::ready,
            "owner unload returned");
    unloading.get();
    const bool peer_still_blocked = !std::filesystem::exists(peer / "finished");
    mark(peer / "release");
    require(wait_for(peer / "finished"), "release unrelated worker");
    require(wait_for(peer / "queued-ran"), "peer work queued during owner unload");
    host.unload_all();
    require(owner_reached_unload, "unloading an idle owner waited for an unrelated callback");
    require(peer_still_blocked, "owner unload required unrelated async work to finish");
    require(peer_accepted, "unloading one owner refused another plugin's async submission");
    require(read(owner / "unloaded") == "released", "owner teardown completed");
    require(read(peer / "finished") == "released", "peer callback did not time out");
    require(std::filesystem::exists(peer / "queued-ran"), "peer queued work was preserved");
    require(!std::filesystem::exists(owner / "pending-ran"), "retired owner's queued callback ran");
  }
  {
    const auto plugins = root / "enable-failure";
    const auto peer = install(plugins, "a-peer", "unload-peer", argv[2]);
    const auto owner = install(plugins, "b-owner", "unload-owner", argv[1]);
    const auto dependent = install(plugins, "c-dependent", "unload-dependent", argv[3]);
    std::ofstream(plugins / "c-dependent" / "+mc-plugin.toml", std::ios::app)
        << "depends = [\"unload-owner\"]\n";
    mark(owner / "enable-failure");
    mc::plugins::Host host;
    std::string error;
    require(host.load_directory(plugins.string(), &error), "load enable-failure case: " + error);
    require(host.plugin_count() == 3 && host.failed_count() == 0, "failure case modules loaded");
    auto enabling = std::async(std::launch::async, [&host] { host.enable_all(); });
    const bool peer_started = wait_for(peer / "started");
    const bool owner_cleanup = wait_for(owner / "unloading");
    bool peer_accepted = false;
    if (owner_cleanup) {
      require(host.dispatch_command("tester", {"unload-peer-submit"}, {}),
              "peer command during failed enable");
      peer_accepted = read(peer / "submitted") == "accepted";
    }
    mark(owner / "unload-release");
    if (!owner_cleanup)
      mark(peer / "release");
    const bool dependent_cleanup = wait_for(dependent / "unloading");
    mark(dependent / "unload-release");
    if (!dependent_cleanup)
      mark(peer / "release");
    require(enabling.wait_for(std::chrono::seconds(3)) == std::future_status::ready,
            "failed enable and dependency cleanup returned");
    enabling.get();
    const bool peer_still_blocked = !std::filesystem::exists(peer / "finished");
    mark(peer / "release");
    require(wait_for(peer / "finished"), "release peer after enable failures");
    require(wait_for(peer / "queued-ran"), "peer work queued during failed enable");
    host.unload_all();
    require(peer_started && owner_cleanup && dependent_cleanup,
            "enable or dependency failure cleanup waited for an unrelated callback");
    require(peer_accepted && peer_still_blocked, "failed enable interrupted unrelated async work");
    require(host.failed_count() == 2, "both enable and dependency failures accounted");
    require(!std::filesystem::exists(owner / "pending-ran"), "failed owner's pending work ran");
    require(!std::filesystem::exists(dependent / "scheduled"), "refused dependent enabled");
    require(std::filesystem::exists(peer / "queued-ran"), "failed enable dropped peer work");
  }
  {
    const auto plugins = root / "load-failure";
    const auto peer = install(plugins / "healthy", "peer", "unload-peer", argv[2]);
    const auto owner = install(plugins / "refused", "owner", "unload-owner", argv[1]);
    mark(owner / "load-failure");
    mc::plugins::Host host;
    std::string error;
    require(host.load_directory((plugins / "healthy").string(), &error), "load healthy peer");
    host.enable_all();
    require(wait_for(peer / "started"), "load-failure peer started");
    auto loading = std::async(std::launch::async, [&host, &plugins] {
      std::string why;
      return host.load_directory((plugins / "refused").string(), &why);
    });
    const bool independent = loading.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
    if (!independent)
      mark(peer / "release");
    require(loading.wait_for(std::chrono::seconds(3)) == std::future_status::ready,
            "refused load returned");
    require(loading.get(), "directory scan completed with refused plugin");
    require(host.dispatch_command("tester", {"unload-peer-submit"}, {}),
            "peer command after failed load");
    mark(peer / "release");
    require(wait_for(peer / "finished"), "release peer after failed load");
    require(wait_for(peer / "queued-ran"), "peer work queued after failed load");
    host.unload_all();
    require(independent, "refused on_load waited for an unrelated callback");
    require(host.failed_count() == 1, "load failure accounted");
    require(read(peer / "submitted") == "accepted", "refused load stopped peer async submission");
    require(!std::filesystem::exists(owner / "pending-ran"),
            "refused plugin's pending callback ran");
    require(std::filesystem::exists(peer / "queued-ran"),
            "refused load dropped peer async callback");
  }
  {
    const auto plugins = root / "active";
    const auto owner = install(plugins, "owner", "unload-owner", argv[1]);
    mark(owner / "active-mode");
    mark(owner / "unload-release");
    mc::plugins::Host host;
    std::string error;
    require(host.load_directory(plugins.string(), &error), "load active case: " + error);
    require(host.plugin_count() == 1 && host.failed_count() == 0, "active owner loaded");
    host.enable_all();
    require(wait_for(owner / "active-started"), "owner active callback started");
    require(host.request_unload("unload-owner", &error), "request active unload: " + error);
    auto unloading = std::async(std::launch::async, [&host] { host.tick(0); });
    const bool waited =
        unloading.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout;
    const bool teardown_deferred = !std::filesystem::exists(owner / "unloading");
    mark(owner / "active-release");
    require(unloading.wait_for(std::chrono::seconds(3)) == std::future_status::ready,
            "active owner unload completed after its callback");
    unloading.get();
    host.unload_all();
    require(waited && teardown_deferred,
            "owner module teardown ran before its active callback finished");
    require(read(owner / "active-finished") == "released",
            "active owner callback did not time out");
  }
  std::filesystem::remove_all(root, ec);
  require(!ec, "cleanup run directory");
  std::cout << "PASS: unload waits for owner callbacks, purges owner work, and preserves peer "
               "async work\n";
}
