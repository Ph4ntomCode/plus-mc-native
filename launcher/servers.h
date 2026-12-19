// SPDX-License-Identifier: GPL-3.0-or-later
//
// The launcher's server rail. A profile is only metadata: the verified content
// and revision history stay in the cache directory shared with plusmc-launch.

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace mc::launcher {

struct ServerProfile {
  std::string name;
  std::string host = "127.0.0.1";
  std::uint16_t port = 25565;
  std::string description;
  // Locally selected public verification keys. Multiple entries are an
  // explicit trust set: every package must verify against its own matching
  // key, and duplicates/empty entries are ignored deterministically.
  std::vector<std::string> author_keys;
  std::string catalog;                 // Locally selected signed catalog file.
  std::string catalog_key;             // Locally selected catalog root public key.
  std::string pack_signer;             // Last verified package signer returned by plusmc-launch.
  std::string last_status = "unknown"; // unknown, online, no-content, offline
  std::string last_error;
  std::string pack_id;
  std::string pack_version;
  std::string pack_sha256;
  bool pack_required = false;
  std::int64_t last_played_at = 0;
  std::string last_event;
};

struct ServerStore {
  std::vector<ServerProfile> servers;
  std::string selected;
};

struct RevisionInfo {
  std::string sha256;
  bool active = false;
  std::int64_t modified_at = 0;
};

std::filesystem::path default_servers_path();
// Add one explicit author key to a profile. Empty and duplicate entries are
// rejected (returns false) so persisted trust sets remain unambiguous.
bool add_author_key(ServerProfile* server, std::string_view key);
std::string server_key(const ServerProfile& server);
std::string server_key(std::string_view host, std::uint16_t port);
ServerStore default_server_store();
ServerProfile* find_server(ServerStore* store, std::string_view key);
ServerProfile* find_server(ServerStore& store, std::string_view key);
const ServerProfile* find_server(const ServerStore& store, std::string_view key);
ServerProfile* selected_server(ServerStore* store);
ServerProfile* selected_server(ServerStore& store);
const ServerProfile* selected_server(const ServerStore& store);

// The directory is the same sanitized host_port name plusmc-launch uses.
std::string profile_directory_name(std::string_view host, std::uint16_t port);
std::filesystem::path server_profile_path(const std::filesystem::path& cache,
                                          const ServerProfile& server);
std::string active_revision(const std::filesystem::path& profile);
std::vector<RevisionInfo> installed_revisions(const std::filesystem::path& profile);

bool load_servers(const std::filesystem::path& path, ServerStore* store, std::string* error);
bool save_servers(const std::filesystem::path& path, const ServerStore& store, std::string* error);

} // namespace mc::launcher
