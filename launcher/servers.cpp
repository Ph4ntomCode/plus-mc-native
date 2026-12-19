// SPDX-License-Identifier: GPL-3.0-or-later

#include "servers.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <system_error>

namespace mc::launcher {
namespace {

std::string trim(std::string_view value) {
  std::size_t begin = 0;
  while (begin < value.size() && std::isspace(static_cast<unsigned char>(value[begin])) != 0)
    ++begin;
  std::size_t end = value.size();
  while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1])) != 0)
    --end;
  return std::string(value.substr(begin, end - begin));
}

std::string home_directory() {
  const char* home = std::getenv("HOME");
#ifdef _WIN32
  if (home == nullptr || *home == '\0')
    home = std::getenv("USERPROFILE");
#endif
  return home != nullptr && *home != '\0' ? std::string(home) : ".";
}

std::string quote_value(std::string_view value) {
  std::string out = "\"";
  for (const char ch : value) {
    switch (ch) {
    case '\\':
      out += "\\\\";
      break;
    case '"':
      out += "\\\"";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      out.push_back(ch);
      break;
    }
  }
  out += '"';
  return out;
}

bool unquote_value(std::string_view value, std::string* out) {
  const std::string text = trim(value);
  if (text.size() < 2 || text.front() != '"' || text.back() != '"')
    return false;
  out->clear();
  for (std::size_t i = 1; i + 1 < text.size(); ++i) {
    const char ch = text[i];
    if (ch != '\\') {
      out->push_back(ch);
      continue;
    }
    if (i + 2 >= text.size())
      return false;
    switch (text[++i]) {
    case '\\':
      out->push_back('\\');
      break;
    case '"':
      out->push_back('"');
      break;
    case 'n':
      out->push_back('\n');
      break;
    case 'r':
      out->push_back('\r');
      break;
    case 't':
      out->push_back('\t');
      break;
    default:
      return false;
    }
  }
  return true;
}

bool parse_uint16(std::string_view value, std::uint16_t* out) {
  const std::string text = trim(value);
  if (text.empty())
    return false;
  int parsed = 0;
  for (const char ch : text) {
    if (ch < '0' || ch > '9')
      return false;
    parsed = parsed * 10 + (ch - '0');
    if (parsed > 65535)
      return false;
  }
  if (parsed <= 0)
    return false;
  *out = static_cast<std::uint16_t>(parsed);
  return true;
}

bool parse_int64(std::string_view value, std::int64_t* out) {
  const std::string text = trim(value);
  if (text.empty())
    return false;
  char* end = nullptr;
  const long long parsed = std::strtoll(text.c_str(), &end, 10);
  if (end == text.c_str() || *end != '\0')
    return false;
  *out = parsed;
  return true;
}

std::int64_t file_time_seconds(const std::filesystem::file_time_type& time) {
  const auto system_time =
      std::chrono::system_clock::now() + (time - std::filesystem::file_time_type::clock::now());
  return std::chrono::duration_cast<std::chrono::seconds>(system_time.time_since_epoch()).count();
}

} // namespace

std::filesystem::path default_servers_path() {
  return std::filesystem::path(home_directory()) / ".plusmc" / "servers.toml";
}

bool add_author_key(ServerProfile* server, std::string_view key) {
  if (server == nullptr)
    return false;
  const std::string value = trim(key);
  if (value.empty())
    return false;
  if (std::find(server->author_keys.begin(), server->author_keys.end(), value) !=
      server->author_keys.end())
    return false;
  server->author_keys.push_back(value);
  return true;
}

std::string server_key(std::string_view host, std::uint16_t port) {
  return std::string(host) + ":" + std::to_string(port);
}

std::string server_key(const ServerProfile& server) {
  return server_key(server.host, server.port);
}

ServerStore default_server_store() {
  ServerStore store;
  ServerProfile local;
  local.name = "Local server";
  local.host = "127.0.0.1";
  local.port = 25565;
  local.description = "Local development server";
  store.servers.push_back(std::move(local));
  store.selected = server_key(store.servers.front());
  return store;
}

ServerProfile* find_server(ServerStore* store, std::string_view key) {
  if (store == nullptr)
    return nullptr;
  for (ServerProfile& server : store->servers)
    if (server_key(server) == key)
      return &server;
  return nullptr;
}

ServerProfile* find_server(ServerStore& store, std::string_view key) {
  return find_server(&store, key);
}

const ServerProfile* find_server(const ServerStore& store, std::string_view key) {
  for (const ServerProfile& server : store.servers)
    if (server_key(server) == key)
      return &server;
  return nullptr;
}

ServerProfile* selected_server(ServerStore* store) {
  if (store == nullptr)
    return nullptr;
  if (ServerProfile* server = find_server(store, store->selected))
    return server;
  if (store->servers.empty())
    return nullptr;
  store->selected = server_key(store->servers.front());
  return &store->servers.front();
}

