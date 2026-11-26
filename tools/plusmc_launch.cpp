// SPDX-License-Identifier: GPL-3.0-or-later
//
// `plusmc-launch`: the 13B launcher core (docs/MOD_DISTRIBUTION.md §5, docs/PHASE13.md).
//
// It joins a server exactly as a client would, answers the login-plugin channel
// `plusmc:mods/v1`, and — with `--accept` — downloads the archive the manifest
// advertises, checks its size and SHA-256, verifies the package signature with
// the same preflight `--mods` uses, and installs it atomically into a
// per-`host:port` profile. The server never sends code it expects this program
// to execute: the manifest is a pointer, and every byte is verified against the
// archive digest before it is unpacked.
//
// There is no prompt, no window and no JVM here. `--accept` is the non-interactive
// form a script or a future UI drives; without it the launcher prints what the
// server offers and installs nothing.

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "content/hash.h"
#include "json.hpp"
#include "modapi/mod_package.h"
#include "net/byte_buffer.h"
#include "net/socket_compat.h"
#include "net/tcp_server.h"
#include "protocol/framing.h"
#include "protocol/packet_ids.h"
#include "server/mods_advert.h"

#if defined(HAVE_LIBCURL)
#include <curl/curl.h>
#endif

#if defined(_WIN32)
#include <process.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {

using mc::net::Connection;
using mc::net::Reader;
using mc::net::Stream;
using mc::net::Writer;
using mc::protocol::State;

constexpr int kProtocol = 777;
constexpr std::uint64_t kMaxDownloadBytes = 64ull * 1024 * 1024;

constexpr int client_packet(State state, std::string_view name) {
  return mc::protocol::checked_packet_id(mc::protocol::clientbound_id(state, name));
}
constexpr int serverbound(State state, std::string_view name) {
  return mc::protocol::checked_packet_id(mc::protocol::serverbound_template_id(state, name));
}

constexpr int kCbLoginDisconnect = client_packet(State::Login, "login_disconnect");
constexpr int kCbLoginCompression = client_packet(State::Login, "login_compression");
constexpr int kCbLoginSuccess = client_packet(State::Login, "login_finished");
constexpr int kCbLoginPluginRequest = client_packet(State::Login, "custom_query");
constexpr int kSbHandshake = serverbound(State::Handshake, "intention");
constexpr int kSbLoginStart = serverbound(State::Login, "hello");
// The packet's name in the generated table (vanilla's own registration order,
// `tools/gen_protocol_table.py`) is `custom_query_answer`; the older hand
// written table in packet_table.cpp calls the same 0x02 `login_plugin_response`.
constexpr int kSbLoginPluginResponse = serverbound(State::Login, "custom_query_answer");

struct Packet {
  int id = -1;
  std::vector<uint8_t> body;
};

bool receive_packet(Stream& io, int threshold, Packet* packet, std::string* error) {
  auto payload = mc::protocol::read_frame(io, threshold);
  if (!payload) {
    *error = "connection closed, timed out, or sent a malformed frame";
    return false;
  }
  Reader reader(*payload);
  uint32_t id = 0;
  if (!reader.varint(&id)) {
    *error = "packet has no id";
    return false;
  }
  packet->id = static_cast<int>(id);
  packet->body.clear();
  reader.rest(&packet->body);
  return true;
}

template <typename Body>
bool send_packet(Stream& io, int threshold, int id, Body&& body) {
  Writer packet;
  packet.varint(static_cast<uint32_t>(id));
  body(packet);
  return mc::protocol::write_frame(io, threshold, std::move(packet).take());
}

std::unique_ptr<Connection> connect_to(const std::string& host, uint16_t port, int timeout_ms,
                                       std::string* error) {
  if (!mc::net::ensure_sockets()) {
    *error = "cannot initialize sockets: " + mc::net::socket_startup_error();
    return nullptr;
  }
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;
  addrinfo* addresses = nullptr;
  const std::string service = std::to_string(port);
  if (::getaddrinfo(host.c_str(), service.c_str(), &hints, &addresses) != 0) {
    *error = "cannot resolve " + host;
    return nullptr;
  }
  mc::net::socket_t fd = mc::net::kInvalidSocket;
  int last_error = 0;
  for (addrinfo* address = addresses; address != nullptr; address = address->ai_next) {
    fd = ::socket(address->ai_family, address->ai_socktype, address->ai_protocol);
    if (!mc::net::socket_valid(fd)) {
      last_error = mc::net::last_socket_error();
      continue;
    }
    if (::connect(fd, address->ai_addr,
                  static_cast<mc::net::socket_len_t>(address->ai_addrlen)) == 0)
      break;
    last_error = mc::net::last_socket_error();
    mc::net::close_socket(fd);
    fd = mc::net::kInvalidSocket;
  }
  ::freeaddrinfo(addresses);
  if (!mc::net::socket_valid(fd)) {
    *error = "cannot connect to " + host + ":" + service;
    if (last_error != 0)
      *error += ": " + mc::net::socket_error_text(last_error);
    return nullptr;
  }
  return std::make_unique<Connection>(fd, timeout_ms);
}

// ---- manifest -----------------------------------------------------------------

struct AdvertisedPack {
  std::string id;
  std::string version;
  std::string sha256;
  std::uint64_t size = 0;
  std::string host;
  std::string engine;
  std::string api;
  std::string signature;
};

struct Manifest {
  std::string url;
  bool required = false;
  std::vector<AdvertisedPack> packs;
};

const pj::J* member(const pj::J& object, const char* key) {
  for (const auto& [name, value] : object.object_items())
    if (name == key)
      return &value;
  return nullptr;
}

