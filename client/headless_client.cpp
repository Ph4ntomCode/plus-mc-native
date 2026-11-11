// SPDX-License-Identifier: GPL-3.0-or-later
//
// Phase 14A: a native process joins the canonical 777 server. This file owns
// only the wire session; no window, renderer, asset cache or Java process is
// involved. It reuses the server's framing and generated packet tables so a
// packet-id or compression change cannot silently diverge from the protocol
// implementation the tests already exercise.

#include "headless_client.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "net/byte_buffer.h"
#include "net/socket_compat.h"
#include "net/tcp_server.h"
#include "protocol/framing.h"
#include "protocol/packet_ids.h"

namespace mc::client {
namespace {

using mc::net::Connection;
using mc::net::Reader;
using mc::net::Stream;
using mc::net::Writer;
using mc::protocol::State;
using mc::protocol::checked_packet_id;
using mc::protocol::clientbound_id;
using mc::protocol::serverbound_template_id;

constexpr int kProtocol = 777;

constexpr int client_packet(State state, std::string_view name) {
  return checked_packet_id(clientbound_id(state, name));
}

constexpr int serverbound(State state, std::string_view name) {
  return checked_packet_id(serverbound_template_id(state, name));
}

// Login.
constexpr int kCbLoginDisconnect = client_packet(State::Login, "login_disconnect");
constexpr int kCbLoginCompression = client_packet(State::Login, "login_compression");
constexpr int kCbLoginSuccess = client_packet(State::Login, "login_finished");
constexpr int kSbHandshake = serverbound(State::Handshake, "intention");
constexpr int kSbLoginStart = serverbound(State::Login, "hello");
constexpr int kSbLoginAcknowledged = serverbound(State::Login, "login_acknowledged");

// Configuration.
constexpr int kCbConfigBrand = client_packet(State::Configuration, "custom_payload");
constexpr int kCbConfigDisconnect = client_packet(State::Configuration, "disconnect");
constexpr int kCbConfigFinish = client_packet(State::Configuration, "finish_configuration");
constexpr int kCbConfigKeepAlive = client_packet(State::Configuration, "keep_alive");
constexpr int kCbConfigKnownPacks = client_packet(State::Configuration, "select_known_packs");
constexpr int kCbConfigRegistry = client_packet(State::Configuration, "registry_data");
constexpr int kCbConfigTags = client_packet(State::Configuration, "update_tags");
constexpr int kSbConfigFinish = serverbound(State::Configuration, "finish_configuration");
constexpr int kSbConfigKeepAlive = serverbound(State::Configuration, "keep_alive");
constexpr int kSbConfigKnownPacks = serverbound(State::Configuration, "select_known_packs");

// Play.
constexpr int kCbPlayAddEntity = client_packet(State::Play, "add_entity");
constexpr int kCbPlayBatchFinished = client_packet(State::Play, "chunk_batch_finished");
constexpr int kCbPlayBatchStart = client_packet(State::Play, "chunk_batch_start");
constexpr int kCbPlayChunk = client_packet(State::Play, "level_chunk_with_light");
constexpr int kCbPlayContainerContent = client_packet(State::Play, "container_set_content");
constexpr int kCbPlayDisconnect = client_packet(State::Play, "disconnect");
constexpr int kCbPlayKeepAlive = client_packet(State::Play, "keep_alive");
constexpr int kCbPlayJoin = client_packet(State::Play, "login");
constexpr int kCbPlayPosition = client_packet(State::Play, "player_position");
constexpr int kCbPlaySystemChat = client_packet(State::Play, "system_chat");
constexpr int kSbPlayAcceptTeleportation = serverbound(State::Play, "accept_teleportation");
constexpr int kSbPlayChat = serverbound(State::Play, "chat");
constexpr int kSbPlayChunkBatch = serverbound(State::Play, "chunk_batch_received");
constexpr int kSbPlayKeepAlive = serverbound(State::Play, "keep_alive");
constexpr int kSbPlayMovePosition = serverbound(State::Play, "move_player_pos");
constexpr int kSbPlayPlayerLoaded = serverbound(State::Play, "player_loaded");

struct Packet {
  int id = -1;
  std::vector<uint8_t> body;
};

struct KnownPack {
  std::string name_space;
  std::string name;
  std::string version;
};

std::int64_t elapsed_ms(std::chrono::steady_clock::time_point start) {
  const auto elapsed = std::chrono::steady_clock::now() - start;
  return std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
}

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

bool parse_join(const std::vector<uint8_t>& body, HeadlessSummary* summary,
                std::string* error) {
  Reader reader(body);
  uint32_t entity_id = 0;
  uint8_t hardcore = 0;
  uint32_t dimension_count = 0;
  if (!reader.u32(&entity_id) || !reader.u8(&hardcore) || !reader.varint(&dimension_count)) {
    *error = "Join Game is truncated";
    return false;
  }
  for (uint32_t i = 0; i < dimension_count; ++i) {
    std::string dimension;
    if (!reader.string(&dimension)) {
      *error = "Join Game dimension list is truncated";
      return false;
    }
  }
  uint32_t max_players = 0;
  uint32_t view_distance = 0;
  uint32_t simulation_distance = 0;
  uint8_t reduced_debug = 0, respawn_screen = 0, limited_crafting = 0;
  uint32_t dimension_type = 0;
  std::string dimension;
  int64_t hashed_seed = 0;
  uint8_t gamemode = 0, previous_gamemode = 0, debug = 0, flat = 0, has_death = 0;
  uint32_t portal_cooldown = 0;
  uint32_t sea_level = 0;
  uint8_t authentication = 0, secure_chat = 0;
  if (!reader.varint(&max_players) || !reader.varint(&view_distance) ||
      !reader.varint(&simulation_distance) || !reader.u8(&reduced_debug) ||
      !reader.u8(&respawn_screen) || !reader.u8(&limited_crafting) ||
      !reader.varint(&dimension_type) || !reader.string(&dimension) ||
      !reader.i64(&hashed_seed) || !reader.u8(&gamemode) || !reader.u8(&previous_gamemode) ||
      !reader.u8(&debug) || !reader.u8(&flat) || !reader.u8(&has_death) ||
      !reader.varint(&portal_cooldown) || !reader.varint(&sea_level) ||
      !reader.u8(&authentication) || !reader.u8(&secure_chat)) {
    *error = "Join Game body is truncated";
    return false;
  }
  (void)hardcore;
  (void)max_players;
  (void)simulation_distance;
  (void)reduced_debug;
  (void)respawn_screen;
  (void)limited_crafting;
  (void)dimension_type;
  (void)hashed_seed;
  (void)gamemode;
  (void)previous_gamemode;
  (void)debug;
  (void)flat;
  (void)has_death;
  (void)portal_cooldown;
  (void)sea_level;
  (void)authentication;
  (void)secure_chat;
  (void)dimension;
  summary->entity_id = static_cast<int32_t>(entity_id);
  summary->view_distance = static_cast<int>(view_distance);
  summary->joined = true;
  return true;
}

bool parse_position(const std::vector<uint8_t>& body, uint32_t* teleport_id,
                    double* x, double* y, double* z, std::string* error) {
  Reader reader(body);
  if (!reader.varint(teleport_id) || !reader.f64(x) || !reader.f64(y) || !reader.f64(z)) {
    *error = "Synchronize Player Position is truncated";
    return false;
  }
  return true;
}

bool parse_known_packs(const std::vector<uint8_t>& body, std::vector<KnownPack>* packs,
                       std::string* error) {
  Reader reader(body);
  uint32_t count = 0;
  if (!reader.varint(&count)) {
    *error = "Known Packs is truncated";
    return false;
  }
  for (uint32_t i = 0; i < count; ++i) {
    KnownPack pack;
    if (!reader.string(&pack.name_space) || !reader.string(&pack.name) ||
        !reader.string(&pack.version)) {
      *error = "Known Packs entry is truncated";
      return false;
    }
    packs->push_back(std::move(pack));
  }
  return true;
}

bool parse_inventory_slots(const std::vector<uint8_t>& body, int* slots, std::string* error) {
  Reader reader(body);
  uint32_t window = 0, state = 0, count = 0;
  if (!reader.varint(&window) || !reader.varint(&state) || !reader.varint(&count)) {
    *error = "Set Container Content is truncated";
    return false;
  }
  (void)window;
  (void)state;
  *slots = static_cast<int>(count);
  return true;
}

std::unique_ptr<Connection> connect_to_server(const HeadlessOptions& options,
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
  const std::string port = std::to_string(options.port);
  const int resolved = ::getaddrinfo(options.host.c_str(), port.c_str(), &hints, &addresses);
  if (resolved != 0) {
    *error = "cannot resolve " + options.host + ": getaddrinfo error " +
             std::to_string(resolved);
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
                  static_cast<mc::net::socket_len_t>(address->ai_addrlen)) == 0) {
      break;
    }
    last_error = mc::net::last_socket_error();
    mc::net::close_socket(fd);
    fd = mc::net::kInvalidSocket;
  }
  ::freeaddrinfo(addresses);

