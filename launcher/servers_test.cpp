// SPDX-License-Identifier: GPL-3.0-or-later
//
// Headless checks for the launcher's server rail and its view of the shared
// content cache. The GUI uses the same functions; this keeps the persistence
// and revision rules testable without a display or a server.

#include "servers.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace {

int failures = 0;

void expect(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << "\n";
    ++failures;
  }
}

std::string hex(char ch) {
  return std::string(64, ch);
}

} // namespace

int main() {
  using namespace mc::launcher;

  const ServerStore defaults = default_server_store();
  expect(defaults.servers.size() == 1, "default store has one server");
  expect(server_key(defaults.servers.front()) == "127.0.0.1:25565",
         "default server key");
  expect(server_key("::1", 25565) == "::1:25565", "IPv6 key is unambiguous enough");

  const std::filesystem::path root =
      std::filesystem::temp_directory_path() / "plusmc-launcher-servers-test";
  std::error_code ignored;
  std::filesystem::remove_all(root, ignored);
  std::filesystem::create_directories(root);

  const std::filesystem::path path = root / "servers.toml";
  ServerStore missing;
  std::string error;
  expect(load_servers(path, &missing, &error), "missing file loads defaults");
  expect(missing.servers.size() == 1, "missing file has the local default");
  expect(missing.selected == "127.0.0.1:25565", "missing file selects the default");

  ServerStore saved;
  ServerProfile local;
  local.name = "Sundown \"Core\"";
  local.host = "mc.example.net";
  local.port = 25580;
  local.description = "Shared world";
  local.last_status = "online";
  local.pack_id = "Sundown Core";
  local.pack_version = "1.4.0";
  local.pack_sha256 = hex('a');
  local.pack_required = true;
  local.last_played_at = 1234567;
  local.last_event = "Client session ended cleanly.";
  saved.servers.push_back(local);
  ServerProfile archive;
  archive.name = "The Archive";
  archive.host = "127.0.0.1";
  archive.port = 25566;
  archive.last_status = "no-content";
  saved.servers.push_back(archive);
  saved.selected = server_key(archive);
  expect(save_servers(path, saved, &error), "servers save succeeds");

  ServerStore loaded;
  expect(load_servers(path, &loaded, &error), "servers load succeeds");
  expect(loaded.servers.size() == 2, "both servers round trip");
  expect(loaded.selected == "127.0.0.1:25566", "selected server round trips");
  expect(loaded.servers[0].name == "Sundown \"Core\"", "quoted name round trips");
  expect(loaded.servers[0].host == "mc.example.net", "host round trips");
  expect(loaded.servers[0].pack_required, "required bit round trips");
  expect(loaded.servers[0].pack_sha256 == hex('a'), "pack hash round trips");
  expect(loaded.servers[0].last_played_at == 1234567, "timestamp round trips");
  expect(loaded.servers[1].last_status == "no-content", "status round trips");

  ServerProfile* selected = selected_server(loaded);
  expect(selected != nullptr && selected->name == "The Archive",
         "selected_server follows the saved selection");

  std::filesystem::create_directories(root / "cache" / "mc.example.net_25580" / hex('a'));
  std::filesystem::create_directories(root / "cache" / "mc.example.net_25580" / hex('b'));
  {
    std::ofstream marker(root / "cache" / "mc.example.net_25580" / hex('a') /
                         ".plusmc-installed");
    marker << hex('a') << "\n";
    std::ofstream marker2(root / "cache" / "mc.example.net_25580" / hex('b') /
                          ".plusmc-installed");
    marker2 << hex('b') << "\n";
    std::ofstream active(root / "cache" / "mc.example.net_25580" / "active");
    active << hex('b') << "\n";
  }
  const std::filesystem::path profile =
      server_profile_path(root / "cache", local);
  expect(profile.filename() == "mc.example.net_25580", "profile directory name");
  expect(active_revision(profile) == hex('b'), "active marker is read");
  const std::vector<RevisionInfo> revisions = installed_revisions(profile);
  expect(revisions.size() == 2, "both installed revisions are listed");
  bool active_seen = false;
  for (const RevisionInfo& revision : revisions) {
    if (revision.sha256 == hex('b') && revision.active)
      active_seen = true;
  }
  expect(active_seen, "the active revision is marked");

  const std::filesystem::path broken = root / "broken.toml";
  {
    std::ofstream file(broken);
    file << "[[server]]\nhost = \"127.0.0.1\"\nport = nope\n";
  }
  ServerStore rejected;
  expect(!load_servers(broken, &rejected, &error), "invalid port is rejected");

  std::filesystem::remove_all(root, ignored);
  if (failures != 0) {
    std::cerr << failures << " launcher server check(s) failed\n";
    return 1;
  }
  std::cout << "launcher servers: all checks passed\n";
  return 0;
}