// Parses the manifest the server sent. Every field is validated here, because
// this program turns them into a URL to fetch and a directory to write.
bool parse_manifest(std::string_view text, Manifest* out, std::string* error) {
  *out = Manifest{};
  pj::J doc;
  try {
    doc = pj::J::parse(std::string(text));
  } catch (const std::exception&) {
    *error = "the server's manifest is not JSON";
    return false;
  }
  if (!doc.is_object()) {
    *error = "the server's manifest is not an object";
    return false;
  }
  const pj::J* version = member(doc, "version");
  if (version == nullptr || version->type() != pj::J::Type::Number ||
      version->as_number() != 1.0) {
    *error = "the server's manifest is not version 1";
    return false;
  }
  const pj::J* url = member(doc, "url");
  if (url == nullptr || url->type() != pj::J::Type::String ||
      !mc::server::mods::is_publishable_url(url->as_string())) {
    *error = "the server's manifest has no publishable download URL";
    return false;
  }
  out->url = url->as_string();
  const pj::J* required = member(doc, "required");
  out->required = required != nullptr && required->type() == pj::J::Type::Bool &&
                  required->as_bool();
  const pj::J* packs = member(doc, "packs");
  if (packs == nullptr || !packs->is_array() || packs->array_items().empty()) {
    *error = "the server's manifest advertises no packs";
    return false;
  }
  for (const pj::J& entry : packs->array_items()) {
    if (!entry.is_object()) {
      *error = "the server's manifest has a malformed pack";
      return false;
    }
    const pj::J* id = member(entry, "id");
    const pj::J* hash = member(entry, "sha256");
    const pj::J* size = member(entry, "size");
    const pj::J* pack_version = member(entry, "version");
    if (id == nullptr || id->type() != pj::J::Type::String || hash == nullptr ||
        hash->type() != pj::J::Type::String || size == nullptr ||
        size->type() != pj::J::Type::Number || pack_version == nullptr ||
        pack_version->type() != pj::J::Type::String) {
      *error = "the server's manifest has a pack without id/sha256/size/version";
      return false;
    }
    AdvertisedPack pack;
    pack.id = id->as_string();
    pack.version = pack_version->as_string();
    pack.sha256 = hash->as_string();
    if (!mc::content::is_sha256_hex(pack.sha256)) {
      *error = "the server's manifest has a pack without a valid sha256";
      return false;
    }
    const double bytes = size->as_number();
    if (!(bytes > 0.0) || bytes > static_cast<double>(kMaxDownloadBytes)) {
      *error = "the server's manifest declares an empty or oversized pack";
      return false;
    }
    pack.size = static_cast<std::uint64_t>(bytes);
    if (const pj::J* host = member(entry, "host"); host && host->type() == pj::J::Type::String)
      pack.host = host->as_string();
    if (const pj::J* engine = member(entry, "engine");
        engine && engine->type() == pj::J::Type::String)
      pack.engine = engine->as_string();
    if (const pj::J* api = member(entry, "api"); api && api->type() == pj::J::Type::String)
      pack.api = api->as_string();
    if (const pj::J* signature = member(entry, "signature");
        signature && signature->type() == pj::J::Type::String)
      pack.signature = signature->as_string();
    out->packs.push_back(std::move(pack));
  }
  return true;
}

// ---- the login probe ----------------------------------------------------------

struct ProbeResult {
  bool offered = false;
  Manifest manifest;
  std::string reason; // why the server refused a required pack, or why the probe failed
  bool kicked = false;
};

bool probe(const std::string& host, uint16_t port, const std::string& name, bool accept,
           int timeout_ms, ProbeResult* result, std::string* error) {
  std::unique_ptr<Connection> connection = connect_to(host, port, timeout_ms, error);
  if (!connection)
    return false;
  Stream& io = *connection;

  if (!send_packet(io, -1, kSbHandshake, [&](Writer& packet) {
        packet.varint(kProtocol);
        packet.string(host);
        packet.u16(port);
        packet.varint(static_cast<uint32_t>(State::Login));
      })) {
    *error = "write failed sending the handshake";
    return false;
  }
  uint8_t offline_uuid[16]{};
  if (!send_packet(io, -1, kSbLoginStart, [&](Writer& packet) {
        packet.string(name);
        packet.bytes(offline_uuid, sizeof(offline_uuid));
      })) {
    *error = "write failed sending Login Start";
    return false;
  }

  int threshold = -1;
  for (;;) {
    Packet packet;
    if (!receive_packet(io, threshold, &packet, error))
      return false;
    if (packet.id == kCbLoginCompression) {
      uint32_t value = 0;
      Reader reader(packet.body);
      if (!reader.varint(&value)) {
        *error = "Set Compression is truncated";
        return false;
      }
      threshold = static_cast<int>(value);
      continue;
    }
    if (packet.id == kCbLoginDisconnect) {
      Reader reader(packet.body);
      std::string text;
      result->kicked = true;
      result->reason = reader.string(&text) ? text : "the server disconnected without a reason";
      return true;
    }
    if (packet.id == kCbLoginSuccess)
      return true; // the probe is done; the session is not needed any further
    if (packet.id != kCbLoginPluginRequest) {
      continue; // encryption requests are not used by an offline probe
    }

    Reader reader(packet.body);
    uint32_t message_id = 0;
    std::string channel;
    if (!reader.varint(&message_id) || !reader.string(&channel)) {
      *error = "Login Plugin Request is truncated";
      return false;
    }
    std::vector<uint8_t> payload;
    reader.rest(&payload);

    std::vector<uint8_t> answer;
    bool success = false;
    if (channel == mc::server::mods::kChannel) {
      const std::string_view text(reinterpret_cast<const char*>(payload.data()), payload.size());
      std::string parse_error;
      if (!parse_manifest(text, &result->manifest, &parse_error)) {
        *error = parse_error;
        return false;
      }
      result->offered = true;
      if (accept) {
        std::string json = "{\"accept\":true,\"sha256\":[";
        for (std::size_t i = 0; i < result->manifest.packs.size(); ++i) {
          if (i != 0)
            json += ',';
          json += '"' + result->manifest.packs[i].sha256 + '"';
        }
        json += "]}";
        answer.assign(json.begin(), json.end());
        success = true;
      }
    }
    if (!send_packet(io, threshold, kSbLoginPluginResponse, [&](Writer& packet) {
          packet.varint(message_id);
          packet.u8(success ? 1 : 0);
          if (success) {
            packet.varint(static_cast<uint32_t>(answer.size()));
            packet.bytes(answer);
          }
        })) {
      *error = "write failed answering the mod probe";
      return false;
    }
  }
}

