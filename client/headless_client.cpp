// SPDX-License-Identifier: GPL-3.0-or-later
//
// Phase 14A: a native process joins the canonical 777 server. This file owns
// only the wire session; no window, renderer, asset cache or Java process is
// involved. It reuses the server's framing and generated packet tables so a
// packet-id or compression change cannot silently diverge from the protocol
// implementation the tests already exercise.

#include "headless_client.h"
#include "login_stream.h"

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
#include "world/item.h"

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
constexpr int kCbLoginPluginRequest = client_packet(State::Login, "custom_query");
constexpr int kCbLoginSuccess = client_packet(State::Login, "login_finished");
constexpr int kSbHandshake = serverbound(State::Handshake, "intention");
constexpr int kSbLoginStart = serverbound(State::Login, "hello");
constexpr int kSbLoginAcknowledged = serverbound(State::Login, "login_acknowledged");
constexpr int kSbLoginPluginResponse = serverbound(State::Login, "custom_query_answer");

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
constexpr int kCbPlayContainerSlot = client_packet(State::Play, "container_set_slot");
// The container screens (14C): the window the server opens over the player menu,
// and the close that ends it.
constexpr int kCbPlayOpenScreen = client_packet(State::Play, "open_screen");
constexpr int kCbPlayContainerClose = client_packet(State::Play, "container_close");
constexpr int kCbPlayCursorItem = client_packet(State::Play, "set_cursor_item");
constexpr int kCbPlayContainerData = client_packet(State::Play, "container_set_data");
constexpr int kCbPlaySetHealth = client_packet(State::Play, "set_health");
constexpr int kCbPlaySetExperience = client_packet(State::Play, "set_experience");
constexpr int kSbPlayCloseWindow = serverbound(State::Play, "container_close");
constexpr int kSbPlayContainerClick = serverbound(State::Play, "container_click");
constexpr int kCbPlayDisconnect = client_packet(State::Play, "disconnect");
constexpr int kCbPlayKeepAlive = client_packet(State::Play, "keep_alive");
constexpr int kCbPlayJoin = client_packet(State::Play, "login");
constexpr int kCbPlayCenter = client_packet(State::Play, "set_chunk_cache_center");
constexpr int kCbPlayRadius = client_packet(State::Play, "set_chunk_cache_radius");
constexpr int kCbPlayForget = client_packet(State::Play, "forget_level_chunk");
constexpr int kCbPlayPosition = client_packet(State::Play, "player_position");
constexpr int kCbPlaySystemChat = client_packet(State::Play, "system_chat");
constexpr int kCbPlayBlockUpdate = client_packet(State::Play, "block_update");
constexpr int kCbPlayBlockAck = client_packet(State::Play, "block_changed_ack");
// The tracked-entity relay's shapes (14C's entities slice): the pairing burst,
// the per-tick position, the despawn, and the two packets whose bodies are not
// decoded (`set_entity_data` is counted, `take_item_entity` names the item that
// is gone).
constexpr int kCbPlayEntitySync = client_packet(State::Play, "entity_position_sync");
constexpr int kCbPlayRemoveEntities = client_packet(State::Play, "remove_entities");
constexpr int kCbPlaySetEntityData = client_packet(State::Play, "set_entity_data");
constexpr int kCbPlayTakeItemEntity = client_packet(State::Play, "take_item_entity");
constexpr int kSbPlayAction = serverbound(State::Play, "player_action");
constexpr int kSbPlayUseItemOn = serverbound(State::Play, "use_item_on");
constexpr int kSbPlayCreativeSlot = serverbound(State::Play, "set_creative_mode_slot");
constexpr int kSbPlayCarriedItem = serverbound(State::Play, "set_carried_item");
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
  summary->gamemode = static_cast<int>(gamemode);
  summary->joined = true;
  return true;
}

// set_health (0x68/0x6a): [f32 health][varint food][f32 saturation], with no
// entity id — the packet always describes the receiving player.
bool parse_health(const std::vector<uint8_t>& body, PlayerVitals* out, std::string* error) {
  Reader reader(body);
  float health = 0.0f, saturation = 0.0f;
  uint32_t food = 0;
  if (!reader.f32(&health) || !reader.varint(&food) || !reader.f32(&saturation)) {
    *error = "Set Health is truncated";
    return false;
  }
  out->health = std::max(0.0f, health);
  out->food = static_cast<int>(std::min<std::uint32_t>(food, 20));
  out->saturation = std::max(0.0f, saturation);
  return true;
}

// set_experience (0x67/0x69): [f32 progress][varint level][varint total].
bool parse_experience(const std::vector<uint8_t>& body, PlayerVitals* out, std::string* error) {
  Reader reader(body);
  float progress = 0.0f;
  uint32_t level = 0, total = 0;
  if (!reader.f32(&progress) || !reader.varint(&level) || !reader.varint(&total)) {
    *error = "Set Experience is truncated";
    return false;
  }
  out->experience_progress = std::clamp(progress, 0.0f, 1.0f);
  out->experience_level = static_cast<int>(std::min<uint32_t>(level, 0x7FFFFFFFu));
  out->experience_total = static_cast<int>(std::min<uint32_t>(total, 0x7FFFFFFFu));
  return true;
}