  if (!mc::net::socket_valid(fd)) {
    *error = "cannot connect to " + options.host + ":" + port;
    if (last_error != 0)
      *error += ": " + mc::net::socket_error_text(last_error);
    return nullptr;
  }
  return std::make_unique<Connection>(fd, options.timeout_ms);
}

bool acknowledge_keepalive(Stream& io, int threshold, int serverbound_id, const Packet& packet,
                           std::string* error) {
  Reader reader(packet.body);
  int64_t payload = 0;
  if (!reader.i64(&payload)) {
    *error = "keep-alive packet is truncated";
    return false;
  }
  if (!send_packet(io, threshold, serverbound_id,
                   [payload](Writer& out) { out.i64(payload); })) {
    *error = "write failed acknowledging keep-alive";
    return false;
  }
  return true;
}

} // namespace

int run_headless(const HeadlessOptions& options, HeadlessSummary* summary) {
  if (summary == nullptr)
    return 1;
  HeadlessSummary out;
  out.protocol = kProtocol;
  out.name = options.name;
  const auto started = std::chrono::steady_clock::now();
  const auto fail = [&](std::string text) -> int {
    out.ok = false;
    out.error = std::move(text);
    out.elapsed_ms = elapsed_ms(started);
    *summary = std::move(out);
    return 1;
  };

  if (options.name.empty() || options.name.size() > 16)
    return fail("name must contain 1..16 UTF-8 bytes");
  if (options.port == 0)
    return fail("port must be non-zero");
  if (options.chat.size() > 256)
    return fail("chat message must be at most 256 bytes");

  std::string error;
  std::unique_ptr<Connection> connection = connect_to_server(options, &error);
  if (!connection)
    return fail(std::move(error));
  Stream& io = *connection;

  // ---- Handshake + Login ----
  if (!send_packet(io, -1, kSbHandshake, [&](Writer& packet) {
        packet.varint(kProtocol);
        packet.string(options.host);
        packet.u16(options.port);
        packet.varint(static_cast<uint32_t>(State::Login));
      })) {
    return fail("write failed sending the handshake");
  }

  uint8_t offline_uuid[16]{};
  if (!send_packet(io, -1, kSbLoginStart, [&](Writer& packet) {
        packet.string(options.name);
        packet.bytes(offline_uuid, sizeof(offline_uuid));
      })) {
    return fail("write failed sending Login Start");
  }

  int threshold = -1;
  bool login_finished = false;
  while (!login_finished) {
    Packet packet;
    if (!receive_packet(io, threshold, &packet, &error))
      return fail("login: " + error);
    if (packet.id == kCbLoginCompression) {
      Reader reader(packet.body);
      uint32_t value = 0;
      if (!reader.varint(&value))
        return fail("login: Set Compression is malformed");
      threshold = static_cast<int>(value);
      out.compression = threshold;
    } else if (packet.id == kCbLoginSuccess) {
      login_finished = true;
    } else if (packet.id == kCbLoginDisconnect) {
      Reader reader(packet.body);
      std::string reason;
      if (reader.string(&reason))
        return fail("login rejected: " + reason);
      return fail("login rejected with a malformed disconnect packet");
    } else {
      return fail("login: unexpected packet id " + std::to_string(packet.id));
    }
  }

  if (!send_packet(io, threshold, kSbLoginAcknowledged, [](Writer&) {}))
    return fail("write failed acknowledging Login Success");

  // ---- Configuration ----
  bool configuration_finished = false;
  while (!configuration_finished) {
    Packet packet;
    if (!receive_packet(io, threshold, &packet, &error))
      return fail("configuration: " + error);
    if (packet.id == kCbConfigBrand) {
      Reader reader(packet.body);
      std::string channel;
      std::string value;
      if (!reader.string(&channel) || !reader.string(&value))
        return fail("configuration: brand packet is malformed");
      if (channel == "minecraft:brand")
        out.brand = value;
    } else if (packet.id == kCbConfigKnownPacks) {
      std::vector<KnownPack> packs;
      if (!parse_known_packs(packet.body, &packs, &error))
        return fail("configuration: " + error);
      const auto selected = packs.empty() ? std::optional<KnownPack>() : std::optional(packs.front());
      if (!send_packet(io, threshold, kSbConfigKnownPacks, [&](Writer& reply) {
            reply.varint(selected ? 1u : 0u);
            if (selected) {
              reply.string(selected->name_space);
              reply.string(selected->name);
              reply.string(selected->version);
            }
          })) {
        return fail("write failed answering Known Packs");
      }
    } else if (packet.id == kCbConfigRegistry) {
      ++out.registries;
    } else if (packet.id == kCbConfigTags) {
      out.tag_bytes = packet.body.size();
    } else if (packet.id == kCbConfigKeepAlive) {
      if (!acknowledge_keepalive(io, threshold, kSbConfigKeepAlive, packet, &error))
        return fail("configuration: " + error);
    } else if (packet.id == kCbConfigFinish) {
      if (!send_packet(io, threshold, kSbConfigFinish, [](Writer&) {}))
        return fail("write failed acknowledging Finish Configuration");
      configuration_finished = true;
    } else if (packet.id == kCbConfigDisconnect) {
      return fail("configuration rejected by the server");
    }
    // Other configuration packets (feature flags, resource-pack push, links,
    // dialogs) are informational for this probe and are intentionally ignored.
  }

  // ---- Play entry: Join Game, position, chunks, batch finished ----
  bool batch_started = false;
  bool batch_finished = false;
  bool position_seen = false;
  double position_x = 0, position_y = 0, position_z = 0;
  while (!batch_finished) {
    Packet packet;
    if (!receive_packet(io, threshold, &packet, &error))
      return fail("play entry: " + error);
    if (packet.id == kCbPlayJoin) {
      if (!parse_join(packet.body, &out, &error))
        return fail("play entry: " + error);
    } else if (packet.id == kCbPlayPosition) {
      uint32_t teleport_id = 0;
      if (!parse_position(packet.body, &teleport_id, &position_x, &position_y, &position_z,
                          &error))
        return fail("play entry: " + error);
      position_seen = true;
      if (!send_packet(io, threshold, kSbPlayAcceptTeleportation,
                       [teleport_id](Writer& reply) { reply.varint(teleport_id); })) {
        return fail("write failed accepting the spawn teleport");
      }
    } else if (packet.id == kCbPlayChunk) {
      Reader reader(packet.body);
      uint32_t x = 0, z = 0;
      if (!reader.u32(&x) || !reader.u32(&z))
        return fail("play entry: chunk header is truncated");
      if (out.chunks == 0) {
        out.first_chunk_x = static_cast<int32_t>(x);
        out.first_chunk_z = static_cast<int32_t>(z);
      }
      ++out.chunks;
    } else if (packet.id == kCbPlayBatchStart) {
      batch_started = true;
    } else if (packet.id == kCbPlayBatchFinished) {
      Reader reader(packet.body);
      uint32_t count = 0;
      if (!reader.varint(&count))
        return fail("play entry: Chunk Batch Finished is truncated");
      out.batch_count = static_cast<int>(count);
      batch_finished = true;
    } else if (packet.id == kCbPlayKeepAlive) {
      if (!acknowledge_keepalive(io, threshold, kSbPlayKeepAlive, packet, &error))
        return fail("play entry: " + error);
    } else if (packet.id == kCbPlayContainerContent) {
      if (!parse_inventory_slots(packet.body, &out.inventory_slots, &error))
        return fail("play entry: " + error);
    } else if (packet.id == kCbPlayAddEntity) {
      ++out.entity_packets;
    } else if (packet.id == kCbPlayDisconnect) {
      return fail("play entry: server disconnected the client");
    }
  }

  if (!out.joined)
    return fail("play entry: server did not send Join Game");
  if (!position_seen)
    return fail("play entry: server did not send the spawn position");
  if (!batch_started)
    return fail("play entry: server did not send Chunk Batch Start");
  if (out.chunks <= 0)
    return fail("play entry: server sent no chunks");
  if (out.batch_count != out.chunks)
    return fail("play entry: batch count " + std::to_string(out.batch_count) +
                " does not match " + std::to_string(out.chunks) + " chunks");

  // The batch ack and Player Loaded are what a real client sends once the
  // loading screen can drop. This server accepts both, and a later streaming
  // implementation will depend on the first one.
  if (!send_packet(io, threshold, kSbPlayChunkBatch,
                   [](Writer& packet) { packet.f32(8.0f); }))
    return fail("write failed acknowledging the chunk batch");
  if (!send_packet(io, threshold, kSbPlayPlayerLoaded, [](Writer&) {}))
    return fail("write failed sending Player Loaded");

  // Send one movement packet at the server-authored spawn. The body is the
  // 777 shape (three doubles and an on-ground byte).
  if (!send_packet(io, threshold, kSbPlayMovePosition, [&](Writer& packet) {
        packet.f64(position_x);
        packet.f64(position_y);
        packet.f64(position_z);
        packet.u8(1);
      })) {
    return fail("write failed sending movement");
  }

  if (!options.chat.empty()) {
    if (!send_packet(io, threshold, kSbPlayChat,
                     [&](Writer& packet) { packet.string(options.chat); })) {
      return fail("write failed sending chat");
    }

    // Chat is asynchronous. Keep the connection's normal timeout for the
    // session, but cap this final wait so a silent server is an error rather
    // than a 30-second pause. The server still owns the socket; this is the
    // same per-connection SO_RCVTIMEO the transport already exposes.
    mc::net::set_receive_timeout_ms(connection->fd(),
                                    std::max(1000, std::min(options.timeout_ms, 8000)));
    const std::string expected = "<" + options.name + "> " + options.chat;
    const auto chat_started = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - chat_started < std::chrono::seconds(8)) {
      Packet packet;
      if (!receive_packet(io, threshold, &packet, &error))
        return fail("chat: " + error);
      if (packet.id == kCbPlaySystemChat) {
        ++out.system_chats;
        const std::string body_text(packet.body.begin(), packet.body.end());
        if (body_text.find(expected) != std::string::npos) {
          out.chat_echo = true;
          break;
        }
      } else if (packet.id == kCbPlayKeepAlive) {
        if (!acknowledge_keepalive(io, threshold, kSbPlayKeepAlive, packet, &error))
          return fail("chat: " + error);
      } else if (packet.id == kCbPlayDisconnect) {
        return fail("chat: server disconnected the client");
      }
    }
    if (!out.chat_echo)
      return fail("chat: server did not echo " + expected);
  }

  out.ok = true;
  out.elapsed_ms = elapsed_ms(started);
  *summary = std::move(out);
  return 0;
}

} // namespace mc::client