// ---- download -----------------------------------------------------------------

#if defined(HAVE_LIBCURL)
std::size_t append_bytes(char* data, std::size_t size, std::size_t count, void* user) {
  auto* out = static_cast<std::string*>(user);
  if (out->size() + size * count > kMaxDownloadBytes)
    return 0; // aborts the transfer: the manifest already bounded this
  out->append(data, size * count);
  return size * count;
}
#endif

bool download(const std::string& url, std::uint64_t expected_bytes, std::string* body,
              std::string* error) {
#if defined(HAVE_LIBCURL)
  if (curl_global_init(CURL_GLOBAL_DEFAULT) != 0) {
    *error = "cannot initialize libcurl";
    return false;
  }
  CURL* curl = curl_easy_init();
  if (curl == nullptr) {
    *error = "cannot create a libcurl handle";
    return false;
  }
  body->clear();
  body->reserve(static_cast<std::size_t>(expected_bytes));
  char curl_error[CURL_ERROR_SIZE] = {0};
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, append_bytes);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, body);
  curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, curl_error);
  curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 3L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "plusmc-launch/1");
  // TLS verification stays on: this is the one place a server can point the
  // launcher at bytes it did not author.
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
  const CURLcode code = curl_easy_perform(curl);
  long status = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
  curl_easy_cleanup(curl);
  curl_global_cleanup();
  if (code != CURLE_OK) {
    *error = std::string("download failed: ") + (curl_error[0] ? curl_error : "curl error");
    return false;
  }
  if (status != 200) {
    *error = "download failed: HTTP " + std::to_string(status);
    return false;
  }
  return true;
#else
  (void)url;
  (void)expected_bytes;
  (void)body;
  *error = "this build has no libcurl, so it cannot download a pack";
  return false;
#endif
}

// ---- install ------------------------------------------------------------------

struct InstallResult {
  bool installed = false;
  bool already = false;
  fs::path destination;
  std::string sha256;
  std::optional<std::string> previous_active;
};

std::string profile_dir_name(const std::string& host, uint16_t port) {
  std::string name = host;
  for (char& c : name)
    if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_'))
      c = '_';
  return name + "_" + std::to_string(port);
}

fs::path profile_path(const fs::path& cache, const std::string& host, uint16_t port) {
  return cache / profile_dir_name(host, port);
}

bool revision_exists(const fs::path& profile, const std::string& sha256) {
  std::error_code ec;
  return mc::content::is_sha256_hex(sha256) &&
         fs::is_regular_file(profile / sha256 / ".plusmc-installed", ec);
}

std::optional<std::string> read_active(const fs::path& profile) {
  std::ifstream in(profile / "active", std::ios::binary);
  std::string sha256;
  if (!(in >> sha256) || !mc::content::is_sha256_hex(sha256))
    return std::nullopt;
  if (!revision_exists(profile, sha256))
    return std::nullopt;
  return sha256;
}

