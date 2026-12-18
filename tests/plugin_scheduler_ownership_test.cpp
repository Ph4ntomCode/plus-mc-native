#include "pluginapi/plugin_host.h"
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <thread>

namespace {
void require(bool ok, const std::string& message) {
  if (!ok) {
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
  }
}
std::string read(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}
void manifest(const std::filesystem::path& dir, const char* name) {
  std::filesystem::create_directories(dir);
  std::ofstream out(dir / "+mc-plugin.toml");
  out << "name = \"" << name << "\"\nversion = \"1.0.0\"\napi = 1\nlibrary = \"" << name
      << "\"\nentry = \"pmc_plugin_entry\"\n";
  require(static_cast<bool>(out), "manifest write failed");
}
} // namespace
int main(int argc, char** argv) {
  if (argc != 4) {
    std::cerr << "usage: plugin_scheduler_ownership_test <a> <b> <run-dir>\n";
    return 2;
  }
  const std::filesystem::path a(argv[1]), b(argv[2]), run(argv[3]);
  std::error_code ec;
  std::filesystem::remove_all(run, ec);
  require(!ec, "clear run dir");
  const auto plugins = run / "plugins";
  const auto adir = plugins / "owner-a";
  const auto bdir = plugins / "owner-b";
  manifest(adir, "owner-a");
  manifest(bdir, "owner-b");
  std::filesystem::copy_file(a, adir / a.filename(),
                             std::filesystem::copy_options::overwrite_existing);
  std::filesystem::copy_file(b, bdir / b.filename(),
                             std::filesystem::copy_options::overwrite_existing);
  mc::plugins::Host host;
  std::string error;
  require(host.load_directory(plugins.string(), &error), "load failed: " + error);
  require(host.plugin_count() == 2 && host.failed_count() == 0, "both owner fixtures loaded");
  host.enable_all();
  const auto adata = adir / "data";
  const auto bdata = bdir / "data";
  require(read(adata / "async-setup.txt") == "ok", "could not queue the async ownership fixture");
  require(read(bdata / "foreign-tick-cancel-result.txt") == "-1",
          "cross-plugin tick-task cancellation was accepted");
  require(read(bdata / "own-tick-cancel-result.txt") == "0",
          "owner tick cancellation was rejected");
  require(read(bdata / "foreign-async-cancel-result.txt") == "-1",
          "cross-plugin async-task cancellation was accepted");
  require(read(bdata / "own-async-cancel-result.txt") == "0",
          "owner async cancellation was rejected");
  host.tick(250);
  require(std::filesystem::exists(adata / "foreign-tick-ran.txt"),
          "another plugin canceled the owner tick task despite ownership refusal");
  require(!std::filesystem::exists(bdata / "own-tick-ran.txt"),
          "owner canceled tick task still ran");
  const auto async_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!std::filesystem::exists(adata / "foreign-async-ran.txt") &&
         std::chrono::steady_clock::now() < async_deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  require(std::filesystem::exists(adata / "async-blocker-released.txt"),
          "async queue blocker did not observe the release marker");
  require(read(adata / "async-blocker-released.txt") == "released",
          "async queue blocker timed out");
  require(std::filesystem::exists(adata / "foreign-async-ran.txt"),
          "another plugin canceled the owner async task despite ownership refusal");
  require(!std::filesystem::exists(bdata / "own-async-ran.txt"),
          "owner canceled async task still ran");
  host.unload_all();
  std::filesystem::remove_all(run, ec);
  require(!ec, "cleanup failed");
  std::cout << "PASS: tick and async cancellation are owner-scoped\n";
  return 0;
}
