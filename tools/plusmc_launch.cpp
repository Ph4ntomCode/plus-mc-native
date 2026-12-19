// SPDX-License-Identifier: GPL-3.0-or-later
//
// `plusmc-launch`: the 13B launcher core (docs/MOD_DISTRIBUTION.md §5, docs/PHASE13.md).
//
// It joins a server exactly as a client would, answers the login-plugin channel
// `plusmc:mods/v1`, and — with `--accept` — downloads the archive the manifest
// advertises, checks its size and SHA-256, verifies the package signature with
// the client-only verifier, and installs the signed pack atomically into a
// per-`host:port` profile. The server never sends code it expects this program
// to execute: the manifest is a pointer, and every byte is verified against the
// archive digest before it is unpacked.
//
// The desktop uses --inspect to display the offer and --expect-revision to
// bind consent to the exact package set it displayed.

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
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
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "content/hash.h"
#include "json.hpp"
#include "login_stream.h"
#include "modapi/mod_package.h"
#include "modapi/mod_policy.h"
#include "modapi/package_install.h"
#include "net/byte_buffer.h"
#include "net/socket_compat.h"
#include "net/tcp_server.h"
#include "protocol/framing.h"
#include "protocol/packet_ids.h"
#include "server/mods_advert.h"
#include "servers.h"
#include "world/directory_lock.h"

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
constexpr const char* kPolicyFilename = ".plusmc-policy.json";
constexpr const char* kPendingActivationFilename = ".plusmc-activation.pending";
constexpr const char* kPreviousPolicyFilename = ".plusmc-policy.previous";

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