bool write_active(const fs::path& profile, const std::string& sha256, std::string* error) {
  if (!mc::content::is_sha256_hex(sha256)) {
    *error = "refusing to activate an invalid pack hash";
    return false;
  }
  std::error_code ec;
  fs::create_directories(profile, ec);
  if (ec) {
    *error = "cannot create " + profile.string() + ": " + ec.message();
    return false;
  }
  const fs::path temporary =
      profile / (".active-" +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  {
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    out << sha256 << '\n';
    if (!out) {
      *error = "cannot write " + temporary.string();
      return false;
    }
  }
  fs::rename(temporary, profile / "active", ec);
  if (ec) {
    // Windows does not replace an existing file with rename(); a retry after
    // removing the old marker is still a single-file, crash-safe update.
    ec.clear();
    fs::remove(profile / "active", ec);
    ec.clear();
    fs::rename(temporary, profile / "active", ec);
  }
  if (ec) {
    fs::remove(temporary, ec);
    *error = "cannot activate " + sha256 + ": " + ec.message();
    return false;
  }
  return true;
}

void clear_active(const fs::path& profile) {
  std::error_code ec;
  fs::remove(profile / "active", ec);
}

struct Revision {
  std::string sha256;
  fs::file_time_type modified{};
};

std::vector<Revision> installed_revisions(const fs::path& profile) {
  std::vector<Revision> revisions;
  std::error_code ec;
  if (!fs::is_directory(profile, ec))
    return revisions;
  for (const auto& entry : fs::directory_iterator(profile, ec)) {
    if (ec)
      break;
    const std::string name = entry.path().filename().string();
    if (!entry.is_directory(ec) || !mc::content::is_sha256_hex(name) ||
        !fs::is_regular_file(entry.path() / ".plusmc-installed", ec))
      continue;
    const fs::file_time_type modified = fs::last_write_time(entry.path(), ec);
    revisions.push_back(Revision{name, ec ? fs::file_time_type{} : modified});
    ec.clear();
  }
  std::sort(revisions.begin(), revisions.end(), [](const Revision& left, const Revision& right) {
    if (left.modified != right.modified)
      return left.modified < right.modified;
    return left.sha256 < right.sha256;
  });
  return revisions;
}

std::optional<std::string> current_revision(const fs::path& profile) {
  if (const auto active = read_active(profile))
    return active;
  const auto revisions = installed_revisions(profile);
  if (revisions.empty())
    return std::nullopt;
  return revisions.back().sha256;
}

std::optional<std::string> previous_revision(const fs::path& profile,
                                             const std::string& current) {
  const auto revisions = installed_revisions(profile);
  for (std::size_t index = 0; index < revisions.size(); ++index) {
    if (revisions[index].sha256 != current)
      continue;
    if (index == 0)
      return std::nullopt;
    return revisions[index - 1].sha256;
  }
  return std::nullopt;
}

std::optional<std::string> fallback_revision(const fs::path& profile,
                                             const std::string& removed) {
  const auto revisions = installed_revisions(profile);
  for (auto it = revisions.rbegin(); it != revisions.rend(); ++it)
    if (it->sha256 != removed)
      return it->sha256;
  return std::nullopt;
}

fs::path vanilla_profile(const fs::path& profile) {
  const fs::path path = profile / "vanilla";
  std::error_code ec;
  fs::create_directories(path, ec);
  return path;
}

std::string short_hash(const std::string& sha256) { return sha256.substr(0, 12); }

bool install_pack(const Manifest& manifest, const AdvertisedPack& pack, const fs::path& cache,
                  const std::vector<fs::path>& keys, const std::string& host, uint16_t port,
                  InstallResult* result, std::string* error) {
  const fs::path profile = profile_path(cache, host, port);
  const fs::path destination = profile / pack.sha256;
  std::error_code ec;
  result->sha256 = pack.sha256;
  result->previous_active = current_revision(profile);
  if (result->previous_active && !read_active(profile)) {
    // A cache written by the first launcher has no active marker. Pin the
    // revision it was using before installing a new one, so a failed launch
    // cannot make the new, never-run revision look active later.
    if (!write_active(profile, *result->previous_active, error))
      return false;
  }
  if (fs::is_regular_file(destination / ".plusmc-installed", ec)) {
    result->installed = true;
    result->already = true;
    result->destination = destination;
    return true;
  }

  std::string body;
  if (!download(manifest.url, pack.size, &body, error))
    return false;
  if (body.size() != pack.size) {
    *error = "the download is " + std::to_string(body.size()) + " bytes, the manifest says " +
             std::to_string(pack.size);
    return false;
  }
  const std::string digest = mc::content::sha256_hex(
      std::vector<uint8_t>(body.begin(), body.end()));
  if (digest != pack.sha256) {
    *error = "the download does not match the manifest's sha256 (got " + digest + ")";
    return false;
  }

  // Write the verified bytes next to the profile, then let the 13A preflight
  // decide whether the package may be installed at all.
  const fs::path archive = profile / (pack.sha256 + ".pmcmod");
  fs::create_directories(profile, ec);
  if (ec) {
    *error = "cannot create " + profile.string() + ": " + ec.message();
    return false;
  }
  {
    std::ofstream out(archive, std::ios::binary | std::ios::trunc);
    out.write(body.data(), static_cast<std::streamsize>(body.size()));
    if (!out) {
      *error = "cannot write " + archive.string();
      return false;
    }
  }
  mc::modapi::VerifyOptions options;
  options.trusted_keys = keys;
  const mc::modapi::VerifyReport report = mc::modapi::verify_package(archive, options);
  if (!report.ready) {
    fs::remove(archive, ec);
    *error = "the package was refused: " + report.reason;
    return false;
  }
  if (report.id != pack.id || report.version != pack.version) {
    fs::remove(archive, ec);
    *error = "the package is " + report.id + " " + report.version + ", the manifest advertises " +
             pack.id + " " + pack.version;
    return false;
  }

  const fs::path staging = profile / (pack.sha256 + ".partial");
  fs::remove_all(staging, ec);
  mc::modapi::ExtractOptions extract_options;
  extract_options.verify = options;
  const mc::modapi::ExtractReport extracted =
      mc::modapi::extract_package(archive, staging, extract_options);
  if (!extracted.extracted) {
    fs::remove_all(staging, ec);
    *error = "cannot extract the package: " + extracted.error;
    return false;
  }
  std::ofstream marker(staging / ".plusmc-installed", std::ios::binary | std::ios::trunc);
  marker << pack.sha256 << "\n";
  marker.close();
  fs::remove_all(destination, ec);
  fs::rename(staging, destination, ec);
  if (ec) {
    fs::remove_all(staging, ec);
    *error = "cannot move the extracted package into place: " + ec.message();
    return false;
  }
  fs::remove(archive, ec);
  result->installed = true;
  result->destination = destination;
  return true;
}

// ---- CLI ----------------------------------------------------------------------

void usage(const char* program) {
  std::cout << "Usage: " << program << " --host <host> [options]\n"
            << "       " << program << " --host <host> --rollback|--remove [--cache DIR]\n"
            << "       " << program << " --clear-cache [--cache DIR]\n"
            << "\n"
            << "Probe a +MC server's content pack, prompt for it, launch the native\n"
            << "client, and manage one isolated profile per host:port.\n"
            << "\n"
            << "Join options:\n"
            << "  --host <host>         Server address (required)\n"
            << "  --port <port>         Server port (default 25565)\n"
            << "  --name <name>         Login name used for the probe (default ModLauncher)\n"
            << "  --cache <dir>         Profile store (default ~/.plusmc/packs)\n"
            << "  --key <pem>           Trusted author key for the package (repeatable)\n"
            << "  --accept              Install without a prompt (for scripts)\n"
            << "  --prompt              Ask install / play without mods / cancel\n"
            << "  --launch <client>     Client executable to start after the choice\n"
            << "  --launch-arg <arg>    Extra client argument (repeatable, before --host)\n"
            << "  --json                Print one machine-readable report\n"
            << "  --timeout <ms>        Socket receive timeout, 1000..120000 (default 15000)\n"
            << "\n"
            << "Profile actions (no server connection):\n"
            << "  --rollback            Activate the previous verified revision\n"
            << "  --remove              Remove the active revision and fall back\n"
            << "  --clear-cache         Remove every downloaded/installed profile\n"
            << "  --help                Show this help\n";
}

struct Options {
  std::string host = "127.0.0.1";
  uint16_t port = 25565;
  std::string name = "ModLauncher";
  fs::path cache;
  std::vector<fs::path> keys;
  std::vector<std::string> launch_args;
  std::string launch;
  bool accept = false;
  bool prompt = false;
  bool rollback = false;
  bool remove = false;
  bool clear_cache = false;
  bool host_set = false;
  bool json = false;
  int timeout_ms = 15000;
};

bool parse_port(std::string_view text, uint16_t* out) {
  int value = 0;
  for (const char c : text) {
    if (c < '0' || c > '9')
      return false;
    value = value * 10 + (c - '0');
    if (value > 65535)
      return false;
  }
  if (value <= 0)
    return false;
  *out = static_cast<uint16_t>(value);
  return true;
}

std::string json_string(std::string_view text) {
  std::string out = "\"";
  for (const char c : text) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20)
          out += ' ';
        else
          out += c;
    }
  }
  out += '"';
  return out;
}