ServerProfile* selected_server(ServerStore& store) {
  return selected_server(&store);
}

const ServerProfile* selected_server(const ServerStore& store) {
  if (const ServerProfile* server = find_server(store, store.selected))
    return server;
  return store.servers.empty() ? nullptr : &store.servers.front();
}

std::string profile_directory_name(std::string_view host, std::uint16_t port) {
  // Escape '%' too, so IPv6, zone IDs and literal underscores cannot alias.
  constexpr char hex[] = "0123456789ABCDEF";
  std::string name;
  for (const unsigned char ch : host) {
    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
        ch == '.' || ch == '-' || ch == '_') {
      name += static_cast<char>(ch);
    } else {
      name += '%';
      name += hex[ch >> 4];
      name += hex[ch & 15];
    }
  }
  return name + "_" + std::to_string(port);
}

std::filesystem::path server_profile_path(const std::filesystem::path& cache,
                                          const ServerProfile& server) {
  return cache / profile_directory_name(server.host, server.port);
}

static std::string read_revision_marker(const std::filesystem::path& path) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(path, ec)) ||
      std::filesystem::file_size(path, ec) != 65)
    return {};
  std::ifstream in(path, std::ios::binary);
  std::string hash;
  if (!std::getline(in, hash) || hash.size() != 64 ||
      hash.find_first_not_of("0123456789abcdef") != std::string::npos)
    return {};
  return hash;
}

std::string active_revision(const std::filesystem::path& profile) {
  std::error_code ec;
  if (!std::filesystem::is_directory(std::filesystem::symlink_status(profile, ec)))
    return {};
  const auto sha = read_revision_marker(profile / "active");
  if (sha.empty() ||
      !std::filesystem::is_directory(std::filesystem::symlink_status(profile / sha, ec)) ||
      read_revision_marker(profile / sha / ".plusmc-installed") != sha)
    return {};
  return sha;
}

std::vector<RevisionInfo> installed_revisions(const std::filesystem::path& profile) {
  std::vector<RevisionInfo> revisions;
  std::error_code ec;
  if (!std::filesystem::is_directory(std::filesystem::symlink_status(profile, ec)))
    return revisions;
  for (const auto& entry : std::filesystem::directory_iterator(profile, ec)) {
    if (ec)
      break;
    const std::string name = entry.path().filename().string();
    if (name.size() != 64 || !std::filesystem::is_directory(entry.symlink_status(ec)) ||
        read_revision_marker(entry.path() / ".plusmc-installed") != name)
      continue;
    const auto modified = std::filesystem::last_write_time(entry.path(), ec);
    revisions.push_back(RevisionInfo{name, false, ec ? 0 : file_time_seconds(modified)});
    ec.clear();
  }
  std::sort(revisions.begin(), revisions.end(),
            [](const RevisionInfo& left, const RevisionInfo& right) {
              if (left.modified_at != right.modified_at)
                return left.modified_at < right.modified_at;
              return left.sha256 < right.sha256;
            });
  const std::string active = active_revision(profile);
  for (RevisionInfo& revision : revisions)
    revision.active = !active.empty() && revision.sha256 == active;
  return revisions;
}

