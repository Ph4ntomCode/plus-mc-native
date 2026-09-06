// SPDX-License-Identifier: GPL-3.0-or-later
#include "server/session.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "core/log.h"
#include "net/byte_buffer.h"
#include "protocol/framing.h"
#include "protocol/ids.h"
#include "server/status.h"

namespace mc::server {

namespace {

using namespace mc::protocol; // packet id constants

void send_disconnect_json(mc::net::Connection& conn, int threshold, const std::string& reason);

// ---------------------------------------------------------------------------
// Global player registry (interim single-machine broadcast).
// ---------------------------------------------------------------------------
struct Player {
  mc::net::Connection* conn = nullptr;
  std::string name;
  uint8_t uuid[16]{};
  int threshold = -1; // this player's compression threshold
};

std::mutex g_players_mutex;
std::vector<Player> g_players;

// Serializes writes on every socket so broadcasts/keep-alives cannot interleave
// frames on the same connection. (Per-connection locks arrive with the async
// networking phase.)
std::mutex g_write_mutex;

std::atomic<int64_t> g_next_entity_id{1};

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

std::string offline_uuid(const std::string& name) {
  // Deterministic offline uuid. (Vanilla uses UUID v3 over MD5; we use FNV-1a —
  // any uuid is acceptable offline, the client does not validate it.)
  std::string base = "OfflinePlayer:" + name;
  uint64_t h = 1469598103934665603ULL;
  for (char ch : base) {
    h ^= static_cast<unsigned char>(ch);
    h *= 1099511628211ULL;
  }
  uint8_t out[16];
  for (int i = 0; i < 8; ++i)
    out[i] = static_cast<uint8_t>(h >> (8 * i));
  for (int i = 0; i < 8; ++i)
    out[8 + i] = static_cast<uint8_t>(
        static_cast<unsigned char>(base[static_cast<size_t>(i) % base.size()]));
  out[6] = static_cast<uint8_t>((out[6] & 0x0F) | 0x30); // version nibble 3
  out[8] = static_cast<uint8_t>((out[8] & 0x3F) | 0x80); // RFC 4122 variant
  return std::string(reinterpret_cast<const char*>(out), 16);
}

bool write(mc::net::Connection& conn, int threshold, const std::vector<uint8_t>& payload) {
  std::lock_guard<std::mutex> lock(g_write_mutex);
  return mc::protocol::write_frame(conn, threshold, payload);
}

std::string json_escape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  static constexpr char kHex[] = "0123456789abcdef";
  for (char ch : s) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(static_cast<char>(c));
    } else if (c < 0x20) {
      out += "\\u00";
      out.push_back(kHex[c >> 4]);
      out.push_back(kHex[c & 0xF]);
    } else {
      out.push_back(static_cast<char>(c));
    }
  }
  return out;
}

void send_disconnect_json(mc::net::Connection& conn, int threshold, const std::string& reason) {
  // Only used in states where the disconnect packet id is 0x00 (login; status is
  // handled elsewhere). Reason is a JSON text component.
  mc::net::Writer payload;
  payload.varint(0x00);
  payload.string("{\"text\":\"" + json_escape(reason) + "\"}");
  write(conn, threshold, std::move(payload).take());
}

// ---------------------------------------------------------------------------
// Login (offline mode)
// ---------------------------------------------------------------------------

// Reads Login Start and answers with Set Compression (when enabled) + Login
// Success, then waits for Login Acknowledged. On success fills `name`/`uuid`
// (uuid is our offline-derived identity) and returns true.
bool run_login(mc::net::Connection& conn, int threshold, std::string* name, uint8_t uuid[16]) {
  auto frame = mc::protocol::read_frame(conn, -1);
  if (!frame)
    return false;
  mc::net::Reader r(*frame);
  uint32_t id = 0;
  if (!r.varint(&id) || id != kLoginStartId || !r.string(name)) {
    log::debug("login: malformed login start");
    return false;
  }
  if (name->empty() || name->size() > 16) {
    log::debug("login: bad name length");
    return false;
  }
  std::string uuid_str = offline_uuid(*name);
  std::memcpy(uuid, uuid_str.data(), 16);
  log::info("login: ", *name, " (offline)");

  if (threshold >= 0) {
    mc::net::Writer comp;
    comp.varint(kLoginSetCompressionId);
    comp.varint(static_cast<uint32_t>(threshold));
    if (!write(conn, -1, std::move(comp).take()))
      return false;
    // Both directions now use the compressed frame format.
  }

  // Login Success: profile (uuid + name + 0 properties) + session id.
  uint8_t session_id[16];
  static std::atomic<uint64_t> g_session_counter{0};
  const uint64_t s = g_session_counter.fetch_add(1);
  for (int i = 0; i < 16; ++i)
    session_id[i] = static_cast<uint8_t>(s >> (8 * (i % 8)));

  mc::net::Writer ok;
  ok.varint(kLoginSuccessId);
  ok.bytes(uuid, 16);
  ok.string(*name);
  ok.varint(0); // profile properties
  ok.bytes(session_id, 16);
  if (!write(conn, threshold, std::move(ok).take()))
    return false;

  while (true) {
    auto ack = mc::protocol::read_frame(conn, threshold);
    if (!ack) {
      log::debug("login: read failed while awaiting login acknowledged");
      return false;
    }
    mc::net::Reader ar(*ack);
    uint32_t aid = 0;
    if (!ar.varint(&aid))
      return false;
    if (aid == kLoginAcknowledgedId)
      return true;
    log::debug("login: ignoring serverbound id ", aid, " before acknowledgement");
  }
}

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