std::string trimmed(std::string text) {
  const auto not_space = [](unsigned char c) { return std::isspace(c) == 0; };
  text.erase(text.begin(), std::find_if(text.begin(), text.end(), not_space));
  text.erase(std::find_if(text.rbegin(), text.rend(), not_space).base(), text.end());
  return text;
}

void print_offer(const Manifest& manifest, const AdvertisedPack& pack) {
  std::cout << "This server offers " << pack.id << " " << pack.version
            << (manifest.required ? " (required)" : " (optional)") << ":\n"
            << "  size: " << pack.size << " bytes\n"
            << "  sha256: " << pack.sha256 << "\n"
            << "  host: " << (pack.host.empty() ? "(unspecified)" : pack.host)
            << "  engine: " << (pack.engine.empty() ? "(unspecified)" : pack.engine)
            << "  signature: " << (pack.signature.empty() ? "unsigned" : pack.signature)
            << "\n  download: " << manifest.url << "\n";
}

enum class PromptChoice { Install, Vanilla, Cancel };

PromptChoice ask_choice(const Manifest& manifest, const AdvertisedPack& pack) {
  print_offer(manifest, pack);
  for (int attempt = 0; attempt < 3; ++attempt) {
    if (manifest.required)
      std::cout << "[i]nstall and play / [c]ancel: ";
    else
      std::cout << "[i]nstall and play / [p]lay without mods / [c]ancel: ";
    std::cout.flush();
    std::string line;
    if (!std::getline(std::cin, line)) {
      std::cout << "\n";
      return PromptChoice::Cancel;
    }
    line = trimmed(line);
    for (char& c : line)
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (line == "i" || line == "install" || line == "install and play" || line == "y" ||
        line == "yes")
      return PromptChoice::Install;
    if (!manifest.required &&
        (line == "p" || line == "play" || line == "play without mods" || line == "n" ||
         line == "no"))
      return PromptChoice::Vanilla;
    if (line == "c" || line == "cancel" || line == "q" || line == "quit")
      return PromptChoice::Cancel;
    std::cout << "Please choose " << (manifest.required ? "i or c" : "i, p or c") << ".\n";
  }
  return PromptChoice::Cancel;
}

struct LaunchOutcome {
  bool started = false;
  int exit_code = 1;
  std::string error;
};

