// SPDX-License-Identifier: GPL-3.0-or-later
//
// Contract test for the client loader's lifecycle events: SERVER_JOIN,
// SERVER_LEAVE, TICK and the two frame events must reach a loaded module, the
// local player name must persist on tick/frame events between join and leave,
// and a second leave must not dispatch again.
#include "mod_loader.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;

int fail(const std::string& message) {
  std::cerr << "client_mod_events_test: " << message << '\n';
  return 1;
}

std::string read_all(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream out;
  out << in.rdbuf();
  return out.str();
}

std::size_t count_of(const std::string& text, const std::string& needle) {
  std::size_t count = 0;
  for (std::size_t at = text.find(needle); at != std::string::npos;
       at = text.find(needle, at + needle.size()))
    ++count;
  return count;
}

} // namespace

int main(int argc, char** argv) {
  if (argc != 2)
    return fail("usage: client_mod_events_test <client-event-mod library>");
  std::error_code ec;
  const fs::path library = fs::absolute(argv[1], ec).lexically_normal();
  if (ec || !fs::is_regular_file(library, ec))
    return fail("module library not found: " + std::string(argv[1]));

  const fs::path root = fs::temp_directory_path(ec) /
                        ("plusmc-client-events-" + std::to_string(
                            static_cast<unsigned long long>(fs::file_time_type::clock::now()
                                                                .time_since_epoch()
                                                                .count())));
  const fs::path staged = root / "event-mod";
  fs::create_directories(staged, ec);
  if (ec)
    return fail("cannot create staging directory: " + ec.message());
  const fs::path module = staged / ("client-event-mod" + library.extension().string());
  fs::copy_file(library, module, fs::copy_options::overwrite_existing, ec);
  if (ec)
    return fail("cannot stage module: " + ec.message());
  {
    std::ofstream manifest(staged / "+mc-client.toml", std::ios::binary);
    manifest << "name = \"client-event-mod\"\n"
             << "version = \"1.0.0\"\n"
             << "api = 1\n"
             << "kind = \"client\"\n"
             << "library = \"client-event-mod\"\n"
             << "entry = \"pmc_client_mod_entry\"\n";
    if (!manifest)
      return fail("cannot write manifest");
  }

  const fs::path capture =
      fs::temp_directory_path(ec) /
      ("plusmc-client-events-" +
       std::to_string(static_cast<unsigned long long>(
           fs::file_time_type::clock::now().time_since_epoch().count())) +
       ".log");
  std::fflush(stderr);
  if (std::freopen(capture.string().c_str(), "w", stderr) == nullptr)
    return fail("cannot capture stderr");

  bool ok = false;
  {
    mc::client::ClientModHost host;
    std::string error;
    if (!host.load(root.string(), &error))
      return fail("load failed: " + error);
    if (!host.enable(&error))
      return fail("enable failed: " + error);
    host.server_join("JoinPlayer");
    host.tick();
    std::vector<std::uint32_t> pixels(16, 0);
    host.begin_frame(pixels.data(), 4, 4, true, "JoinPlayer");
    host.begin_frame(pixels.data(), 4, 4, false, "JoinPlayer");
    host.tick();
    host.server_leave();
    host.server_leave();
    host.unload();
    ok = true;
  }
  std::fflush(stderr);
  std::fclose(stderr);

  const std::string log = read_all(capture);
  fs::remove_all(root, ec);
  if (!ok)
    return 1;
  const std::string prefix = "client-mods: [client-event-mod] info: event-mod ";
  for (const std::string& expected :
       {prefix + "server_join: JoinPlayer", prefix + "tick 1: JoinPlayer",
        prefix + "frame world: JoinPlayer", prefix + "frame menu: JoinPlayer",
        prefix + "tick 2: JoinPlayer", prefix + "server_leave: JoinPlayer"}) {
    if (log.find(expected) == std::string::npos)
      return fail("missing log line: " + expected + "\n--- log ---\n" + log);
  }
  if (count_of(log, "event-mod server_leave:") != 1)
    return fail("server_leave dispatched more than once:\n" + log);
  if (log.find("event-mod tick 1: JoinPlayer") == std::string::npos ||
      log.find("event-mod tick 2: JoinPlayer") == std::string::npos)
    return fail("local player name did not persist across ticks:\n" + log);
  std::cout << "PASS client loader server join/leave, tick and frame event dispatch\n";
  return 0;
}