bool load_servers(const std::filesystem::path& path, ServerStore* store, std::string* error) {
  if (store == nullptr) {
    if (error != nullptr)
      *error = "no server store destination";
    return false;
  }
  ServerStore loaded;
  std::error_code exists_error;
  if (!std::filesystem::exists(path, exists_error)) {
    if (exists_error) {
      if (error != nullptr)
        *error = "cannot inspect " + path.string() + ": " + exists_error.message();
      return false;
    }
    *store = default_server_store();
    return true;
  }

  std::ifstream input(path);
  if (!input) {
    if (error != nullptr)
      *error = "cannot read " + path.string();
    return false;
  }

  bool in_server = false;
  ServerProfile current;
  std::string selected_key;
  int line_number = 0;
  std::string line;
  const auto finish = [&]() {
    if (!in_server)
      return true;
    if (current.name.empty())
      current.name = current.host;
    if (current.host.empty()) {
      if (error != nullptr)
        *error = "a server has no host";
      return false;
    }
    loaded.servers.push_back(std::move(current));
    current = ServerProfile{};
    in_server = false;
    return true;
  };

  while (std::getline(input, line)) {
    ++line_number;
    const std::string text = trim(line);
    if (text.empty() || text.front() == '#')
      continue;
    if (text == "[[server]]") {
      if (!finish())
        return false;
      in_server = true;
      continue;
    }
    const std::size_t equals = text.find('=');
    if (equals == std::string::npos) {
      if (error != nullptr)
        *error = "line " + std::to_string(line_number) + " has no '='";
      return false;
    }
    const std::string key = trim(std::string_view(text).substr(0, equals));
    const std::string raw = trim(std::string_view(text).substr(equals + 1));
    std::string value;
    if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') {
      if (!unquote_value(raw, &value)) {
        if (error != nullptr)
          *error = "line " + std::to_string(line_number) + " has an unreadable value";
        return false;
      }
    } else {
      value = raw;
    }

    if (!in_server) {
      if (key == "selected") {
        selected_key = value;
        continue;
      }
      if (error != nullptr)
        *error = "line " + std::to_string(line_number) + " is outside [[server]]";
      return false;
    }

    if (key == "name")
      current.name = value;
    else if (key == "host")
      current.host = value;
    else if (key == "port") {
      if (!parse_uint16(value, &current.port)) {
        if (error != nullptr)
          *error = "line " + std::to_string(line_number) + " has an invalid port";
        return false;
      }
    } else if (key == "description")
      current.description = value;
    else if (key == "author_key") {
      // Repeated author_key lines preserve the old single-key format while
      // loading multi-key profiles; duplicates are collapsed.
      add_author_key(&current, value);
    } else if (key == "catalog")
      current.catalog = value;
    else if (key == "catalog_key")
      current.catalog_key = value;
    else if (key == "pack_signer")
      current.pack_signer = value;
    else if (key == "last_status")
      current.last_status = value;
    else if (key == "last_error")
      current.last_error = value;
    else if (key == "pack_id")
      current.pack_id = value;
    else if (key == "pack_version")
      current.pack_version = value;
    else if (key == "pack_sha256")
      current.pack_sha256 = value;
    else if (key == "pack_required")
      current.pack_required = value == "true";
    else if (key == "last_played_at") {
      if (!parse_int64(value, &current.last_played_at)) {
        if (error != nullptr)
          *error = "line " + std::to_string(line_number) + " has an invalid timestamp";
        return false;
      }
    } else if (key == "last_event")
      current.last_event = value;
  }
  if (!input.eof()) {
    if (error != nullptr)
      *error = "cannot finish reading " + path.string();
    return false;
  }
  if (!finish())
    return false;
  if (const ServerProfile* selected = find_server(loaded, selected_key))
    loaded.selected = server_key(*selected);
  else if (!loaded.servers.empty())
    loaded.selected = server_key(loaded.servers.front());
  *store = std::move(loaded);
  return true;
}

bool save_servers(const std::filesystem::path& path, const ServerStore& store, std::string* error) {
  std::error_code directory_error;
  if (!path.parent_path().empty()) {
    std::filesystem::create_directories(path.parent_path(), directory_error);
    if (directory_error) {
      if (error != nullptr)
        *error = "cannot create " + path.parent_path().string() + ": " + directory_error.message();
      return false;
    }
  }

  std::ostringstream out;
  out << "# +MC launcher server profiles.\n";
  if (!store.selected.empty())
    out << "selected = " << quote_value(store.selected) << "\n";
  for (const ServerProfile& server : store.servers) {
    out << "\n[[server]]\n";
    out << "name = " << quote_value(server.name) << "\n";
    out << "host = " << quote_value(server.host) << "\n";
    out << "port = " << server.port << "\n";
    out << "description = " << quote_value(server.description) << "\n";
    if (server.author_keys.empty())
      out << "author_key = \"\"\n";
    for (const std::string& key : server.author_keys)
      out << "author_key = " << quote_value(key) << "\n";
    out << "catalog = " << quote_value(server.catalog) << "\n";
    out << "catalog_key = " << quote_value(server.catalog_key) << "\n";
    out << "pack_signer = " << quote_value(server.pack_signer) << "\n";
    out << "last_status = " << quote_value(server.last_status) << "\n";
    out << "last_error = " << quote_value(server.last_error) << "\n";
    out << "pack_id = " << quote_value(server.pack_id) << "\n";
    out << "pack_version = " << quote_value(server.pack_version) << "\n";
    out << "pack_sha256 = " << quote_value(server.pack_sha256) << "\n";
    out << "pack_required = " << (server.pack_required ? "true" : "false") << "\n";
    out << "last_played_at = " << server.last_played_at << "\n";
    out << "last_event = " << quote_value(server.last_event) << "\n";
  }

  const std::filesystem::path temporary = path.string() + ".tmp";
  {
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    if (!file) {
      if (error != nullptr)
        *error = "cannot write " + temporary.string();
      return false;
    }
    file << out.str();
    if (!file) {
      if (error != nullptr)
        *error = "cannot finish writing " + temporary.string();
      return false;
    }
  }
  std::error_code rename_error;
  std::filesystem::rename(temporary, path, rename_error);
  if (rename_error) {
    std::error_code remove_error;
    std::filesystem::remove(path, remove_error);
    rename_error.clear();
    std::filesystem::rename(temporary, path, rename_error);
  }
  if (rename_error) {
    if (error != nullptr)
      *error = "cannot replace " + path.string() + ": " + rename_error.message();
    return false;
  }
  return true;
}

} // namespace mc::launcher