template <typename Body> bool send_packet(Stream& io, int threshold, int id, Body&& body) {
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
    if (::connect(fd, address->ai_addr, static_cast<mc::net::socket_len_t>(address->ai_addrlen)) ==
        0)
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
  if (text.size() > mc::server::mods::kMaxManifestBytes) {
    *error = "the server's manifest exceeds the login size limit";
    return false;
  }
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
  if (version == nullptr || version->type() != pj::J::Type::Number || version->as_number() != 1.0) {
    *error = "the server's manifest is not version 1";
    return false;
  }
  const auto* delivery = member(doc, "delivery");
  if (!delivery || !delivery->is_string() || delivery->as_string() != "client-v1") {
    *error = "server must advertise client-only packs (client-v1)";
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
  const pj::J* channel = member(doc, "channel");
  if (!required || required->type() != pj::J::Type::Bool || !channel ||
      channel->type() != pj::J::Type::String ||
      channel->as_string() != mc::server::mods::kChannel) {
    *error = "the server's manifest has an invalid channel or required flag";
    return false;
  }
  out->required = required->as_bool();
  std::set<std::string> ids, hashes;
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
    if (pack.id.empty() || pack.version.empty() || !ids.insert(pack.id).second ||
        !hashes.insert(pack.sha256).second) {
      *error = "the server's manifest has an empty or duplicate package identity";
      return false;
    }
    if (!mc::content::is_sha256_hex(pack.sha256)) {
      *error = "the server's manifest has a pack without a valid sha256";
      return false;
    }
    const double bytes = size->as_number();
    if (!(bytes > 0.0) || std::floor(bytes) != bytes ||
        bytes > static_cast<double>(kMaxDownloadBytes)) {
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
    out->packs.push_back(std::move(pack));
  }
  std::string url_template = out->url;
  const auto token = url_template.find("{sha256}");
  if (token != std::string::npos)
    url_template.erase(token, 8);
  if ((out->packs.size() > 1 && token == std::string::npos) ||
      url_template.find_first_of("{}") != std::string::npos) {
    *error = "invalid package URL template";
    return false;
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
  mc::account::LoginStream io(*connection);

  if (!send_packet(io, -1, kSbHandshake, [&](Writer& packet) {
        packet.varint(kProtocol);
        packet.string(host);
        packet.u16(port);
        packet.varint(static_cast<uint32_t>(State::Login));
      })) {
    *error = "write failed sending the handshake";
    return false;
  }
  const auto uuid = mc::account::current().uuid();
  if (!send_packet(io, -1, kSbLoginStart, [&](Writer& packet) {
        packet.string(name);
        packet.bytes(uuid.data(), uuid.size());
      })) {
    *error = "write failed sending Login Start";
    return false;
  }

  int threshold = -1;
  for (;;) {
    Packet packet;
    if (!receive_packet(io, threshold, &packet, error))
      return false;
    if (packet.id == mc::protocol::kLoginEncryptionRequestId) {
      if (!io.enable(packet.body, threshold, error))
        return false;
      continue;
    }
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
      continue;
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

    if (channel == mc::server::mods::kChannel) {
      const std::string_view text(reinterpret_cast<const char*>(payload.data()), payload.size());
      std::string parse_error;
      if (!parse_manifest(text, &result->manifest, &parse_error)) {
        *error = parse_error;
        return false;
      }
      result->offered = true;
      // Only a real client can acknowledge an authenticated profile.
      if (accept)
        return true;
    }
    if (!send_packet(io, threshold, kSbLoginPluginResponse, [&](Writer& packet) {
          packet.varint(message_id);
          packet.u8(0);
        })) {
      *error = "write failed answering the mod probe";
      return false;
    }
  }
}

// ---- download -----------------------------------------------------------------

#if defined(HAVE_LIBCURL)
struct DownloadBuffer {
  std::string* body;
  std::uint64_t limit;
};

std::size_t append_bytes(char* data, std::size_t size, std::size_t count, void* user) {
  const auto& target = *static_cast<DownloadBuffer*>(user);
  auto* out = target.body;
  if (size && count > (target.limit - out->size()) / size)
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
  DownloadBuffer target{body, expected_bytes};
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &target);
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

std::string url_for_pack(const std::string& url, const std::string& sha256) {
  constexpr std::string_view token = "{sha256}";
  const std::size_t position = url.find(token);
  if (position == std::string::npos)
    return url;
  std::string resolved = url;
  resolved.replace(position, token.size(), sha256);
  return resolved;
}

// ---- install ------------------------------------------------------------------

struct InstallResult {
  bool already = false;
  fs::path destination;
  std::string sha256;
  std::vector<mc::modapi::VerifyReport> reports;
  mc::modapi::TrustPolicyState next_policy;
};

struct PolicyRequest {
  const mc::modapi::TrustPolicyState* current = nullptr;
  bool approve_identity = false;
  std::string active_revision;
};

struct ScratchDirectory {
  fs::path path;
  ~ScratchDirectory() {
    std::error_code ignored;
    if (!path.empty())
      fs::remove_all(path, ignored);
  }
  bool reserve(const fs::path& destination, std::string* error) {
    std::error_code ec;
    fs::create_directories(destination.parent_path(), ec);
    if (ec) {
      *error = "cannot create profile: " + ec.message();
      return false;
    }
    fs::path reserved;
    if (!mc::modapi::detail::reserve_package_directory(destination, ".partial-", &reserved, error))
      return false;
    path = std::move(reserved);
    return true;
  }
};

fs::path profile_path(const fs::path& cache, const std::string& host, uint16_t port) {
  return cache / mc::launcher::profile_directory_name(host, port);
}

bool installed_marker_matches(const fs::path& package_directory, const std::string& sha256) {
  std::error_code ec;
  if (!fs::is_directory(fs::symlink_status(package_directory, ec)) ||
      !fs::is_regular_file(fs::symlink_status(package_directory / ".plusmc-installed", ec)))
    return false;
  std::ifstream marker(package_directory / ".plusmc-installed", std::ios::binary);
  std::string recorded;
  if (!std::getline(marker, recorded) || recorded != sha256)
    return false;
  char extra = 0;
  return !marker.get(extra);
}

std::optional<std::string> read_active(const fs::path& profile) {
  const auto sha = mc::launcher::active_revision(profile);
  return sha.empty() ? std::nullopt : std::optional<std::string>(sha);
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
  std::string write_error;
  if (!mc::modapi::write_atomic_file(profile / "active", sha256 + "\n", &write_error)) {
    *error = "cannot activate " + sha256 + ": " + write_error;
    return false;
  }
  ec.clear();
  const fs::path marker = profile / (".inactive-" + sha256);
  const fs::file_status marker_status = fs::symlink_status(marker, ec);
  if (ec && ec != std::errc::no_such_file_or_directory)
    *error = "cannot inspect inactive revision marker: " + ec.message();
  else if (!ec && marker_status.type() != fs::file_type::not_found) {
    if (fs::is_symlink(marker_status) ||
        (!fs::is_regular_file(marker_status) && !fs::is_directory(marker_status))) {
      *error = "refusing non-regular inactive revision marker " + marker.string();
    } else if (!fs::remove(marker, ec)) {
      *error = "cannot remove inactive revision marker: " +
               (ec ? ec.message() : std::string("file still exists"));
    } else {
      std::string sync_error;
      if (!mc::modapi::sync_directory(profile, &sync_error))
        *error = "cannot sync profile after clearing inactive marker: " + sync_error;
    }
  }
  if (!error->empty()) {
    ec.clear();
    return false;
  }
  return true;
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
        !installed_marker_matches(entry.path(), name))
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

// A verified download can still fail its first launch. Keep that revision
// available for retries, but never choose it as an automatic fallback.
bool eligible_revision(const fs::path& profile, const std::string& hash) {
  std::error_code ec;
  return fs::symlink_status(profile / (".inactive-" + hash), ec).type() == fs::file_type::not_found;
}

// Record a pending revision before publishing its tree. An interrupted first
// launch must never be selected implicitly by rollback or removal.
bool mark_pending(const fs::path& profile, const std::string& hash, std::string* error) {
  if (read_active(profile) == hash)
    return true;
  const auto pending = profile / (".inactive-" + hash);
  std::error_code ec;
  if (fs::create_directory(pending, ec) || fs::is_directory(fs::symlink_status(pending, ec)))
    return true;
  *error = "cannot record pending revision at " + pending.string();
  return false;
}

std::optional<std::string> previous_revision(const fs::path& profile, const std::string& current) {
  const auto revisions = installed_revisions(profile);
  for (std::size_t index = 0; index < revisions.size(); ++index) {
    if (revisions[index].sha256 != current)
      continue;
    while (index > 0) {
      const auto& candidate = revisions[--index].sha256;
      if (eligible_revision(profile, candidate))
        return candidate;
    }
    break;
  }
  return std::nullopt;
}

std::optional<std::string> fallback_revision(const fs::path& profile, const std::string& removed) {
  const auto revisions = installed_revisions(profile);
  for (auto it = revisions.rbegin(); it != revisions.rend(); ++it)
    if (it->sha256 != removed && eligible_revision(profile, it->sha256))
      return it->sha256;
  return std::nullopt;
}

fs::path vanilla_profile(const fs::path& profile) {
  const fs::path path = profile / "vanilla";
  std::error_code ec;
  if (fs::is_symlink(path, ec))
    return {};
  fs::create_directories(path, ec);
  return ec ? fs::path{} : path;
}

std::string short_hash(const std::string& sha256) {
  return sha256.substr(0, 12);
}

fs::path policy_path(const fs::path& profile) {
  return profile / kPolicyFilename;
}

fs::path cache_lock_directory(const fs::path& resolved_cache);

bool lock_component_is_safe(const fs::path& path, const char* what, std::string* error) {
  std::error_code ec;
  const fs::file_status status = fs::symlink_status(path, ec);
  if (ec == std::errc::no_such_file_or_directory)
    return true;
  if (ec) {
    *error = std::string("cannot inspect ") + what + " path " + path.string() + ": " + ec.message();
    return false;
  }
  if (!fs::is_directory(status) || fs::is_symlink(status)) {
    *error =
        std::string("refusing a redirected or non-directory ") + what + " path " + path.string();
    return false;
  }
  return true;
}

// Resolve the cache path to one physical directory before deriving any lock
// identity. Both processes enter through the same real directory, so relative
// paths, '.', '..', nested symlinks and case-insensitive spellings converge on
// the same inode-backed lock file.
bool resolve_cache_for_lock(const fs::path& cache, fs::path* resolved, std::string* error) {
  if (cache.empty()) {
    *error = "refusing an empty cache path";
    return false;
  }
  std::error_code ec;
  fs::create_directories(cache, ec);
  if (ec && !fs::is_directory(cache, ec)) {
    *error = "cannot create " + cache.string() + ": " + ec.message();
    return false;
  }
  ec.clear();
  fs::path canonical = fs::canonical(cache, ec);
  if (ec) {
    *error = "cannot resolve cache path " + cache.string() + ": " + ec.message();
    return false;
  }
  // The lock anchor lives beside the cache, not inside it. Refuse a redirected
  // or non-directory anchor path so a local symlink cannot split the lock
  // namespace from the cache and profile tree it is meant to protect.
  const fs::path cache_anchor = cache_lock_directory(canonical);
  if (!lock_component_is_safe(cache_anchor.parent_path(), "cache lock", error) ||
      !lock_component_is_safe(cache_anchor, "cache lock", error))
    return false;
  *resolved = std::move(canonical);
  return true;
}

fs::path cache_lock_directory(const fs::path& resolved_cache) {
  const fs::path parent =
      resolved_cache.parent_path().empty() ? fs::path(".") : resolved_cache.parent_path();
  const std::string seed = resolved_cache.string();
  const std::string key = mc::content::sha256_hex(std::vector<uint8_t>(seed.begin(), seed.end()));
  return parent / ".plusmc-locks" / ("cache-" + key);
}

fs::path profile_lock_directory(const fs::path& resolved_cache, const std::string& host,
                                uint16_t port) {
  return cache_lock_directory(resolved_cache) / "profiles" /
         mc::launcher::profile_directory_name(host, port);
}

bool path_missing(const fs::path& path, std::error_code* ec) {
  const fs::file_status status = fs::symlink_status(path, *ec);
  if (*ec == std::errc::no_such_file_or_directory) {
    ec->clear();
    return true;
  }
  return !*ec && status.type() == fs::file_type::not_found;
}

bool remove_regular_file_if_present(const fs::path& path, const char* what, std::string* error) {
  std::error_code ec;
  if (path_missing(path, &ec))
    return true;
  if (ec) {
    *error = std::string("cannot inspect ") + what + " path " + path.string() + ": " + ec.message();
    return false;
  }
  const fs::file_status status = fs::symlink_status(path, ec);
  if (ec) {
    *error = std::string("cannot inspect ") + what + " path " + path.string() + ": " + ec.message();
    return false;
  }
  if (fs::is_symlink(status) || !fs::is_regular_file(status)) {
    *error = std::string("refusing non-regular ") + what + " path " + path.string();
    return false;
  }
  if (!fs::remove(path, ec)) {
    *error = std::string("cannot remove ") + what + " path " + path.string() + ": " +
             (ec ? ec.message() : "file still exists");
    return false;
  }
  std::string sync_error;
  if (!mc::modapi::sync_directory(path.parent_path(), &sync_error)) {
    *error = std::string("cannot sync the directory after removing ") + what + " path " +
             path.string() + ": " + sync_error;
    return false;
  }
  return true;
}

bool cleanup_temp_policy_files(const fs::path& profile, std::string* error) {
  std::error_code ec;
  if (path_missing(profile, &ec))
    return true;
  if (ec) {
    *error = "cannot inspect profile while cleaning temporary files: " + ec.message();
    return false;
  }
  std::vector<fs::path> stale;
  constexpr const char* kTempPrefixes[] = {".plusmc-policy.json.tmp-",
                                           ".plusmc-activation.pending.tmp-",
                                           ".plusmc-policy.previous.tmp-", "active.tmp-"};
  for (const auto& entry : fs::directory_iterator(profile, ec)) {
    if (ec) {
      *error = "cannot list profile while cleaning temporary files: " + ec.message();
      return false;
    }
    const std::string name = entry.path().filename().string();
    bool matches = false;
    for (const char* prefix : kTempPrefixes)
      if (name.rfind(prefix, 0) == 0) {
        matches = true;
        break;
      }
    if (!matches)
      continue;
    std::error_code status_error;
    const fs::file_status status = fs::symlink_status(entry.path(), status_error);
    if (status_error || fs::is_symlink(status) || !fs::is_regular_file(status)) {
      *error = "refusing non-regular temporary policy path " + entry.path().string();
      return false;
    }
    stale.push_back(entry.path());
  }
  if (ec) {
    *error = "cannot finish listing profile while cleaning temporary files: " + ec.message();
    return false;
  }
  for (const fs::path& path : stale) {
    if (!remove_regular_file_if_present(path, "temporary policy file", error))
      return false;
  }
  return true;
}

bool recover_policy_commit(const fs::path& profile, std::string* error) {
  const fs::path journal = profile / kPendingActivationFilename;
  const fs::path backup = profile / kPreviousPolicyFilename;
  const fs::path policy = policy_path(profile);
  std::error_code ec;
  if (path_missing(journal, &ec)) {
    // No activation is pending. A backup may only be removed when the live
    // policy is valid, so an incomplete or corrupt policy never loses its only
    // recoverable copy. Temporary atomic-write debris is never authoritative
    // and can be cleaned once the profile lock is held.
    std::error_code backup_ec;
    if (!path_missing(backup, &backup_ec) && !backup_ec) {
      mc::modapi::TrustPolicyState live;
      bool exists = false;
      std::string read_error;
      if (mc::modapi::read_trust_policy(policy, &live, &exists, &read_error) && exists) {
        if (!remove_regular_file_if_present(backup, "previous policy backup", error))
          return false;
      }
    } else if (backup_ec) {
      *error = "cannot inspect previous policy backup: " + backup_ec.message();
      return false;
    }
    return cleanup_temp_policy_files(profile, error);
  }
  if (ec) {
    *error = "cannot inspect activation journal: " + ec.message();
    return false;
  }
  const fs::file_status status = fs::symlink_status(journal, ec);
  if (ec) {
    *error = "cannot inspect activation journal: " + ec.message();
    return false;
  }
  if (fs::is_symlink(status) || !fs::is_regular_file(status)) {
    *error = "refusing non-regular activation journal path " + journal.string();
    return false;
  }
  if (fs::file_size(journal, ec) > 4096 || ec) {
    *error = "activation journal is too large or unreadable";
    return false;
  }
  std::string bytes;
  {
    std::ifstream in(journal, std::ios::binary);
    in.seekg(0, std::ios::end);
    const auto size = in.tellg();
    if (!in || size < 0 || size > 4096) {
      *error = "cannot read activation journal";
      return false;
    }
    in.seekg(0, std::ios::beg);
    bytes.resize(static_cast<std::size_t>(size));
    in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!in) {
      *error = "cannot finish reading activation journal";
      return false;
    }
  }
  std::string new_active;
  bool had_previous = false;
  try {
    const pj::J doc = pj::J::parse(bytes);
    const pj::J* schema = member(doc, "schema");
    const pj::J* active = member(doc, "new_active");
    const pj::J* previous = member(doc, "had_previous");
    if (!doc.is_object() || doc.object_items().size() != 3 || schema == nullptr ||
        schema->type() != pj::J::Type::Number || schema->as_number() != 1.0 || active == nullptr ||
        active->type() != pj::J::Type::String || !mc::content::is_sha256_hex(active->as_string()) ||
        previous == nullptr || previous->type() != pj::J::Type::Bool) {
      *error = "corrupt activation journal";
      return false;
    }
    new_active = active->as_string();
    had_previous = previous->as_bool();
  } catch (const std::exception&) {
    *error = "corrupt activation journal";
    return false;
  }
  const auto active_now = read_active(profile);
  if (active_now && *active_now == new_active) {
    mc::modapi::TrustPolicyState committed;
    bool exists = false;
    std::string policy_error;
    if (!mc::modapi::read_trust_policy(policy, &committed, &exists, &policy_error) || !exists) {
      *error = "activation journal is incomplete: " +
               (policy_error.empty() ? "trust policy is missing" : policy_error);
      return false;
    }
    if (!remove_regular_file_if_present(journal, "activation journal", error))
      return false;
    if (!remove_regular_file_if_present(backup, "previous policy backup", error))
      return false;
    return cleanup_temp_policy_files(profile, error);
  }
  if (had_previous) {
    mc::modapi::TrustPolicyState previous;
    bool exists = false;
    std::string read_error;
    if (!mc::modapi::read_trust_policy(backup, &previous, &exists, &read_error) || !exists) {
      *error = "cannot recover previous trust policy: " +
               (read_error.empty() ? std::string("backup is missing") : read_error);
      return false;
    }
    if (!mc::modapi::write_trust_policy(policy, previous, error))
      return false;
  } else if (!remove_regular_file_if_present(policy, "trust policy", error)) {
    return false;
  }
  if (!remove_regular_file_if_present(journal, "activation journal", error))
    return false;
  if (!remove_regular_file_if_present(backup, "previous policy backup", error))
    return false;
  return cleanup_temp_policy_files(profile, error);
}

bool apply_policy(const PolicyRequest* request,
                  const std::vector<mc::modapi::VerifyReport>& reports,
                  const std::string& offered_revision, InstallResult* result, std::string* error,
                  std::string* error_code) {
  result->reports = reports;
  if (request == nullptr) {
    result->next_policy = mc::modapi::policy_state_from_reports(reports);
    return true;
  }
  const mc::modapi::TrustPolicyState empty;
  const mc::modapi::TrustPolicyState& current =
      request->current != nullptr ? *request->current : empty;
  const mc::modapi::PolicyTransition transition = mc::modapi::evaluate_policy_transition(
      current, reports, request->approve_identity, offered_revision, request->active_revision);
  if (!transition.allowed) {
    *error = transition.reason;
    if (error_code != nullptr)
      *error_code = transition.code;
    return false;
  }
  result->next_policy = transition.next;
  return true;
}

bool load_effective_policy(const fs::path& profile, const mc::modapi::VerifyOptions& verify,
                           mc::modapi::TrustPolicyState* state, std::string* active_revision,
                           std::string* error) {
  if (!recover_policy_commit(profile, error))
    return false;
  active_revision->clear();
  if (const auto active = read_active(profile))
    *active_revision = *active;
  bool exists = false;
  if (!mc::modapi::read_trust_policy(policy_path(profile), state, &exists, error))
    return false;
  if (exists)
    return true;
  *state = mc::modapi::TrustPolicyState{};
  if (active_revision->empty())
    return true;
  std::vector<mc::modapi::VerifyReport> baseline;
  if (!mc::modapi::verify_profile(profile / *active_revision, *active_revision, verify, &baseline,
                                  error))
    return false;
  *state = mc::modapi::policy_state_from_reports(baseline);
  return true;
}

bool commit_activation(const fs::path& profile, const std::string& sha256,
                       const mc::modapi::TrustPolicyState& next_policy, std::string* error) {
  if (!mc::content::is_sha256_hex(sha256)) {
    *error = "refusing to activate an invalid pack hash";
    return false;
  }
  if (!recover_policy_commit(profile, error))
    return false;
  const fs::path path = policy_path(profile);
  const fs::path backup = profile / kPreviousPolicyFilename;
  const fs::path journal = profile / kPendingActivationFilename;
  mc::modapi::TrustPolicyState previous_policy;
  bool had_previous = false;
  std::string previous_error;
  if (!mc::modapi::read_trust_policy(path, &previous_policy, &had_previous, &previous_error)) {
    *error = "cannot read existing trust policy: " + previous_error;
    return false;
  }
  std::error_code ec;
  fs::create_directories(profile, ec);
  if (ec) {
    *error = "cannot create " + profile.string() + ": " + ec.message();
    return false;
  }
  if (had_previous) {
    if (!mc::modapi::write_trust_policy(backup, previous_policy, error)) {
      *error = "cannot prepare policy rollback backup: " + *error;
      return false;
    }
  } else if (!remove_regular_file_if_present(backup, "previous policy backup", error)) {
    return false;
  }
  const std::string journal_text = "{\"schema\":1,\"new_active\":\"" + sha256 +
                                   "\",\"had_previous\":" + (had_previous ? "true" : "false") +
                                   "}\n";
  if (!mc::modapi::write_atomic_file(journal, journal_text, error)) {
    *error = "cannot write activation journal: " + *error;
    return false;
  }
  const auto restore = [&](const std::string& original) {
    std::string recovery_error;
    if (!recover_policy_commit(profile, &recovery_error))
      *error = original + ". Could not restore the previous trust policy: " + recovery_error;
    else
      *error = original;
    return false;
  };
  if (!mc::modapi::write_trust_policy(path, next_policy, error))
    return restore(*error);
  if (!write_active(profile, sha256, error))
    return restore(*error);
  // Both files are durable. Cleanup is idempotent: if a crash or an unlink
  // error leaves the journal or backup behind, the next recovery sees
  // active == new_active and a valid committed policy, then removes them.
  // Surface cleanup durability errors instead of hiding them.
  if (!remove_regular_file_if_present(journal, "activation journal", error))
    return false;
  if (!remove_regular_file_if_present(backup, "previous policy backup", error))
    return false;
  if (!cleanup_temp_policy_files(profile, error))
    return false;
  return true;
}

bool install_pack(const Manifest& manifest, const AdvertisedPack& pack, const fs::path& profile,
                  const mc::modapi::VerifyOptions& options, const PolicyRequest* policy,
                  InstallResult* result, std::string* error, std::string* error_code) {
  const fs::path destination = profile / pack.sha256;
  std::error_code ec;
  result->sha256 = pack.sha256;
  std::string cache_error;
  std::vector<mc::modapi::VerifyReport> checked;
  if (mc::modapi::verify_profile(destination, pack.sha256, options, &checked, &cache_error) &&
      checked.size() == 1 && checked[0].id == pack.id && checked[0].version == pack.version &&
      checked[0].archive_size == pack.size) {
    if (!apply_policy(policy, checked, pack.sha256, result, error, error_code))
      return false;
    result->already = true;
    result->destination = destination;
    return true;
  }

  std::string body;
  if (!download(url_for_pack(manifest.url, pack.sha256), pack.size, &body, error))
    return false;
  if (body.size() != pack.size) {
    *error = "the download is " + std::to_string(body.size()) + " bytes, the manifest says " +
             std::to_string(pack.size);
    return false;
  }
  const std::string digest =
      mc::content::sha256_hex(std::vector<uint8_t>(body.begin(), body.end()));
  if (digest != pack.sha256) {
    *error = "the download does not match the manifest's sha256 (got " + digest + ")";
    return false;
  }

  ScratchDirectory scratch;
  if (!scratch.reserve(destination, error))
    return false;
  const fs::path archive = scratch.path / "package.pmcpack";
  {
    std::ofstream out(archive, std::ios::binary | std::ios::trunc);
    out.write(body.data(), static_cast<std::streamsize>(body.size()));
    out.close();
    if (!out) {
      *error = "cannot write " + archive.string();
      return false;
    }
  }

  const mc::modapi::VerifyReport report = mc::modapi::verify_package(archive, options);
  if (!report.ready) {
    *error = "the package was refused: " + report.reason;
    return false;
  }
  if (report.id != pack.id || report.version != pack.version) {
    *error = "the package is " + report.id + " " + report.version + ", the manifest advertises " +
             pack.id + " " + pack.version;
    return false;
  }
  if (!apply_policy(policy, {report}, pack.sha256, result, error, error_code))
    return false;

  const fs::path staging = scratch.path / "extracted";
  mc::modapi::ExtractOptions extract_options;
  extract_options.verify = options;
  const mc::modapi::ExtractReport extracted =
      mc::modapi::extract_package(archive, staging, extract_options);
  if (!extracted.extracted) {
    *error = "cannot extract the package: " + extracted.error;
    return false;
  }
  if (extracted.verification.archive_sha256 != pack.sha256) {
    *error = "archive changed during installation";
    return false;
  }
  fs::rename(archive, staging / ".plusmc-archive", ec);
  if (ec) {
    *error = "cannot retain signed package: " + ec.message();
    return false;
  }
  std::ofstream marker(staging / ".plusmc-installed", std::ios::binary | std::ios::trunc);
  marker << pack.sha256 << "\n";
  marker.close();
  if (!marker) {
    *error = "cannot finish writing the installed-package marker";
    return false;
  }
  if ((manifest.packs.size() == 1 && !mark_pending(profile, pack.sha256, error)) ||
      !mc::modapi::detail::install_package_path(staging, destination, true, error))
    return false;
  result->destination = destination;
  return true;
}

std::string revision_hash(const Manifest& manifest) {
  if (manifest.packs.size() == 1)
    return manifest.packs.front().sha256;
  std::vector<uint8_t> set_seed;
  for (const AdvertisedPack& pack : manifest.packs) {
    set_seed.insert(set_seed.end(), pack.sha256.begin(), pack.sha256.end());
    set_seed.push_back('\n');
  }
  return mc::content::sha256_hex(set_seed);
}

// Assemble the full set in a private directory before publishing any member.
bool install_pack_set(const Manifest& manifest, const fs::path& profile,
                      const mc::modapi::VerifyOptions& options, const PolicyRequest& policy,
                      InstallResult* result, std::string* error, std::string* error_code) {
  result->sha256 = revision_hash(manifest);
  result->destination = profile / result->sha256;
  std::vector<mc::modapi::VerifyReport> checked;
  if (installed_marker_matches(result->destination, result->sha256) &&
      mc::modapi::verify_profile(result->destination, result->sha256, options, &checked, error)) {
    if (!apply_policy(&policy, checked, result->sha256, result, error, error_code))
      return false;
    result->already = true;
    return true;
  }
  ScratchDirectory scratch;
  if (!scratch.reserve(result->destination, error))
    return false;
  const fs::path set_staging = scratch.path;
  for (const auto& pack : manifest.packs) {
    InstallResult member;
    if (!install_pack(manifest, pack, set_staging / "packages", options, nullptr, &member, error,
                      error_code))
      return false;
  }
  std::ofstream manifest_file(set_staging / "manifest.json", std::ios::binary | std::ios::trunc);
  if (!manifest_file) {
    *error = "cannot write the package-set manifest";
    return false;
  }
  manifest_file << "{\"sha256\":\"" << result->sha256 << "\",\"packs\":[";
  for (std::size_t i = 0; i < manifest.packs.size(); ++i) {
    if (i != 0)
      manifest_file << ',';
    manifest_file << "\"" << manifest.packs[i].sha256 << "\"";
  }
  manifest_file << "]}\n";
  manifest_file.close();
  if (!manifest_file) {
    *error = "cannot finish writing the package-set manifest";
    return false;
  }
  std::ofstream marker(set_staging / ".plusmc-installed", std::ios::binary | std::ios::trunc);
  marker << result->sha256 << "\n";
  if (!marker) {
    *error = "cannot write the package-set marker";
    return false;
  }
  marker.close();
  if (!marker) {
    *error = "cannot finish writing the package-set marker";
    return false;
  }
  if (!mc::modapi::verify_profile(set_staging, result->sha256, options, &checked, error) ||
      !apply_policy(&policy, checked, result->sha256, result, error, error_code) ||
      !mark_pending(profile, result->sha256, error) ||
      !mc::modapi::detail::install_package_path(set_staging, result->destination, true, error)) {
    return false;
  }
  scratch.path.clear();
  return true;
}

// ---- CLI ----------------------------------------------------------------------

void usage(const char* program) {
  std::cout
      << "Usage: " << program << " --host <host> [options]\n"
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
      << "  --catalog FILE --catalog-key ROOT.pem   Enforce signed package policy\n"
      << "  --key <pem>           Trusted author key for the package (repeatable)\n"
      << "  --accept              Install without a prompt (for scripts)\n"
      << "  --approve-trust-change  Approve a changed package id, signer or same-version content\n"
      << "  --inspect             Show even required offers without accepting or downloading\n"
      << "  --expect-revision SHA Install only the reviewed revision with --accept\n"
      << "  --vanilla             Launch without optional packs or downloads\n"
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
  mc::modapi::VerifyOptions verify;
  std::vector<std::string> launch_args;
  std::string launch;
  bool inspect = false;
  bool vanilla = false;
  std::string expected_revision;
  bool accept = false;
  bool prompt = false;
  bool rollback = false;
  bool remove = false;
  bool clear_cache = false;
  bool approve_trust_change = false;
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
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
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

std::string signer_json_suffix(const std::vector<mc::modapi::VerifyReport>& reports) {
  if (reports.empty())
    return {};
  std::string out = ",\"signer\":" + json_string(reports.front().signer_sha256) + ",\"signers\":[";
  for (std::size_t i = 0; i < reports.size(); ++i) {
    if (i != 0)
      out += ',';
    const auto& report = reports[i];
    out += "{\"id\":" + json_string(report.id) + ",\"version\":" + json_string(report.version) +
           ",\"sha256\":" + json_string(report.archive_sha256) +
           ",\"signer\":" + json_string(report.signer_sha256) + "}";
  }
  out += "]";
  return out;
}

void print_verified_signer(const std::vector<mc::modapi::VerifyReport>& reports) {
  std::vector<std::string> seen;
  for (const auto& report : reports) {
    if (report.signer_sha256.empty() ||
        std::find(seen.begin(), seen.end(), report.signer_sha256) != seen.end())
      continue;
    seen.push_back(report.signer_sha256);
    if (reports.size() == 1) {
      std::cout << "  Verified signer: " << report.signer_sha256 << "\n";
    } else {
      std::cout << "  Verified signer: " << report.signer_sha256 << " (" << report.id << " "
                << report.version << ")\n";
    }
  }
}

void print_failure(const Options& options, const std::string& error, const std::string& code,
                   const std::vector<mc::modapi::VerifyReport>* reports = nullptr) {
  const bool show_reports =
      code == "identity_change_required" && reports != nullptr && !reports->empty();
  if (options.json) {
    std::cout << "{\"ok\":false,\"error\":" << json_string(error);
    if (!code.empty())
      std::cout << ",\"error_code\":" << json_string(code) << ",\"identity_change_required\":"
                << (code == "identity_change_required" ? "true" : "false");
    if (show_reports)
      std::cout << signer_json_suffix(*reports);
    std::cout << "}\n";
  } else {
    std::cerr << "plusmc-launch: " << error << "\n";
    if (show_reports) {
      std::vector<std::string> seen;
      for (const auto& report : *reports) {
        if (report.signer_sha256.empty() ||
            std::find(seen.begin(), seen.end(), report.signer_sha256) != seen.end())
          continue;
        seen.push_back(report.signer_sha256);
        std::cerr << "  Package signer: " << report.signer_sha256 << " (";
        bool first = true;
        for (const auto& package : *reports) {
          if (package.signer_sha256 != report.signer_sha256)
            continue;
          if (!first)
            std::cerr << ", ";
          std::cerr << package.id << " " << package.version;
          first = false;
        }
        std::cerr << ")\n";
      }
    }
  }
}

void print_offer(const Manifest& manifest) {
  std::cout << "This server offers " << manifest.packs.size() << " pack(s)"
            << (manifest.required ? " (required)" : " (optional)") << ":\n";
  for (const AdvertisedPack& pack : manifest.packs)
    std::cout << "  " << pack.id << " " << pack.version << ": " << pack.size << " bytes, sha256 "
              << pack.sha256 << ", host " << (pack.host.empty() ? "(unspecified)" : pack.host)
              << ", engine " << (pack.engine.empty() ? "(unspecified)" : pack.engine) << "\n";
  std::cout << "  Package signers are verified only when the package is installed.\n";
  std::cout << "  download: " << manifest.url << "\n";
}

enum class PromptChoice { Install, Vanilla, Cancel };

PromptChoice ask_choice(const Manifest& manifest) {
  print_offer(manifest);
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
    if (!manifest.required && (line == "p" || line == "play" || line == "play without mods" ||
                               line == "n" || line == "no"))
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
  if (profile.empty()) {
    outcome.error = "cannot create a local client profile";
    return outcome;
  }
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
  std::string trust = "{\"keys\":[";
  for (const auto& key : options.verify.trusted_keys) {
    if (trust.back() != '[')
      trust += ',';
    trust += json_string(key.string());
  }
  trust += "],\"catalog\":" + json_string(options.verify.catalog.string()) +
           ",\"root\":" + json_string(options.verify.catalog_key.string()) + "}";
#if defined(_WIN32)
  _putenv_s("PLUSMC_TRUST", trust.c_str());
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
    ::setenv("PLUSMC_TRUST", trust.c_str(), 1);
    ::setenv("PLUSMC_PROFILE", profile_text.c_str(), 1);
    ::setenv("PLUSMC_SERVER", server.c_str(), 1);
    if (pack_sha256.empty())
      ::unsetenv("PLUSMC_PACK_SHA256");
    else
      ::setenv("PLUSMC_PACK_SHA256", pack_sha256.c_str(), 1);
    ::execvp(argv[0], argv.data());
    std::fprintf(stderr, "plusmc-launch: cannot execute %s: %s\n", argv[0], std::strerror(errno));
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
  if (!recover_policy_commit(profile, error))
    return 1;
  const auto current = read_active(profile);
  if (!current) {
    *error =
        "no verified pack is installed for " + options.host + ":" + std::to_string(options.port);
    return 1;
  }
  const auto previous = previous_revision(profile, *current);
  if (!previous) {
    *error = "there is no previous verified revision to roll back to";
    return 1;
  }
  std::vector<mc::modapi::VerifyReport> checked;
  if (!mc::modapi::verify_profile(profile / *previous, *previous, options.verify, &checked,
                                  error) ||
      !write_active(profile, *previous, error))
    return 1;
  if (options.json) {
    std::cout << "{\"ok\":true,\"action\":\"rollback\",\"from\":" << json_string(*current)
              << ",\"to\":" << json_string(*previous) << signer_json_suffix(checked) << "}\n";
  } else {
    std::cout << "Rolled back " << options.host << ":" << options.port << " from "
              << short_hash(*current) << " to " << short_hash(*previous) << "\n";
    print_verified_signer(checked);
  }
  return 0;
}

int remove_profile(const Options& options, std::string* error) {
  const fs::path profile = profile_path(options.cache, options.host, options.port);
  if (!recover_policy_commit(profile, error))
    return 1;
  auto current = read_active(profile);
  const bool was_active = current.has_value();
  if (!current) {
    const auto revisions = installed_revisions(profile);
    if (!revisions.empty())
      current = revisions.back().sha256;
  }
  if (!current) {
    if (options.json)
      std::cout << "{\"ok\":true,\"action\":\"remove\",\"removed\":false}\n";
    else
      std::cout << "No pack is installed for " << options.host << ":" << options.port << ".\n";
    return 0;
  }
  auto previous = was_active ? fallback_revision(profile, *current) : std::nullopt;
  std::vector<mc::modapi::VerifyReport> checked;
  if (previous &&
      !mc::modapi::verify_profile(profile / *previous, *previous, options.verify, &checked, error))
    previous.reset();
  std::error_code ec;
  const auto source = profile / *current;
  ScratchDirectory scratch;
  if (!scratch.reserve(source, error))
    return 1;
  const auto staged = scratch.path / "removed";
  fs::rename(source, staged, ec);
  if (ec) {
    *error = "cannot stage revision for removal: " + ec.message();
    return 1;
  }
  if (was_active && !previous)
    fs::remove(profile / "active", ec);
  if (ec || (previous && !write_active(profile, *previous, error))) {
    if (ec)
      *error = "cannot clear active revision: " + ec.message();
    fs::rename(staged, source, ec);
    if (ec) {
      *error += ". Recover the previous revision at " + staged.string();
      scratch.path.clear();
    }
    return 1;
  }
  fs::remove(profile / (".inactive-" + *current), ec);
  fs::remove_all(scratch.path, ec);
  if (ec) {
    *error = "revision deselected but cleanup failed: " + ec.message();
    return 1;
  }
  scratch.path.clear();
  if (installed_revisions(profile).empty()) {
    // Keep a vanilla-only profile if the user explicitly launched one; remove
    // the directory only when nothing else lives there.
    ec.clear();
    if (fs::is_empty(profile, ec))
      fs::remove(profile, ec);
  }
  if (options.json) {
    std::cout << "{\"ok\":true,\"action\":\"remove\",\"removed\":true,\"sha256\":"
              << json_string(*current)
              << ",\"active\":" << (previous ? json_string(*previous) : std::string("null"))
              << (previous ? signer_json_suffix(checked) : std::string()) << "}\n";
  } else {
    std::cout << "Removed " << short_hash(*current) << " for " << options.host << ":"
              << options.port;
    if (previous)
      std::cout << "; active is now " << short_hash(*previous);
    else
      std::cout << "; no pack is active";
    std::cout << "\n";
    if (previous)
      print_verified_signer(checked);
  }
  return 0;
}

int clear_cache(const Options& options, std::string* error) {
  // clear_cache removes every profile under the cache. It takes the cache-wide
  // exclusive lock that normal profile operations hold in shared mode, so a
  // launcher cannot delete a profile while another launcher or a running client
  // session is using it under an alias path.
  if (options.cache.empty()) {
    *error = "refusing to clear an empty or root cache path";
    return 1;
  }

  // `remove_all` follows `..` while descending a directory path. A lexical
  // check against `/` alone therefore accepts values such as
  // `cache/child/..`, which can erase the cache's parent. Refuse parent
  // components before normalization, then resolve aliases and check the
  // effective path as well. A final symlink is not a cache directory: never
  // remove it or allow a selected path to name its target implicitly.
  for (const fs::path& component : options.cache) {
    if (component == "..") {
      *error = "refusing to clear a cache path containing '..'";
      return 1;
    }
  }

  std::error_code ec;
  const fs::path absolute = fs::absolute(options.cache, ec).lexically_normal();
  if (ec) {
    *error = "cannot resolve cache path " + options.cache.string() + ": " + ec.message();
    return 1;
  }
  if (absolute == absolute.root_path()) {
    *error = "refusing to clear an empty or root cache path";
    return 1;
  }
  const fs::file_status selected = fs::symlink_status(absolute, ec);
  if (ec && ec != std::errc::no_such_file_or_directory) {
    *error = "cannot inspect cache path " + absolute.string() + ": " + ec.message();
    return 1;
  }
  if (!ec && fs::is_symlink(selected)) {
    *error = "refusing to clear a cache path that is a symbolic link";
    return 1;
  }
  ec.clear();
  const fs::path resolved = fs::weakly_canonical(absolute, ec);
  if (ec) {
    *error = "cannot resolve cache path " + absolute.string() + ": " + ec.message();
    return 1;
  }
  if (resolved == resolved.root_path()) {
    *error = "refusing to clear an empty or root cache path";
    return 1;
  }
  // Take the cache-wide exclusive lock before inspecting or deleting cache
  // entries, including when the cache does not exist yet: a concurrent
  // profile operation could create it between the existence check and
  // remove_all. The anchor lives beside the cache so it survives deletion.
  fs::path lock_seed = resolved;
  if (fs::exists(resolved, ec)) {
    ec.clear();
    lock_seed = fs::canonical(resolved, ec);
    if (ec) {
      *error = "cannot resolve cache path " + absolute.string() + ": " + ec.message();
      return 1;
    }
  }
  ec.clear();
  const fs::path cache_lock_dir = cache_lock_directory(lock_seed);
  if (!lock_component_is_safe(cache_lock_dir.parent_path(), "cache lock", error) ||
      !lock_component_is_safe(cache_lock_dir, "cache lock", error))
    return 1;
  std::string why;
  auto acquired = mc::world::DirectoryLock::acquire(cache_lock_dir, &why,
                                                    mc::world::DirectoryLock::Mode::Exclusive);
  if (!acquired) {
    *error = "another launcher operation is using this cache" +
             (why.empty() ? std::string() : " (" + why + ")");
    return 1;
  }
  std::optional<mc::world::DirectoryLock> cache_lock = std::move(*acquired);
  ec.clear();
  const std::uintmax_t removed = fs::remove_all(resolved, ec);
  if (ec) {
    *error = "cannot clear " + options.cache.string() + ": " + ec.message();
    return 1;
  }
  if (options.json)
    std::cout << "{\"ok\":true,\"action\":\"clear-cache\",\"removed\":" << removed << "}\n";
  else
    std::cout << "Cleared " << removed << " cache item(s) under " << options.cache.string()
              << ".\n";
  return 0;
}

void report_launch(const Options& options, const LaunchOutcome& launched, const fs::path& profile,
                   const std::optional<std::string>& active,
                   const std::vector<mc::modapi::VerifyReport>& reports, const std::string& note) {
  if (options.json) {
    std::cout << "{\"ok\":" << (launched.exit_code == 0 ? "true" : "false")
              << ",\"launched\":true,\"exit_code\":" << launched.exit_code
              << ",\"profile\":" << json_string(profile.string())
              << ",\"active\":" << (active ? json_string(*active) : std::string("null"))
              << signer_json_suffix(reports);
    if (!note.empty())
      std::cout << ",\"note\":" << json_string(note);
    std::cout << "}\n";
    return;
  }
  if (launched.exit_code == 0)
    std::cout << "Launched the client with profile " << profile.string() << "\n";
  else
    std::cout << "The client exited " << launched.exit_code << " with profile " << profile.string()
              << "\n";
  print_verified_signer(reports);
  if (!note.empty())
    std::cout << note << "\n";
}

} // namespace

int main(int argc, char** argv) {
  Options options;
  bool online = false;
  options.verify.client_only = true;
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
    } else if (arg == "--catalog") {
      options.verify.catalog = next("--catalog");
    } else if (arg == "--catalog-key") {
      options.verify.catalog_key = next("--catalog-key");
    } else if (arg == "--key") {
      options.verify.trusted_keys.emplace_back(next("--key"));
    } else if (arg == "--online-stdin") {
      online = true;
    } else if (arg == "--inspect") {
      options.inspect = true;
    } else if (arg == "--vanilla") {
      options.vanilla = true;
    } else if (arg == "--expect-revision") {
      options.expected_revision = next("--expect-revision");
      if (!mc::content::is_sha256_hex(options.expected_revision)) {
        std::cerr << "--expect-revision needs a SHA-256 digest\n";
        return 2;
      }
    } else if (arg == "--accept") {
      options.accept = true;
    } else if (arg == "--approve-trust-change") {
      options.approve_trust_change = true;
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
  if ((options.inspect && (options.vanilla || options.accept || options.prompt || actions ||
                           !options.launch.empty())) ||
      (options.vanilla && (options.accept || options.prompt || options.launch.empty())) ||
      (!options.expected_revision.empty() && !options.accept)) {
    std::cerr << "invalid inspection, vanilla launch or revision selection options\n";
    return 2;
  }
  if (options.prompt && options.accept) {
    std::cerr << "--prompt and --accept are mutually exclusive\n";
    return 2;
  }
  if (options.approve_trust_change &&
      (!(options.accept || options.prompt) || options.inspect || actions != 0)) {
    std::cerr << "--approve-trust-change needs --accept or --prompt on an install/play operation\n";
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
  for (const fs::path& key : options.verify.trusted_keys) {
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
  if (const std::string catalog_error = mc::modapi::check_catalog_configuration(options.verify);
      !catalog_error.empty()) {
    print_failure(options, catalog_error, "catalog_invalid");
    return 1;
  }
  const auto selected_profile = profile_path(options.cache, options.host, options.port);
  std::error_code profile_error;
  if (fs::is_symlink(selected_profile, profile_error) ||
      (profile_error && profile_error != std::errc::no_such_file_or_directory)) {
    std::cerr << "refusing a redirected or inaccessible server profile\n";
    return 1;
  }
  std::optional<mc::world::DirectoryLock> cache_lock;
  std::optional<mc::world::DirectoryLock> profile_lock;
  const auto lock_profile = [&]() -> bool {
    if (profile_lock)
      return true;
    fs::path resolved_cache;
    if (!resolve_cache_for_lock(options.cache, &resolved_cache, &error))
      return false;
    std::string why;
    const fs::path cache_lock_dir = cache_lock_directory(resolved_cache);
    if (!lock_component_is_safe(cache_lock_dir.parent_path(), "cache lock", &error) ||
        !lock_component_is_safe(cache_lock_dir, "cache lock", &error))
      return false;
    auto shared = mc::world::DirectoryLock::acquire(cache_lock_dir, &why,
                                                    mc::world::DirectoryLock::Mode::Shared);
    if (!shared) {
      error = "another launcher operation is using this cache";
      if (!why.empty())
        error += " (" + why + ")";
      return false;
    }
    cache_lock = std::move(*shared);
    const fs::path profile_dir = profile_lock_directory(resolved_cache, options.host, options.port);
    if (!lock_component_is_safe(profile_dir.parent_path(), "profile lock", &error) ||
        !lock_component_is_safe(profile_dir, "profile lock", &error))
      return false;
    auto acquired = mc::world::DirectoryLock::acquire(profile_dir, &why);
    if (!acquired) {
      error = "another launcher operation is using this profile";
      if (!why.empty())
        error += " (" + why + ")";
      return false;
    }
    profile_lock = std::move(*acquired);
    return true;
  };
  if (options.rollback) {
    if (!lock_profile()) {
      print_failure(options, error, "profile_busy");
      return 1;
    }
    const int status = rollback_profile(options, &error);
    if (status != 0)
      std::cerr << "plusmc-launch: " << error << "\n";
    return status;
  }
  if (options.remove) {
    if (!lock_profile()) {
      print_failure(options, error, "profile_busy");
      return 1;
    }
    const int status = remove_profile(options, &error);
    if (status != 0)
      std::cerr << "plusmc-launch: " << error << "\n";
    return status;
  }

  if (online && !mc::account::read_profile(options.name)) {
    std::cerr << "Online profile expired or invalid. Sign in again.\n";
    return 1;
  }
  if (online && !options.launch.empty())
    options.launch_args.push_back("--online-stdin");
  ProbeResult probe_result;
  if (!probe(options.host, options.port, options.name,
             options.accept || options.prompt || options.inspect || options.vanilla,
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
  if (!options.expected_revision.empty() &&
      (!probe_result.offered ||
       revision_hash(probe_result.manifest) != options.expected_revision)) {
    error = "The server offer changed. Check the content again before installing.";
    if (options.json)
      std::cout << "{\"ok\":false,\"error\":" << json_string(error) << "}\n";
    else
      std::cerr << error << "\n";
    return 1;
  }
  if (options.vanilla && probe_result.offered && probe_result.manifest.required) {
    error = "This server requires its content pack. Check content before playing.";
    if (options.json)
      std::cout << "{\"ok\":false,\"error\":" << json_string(error) << "}\n";
    else
      std::cerr << error << "\n";
    return 1;
  }
  if (!probe_result.offered || options.vanilla) {
    if (!options.launch.empty() && (options.accept || options.prompt || options.vanilla)) {
      if (!lock_profile()) {
        print_failure(options, error, "profile_busy");
        return 1;
      }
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
      report_launch(
          options, launched, vanilla, std::nullopt, {},
          probe_result.offered
              ? "The client used the vanilla profile."
              : "This server publishes no content pack. The client used the vanilla profile.");
      return launched.exit_code;
    }
    if (options.json)
      std::cout << "{\"ok\":true,\"offered\":false}\n";
    else
      std::cout << "This server publishes no content pack.\n";
    return 0;
  }

  const Manifest& manifest = probe_result.manifest;
  std::vector<mc::modapi::CatalogOffer> catalog_offers;
  for (const AdvertisedPack& offered : manifest.packs)
    catalog_offers.push_back({offered.id, offered.version, offered.sha256});
  if (const std::string offer_refusal =
          mc::modapi::catalog_offer_refusal(options.verify, catalog_offers);
      !offer_refusal.empty()) {
    print_failure(options, offer_refusal, "catalog_refused");
    return 1;
  }
  const bool multi_pack = manifest.packs.size() > 1;
  const AdvertisedPack& pack = manifest.packs.front();
  bool install = options.accept;
  if (options.prompt) {
    switch (ask_choice(manifest)) {
    case PromptChoice::Cancel:
      std::cout << "Cancelled; nothing was installed or launched.\n";
      return 0;
    case PromptChoice::Vanilla:
      if (options.launch.empty()) {
        std::cout << "Playing without mods; no --launch client is configured.\n";
        return 0;
      } else {
        if (!lock_profile()) {
          std::cerr << "plusmc-launch: " << error << "\n";
          return 1;
        }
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
        report_launch(options, launched, vanilla, std::nullopt, {},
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
      std::cout << "{\"ok\":true,\"offered\":true,\"required\":"
                << (manifest.required ? "true" : "false")
                << ",\"revision\":" << json_string(revision_hash(manifest))
                << ",\"url\":" << json_string(manifest.url) << ",\"packs\":[";
      for (std::size_t i = 0; i < manifest.packs.size(); ++i) {
        if (i != 0)
          std::cout << ',';
        std::cout << "{\"id\":" << json_string(manifest.packs[i].id)
                  << ",\"version\":" << json_string(manifest.packs[i].version)
                  << ",\"sha256\":" << json_string(manifest.packs[i].sha256)
                  << ",\"size\":" << manifest.packs[i].size << "}";
      }
      std::cout << "]}\n";
    } else {
      std::cout << "This server offers " << manifest.packs.size() << " pack(s)"
                << (manifest.required ? " (required)" : " (optional)") << ":\n";
      for (const auto& advertised : manifest.packs)
        std::cout << "  " << advertised.id << " " << advertised.version << "  " << advertised.size
                  << " bytes  " << advertised.sha256.substr(0, 12) << "…\n";
      std::cout << "Download: " << manifest.url << "\n"
                << "Package signers are verified only when the package is installed.\n"
                << "Nothing installed. Pass --accept to install.\n";
    }
    return 0;
  }

  if (!lock_profile()) {
    print_failure(options, error, "profile_busy");
    return 1;
  }
  const fs::path profile = profile_path(options.cache, options.host, options.port);
  mc::modapi::TrustPolicyState policy_state;
  std::string active_revision;
  if (!load_effective_policy(profile, options.verify, &policy_state, &active_revision, &error)) {
    print_failure(options, error, "policy_invalid");
    return 1;
  }
  const PolicyRequest policy_request{&policy_state, options.approve_trust_change, active_revision};
  InstallResult installed;
  std::string error_code;
  if (!(multi_pack ? install_pack_set(manifest, profile, options.verify, policy_request, &installed,
                                      &error, &error_code)
                   : install_pack(manifest, pack, profile, options.verify, &policy_request,
                                  &installed, &error, &error_code))) {
    print_failure(options, error, error_code, &installed.reports);
    return 1;
  }
  const auto& installed_destination = installed.destination;
  const auto& installed_hash = installed.sha256;
  const bool already = installed.already;
  std::vector<mc::modapi::VerifyReport> checked;
  if (!mc::modapi::verify_profile(installed_destination, installed_hash, options.verify, &checked,
                                  &error) ||
      checked.size() != manifest.packs.size()) {
    std::cerr << "plusmc-launch: profile verification failed: " << error << "\n";
    return 1;
  }
  for (size_t i = 0; i < checked.size(); ++i) {
    const auto& advertised = manifest.packs[i];
    if (checked[i].id != advertised.id || checked[i].version != advertised.version ||
        checked[i].archive_sha256 != advertised.sha256 ||
        checked[i].archive_size != advertised.size) {
      std::cerr << "plusmc-launch: installed profile differs from advertisement\n";
      return 1;
    }
  }
  if (!mc::modapi::policy_has_baseline(installed.next_policy))
    installed.next_policy = mc::modapi::policy_state_from_reports(checked);
  std::optional<std::string> active;
  if (!options.launch.empty()) {
    if (!options.json)
      std::cout << (already ? "Already installed: " : "Installed ") << manifest.packs.size()
                << " pack(s) for " << options.host << ":" << options.port << "\n";
    const LaunchOutcome launched = start_client(options, installed_destination, installed_hash);
    if (!launched.started) {
      error = launched.error;
      print_failure(options, error, "launch_failed");
      return 1;
    }
    if (launched.exit_code == 0) {
      if (!mc::modapi::verify_profile(installed_destination, installed_hash, options.verify,
                                      &checked, &error) ||
          !commit_activation(profile, installed_hash, installed.next_policy, &error)) {
        print_failure(options, error, "activation_failed");
        return 1;
      }
      active = installed_hash;
      report_launch(options, launched, installed_destination, active, checked, "");
    } else {
      active = read_active(profile);
      std::string note;
      if (already)
        note = "The client failed; the active revision was left unchanged.";
      else if (active)
        note = "The new revision stayed inactive; active remains " + short_hash(*active) + ".";
      else
        note = "The new revision stayed inactive; no pack is active.";
      report_launch(options, launched, installed_destination, active, checked, note);
    }
    return launched.exit_code;
  }
  if (!commit_activation(profile, installed_hash, installed.next_policy, &error)) {
    print_failure(options, error, "activation_failed");
    return 1;
  }
  active = installed_hash;
  if (options.json) {
    std::cout << "{\"ok\":true,\"offered\":true,\"installed\":true,\"already\":"
              << (already ? "true" : "false") << ",\"packs\":" << manifest.packs.size()
              << ",\"id\":" << json_string(pack.id) << ",\"version\":" << json_string(pack.version)
              << ",\"required\":" << (manifest.required ? "true" : "false")
              << ",\"dir\":" << json_string(installed_destination.string())
              << ",\"active\":" << json_string(installed_hash) << signer_json_suffix(checked)
              << "}\n";
  } else {
    std::cout << (already ? "Already installed: " : "Installed ") << manifest.packs.size()
              << " pack(s) for " << options.host << ":" << options.port << "\n  "
              << installed_destination.string() << "\n";
    print_verified_signer(checked);
    if (options.prompt)
      std::cout << "No --launch client is configured; the pack is ready.\n";
  }
  return 0;
}