LaunchOutcome start_client(const Options& options, const fs::path& profile,
                           const std::string& pack_sha256) {
  LaunchOutcome outcome;
  if (options.launch.empty()) {
    outcome.error = "no client was configured";
    return outcome;
  }
  std::vector<std::string> arguments;
  arguments.push_back(options.launch);
  arguments.insert(arguments.end(), options.launch_args.begin(), options.launch_args.end());
  arguments.push_back("--host");
  arguments.push_back(options.host);
  arguments.push_back("--port");
  arguments.push_back(std::to_string(options.port));
  arguments.push_back("--profile");
  arguments.push_back(profile.string());
  std::vector<char*> argv;
  argv.reserve(arguments.size() + 1);
  for (std::string& argument : arguments)
    argv.push_back(argument.data());
  argv.push_back(nullptr);

  const std::string server = options.host + ":" + std::to_string(options.port);
  const std::string profile_text = profile.string();
#if defined(_WIN32)
  _putenv_s("PLUSMC_PROFILE", profile_text.c_str());
  _putenv_s("PLUSMC_SERVER", server.c_str());
  _putenv_s("PLUSMC_PACK_SHA256", pack_sha256.c_str());
  const intptr_t code = _spawnvp(_P_WAIT, argv[0], argv.data());
  if (code < 0) {
    outcome.error = std::string("cannot start ") + options.launch + ": " + std::strerror(errno);
    return outcome;
  }
  outcome.started = true;
  outcome.exit_code = static_cast<int>(code);
  return outcome;
#else
  const pid_t pid = ::fork();
  if (pid < 0) {
    outcome.error = std::string("cannot fork: ") + std::strerror(errno);
    return outcome;
  }
  if (pid == 0) {
    ::setenv("PLUSMC_PROFILE", profile_text.c_str(), 1);
    ::setenv("PLUSMC_SERVER", server.c_str(), 1);
    if (pack_sha256.empty())
      ::unsetenv("PLUSMC_PACK_SHA256");
    else
      ::setenv("PLUSMC_PACK_SHA256", pack_sha256.c_str(), 1);
    ::execvp(argv[0], argv.data());
    std::fprintf(stderr, "plusmc-launch: cannot execute %s: %s\n", argv[0],
                 std::strerror(errno));
    _exit(127);
  }
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0) {
    if (errno == EINTR)
      continue;
    outcome.error = std::string("cannot wait for the client: ") + std::strerror(errno);
    return outcome;
  }
  outcome.started = true;
  if (WIFEXITED(status))
    outcome.exit_code = WEXITSTATUS(status);
  else if (WIFSIGNALED(status))
    outcome.exit_code = 128 + WTERMSIG(status);
  else
    outcome.exit_code = 1;
  return outcome;
#endif
}

int rollback_profile(const Options& options, std::string* error) {
  const fs::path profile = profile_path(options.cache, options.host, options.port);
  const auto current = current_revision(profile);
  if (!current) {
    *error = "no verified pack is installed for " + options.host + ":" +
             std::to_string(options.port);
    return 1;
  }
  const auto previous = previous_revision(profile, *current);
  if (!previous) {
    *error = "there is no previous verified revision to roll back to";
    return 1;
  }
  if (!write_active(profile, *previous, error))
    return 1;
  if (options.json) {
    std::cout << "{\"ok\":true,\"action\":\"rollback\",\"from\":" << json_string(*current)
              << ",\"to\":" << json_string(*previous) << "}\n";
  } else {
    std::cout << "Rolled back " << options.host << ":" << options.port << " from "
              << short_hash(*current) << " to " << short_hash(*previous) << "\n";
  }
  return 0;
}

int remove_profile(const Options& options, std::string* error) {
  const fs::path profile = profile_path(options.cache, options.host, options.port);
  const auto current = current_revision(profile);
  if (!current) {
    if (options.json)
      std::cout << "{\"ok\":true,\"action\":\"remove\",\"removed\":false}\n";
    else
      std::cout << "No pack is installed for " << options.host << ":" << options.port << ".\n";
    return 0;
  }
  const auto previous = fallback_revision(profile, *current);
  std::error_code ec;
  fs::remove_all(profile / *current, ec);
  if (ec) {
    *error = "cannot remove " + (profile / *current).string() + ": " + ec.message();
    return 1;
  }
  fs::remove(profile / (*current + ".pmcmod"), ec);
  if (previous)
    if (!write_active(profile, *previous, error))
      return 1;
  if (!previous)
    clear_active(profile);
  if (installed_revisions(profile).empty()) {
    // Keep a vanilla-only profile if the user explicitly launched one; remove
    // the directory only when nothing else lives there.
    ec.clear();
    if (fs::is_empty(profile, ec))
      fs::remove(profile, ec);
  }
  if (options.json) {
    std::cout << "{\"ok\":true,\"action\":\"remove\",\"removed\":true,\"sha256\":"
              << json_string(*current) << ",\"active\":"
              << (previous ? json_string(*previous) : std::string("null")) << "}\n";
  } else {
    std::cout << "Removed " << short_hash(*current) << " for " << options.host << ":"
              << options.port;
    if (previous)
      std::cout << "; active is now " << short_hash(*previous);
    else
      std::cout << "; no pack is active";
    std::cout << "\n";
  }
  return 0;
}

int clear_cache(const Options& options, std::string* error) {
  if (options.cache.empty() || options.cache == options.cache.root_path()) {
    *error = "refusing to clear an empty or root cache path";
    return 1;
  }
  std::error_code ec;
  const std::uintmax_t removed = fs::remove_all(options.cache, ec);
  if (ec) {
    *error = "cannot clear " + options.cache.string() + ": " + ec.message();
    return 1;
  }
  if (options.json)
    std::cout << "{\"ok\":true,\"action\":\"clear-cache\",\"removed\":" << removed
              << "}\n";
  else
    std::cout << "Cleared " << removed << " cache item(s) under " << options.cache.string()
              << ".\n";
  return 0;
}

void report_launch(const Options& options, const LaunchOutcome& launched,
                   const fs::path& profile, const std::optional<std::string>& active,
                   const std::string& note) {
  if (options.json) {
    std::cout << "{\"ok\":" << (launched.exit_code == 0 ? "true" : "false")
              << ",\"launched\":true,\"exit_code\":" << launched.exit_code
              << ",\"profile\":" << json_string(profile.string()) << ",\"active\":"
              << (active ? json_string(*active) : std::string("null"));
    if (!note.empty())
      std::cout << ",\"note\":" << json_string(note);
    std::cout << "}\n";
    return;
  }
  if (launched.exit_code == 0)
    std::cout << "Launched the client with profile " << profile.string() << "\n";
  else
    std::cout << "The client exited " << launched.exit_code << " with profile "
              << profile.string() << "\n";
  if (!note.empty())
    std::cout << note << "\n";
}

} // namespace