void send_config_registry_data(
    mc::net::Connection& conn, int threshold,
    const std::vector<std::pair<std::string, std::vector<std::string>>>& registries) {
  for (const auto& [rid, entries] : registries) {
    mc::net::Writer p;
    p.varint(kConfigRegistryDataId);
    p.string(rid);
    p.varint(static_cast<uint32_t>(entries.size()));
    for (const auto& entry : entries) {
      p.string(entry);
      p.u8(0x00); // optional NBT absent: client sources data from known packs
    }
    if (!write(conn, threshold, std::move(p).take())) {
      log::debug("config: write failed mid-registry-data");
      return;
    }
  }
}

// Sends the full configuration payload and returns true once the client has
// acknowledged Finish Configuration (connection then in Play state).
bool run_configuration(mc::net::Connection& conn, int threshold, const SessionSettings& settings) {
  const auto& cc = settings.client_config;
  if (!cc.ok()) {
    send_disconnect_json(conn, threshold, "server has no client config assets for its version");
    return false;
  }

  // Server brand plugin message.
  {
    mc::net::Writer p;
    p.varint(kConfigPluginMessageId);
    p.string("minecraft:brand");
    const std::string brand = "plusmc";
    p.bytes(reinterpret_cast<const uint8_t*>(brand.data()), brand.size());
    if (!write(conn, threshold, std::move(p).take()))
      return false;
  }
  // Feature flags: vanilla feature set.
  {
    mc::net::Writer p;
    p.varint(kConfigFeatureFlagsId);
    p.varint(1);
    p.string("minecraft:vanilla");
    if (!write(conn, threshold, std::move(p).take()))
      return false;
  }
  // Known packs negotiation: advertise minecraft:core/<version> and wait for the
  // client's response before sending registry listings (mirrors vanilla).
  {
    mc::net::Writer p;
    p.varint(kConfigKnownPacksCbId);
    p.varint(1);
    p.string("minecraft");
    p.string("core");
    p.string(cc.version);
    if (!write(conn, threshold, std::move(p).take()))
      return false;
  }

  bool packs_seen = false;
  while (!packs_seen) {
    auto frame = mc::protocol::read_frame(conn, threshold);
    if (!frame)
      return false;
    mc::net::Reader r(*frame);
    uint32_t id = 0;
    if (!r.varint(&id))
      return false;
    switch (id) {
    case kConfigKnownPacksId:
      packs_seen = true;
      break;
    case kConfigClientInformationId:
      break; // a real client sends this on entering configuration; ignore body
    default:
      break;
    }
  }

  send_config_registry_data(conn, threshold, cc.registries);

  if (!cc.tags.empty()) {
    mc::net::Writer p;
    p.varint(kConfigTagsId);
    p.bytes(cc.tags);
    if (!write(conn, threshold, std::move(p).take()))
      return false;
  }

  {
    mc::net::Writer p;
    p.varint(kConfigFinishId);
    if (!write(conn, threshold, std::move(p).take()))
      return false;
  }
  while (true) {
    auto frame = mc::protocol::read_frame(conn, threshold);
    if (!frame)
      return false;
    mc::net::Reader r(*frame);
    uint32_t id = 0;
    if (!r.varint(&id))
      return false;
    if (id == kConfigAckFinishId)
      return true;
    log::debug("configuration: ignoring serverbound id ", id);
  }
}

// ---------------------------------------------------------------------------
// Play (minimal)
// ---------------------------------------------------------------------------