bool parse_position(const std::vector<uint8_t>& body, PositionSnapshot* out,
                    std::string* error) {
  Reader reader(body);
  if (!reader.varint(&out->teleport_id) || !reader.f64(&out->x) || !reader.f64(&out->y) ||
      !reader.f64(&out->z)) {
    *error = "Synchronize Player Position is truncated";
    return false;
  }
  // 777 puts the velocity delta between the position and the look:
  // [varint id][f64 x][f64 y][f64 z][f64 dx][f64 dy][f64 dz][f32 yaw][f32 pitch]
  // [u32 relative flags]. A body that stops after the absolute position still
  // counts — the camera then looks south, the packet's own default — because a
  // peer that fills in fewer fields is not a reason to drop the spawn.
  if (!reader.f64(&out->dx) || !reader.f64(&out->dy) || !reader.f64(&out->dz))
    return true;
  if (!reader.f32(&out->yaw) || !reader.f32(&out->pitch))
    return true;
  reader.u32(&out->relatives);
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
  account::LoginStream io(*connection);

  // ---- Handshake + Login ----
  if (!send_packet(io, -1, kSbHandshake, [&](Writer& packet) {
        packet.varint(kProtocol);
        packet.string(options.host);
        packet.u16(options.port);
        packet.varint(static_cast<uint32_t>(State::Login));
      })) {
    return fail("write failed sending the handshake");
  }

  const auto uuid = account::current().uuid();
  if (!send_packet(io, -1, kSbLoginStart, [&](Writer& packet) {
        packet.string(options.name);
        packet.bytes(uuid.data(), uuid.size());
      })) {
    return fail("write failed sending Login Start");
  }

  Companion companion_;
  int threshold = -1;
  bool login_finished = false;
  while (!login_finished) {
    Packet packet;
    if (!receive_packet(io, threshold, &packet, &error))
      return fail("login: " + error);
    if (packet.id == protocol::kLoginEncryptionRequestId) {
      if (!io.enable(packet.body, threshold, &error))
        return fail("login: " + error);
      continue;
    }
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
    } else if (packet.id == kCbLoginPluginRequest) {
      Reader reader(packet.body);
      uint32_t message_id = 0;
      std::string channel;
      if (!reader.varint(&message_id) || !reader.string(&channel))
        return fail("login: plugin request is malformed");
      std::vector<uint8_t> payload;
      reader.rest(&payload);
      const auto answer = companion_.answer(options, channel, payload);
      if (!send_packet(io, threshold, kSbLoginPluginResponse, [&](Writer& reply) {
            reply.varint(message_id);
            reply.u8(answer.empty() ? 0 : 1);
            if (!answer.empty())
              reply.string(answer);
          }))
        return fail("write failed answering a login plugin request");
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
      PositionSnapshot position;
      if (!parse_position(packet.body, &position, &error))
        return fail("play entry: " + error);
      position_seen = true;
      position_x = position.x;
      position_y = position.y;
      position_z = position.z;
      out.yaw = position.yaw;
      out.pitch = position.pitch;
      out.spawn_x = position_x;
      out.spawn_y = position_y;
      out.spawn_z = position_z;
      if (!send_packet(io, threshold, kSbPlayAcceptTeleportation,
                       [id = position.teleport_id](Writer& reply) { reply.varint(id); })) {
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
      if (options.keep_world) {
        // The section bytes are what the mesher needs; a body this client cannot
        // decode is a protocol failure, not a bad frame to draw.
        DecodedChunk chunk;
        if (!decode_chunk_data(packet.body.data(), packet.body.size(), &chunk, &error))
          return fail("play entry: chunk (" + std::to_string(static_cast<int32_t>(x)) + "," +
                      std::to_string(static_cast<int32_t>(z)) + "): " + error);
        out.world.push_back(std::move(chunk));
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

// ---------------------------------------------------------------------------
// LiveSession (Phase 14B step 5)
// ---------------------------------------------------------------------------

LiveSession::LiveSession() = default;
LiveSession::~LiveSession() = default;

void LiveSession::close() {
  companion_.close();
  if (connection_)
    connection_->close();
  transport_.reset();
  connection_.reset();
  threshold_ = -1;
  alive_ = false;
}

bool LiveSession::open(const HeadlessOptions& options, ChunkStore* store,
                       Spawn* spawn, std::string* error) {
  if (store == nullptr || spawn == nullptr || error == nullptr)
    return false;
  close();
  error_.clear();
  *spawn = Spawn{};
  spawn_ = Spawn{};
  store->clear();
  inventory_ = PlayerInventory{};
  container_.clear();
  vitals_.reset();
  drag_kind_ = -1;

  const auto fail = [&](std::string text) {
    error_ = std::move(text);
    if (error != nullptr)
      *error = error_;
    close();
    return false;
  };
  if (options.name.empty() || options.name.size() > 16)
    return fail("name must contain 1..16 UTF-8 bytes");
  if (options.port == 0)
    return fail("port must be non-zero");

  std::string connect_error;
  connection_ = connect_to_server(options, &connect_error);
  if (!connection_)
    return fail(std::move(connect_error));
  transport_ = std::make_unique<account::LoginStream>(*connection_);
  auto& io = *transport_;

  // ---- Handshake + Login (the same flow run_headless uses) ----
  if (!send_packet(io, -1, kSbHandshake, [&](Writer& packet) {
        packet.varint(kProtocol);
        packet.string(options.host);
        packet.u16(options.port);
        packet.varint(static_cast<uint32_t>(State::Login));
      }))
    return fail("write failed sending the handshake");
  const auto uuid = account::current().uuid();
  if (!send_packet(io, -1, kSbLoginStart, [&](Writer& packet) {
        packet.string(options.name);
        packet.bytes(uuid.data(), uuid.size());
      }))
    return fail("write failed sending Login Start");

  bool login_finished = false;
  while (!login_finished) {
    Packet packet;
    if (!receive_packet(io, threshold_, &packet, &connect_error))
      return fail("login: " + connect_error);
    if (packet.id == protocol::kLoginEncryptionRequestId) {
      if (!io.enable(packet.body, threshold_, &connect_error))
        return fail("login: " + connect_error);
      continue;
    }
    if (packet.id == kCbLoginCompression) {
      Reader reader(packet.body);
      uint32_t value = 0;
      if (!reader.varint(&value))
        return fail("login: Set Compression is malformed");
      threshold_ = static_cast<int>(value);
    } else if (packet.id == kCbLoginSuccess) {
      login_finished = true;
    } else if (packet.id == kCbLoginDisconnect) {
      return fail("login rejected by the server");
    } else if (packet.id == kCbLoginPluginRequest) {
      Reader reader(packet.body);
      uint32_t message_id = 0;
      std::string channel;
      if (!reader.varint(&message_id) || !reader.string(&channel))
        return fail("login: plugin request is malformed");
      std::vector<uint8_t> payload;
      reader.rest(&payload);
      const auto answer = companion_.answer(options, channel, payload);
      if (!send_packet(io, threshold_, kSbLoginPluginResponse, [&](Writer& reply) {
            reply.varint(message_id);
            reply.u8(answer.empty() ? 0 : 1);
            if (!answer.empty())
              reply.string(answer);
          }))
        return fail("write failed answering a login plugin request");
    } else {
      return fail("login: unexpected packet id " + std::to_string(packet.id));
    }
  }
  if (!send_packet(io, threshold_, kSbLoginAcknowledged, [](Writer&) {}))
    return fail("write failed acknowledging Login Success");

  // ---- Configuration ----
  bool configuration_finished = false;
  while (!configuration_finished) {
    Packet packet;
    if (!receive_packet(io, threshold_, &packet, &connect_error))
      return fail("configuration: " + connect_error);
    if (packet.id == kCbConfigBrand) {
      Reader reader(packet.body);
      std::string channel;
      std::string value;
      if (!reader.string(&channel) || !reader.string(&value))
        return fail("configuration: brand packet is malformed");
    } else if (packet.id == kCbConfigKnownPacks) {
      std::vector<KnownPack> packs;
      if (!parse_known_packs(packet.body, &packs, &connect_error))
        return fail("configuration: " + connect_error);
      const auto selected = packs.empty() ? std::optional<KnownPack>() : std::optional(packs.front());
      if (!send_packet(io, threshold_, kSbConfigKnownPacks, [&](Writer& reply) {
            reply.varint(selected ? 1u : 0u);
            if (selected) {
              reply.string(selected->name_space);
              reply.string(selected->name);
              reply.string(selected->version);
            }
          }))
        return fail("write failed answering Known Packs");
    } else if (packet.id == kCbConfigKeepAlive) {
      if (!acknowledge_keepalive(io, threshold_, kSbConfigKeepAlive, packet, &connect_error))
        return fail("configuration: " + connect_error);
    } else if (packet.id == kCbConfigFinish) {
      if (!send_packet(io, threshold_, kSbConfigFinish, [](Writer&) {}))
        return fail("write failed acknowledging Finish Configuration");
      configuration_finished = true;
    } else if (packet.id == kCbConfigDisconnect) {
      return fail("configuration rejected by the server");
    }
  }

  // ---- Play entry: Join Game, position, the spawn batch ----
  HeadlessSummary info;
  bool position_seen = false;
  bool batch_finished = false;
  bool batch_started = false;
  while (!batch_finished) {
    Packet packet;
    if (!receive_packet(io, threshold_, &packet, &connect_error))
      return fail("play entry: " + connect_error);
    if (packet.id == kCbPlayJoin) {
      if (!parse_join(packet.body, &info, &connect_error))
        return fail("play entry: " + connect_error);
      spawn_.view_distance = info.view_distance > 0 ? info.view_distance : 8;
      spawn_.gamemode = info.gamemode;
      if (spawn_.radius < 0)
        spawn_.radius = spawn_.view_distance;
    } else if (packet.id == kCbPlayPosition) {
      PositionSnapshot position;
      if (!parse_position(packet.body, &position, &connect_error))
        return fail("play entry: " + connect_error);
      position_seen = true;
      spawn_.x = position.x;
      spawn_.y = position.y;
      spawn_.z = position.z;
      spawn_.yaw = position.yaw;
      spawn_.pitch = position.pitch;
      last_position_ = position;
      ++position_packets_;
      if (!send_packet(io, threshold_, kSbPlayAcceptTeleportation,
                       [id = position.teleport_id](Writer& reply) { reply.varint(id); }))
        return fail("write failed accepting the spawn teleport");
    } else if (packet.id == kCbPlayChunk) {
      Reader reader(packet.body);
      uint32_t x = 0, z = 0;
      if (!reader.u32(&x) || !reader.u32(&z))
        return fail("play entry: chunk header is truncated");
      DecodedChunk chunk;
      if (!decode_chunk_data(packet.body.data(), packet.body.size(), &chunk, &connect_error))
        return fail("play entry: chunk (" + std::to_string(static_cast<int32_t>(x)) + "," +
                    std::to_string(static_cast<int32_t>(z)) + "): " + connect_error);
      store->insert(std::move(chunk));
      ++chunks_received_;
    } else if (packet.id == kCbPlayCenter) {
      Reader reader(packet.body);
      uint32_t x = 0, z = 0;
      if (!reader.varint(&x) || !reader.varint(&z))
        return fail("play entry: Set Center Chunk is truncated");
      centre_x_ = static_cast<int32_t>(x);
      centre_z_ = static_cast<int32_t>(z);
      have_centre_ = true;
    } else if (packet.id == kCbPlayRadius) {
      Reader reader(packet.body);
      uint32_t value = 0;
      if (!reader.varint(&value))
        return fail("play entry: Set Chunk Cache Radius is truncated");
      spawn_.radius = static_cast<int>(value);
    } else if (packet.id == kCbPlayBatchStart) {
      batch_started = true;
    } else if (packet.id == kCbPlayBatchFinished) {
      Reader reader(packet.body);
      uint32_t count = 0;
      if (!reader.varint(&count))
        return fail("play entry: Chunk Batch Finished is truncated");
      batch_finished = true;
    } else if (packet.id == kCbPlaySetHealth) {
      if (!parse_health(packet.body, &vitals_, &connect_error))
        return fail("play entry: " + connect_error);
    } else if (packet.id == kCbPlaySetExperience) {
      if (!parse_experience(packet.body, &vitals_, &connect_error))
        return fail("play entry: " + connect_error);
    } else if (packet.id == kCbPlayKeepAlive) {
      if (!acknowledge_keepalive(io, threshold_, kSbPlayKeepAlive, packet, &connect_error))
        return fail("play entry: " + connect_error);
    } else if (packet.id == kCbPlayDisconnect) {
      return fail("play entry: server disconnected the client");
    }
  }
  if (!info.joined)
    return fail("play entry: server did not send Join Game");
  if (!position_seen)
    return fail("play entry: server did not send the spawn position");
  if (!batch_started)
    return fail("play entry: server did not send Chunk Batch Start");
  if (store->empty())
    return fail("play entry: server sent no chunks");

  // The batch ack and Player Loaded are what a real client sends once the
  // loading screen can drop. The server accepts both, and streaming (the
  // boundary crossings below) starts from the batch they acknowledge.
  if (!send_packet(io, threshold_, kSbPlayChunkBatch,
                   [](Writer& packet) { packet.f32(8.0f); }))
    return fail("write failed acknowledging the chunk batch");
  if (!send_packet(io, threshold_, kSbPlayPlayerLoaded, [](Writer&) {}))
    return fail("write failed sending Player Loaded");

  *spawn = spawn_;
  alive_ = true;
  return true;
}

const char* const kStreamClosed = "the server closed the stream";

LiveSession::PollResult LiveSession::poll(ChunkStore* store,
                                          std::vector<std::pair<int, int>>* dirty,
                                          double budget_ms, int max_packets) {
  PollResult result;
  if (!alive_ || !connection_ || store == nullptr || dirty == nullptr)
    return result;

  // Deduplicate the dirty list against what an earlier frame left unmeshed, and
  // sort it so two runs that saw the same packets remesh in the same order.
  const auto mark = [&](int cx, int cz) { dirty->emplace_back(cx, cz); };
  const auto mark_neighbours = [&](int cx, int cz) {
    mark(cx - 1, cz);
    mark(cx + 1, cz);
    mark(cx, cz - 1);
    mark(cx, cz + 1);
  };

  const auto started = std::chrono::steady_clock::now();
  while (result.packets < max_packets) {
    if (!connection_->wait_readable(0))
      break;
    Packet packet;
    std::string read_error;
    if (!receive_packet(*transport_, threshold_, &packet, &read_error)) {
      error_ = "stream: " + (read_error.empty() ? kStreamClosed : read_error);
      alive_ = false;
      result.closed = true;
      close();
      break;
    }
    ++result.packets;

    if (packet.id == kCbPlayChunk) {
      Reader reader(packet.body);
      uint32_t x = 0, z = 0;
      if (!reader.u32(&x) || !reader.u32(&z)) {
        error_ = "stream: chunk header is truncated";
        alive_ = false;
        break;
      }
      const int cx = static_cast<int32_t>(x);
      const int cz = static_cast<int32_t>(z);
      // A chunk outside the announced cache is one vanilla would drop on
      // arrival; dropping it here is what bounds the held set to the square.
      const int cache_radius = spawn_.radius < 0 ? 0 : spawn_.radius;
      if (have_centre_ && (std::abs(cx - centre_x_) > cache_radius ||
                           std::abs(cz - centre_z_) > cache_radius)) {
        ++result.pruned;
        continue;
      }
      DecodedChunk chunk;
      if (!decode_chunk_data(packet.body.data(), packet.body.size(), &chunk, &read_error)) {
        error_ = "stream: chunk (" + std::to_string(cx) + "," + std::to_string(cz) +
                 "): " + read_error;
        alive_ = false;
        break;
      }
      // The column itself and every column whose border faces it can see: a
      // neighbour that was culled against air has to be rebuilt now that there
      // is a block, or the seam between them stays open.
      const bool inserted = store->insert(std::move(chunk));
      (void)inserted;
      mark(cx, cz);
      mark_neighbours(cx, cz);
      ++result.chunks;
      ++chunks_received_;
    } else if (packet.id == kCbPlayCenter) {
      Reader reader(packet.body);
      uint32_t x = 0, z = 0;
      if (!reader.varint(&x) || !reader.varint(&z)) {
        error_ = "stream: Set Center Chunk is truncated";
        alive_ = false;
        break;
      }
      const int cx = static_cast<int32_t>(x);
      const int cz = static_cast<int32_t>(z);
      const bool moved = !have_centre_ || cx != centre_x_ || cz != centre_z_;
      centre_x_ = cx;
      centre_z_ = cz;
      have_centre_ = true;
      if (moved) {
        ++result.centre_moves;
        const auto dropped = store->prune(cx, cz, spawn_.radius);
        result.pruned += static_cast<int>(dropped.size());
        for (const auto& [dx, dz] : dropped)
          mark_neighbours(dx, dz);
      }
    } else if (packet.id == kCbPlayRadius) {
      Reader reader(packet.body);
      uint32_t value = 0;
      if (!reader.varint(&value)) {
        error_ = "stream: Set Chunk Cache Radius is truncated";
        alive_ = false;
        break;
      }
      spawn_.radius = static_cast<int>(value);
    } else if (packet.id == kCbPlayForget) {
      // 26.x sends the chunk position as two integers (`ChunkPos`), not the
      // packed block position an older forget packet used.
      Reader reader(packet.body);
      uint32_t x = 0, z = 0;
      if (!reader.u32(&x) || !reader.u32(&z)) {
        error_ = "stream: Forget Level Chunk is truncated";
        alive_ = false;
        break;
      }
      const int cx = static_cast<int32_t>(x);
      const int cz = static_cast<int32_t>(z);
      if (store->erase(cx, cz)) {
        ++result.pruned;
        mark_neighbours(cx, cz);
      }
    } else if (packet.id == kCbPlayBlockUpdate) {
      // ClientboundBlockUpdatePacket: [position packed i64][block state VarInt].
      // The position packs x into the top 26 bits, z into the next 26 and y into
      // the low 12, each sign-extended on the way out.
      Reader reader(packet.body);
      int64_t packed = 0;
      uint32_t state = 0;
      if (!reader.i64(&packed) || !reader.varint(&state)) {
        error_ = "stream: block update is truncated";
        alive_ = false;
        break;
      }
      const int bx = static_cast<int>(packed >> 38);
      const int bz = static_cast<int>((packed << 26) >> 38);
      const int by = static_cast<int>((packed << 52) >> 52);
      // A cell in a column the client no longer holds is not an error: the
      // server can broadcast an update for a chunk a centre move just dropped.
      if (store->set_state(bx, by, bz, static_cast<int32_t>(state))) {
        mark(bx >> 4, bz >> 4);
        mark_neighbours(bx >> 4, bz >> 4);
        ++result.block_updates;
        ++block_updates_;
      }
    } else if (packet.id == kCbPlayBlockAck) {
      // ClientboundBlockChangedAckPacket: [sequence VarInt]. The client's own
      // prediction is not modelled yet, so the ack is counted and dropped; it is
      // what a later slice will reconcile against.
      Reader reader(packet.body);
      uint32_t sequence = 0;
      if (!reader.varint(&sequence)) {
        error_ = "stream: block changed ack is truncated";
        alive_ = false;
        break;
      }
      ++result.acks;
      ++acks_;
    } else if (packet.id == kCbPlayKeepAlive) {
      if (!acknowledge_keepalive(*transport_, threshold_, kSbPlayKeepAlive, packet,
                                 &read_error)) {
        error_ = "stream: " + read_error;
        alive_ = false;
        break;
      }
    } else if (packet.id == kCbPlayPosition) {
      PositionSnapshot position;
      if (!parse_position(packet.body, &position, &read_error)) {
        error_ = "stream: " + read_error;
        alive_ = false;
        break;
      }
      // An absolute packet (every one this server sends) also updates the
      // spawn view; a relative one describes a delta, so `spawn_` — an absolute
      // point — keeps its old value and the frame loop folds the delta into its
      // own state instead.
      if (position.relatives == 0) {
        spawn_.x = position.x;
        spawn_.y = position.y;
        spawn_.z = position.z;
        spawn_.yaw = position.yaw;
        spawn_.pitch = position.pitch;
      }
      last_position_ = position;
      ++position_packets_;
      result.teleported = true;
      if (!send_packet(*transport_, threshold_, kSbPlayAcceptTeleportation,
                       [id = position.teleport_id](Writer& reply) { reply.varint(id); })) {
        error_ = "stream: write failed accepting a teleport";
        alive_ = false;
        break;
      }
    } else if (packet.id == kCbPlayBatchStart) {
      // The batch's own count arrives with its end; nothing to do here.
    } else if (packet.id == kCbPlayBatchFinished) {
      Reader reader(packet.body);
      uint32_t count = 0;
      if (!reader.varint(&count)) {
        error_ = "stream: Chunk Batch Finished is truncated";
        alive_ = false;
        break;
      }
      ++result.batches;
      ++batches_finished_;
      // Vanilla acknowledges every batch so the server can pace generation; ours
      // ignores it, and a vanilla server would otherwise throttle us.
      if (!send_packet(*transport_, threshold_, kSbPlayChunkBatch,
                       [](Writer& reply) { reply.f32(8.0f); })) {
        error_ = "stream: write failed acknowledging a chunk batch";
        alive_ = false;
        break;
      }
    } else if (packet.id == kCbPlayDisconnect) {
      Reader reader(packet.body);
      std::string reason;
      if (reader.string(&reason) && !reason.empty())
        error_ = "server disconnected the client: " + reason;
      else
        error_ = "server disconnected the client";
      alive_ = false;
      result.closed = true;
      close();
      break;
    } else if (packet.id == kCbPlayAddEntity) {
      // ClientboundAddEntityPacket, in this server's own layout (see
      // entity_store.h): the pairing burst that starts a tracked relationship.
      Entity entity;
      if (!decode_add_entity(packet.body, &entity, &read_error)) {
        error_ = "stream: " + read_error;
        alive_ = false;
        break;
      }
      // A re-pair of an id already held is not a second spawn: the burst is sent
      // again after a visibility gap, and the store replaces the entry.
      if (entities_.add(entity))
        ++entity_spawns_;
    } else if (packet.id == kCbPlayEntitySync) {
      EntitySync sync;
      if (!decode_entity_sync(packet.body, &sync, &read_error)) {
        error_ = "stream: " + read_error;
        alive_ = false;
        break;
      }
      // An id this client never paired with can still be synced to it for a tick
      // (the relay's own ordering); vanilla drops it the same way.
      if (entities_.sync_position(sync))
        ++entity_moves_;
    } else if (packet.id == kCbPlayRemoveEntities) {
      std::vector<int> ids;
      if (!decode_remove_entities(packet.body, &ids, &read_error)) {
        error_ = "stream: " + read_error;
        alive_ = false;
        break;
      }
      for (int id : ids) {
        if (entities_.remove(id))
          ++entity_removals_;
      }
    } else if (packet.id == kCbPlayTakeItemEntity) {
      // Take Item Entity: [item entity id][collector id][amount]. Only the first
      // matters here: the item entity is gone from the world, so the client's
      // copy of it goes too. The count is not modelled.
      Reader reader(packet.body);
      uint32_t item = 0;
      if (!reader.varint(&item)) {
        error_ = "stream: Take Item Entity is truncated";
        alive_ = false;
        break;
      }
      if (entities_.remove(static_cast<int>(item)))
        ++entity_removals_;
    } else if (packet.id == kCbPlayContainerContent) {
      // The whole player menu: 46 menu slots and the carried stack when the
      // window is 0. Another window's content is decoded and dropped by the
      // reader, which keeps the window id so a slot update for it is dropped
      // too.
      if (!read_container_content(packet.body, &inventory_, &read_error, &container_)) {
        error_ = "stream: " + read_error;
        alive_ = false;
        break;
      }
      ++result.inventory_packets;
    } else if (packet.id == kCbPlayOpenScreen) {
      // A block menu over the player menu: a chest, a furnace, an anvil. Its
      // title comes from the component open_screen carries, and the content
      // packet that follows fills its slots.
      if (!read_open_screen(packet.body, &container_, &read_error)) {
        error_ = "stream: " + read_error;
        alive_ = false;
        break;
      }
      ++windows_opened_;
      ++result.windows_opened;
      ++result.inventory_packets;
    } else if (packet.id == kCbPlayContainerClose) {
      const int open_before = container_.window;
      if (!read_container_close(packet.body, &container_, &read_error)) {
        error_ = "stream: " + read_error;
        alive_ = false;
        break;
      }
      if (container_.window != open_before) {
        ++windows_closed_;
        ++result.windows_closed;
      }
    } else if (packet.id == kCbPlayContainerSlot) {
      if (!read_container_slot(packet.body, &inventory_, &read_error, &container_)) {
        error_ = "stream: " + read_error;
        alive_ = false;
        break;
      }
      ++result.inventory_packets;
    } else if (packet.id == kCbPlayContainerData) {
      // The menu's data slots: the furnace family's four timers, brewing's two,
      // the stonecutter's selection. No stacks are involved, so a refused slot
      // number is the only way this can fail.
      if (!read_container_data(packet.body, &container_, &read_error)) {
        error_ = "stream: " + read_error;
        alive_ = false;
        break;
      }
      ++result.inventory_packets;
    } else if (packet.id == kCbPlayCursorItem) {
      // The menu's cursor has no window id: it is the player's one cursor. It
      // belongs to the open block menu, or to the player inventory when no block
      // menu is open. The server refuses a click whose cursor disagrees, so the
      // copy a click sends back has to follow every one of these packets.
      ContainerWindow cursor;
      if (!read_cursor_item(packet.body, &cursor, &read_error)) {
        error_ = "stream: " + read_error;
        alive_ = false;
        break;
      }
      container_.carried = cursor.carried;
      inventory_.carried = cursor.carried;
      ++result.inventory_packets;
    } else if (packet.id == kCbPlaySetHealth) {
      if (!parse_health(packet.body, &vitals_, &read_error)) {
        error_ = "stream: " + read_error;
        alive_ = false;
        break;
      }
      ++result.vitals_packets;
    } else if (packet.id == kCbPlaySetExperience) {
      if (!parse_experience(packet.body, &vitals_, &read_error)) {
        error_ = "stream: " + read_error;
        alive_ = false;
        break;
      }
      ++result.vitals_packets;
    } else if (packet.id == kCbPlaySetEntityData) {
      // A framed packet whose body is metadata entries with type-dependent
      // lengths: skipping it cannot misalign the stream, and nothing in this
      // slice reads an entity's synched values. Counted so a test can see the
      // pairing burst's other half arrive.
      ++entity_data_;
    } else {
      // Join Game and chat packets are not this client's business yet (14C
      // owns the chat half); they
      // are counted so a test can see the session is being read, not skipped.
      ++ignored_packets_;
    }

    if (budget_ms > 0) {
      const double elapsed = std::chrono::duration<double, std::milli>(
                                 std::chrono::steady_clock::now() - started)
                                 .count();
      if (elapsed >= budget_ms)
        break;
    }
  }

  if (dirty->size() > 1) {
    std::sort(dirty->begin(), dirty->end());
    dirty->erase(std::unique(dirty->begin(), dirty->end()), dirty->end());
  }
  return result;
}

bool LiveSession::readable() const {
  return connection_ && connection_->wait_readable(0);
}

bool LiveSession::wait_readable(int timeout_ms) const {
  return connection_ && connection_->wait_readable(timeout_ms);
}

bool LiveSession::send_position(double x, double y, double z, bool on_ground) {
  if (!alive_ || !connection_)
    return false;
  if (!send_packet(*transport_, threshold_, kSbPlayMovePosition, [&](Writer& packet) {
        packet.f64(x);
        packet.f64(y);
        packet.f64(z);
        packet.u8(on_ground ? 1 : 0);
      })) {
    error_ = "stream: write failed sending movement";
    alive_ = false;
    return false;
  }
  ++positions_sent_;
  return true;
}

bool LiveSession::send_chat(const std::string& message) {
  if (!alive_ || !connection_)
    return false;
  // The server bounds both chat and command strings at 256 characters and drops
  // anything longer, so say so here rather than send a packet it will ignore.
  if (message.size() > 256) {
    error_ = "stream: chat message is over 256 bytes";
    return false;
  }
  if (!send_packet(*transport_, threshold_, kSbPlayChat, [&](Writer& packet) {
        packet.string(message);
      })) {
    error_ = "stream: write failed sending chat";
    alive_ = false;
    return false;
  }
  return true;
}

namespace {

// The wire's packed block position: 26 bits of x, 26 of z, 12 of y.
int64_t pack_block_pos(int x, int y, int z) {
  return ((static_cast<int64_t>(x) & 0x3FFFFFF) << 38) |
         ((static_cast<int64_t>(z) & 0x3FFFFFF) << 12) |
         (static_cast<int64_t>(y) & 0xFFF);
}

} // namespace

bool LiveSession::dig(int action, int x, int y, int z, int face) {
  if (!alive_ || !connection_)
    return false;
  const uint32_t sequence = static_cast<uint32_t>(next_sequence_++);
  if (!send_packet(*transport_, threshold_, kSbPlayAction, [&](Writer& packet) {
        packet.varint(static_cast<uint32_t>(action));
        packet.i64(pack_block_pos(x, y, z));
        packet.u8(static_cast<uint8_t>(face));
        packet.varint(sequence);
      })) {
    error_ = "stream: write failed sending a dig";
    alive_ = false;
    return false;
  }
  return true;
}

bool LiveSession::place_block(int x, int y, int z, int face, const double cursor[3]) {
  if (!alive_ || !connection_)
    return false;
  const uint32_t sequence = static_cast<uint32_t>(next_sequence_++);
  if (!send_packet(*transport_, threshold_, kSbPlayUseItemOn, [&](Writer& packet) {
        packet.varint(0); // hand: main hand
        packet.i64(pack_block_pos(x, y, z));
        packet.varint(static_cast<uint32_t>(face));
        packet.f32(static_cast<float>(cursor[0]));
        packet.f32(static_cast<float>(cursor[1]));
        packet.f32(static_cast<float>(cursor[2]));
        packet.u8(0); // inside block
        packet.u8(0); // world border hit
        packet.varint(sequence);
      })) {
    error_ = "stream: write failed sending a placement";
    alive_ = false;
    return false;
  }
  return true;
}

bool LiveSession::set_creative_slot(int hotbar_slot, int item_id, int count) {
  if (!alive_ || !connection_)
    return false;
  if (hotbar_slot < 0 || hotbar_slot >= 9 || item_id < 0 || count <= 0)
    return false;
  mc::world::ItemStack stack;
  stack.item = item_id;
  stack.count = count;
  // The player menu's hotbar slots are 36..44; the server maps them back to
  // inventory slots 0..8 (world/inventory.h).
  if (!send_packet(*transport_, threshold_, kSbPlayCreativeSlot, [&](Writer& packet) {
        packet.u16(static_cast<uint16_t>(36 + hotbar_slot));
        mc::world::write_item_stack(packet, stack);
      })) {
    error_ = "stream: write failed writing a creative slot";
    alive_ = false;
    return false;
  }
  return true;
}

bool LiveSession::close_container() {
  if (!alive_ || !connection_ || !container_.open())
    return false;
  const int window = container_.window;
  if (!send_packet(*transport_, threshold_, kSbPlayCloseWindow,
                   [&](Writer& packet) { packet.varint(static_cast<uint32_t>(window)); })) {
    error_ = "stream: write failed closing the container";
    alive_ = false;
    return false;
  }
  container_.clear();
  return true;
}

void LiveSession::set_air(int air, int max_air) {
  vitals_.max_air = std::clamp(max_air, 1, 300);
  vitals_.air = std::clamp(air, 0, vitals_.max_air);
}

bool LiveSession::click_player_slot(int slot, int button, int click_type) {
  if (!alive_ || !connection_ || container_.open())
    return false;
  if (slot < -999 || slot >= kPlayerMenuSlots)
    return false;
  if (click_type == kClickPickup && button != 0 && button != 1)
    return false;
  const std::vector<std::uint8_t> body =
      write_container_click(0, inventory_.state_id, slot, button, click_type,
                            inventory_.carried, {});
  if (!send_packet(*transport_, threshold_, kSbPlayContainerClick,
                   [&body](Writer& packet) { packet.bytes(body); })) {
    error_ = "stream: write failed clicking the player inventory";
    alive_ = false;
    return false;
  }
  return true;
}

bool LiveSession::click_container_slot(int slot, int button, int click_type) {
  if (!alive_ || !connection_ || !container_.open())
    return false;
  // What the click is predicted to leave behind, which the server parses and
  // then ignores in favour of its own result: PICKUP takes the slot's stack onto
  // an empty cursor, or puts the cursor's stack into an empty slot, and
  // QUICK_MOVE empties the slot. A merge of two non-empty stacks is not
  // predicted, and neither is anything a drag or a gather will do — what those
  // leave behind is the server's answer, which its slot updates state. The
  // cursor itself is checked by the server, so it is the stack the window's
  // content or cursor packet last gave.
  const ItemStack carried = container_.carried;
  std::vector<std::pair<int, ItemStack>> changed;
  if (slot >= 0 && slot < static_cast<int>(container_.slots.size())) {
    const ItemStack& in_slot = container_.slots[static_cast<std::size_t>(slot)];
    if (click_type == kClickPickup) {
      if (carried.empty() && !in_slot.empty())
        changed.emplace_back(slot, ItemStack{});
      else if (!carried.empty() && in_slot.empty())
        changed.emplace_back(slot, carried);
    } else if (click_type == kClickQuickMove && !in_slot.empty()) {
      changed.emplace_back(slot, ItemStack{});
    }
  }
  const std::vector<std::uint8_t> body =
      write_container_click(container_.window, container_.state_id, slot, button, click_type,
                            carried, changed);
  if (!send_packet(*transport_, threshold_, kSbPlayContainerClick,
                   [&body](Writer& packet) { packet.bytes(body); })) {
    error_ = "stream: write failed clicking a container slot";
    alive_ = false;
    return false;
  }
  return true;
}

bool LiveSession::begin_drag(int kind) {
  drag_kind_ = -1;
  if (kind != kDragLeft && kind != kDragRight && kind != kDragMiddle)
    return false;
  // The start and the end name no slot (vanilla sends -999 for them); only a
  // sweep names the slot it swept.
  if (!click_container_slot(-999, drag_button(kind, kDragStart), kClickQuickCraft))
    return false;
  drag_kind_ = kind;
  return true;
}

bool LiveSession::drag_over(int slot) {
  if (drag_kind_ < 0)
    return false;
  return click_container_slot(slot, drag_button(drag_kind_, kDragSweep), kClickQuickCraft);
}

bool LiveSession::end_drag() {
  if (drag_kind_ < 0)
    return false;
  const int kind = drag_kind_;
  drag_kind_ = -1;
  return click_container_slot(-999, drag_button(kind, kDragEnd), kClickQuickCraft);
}

bool LiveSession::gather_from_slot(int slot) {
  return click_container_slot(slot, 0, kClickPickupAll);
}

bool LiveSession::set_held_slot(int hotbar_slot) {
  if (!alive_ || !connection_)
    return false;
  if (hotbar_slot < 0 || hotbar_slot >= 9)
    return false;
  if (!send_packet(*transport_, threshold_, kSbPlayCarriedItem, [&](Writer& packet) {
        packet.u16(static_cast<uint16_t>(hotbar_slot));
      })) {
    error_ = "stream: write failed selecting a hotbar slot";
    alive_ = false;
    return false;
  }
  // The selection is the client's own until the server answers a mutation; no
  // packet carries the held slot back, so it is kept here.
  inventory_.held_slot = hotbar_slot;
  return true;
}

} // namespace mc::client