int main(int argc, char** argv) {
  Options options;
  if (const char* home = std::getenv("HOME"); home != nullptr)
    options.cache = fs::path(home) / ".plusmc" / "packs";

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    const auto next = [&](const char* name) -> std::string {
      if (i + 1 >= argc) {
        std::cerr << name << " needs a value\n";
        std::exit(2);
      }
      return argv[++i];
    };
    if (arg == "--help" || arg == "-h") {
      usage(argv[0]);
      return 0;
    } else if (arg == "--host") {
      options.host = next("--host");
      options.host_set = true;
    } else if (arg == "--port") {
      const std::string value = next("--port");
      if (!parse_port(value, &options.port)) {
        std::cerr << "--port '" << value << "' is not a port\n";
        return 2;
      }
    } else if (arg == "--name") {
      options.name = next("--name");
    } else if (arg == "--cache") {
      options.cache = next("--cache");
    } else if (arg == "--key") {
      options.keys.emplace_back(next("--key"));
    } else if (arg == "--accept") {
      options.accept = true;
    } else if (arg == "--prompt") {
      options.prompt = true;
    } else if (arg == "--launch") {
      options.launch = next("--launch");
    } else if (arg == "--launch-arg") {
      options.launch_args.push_back(next("--launch-arg"));
    } else if (arg == "--rollback") {
      options.rollback = true;
    } else if (arg == "--remove") {
      options.remove = true;
    } else if (arg == "--clear-cache") {
      options.clear_cache = true;
    } else if (arg == "--json") {
      options.json = true;
    } else if (arg == "--timeout") {
      const std::string value = next("--timeout");
      int parsed = 0;
      try {
        parsed = std::stoi(value);
      } catch (const std::exception&) {
        std::cerr << "--timeout '" << value << "' is not a number\n";
        return 2;
      }
      if (parsed < 1000 || parsed > 120000) {
        std::cerr << "--timeout must be 1000..120000 ms\n";
        return 2;
      }
      options.timeout_ms = parsed;
    } else {
      std::cerr << "unknown option '" << arg << "'\n";
      usage(argv[0]);
      return 2;
    }
  }
  if (options.host.empty() || options.name.empty() || options.name.size() > 16) {
    std::cerr << "--host is required and --name must be 1..16 bytes\n";
    return 2;
  }
  const int actions = static_cast<int>(options.rollback) + static_cast<int>(options.remove) +
                      static_cast<int>(options.clear_cache);
  if (actions > 1) {
    std::cerr << "choose one of --rollback, --remove or --clear-cache\n";
    return 2;
  }
  if ((options.rollback || options.remove) && !options.host_set) {
    std::cerr << "--rollback and --remove need an explicit --host\n";
    return 2;
  }
  if (options.prompt && options.accept) {
    std::cerr << "--prompt and --accept are mutually exclusive\n";
    return 2;
  }
  if (options.prompt && options.json) {
    std::cerr << "--prompt cannot be combined with --json\n";
    return 2;
  }
  if (actions != 0 && (options.accept || options.prompt || !options.launch.empty() ||
                       !options.launch_args.empty())) {
    std::cerr << "profile actions cannot be combined with a join or --launch\n";
    return 2;
  }
  if (!options.launch_args.empty() && options.launch.empty()) {
    std::cerr << "--launch-arg needs --launch\n";
    return 2;
  }
  for (const fs::path& key : options.keys) {
    std::error_code ec;
    if (!fs::is_regular_file(key, ec)) {
      std::cerr << "--key " << key.string() << " is not a file\n";
      return 2;
    }
  }

  std::string error;
  if (options.clear_cache) {
    const int status = clear_cache(options, &error);
    if (status != 0)
      std::cerr << "plusmc-launch: " << error << "\n";
    return status;
  }
  if (options.rollback) {
    const int status = rollback_profile(options, &error);
    if (status != 0)
      std::cerr << "plusmc-launch: " << error << "\n";
    return status;
  }
  if (options.remove) {
    const int status = remove_profile(options, &error);
    if (status != 0)
      std::cerr << "plusmc-launch: " << error << "\n";
    return status;
  }

  ProbeResult probe_result;
  if (!probe(options.host, options.port, options.name, options.accept || options.prompt,
             options.timeout_ms, &probe_result, &error)) {
    if (options.json)
      std::cout << "{\"ok\":false,\"error\":" << json_string(error) << "}\n";
    else
      std::cerr << "plusmc-launch: " << error << "\n";
    return 1;
  }
  if (probe_result.kicked) {
    if (options.json)
      std::cout << "{\"ok\":false,\"disconnected\":true,\"reason\":"
                << json_string(probe_result.reason) << "}\n";
    else
      std::cout << "The server disconnected the probe: " << probe_result.reason << "\n";
    return 1;
  }
  if (!probe_result.offered) {
    if (!options.launch.empty() && (options.accept || options.prompt)) {
      const fs::path profile = profile_path(options.cache, options.host, options.port);
      const fs::path vanilla = vanilla_profile(profile);
      const LaunchOutcome launched = start_client(options, vanilla, "");
      if (!launched.started) {
        error = launched.error;
        if (options.json)
          std::cout << "{\"ok\":false,\"error\":" << json_string(error) << "}\n";
        else
          std::cerr << "plusmc-launch: " << error << "\n";
        return 1;
      }
      report_launch(options, launched, vanilla, std::nullopt,
                    "This server publishes no content pack; the client used the vanilla profile.");
      return launched.exit_code;
    }
    if (options.json)
      std::cout << "{\"ok\":true,\"offered\":false}\n";
    else
      std::cout << "This server publishes no content pack.\n";
    return 0;
  }

  const Manifest& manifest = probe_result.manifest;
  const AdvertisedPack& pack = manifest.packs.front();
  bool install = options.accept;
  if (options.prompt) {
    switch (ask_choice(manifest, pack)) {
    case PromptChoice::Cancel:
      std::cout << "Cancelled; nothing was installed or launched.\n";
      return 0;
    case PromptChoice::Vanilla:
      if (options.launch.empty()) {
        std::cout << "Playing without mods; no --launch client is configured.\n";
        return 0;
      } else {
        const fs::path profile = profile_path(options.cache, options.host, options.port);
        const fs::path vanilla = vanilla_profile(profile);
        const LaunchOutcome launched = start_client(options, vanilla, "");
        if (!launched.started) {
          error = launched.error;
          if (options.json)
            std::cout << "{\"ok\":false,\"error\":" << json_string(error) << "}\n";
          else
            std::cerr << "plusmc-launch: " << error << "\n";
          return 1;
        }
        report_launch(options, launched, vanilla, std::nullopt,
                      "Playing without mods; the client used the vanilla profile.");
        return launched.exit_code;
      }
    case PromptChoice::Install:
      install = true;
      break;
    }
  }
  if (!install) {
    if (options.json) {
      std::cout << "{\"ok\":true,\"offered\":true,\"required\":" << (manifest.required ? "true" : "false")
                << ",\"url\":" << json_string(manifest.url) << ",\"packs\":[";
      for (std::size_t i = 0; i < manifest.packs.size(); ++i) {
        if (i != 0)
          std::cout << ',';
        std::cout << "{\"id\":" << json_string(manifest.packs[i].id) << ",\"version\":"
                  << json_string(manifest.packs[i].version) << ",\"sha256\":"
                  << json_string(manifest.packs[i].sha256) << ",\"size\":"
                  << manifest.packs[i].size << "}";
      }
      std::cout << "]}\n";
    } else {
      std::cout << "This server offers " << manifest.packs.size() << " pack(s)"
                << (manifest.required ? " (required)" : " (optional)") << ":\n";
      for (const auto& advertised : manifest.packs)
        std::cout << "  " << advertised.id << " " << advertised.version << "  "
                  << advertised.size << " bytes  " << advertised.sha256.substr(0, 12) << "…  "
                  << advertised.signature << "\n";
      std::cout << "Download: " << manifest.url << "\n"
                << "Nothing installed. Pass --accept to install.\n";
    }
    return 0;
  }

  InstallResult installed;
  if (!install_pack(manifest, pack, options.cache, options.keys, options.host, options.port,
                    &installed, &error)) {
    if (options.json)
      std::cout << "{\"ok\":false,\"error\":" << json_string(error) << "}\n";
    else
      std::cerr << "plusmc-launch: " << error << "\n";
    return 1;
  }
  const fs::path profile = profile_path(options.cache, options.host, options.port);
  std::optional<std::string> active;
  if (!options.launch.empty()) {
    if (!options.json)
      std::cout << (installed.already ? "Already installed: " : "Installed ")
                << pack.id << " " << pack.version << " for " << options.host << ":"
                << options.port << "\n";
    const LaunchOutcome launched = start_client(options, installed.destination, pack.sha256);
    if (!launched.started) {
      error = launched.error;
      if (options.json)
        std::cout << "{\"ok\":false,\"error\":" << json_string(error) << "}\n";
      else
        std::cerr << "plusmc-launch: " << error << "\n";
      return 1;
    }
    if (launched.exit_code == 0) {
      if (!write_active(profile, pack.sha256, &error)) {
        if (options.json)
          std::cout << "{\"ok\":false,\"error\":" << json_string(error) << "}\n";
        else
          std::cerr << "plusmc-launch: " << error << "\n";
        return 1;
      }
      active = pack.sha256;
      report_launch(options, launched, installed.destination, active, "");
    } else {
      active = read_active(profile);
      std::string note;
      if (installed.already)
        note = "The client failed; the active revision was left unchanged.";
      else if (active)
        note = "The new revision stayed inactive; active remains " + short_hash(*active) + ".";
      else
        note = "The new revision stayed inactive; no pack is active.";
      report_launch(options, launched, installed.destination, active, note);
    }
    return launched.exit_code;
  }
  if (!write_active(profile, pack.sha256, &error)) {
    if (options.json)
      std::cout << "{\"ok\":false,\"error\":" << json_string(error) << "}\n";
    else
      std::cerr << "plusmc-launch: " << error << "\n";
    return 1;
  }
  active = pack.sha256;
  if (options.json) {
    std::cout << "{\"ok\":true,\"offered\":true,\"installed\":true,\"already\":"
              << (installed.already ? "true" : "false") << ",\"id\":" << json_string(pack.id)
              << ",\"version\":" << json_string(pack.version) << ",\"dir\":"
              << json_string(installed.destination.string()) << ",\"active\":"
              << json_string(pack.sha256) << "}\n";
  } else {
    std::cout << (installed.already ? "Already installed: " : "Installed ")
              << pack.id << " " << pack.version << " for " << options.host << ":"
              << options.port << "\n  " << installed.destination.string() << "\n";
    if (options.prompt)
      std::cout << "No --launch client is configured; the pack is ready.\n";
  }
  return 0;
}