void broadcast_system_chat(const std::string& rendered);

bool run_play(mc::net::Connection& conn, int threshold, const SessionSettings& settings,
              const std::string& name, const uint8_t uuid[16]) {
  const auto& cc = settings.client_config;
  const int32_t entity_id = static_cast<int32_t>(g_next_entity_id.fetch_add(1));

  Player me{&conn, name, {}, threshold};
  std::memcpy(me.uuid, uuid, 16);
  {
    std::lock_guard<std::mutex> lock(g_players_mutex);
    g_players.push_back(me);
  }
  auto unregister = [&] {
    std::lock_guard<std::mutex> lock(g_players_mutex);
    for (size_t i = 0; i < g_players.size(); ++i) {
      if (g_players[i].conn == &conn) {
        g_players.erase(g_players.begin() + static_cast<ptrdiff_t>(i));
        break;
      }
    }
  };

  auto entry_index = [&](const std::string& rid, const std::string& entry) -> int {
    for (const auto& [id, entries] : cc.registries) {
      if (id != rid)
        continue;
      for (size_t i = 0; i < entries.size(); ++i)
        if (entries[i] == entry)
          return static_cast<int>(i);
    }
    return -1;
  };
  const int dim_type_id = entry_index("minecraft:dimension_type", "minecraft:overworld");

  // Join Game (play "login" packet).
  {
    mc::net::Writer p;
    p.varint(kPlayJoinGameId);
    p.u32(static_cast<uint32_t>(entity_id));
    p.u8(0);     // hardcore
    p.varint(3); // dimension names (order matches vanilla's registry order)
    p.string("minecraft:overworld");
    p.string("minecraft:the_nether");
    p.string("minecraft:the_end");
    p.varint(static_cast<uint32_t>(settings.max_players));
    p.varint(static_cast<uint32_t>(settings.view_distance));
    p.varint(static_cast<uint32_t>(settings.simulation_distance));
    p.u8(0); // reduced debug info
    p.u8(1); // enable respawn screen
    p.u8(0); // do limited crafting
    p.varint(static_cast<uint32_t>(dim_type_id < 0 ? 0 : dim_type_id));
    p.string("minecraft:overworld");
    p.i64(0); // hashed seed
    p.u8(static_cast<uint8_t>(settings.gamemode));
    p.u8(0xFF);   // previous gamemode: -1 (undefined)
    p.u8(0);      // is debug
    p.u8(1);      // is flat (void world)
    p.u8(0);      // has death location
    p.varint(0);  // portal cooldown
    p.varint(63); // sea level
    p.u8(0);      // online mode
    p.u8(0);      // enforces secure chat
    if (!write(conn, threshold, std::move(p).take()))
      return false;
  }

  // Set Default Spawn Position. 776 schema (RespawnData): global position
  // (dimension + packed xyz) + yaw + pitch — cross-checked against a real
  // vanilla 26.2 capture (37-byte body).
  {
    mc::net::Writer p;
    p.varint(kPlaySetDefaultSpawnId);
    p.string("minecraft:overworld");
    const int64_t x = static_cast<int64_t>(settings.spawn_x);
    const int64_t y = static_cast<int64_t>(settings.spawn_y);
    const int64_t z = static_cast<int64_t>(settings.spawn_z);
    const uint64_t packed = (static_cast<uint64_t>(x & 0x3FFFFFF) << 38) |
                            (static_cast<uint64_t>(z & 0x3FFFFFF) << 12) |
                            (static_cast<uint64_t>(y & 0xFFF));
    p.u64(packed);
    p.f32(0.0f); // yaw
    p.f32(0.0f); // pitch
    if (!write(conn, threshold, std::move(p).take()))
      return false;
  }

  // Player Abilities.
  {
    mc::net::Writer p;
    p.varint(kPlayPlayerAbilitiesId);
    p.u8(settings.gamemode == 1 ? 0x05 : 0x00); // creative: invulnerable|allow flying
    p.f32(0.05f);
    p.f32(0.1f);
    if (!write(conn, threshold, std::move(p).take()))
      return false;
  }

  // Game Event: change game mode.
  {
    mc::net::Writer p;
    p.varint(kPlayGameEventId);
    p.u8(3);
    p.f32(static_cast<float>(settings.gamemode));
    if (!write(conn, threshold, std::move(p).take()))
      return false;
  }

  // Set Center Chunk.
  {
    mc::net::Writer p;
    p.varint(kPlaySetCenterChunkId);
    p.varint(static_cast<uint32_t>(static_cast<int>(settings.spawn_x) >> 4));
    p.varint(static_cast<uint32_t>(static_cast<int>(settings.spawn_z) >> 4));
    if (!write(conn, threshold, std::move(p).take()))
      return false;
  }

  // Synchronize Player Position (teleport to spawn).
  {
    mc::net::Writer p;
    p.varint(kPlayPlayerPositionId);
    p.varint(0); // teleport id
    p.f64(settings.spawn_x);
    p.f64(settings.spawn_y);
    p.f64(settings.spawn_z);
    p.f64(0);
    p.f64(0);
    p.f64(0);
    p.f32(0);
    p.f32(0);
    p.u32(0); // relative flags: u32 bitfield in 776 (PositionUpdateRelatives)
    if (!write(conn, threshold, std::move(p).take()))
      return false;
  }

  log::info(name, " joined the game (entity ", entity_id, ")");

  bool running = true;
  while (running) {
    auto frame = mc::protocol::read_frame(conn, threshold);
    if (!frame) {
      log::info(name, " disconnected");
      break;
    }
    mc::net::Reader r(*frame);
    uint32_t id = 0;
    if (!r.varint(&id))
      break;
    switch (id) {
    case kPlayChatMessageId: {
      std::string msg;
      if (!r.string(&msg))
        break;
      log::info("<", name, "> ", msg);
      broadcast_system_chat("<" + name + "> " + msg);
      break;
    }
    case kPlayMovePosId:
    case kPlayMovePosRotId:
    case kPlayMoveRotId:
    case kPlayMoveStatusOnlyId:
    case kPlayAcceptTeleportId:
    case kPlayKeepAliveId:
    case kPlayClientTickEndId:
    case kPlayPlayerLoadedId:
    case kPlayClientInfoId:
      break; // accepted & ignored (void world: nothing to validate against)
    case kPlayPingRequestId: {
      mc::net::Reader rr(*frame);
      uint32_t ignored = 0;
      rr.varint(&ignored);
      std::vector<uint8_t> rest;
      rr.rest(&rest);
      mc::net::Writer out;
      out.varint(kPlayPongCbId);
      out.bytes(rest);
      if (!write(conn, threshold, std::move(out).take()))
        return false;
      break;
    }
    default:
      log::debug("play: unhandled serverbound id 0x", id);
      break;
    }
  }

  unregister();
  return true;
}

void broadcast_system_chat(const std::string& rendered) {
  mc::net::Writer p;
  p.varint(kPlaySystemChatId);
  p.string("{\"text\":\"" + json_escape(rendered) + "\"}");
  p.u8(0); // chat, not actionbar
  std::vector<uint8_t> payload = std::move(p).take();

  std::lock_guard<std::mutex> write_lock(g_write_mutex);
  std::lock_guard<std::mutex> players_lock(g_players_mutex);
  for (const auto& player : g_players)
    mc::protocol::write_frame(*player.conn, player.threshold, payload);
}

} // namespace

void serve_connection(mc::net::Connection& conn, const SessionSettings& settings) {
  // ---- Handshake ----
  auto frame = mc::protocol::read_frame(conn, -1);
  if (!frame)
    return;
  mc::net::Reader r(*frame);
  uint32_t id = 0, protocol = 0, next = 0;
  std::string address;
  uint16_t port = 0;
  if (!r.varint(&id) || id != kHandshakeId || !r.varint(&protocol) || !r.string(&address) ||
      !r.u16(&port) || !r.varint(&next)) {
    log::debug("session: malformed handshake");
    return;
  }
  log::debug("handshake: protocol=", protocol, " addr=", address, " next=", next);

  switch (static_cast<protocol::State>(next)) {
  case protocol::State::Status: {
    StatusInfo info{settings.version_name, settings.protocol, settings.motd, settings.max_players,
                    0};
    run_status_exchange(conn, info);
    return;
  }
  case protocol::State::Login: {
    if (protocol != static_cast<uint32_t>(settings.protocol)) {
      send_disconnect_json(conn, -1, "unsupported protocol version " + std::to_string(protocol));
      return;
    }
    const int threshold = settings.compression_threshold;
    std::string name;
    uint8_t uuid[16]{};
    if (!run_login(conn, threshold, &name, uuid))
      return;
    if (!run_configuration(conn, threshold, settings))
      return;
    run_play(conn, threshold, settings, name, uuid);
    return;
  }
  default:
    log::debug("session: unhandled next state ", next);
    return;
  }
}

} // namespace mc::server
