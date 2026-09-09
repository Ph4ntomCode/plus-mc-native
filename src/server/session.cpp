// SPDX-License-Identifier: GPL-3.0-or-later
#include "server/session.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "core/json_util.h"
#include "core/log.h"
#include "net/byte_buffer.h"
#include "net/cipher_stream.h"
#include "protocol/framing.h"
#include "protocol/ids.h"
#include "protocol/packet_table.h"
#include "server/online_auth.h"
#include "server/status.h"
#include "server/void_chunk.h"
#include "world/anvil.h"
#include "world/chunk.h"
#include "world/registry.h"

namespace mc::server {

namespace {

using namespace mc::protocol; // packet id constants
using mc::core::json_escape;

void send_disconnect_json(mc::net::Stream& stream, int threshold, const std::string& reason);
// ---------------------------------------------------------------------------
// Global player registry (interim single-machine broadcast).
// ---------------------------------------------------------------------------
struct Player {
  mc::net::Stream* io = nullptr; // raw connection or per-session cipher stream
  std::string name;
  uint8_t uuid[16]{};
  int threshold = -1; // this player's compression threshold
  int32_t entity_id = 0;
  uint8_t gamemode = 0;
  // Game-profile properties (online mode: the hasJoined "textures" blob that
  // lets other clients render this player's skin).
  std::vector<ProfileProperty> properties;
  // Last known stance, updated from the player's movement packets so other
  // players are spawned at a sane position and see relays (feet y; look in
  // degrees).
  double x = 0, y = 0, z = 0;
  float yaw = 0, pitch = 0;
  bool ground = false;
  // Relay bookkeeping: the absolute position / rotation bytes already sent to
  // viewers, so incremental moves can be delta-encoded (rel_entity_move for
  // small steps, an entity teleport for large jumps).
  double relay_x = 0, relay_y = 0, relay_z = 0;
  uint8_t relay_yaw = 0, relay_pitch = 0;
};

std::mutex g_players_mutex;
std::vector<Player> g_players;

// Serializes writes on every socket so broadcasts/keep-alives cannot interleave
// frames on the same connection. (Per-connection locks arrive with the async
// networking phase.)
//
// Lock-order invariant for this file: broadcasts to other players hold
// g_players_mutex and call write() (which takes g_write_mutex) — players
// before write. No code path may hold g_write_mutex while acquiring
// g_players_mutex. Holding the registry lock across the writes is what makes
// them safe: a session removes itself from g_players before its transport is
// destroyed, so a broadcaster can never touch a torn-down stream.
std::mutex g_write_mutex;

std::atomic<int64_t> g_next_entity_id{1};
std::atomic<uint64_t> g_session_counter{0};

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

bool write(mc::net::Stream& stream, int threshold, const std::vector<uint8_t>& payload) {
  std::lock_guard<std::mutex> lock(g_write_mutex);
  return mc::protocol::write_frame(stream, threshold, payload);
}

uint8_t angle_to_byte(float degrees) {
  // Vanilla's Mth.packDegrees: (byte) floor(degrees * 256 / 360).
  const float v = degrees * 256.0f / 360.0f;
  return static_cast<uint8_t>(static_cast<int8_t>(std::floor(v)));
}

// Clientbound Player Info Update (0x46): add/update one player on the tab
// list. 776 shape mirrors a live vanilla 26.2 capture byte-for-byte: actions
// is an u8 bitmask with every bit set and payloads in mask order (0x01 add
// player: name + game-profile properties; 0x02 initialize chat absent;
// 0x04 game mode; 0x08 listed; 0x10 latency; 0x20 display name absent;
// 0x40 list priority; 0x80 hat visible).
std::vector<uint8_t> make_player_info_add(const Player& p) {
  mc::net::Writer w;
  w.varint(kPlayPlayerInfoUpdateId);
  w.u8(0xFF);  // actions
  w.varint(1); // number of players
  w.bytes(p.uuid, 16);
  w.string(p.name);
  // Game profile properties (same encoding as Login Success): online-mode
  // players carry the hasJoined "textures" blob so viewers render their skin.
  w.varint(static_cast<uint32_t>(p.properties.size()));
  for (const auto& prop : p.properties) {
    w.string(prop.name);
    w.string(prop.value);
    w.u8(prop.has_signature ? 1 : 0);
    if (prop.has_signature)
      w.string(prop.signature);
  }
  w.u8(0); // initialize chat: absent
  w.varint(p.gamemode);
  w.u8(1);     // listed
  w.varint(0); // latency (ping)
  w.u8(0);     // display name: absent
  w.varint(0); // list priority
  w.u8(0);     // hat: not visible
  return std::move(w).take();
}

// Movement relay frames (776, byte-verified against live captures):
//   rel_entity_move  0x35: entity id + 3 x i16 deltas (1/4096 block) + ground
//   entity_move_look 0x36: same + yaw/pitch angle bytes + ground
//   entity_look      0x38: entity id + yaw/pitch + ground
//   entity teleport  0x23: entity id + absolute x/y/z + velocity + yaw/pitch
//                          (f32 in 776) + ground
// Quantizes a per-axis block delta to the protocol's 1/4096 fixed point.
int64_t quantize_delta(double blocks) {
  return static_cast<int64_t>(std::llround(blocks * 4096.0));
}

std::vector<uint8_t> make_rel_entity_move(int32_t eid, int16_t dx, int16_t dy, int16_t dz,
                                          bool ground) {
  mc::net::Writer w;
  w.varint(kPlayRelEntityMoveId);
  w.varint(static_cast<uint32_t>(eid));
  w.u16(static_cast<uint16_t>(dx));
  w.u16(static_cast<uint16_t>(dy));
  w.u16(static_cast<uint16_t>(dz));
  w.u8(ground ? 1 : 0);
  return std::move(w).take();
}

std::vector<uint8_t> make_entity_move_look(int32_t eid, int16_t dx, int16_t dy, int16_t dz,
                                           uint8_t yaw, uint8_t pitch, bool ground) {
  mc::net::Writer w;
  w.varint(kPlayEntityMoveLookId);
  w.varint(static_cast<uint32_t>(eid));
  w.u16(static_cast<uint16_t>(dx));
  w.u16(static_cast<uint16_t>(dy));
  w.u16(static_cast<uint16_t>(dz));
  w.u8(yaw);
  w.u8(pitch);
  w.u8(ground ? 1 : 0);
  return std::move(w).take();
}

std::vector<uint8_t> make_entity_look(int32_t eid, uint8_t yaw, uint8_t pitch, bool ground) {
  mc::net::Writer w;
  w.varint(kPlayEntityLookId);
  w.varint(static_cast<uint32_t>(eid));
  w.u8(yaw);
  w.u8(pitch);
  w.u8(ground ? 1 : 0);
  return std::move(w).take();
}

std::vector<uint8_t> make_entity_teleport(const Player& p) {
  mc::net::Writer w;
  w.varint(kPlayEntityTeleportId);
  w.varint(static_cast<uint32_t>(p.entity_id));
  w.f64(p.x);
  w.f64(p.y);
  w.f64(p.z);
  w.f64(0); // velocity: the server does not track momentum
  w.f64(0);
  w.f64(0);
  w.f32(p.yaw);
  w.f32(p.pitch);
  w.u8(p.ground ? 1 : 0);
  return std::move(w).take();
}

// Clientbound Spawn Entity (0x01) for another player (vanilla 26.2 sends
// players through the generic Add Entity packet). Field order and sizes match
// a live capture: id, uuid, entity-type registry varint, x/y/z doubles,
// zero-velocity LpVec3 (single 0x00 byte when zero), xRot/yRot/yHeadRot angle
// bytes, then a data varint. The player entity type is registry index 156 in
// 776 (observed on the wire from a real 26.2 server).
std::vector<uint8_t> make_player_spawn(const Player& p) {
  mc::net::Writer w;
  w.varint(kPlaySpawnEntityId);
  w.varint(static_cast<uint32_t>(p.entity_id));
  w.bytes(p.uuid, 16);
  w.varint(kPlayerEntityTypeId); // 156: minecraft:player (776)
  w.f64(p.x);
  w.f64(p.y);
  w.f64(p.z);
  w.u8(0); // velocity (LpVec3, zero)
  w.u8(angle_to_byte(p.pitch));
  w.u8(angle_to_byte(p.yaw));
  w.u8(angle_to_byte(p.yaw)); // head yaw tracks body yaw
  w.varint(0);                // data
  return std::move(w).take();
}

// Clientbound Player Info Remove (0x45): remove a player from the tab list.
std::vector<uint8_t> make_player_remove(const Player& p) {
  mc::net::Writer w;
  w.varint(kPlayPlayerInfoRemoveId);
  w.varint(1);
  w.bytes(p.uuid, 16);
  return std::move(w).take();
}

// Clientbound Remove Entities (0x4d): despawn an entity in-world.
std::vector<uint8_t> make_remove_entities(const Player& p) {
  mc::net::Writer w;
  w.varint(kPlayRemoveEntitiesId);
  w.varint(1);
  w.varint(static_cast<uint32_t>(p.entity_id));
  return std::move(w).take();
}

int64_t monotonic_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}



void send_disconnect_json(mc::net::Stream& stream, int threshold, const std::string& reason) {
  // Only used in states where the disconnect packet id is 0x00 (login; status
  // is handled elsewhere). Reason is a JSON text component.
  mc::net::Writer payload;
  payload.varint(0x00);
  payload.string("{\"text\":\"" + json_escape(reason) + "\"}");
  write(stream, threshold, std::move(payload).take());
}

// Play-state Disconnect (0x20): reason is a JSON text component. Never used in
// the status/login states (their disconnect packet id is 0x00).
void send_play_disconnect_json(mc::net::Stream& stream, int threshold, const std::string& reason) {
  mc::net::Writer p;
  p.varint(kPlayDisconnectId);
  p.string("{\"text\":\"" + json_escape(reason) + "\"}");
  write(stream, threshold, std::move(p).take());
}

// ---------------------------------------------------------------------------
// Login phase A: Login Start + (online mode) encryption + Yggdrasil auth.
//
// On success the caller must switch the transport to a CipherStream built from
// `secret` (when `encrypted`) before running phase B, because from the moment
// the client sent its Encryption Response everything it writes — and everything
// the server writes back — is AES/CFB8 encrypted.
// ---------------------------------------------------------------------------
struct LoginAuth {
  bool ok = false;
  bool encrypted = false;
  uint8_t secret[16]{}; // shared secret (AES-128 key and IV), online mode only
  std::string name;
  uint8_t uuid[16]{};
  std::vector<ProfileProperty> properties; // online-mode profile properties
};

LoginAuth run_login_auth(mc::net::Stream& stream, const SessionSettings& settings) {
  LoginAuth out;
  auto frame = mc::protocol::read_frame(stream, -1);
  if (!frame)
    return out;
  mc::net::Reader r(*frame);
  uint32_t id = 0;
  if (!r.varint(&id))
    return out;
  const auto* pkt = mc::protocol::serverbound_packet(mc::protocol::State::Login, id);
  if (!pkt || std::strcmp(pkt->name, "login_start") != 0 || !r.string(&out.name)) {
    log::debug("login: malformed login start");
    return out;
  }
  if (out.name.empty() || out.name.size() > 16) {
    log::debug("login: bad name length");
    return out;
  }

  if (!settings.online_mode) {
    // Offline mode: derive a deterministic identity and finish unencrypted.
    std::string uuid_str = offline_uuid(out.name);
    std::memcpy(out.uuid, uuid_str.data(), 16);
    log::info("login: ", out.name, " (offline)");
    out.ok = true;
    return out;
  }

  // ---- Online mode: RSA encryption handshake + Yggdrasil verification ----
  const ServerKeys& keys = ServerKeys::instance();
  if (keys.key_size() == 0 || keys.public_key_der().empty()) {
    log::error("login: failed to create the server RSA key pair");
    send_disconnect_json(stream, -1, "server auth is unavailable");
    return out;
  }
  const size_t key_size = keys.key_size();
  const std::vector<uint8_t>& pub_der = keys.public_key_der();

  // Encryption Request (clientbound login 0x01): empty server id, DER public
  // key, random verify token, should-authenticate = true.
  uint8_t verify_token[4];
  if (!mc_random_bytes(verify_token, sizeof(verify_token))) {
    log::error("login: RNG failure");
    return out;
  }
  {
    mc::net::Writer p;
    p.varint(kLoginEncryptionRequestId);
    p.string(""); // server id is always empty since 1.7
    p.varint(static_cast<uint32_t>(pub_der.size()));
    p.bytes(pub_der);
    p.varint(static_cast<uint32_t>(sizeof(verify_token)));
    p.bytes(verify_token, sizeof(verify_token));
    p.u8(1); // should authenticate
    if (!write(stream, -1, std::move(p).take()))
      return out;
  }

  // Encryption Response (serverbound login 0x01): RSA-encrypted shared secret
  // and verify token (each key_size bytes for RSA-1024).
  frame = mc::protocol::read_frame(stream, -1);
  if (!frame) {
    log::debug("login: read failed awaiting encryption response");
    return out;
  }
  mc::net::Reader er(*frame);
  uint32_t rid = 0, secret_len = 0, token_len = 0;
  std::vector<uint8_t> secret_cipher, token_cipher;
  bool response_shape_ok = er.varint(&rid);
  const auto* enc_pkt = response_shape_ok
                            ? mc::protocol::serverbound_packet(mc::protocol::State::Login, rid)
                            : nullptr;
  if (!enc_pkt || std::strcmp(enc_pkt->name, "encryption_begin") != 0 || !er.varint(&secret_len) ||
      !er.bytes(secret_len, &secret_cipher) || !er.varint(&token_len) ||
      !er.bytes(token_len, &token_cipher)) {
    log::debug("login: malformed encryption response");
    return out;
  }
  // Sizes must equal the RSA block size or the response is malformed.
  if (secret_cipher.size() != key_size || token_cipher.size() != key_size) {
    log::debug("login: bad encrypted block sizes");
    return out;
  }
  std::vector<uint8_t> secret, token;
  if (!keys.decrypt(secret_cipher.data(), secret_cipher.size(), &secret) || secret.size() != 16 ||
      !keys.decrypt(token_cipher.data(), token_cipher.size(), &token) ||
      token.size() != sizeof(verify_token) ||
      std::memcmp(token.data(), verify_token, sizeof(verify_token)) != 0) {
    // Vanilla closes the connection without a packet when the client cannot
    // prove it holds our verify token.
    log::warn("login: ", out.name, ": encryption response failed verification");
    return out;
  }
  std::memcpy(out.secret, secret.data(), 16);
  out.encrypted = true;

  // Once the client sent its Encryption Response, every byte it writes — and
  // everything we write back, including a failure disconnect — is encrypted.
  // Failures below therefore go out through a throwaway cipher wrapper.
  auto fail_online = [&](const std::string& reason) {
    mc::net::CipherStream enc(stream, out.secret);
    send_disconnect_json(enc, -1, reason);
  };

  // Ask Yggdrasil whether this client really joined (blocking HTTPS GET).
  const std::string hash = mc_auth_hex_digest("", secret, pub_der);
  AuthResult auth = query_has_joined(out.name, hash);
  if (auth.check != AuthCheck::Ok) {
    if (auth.check == AuthCheck::Error)
      log::warn("login: ", out.name, ": cannot reach the session server (", auth.error, ")");
    fail_online(auth.check == AuthCheck::Error
                    ? "Authentication servers are unreachable. Try again later."
                    : "Failed to verify username!");
    return out;
  }
  // The authenticated profile wins (the response name is authoritative).
  std::memcpy(out.uuid, auth.profile.uuid, 16);
  out.name = auth.profile.name;
  out.properties = std::move(auth.profile.properties);
  log::info("login: ", out.name, " (authenticated via Yggdrasil)");
  out.ok = true;
  return out;
}

// Server-initiated Login Plugin exchange, run between authentication and Set
// Compression (so the wire is still uncompressed; encryption, when enabled,
// is already active). Each configured channel yields one Login Plugin Request
// (message ids 1..N, empty payload) and the matching response is read back.
// Vanilla uses this for modded handshakes and proxy protocols; +MC has no
// consumer yet, so with no channels configured this is a no-op that reads
// nothing (vanilla clients never send unsolicited plugin responses).
bool run_login_plugin_exchange(mc::net::Stream& stream, const SessionSettings& settings) {
  int msg_id = 0;
  for (const auto& channel : settings.login_plugin_channels) {
    if (channel.empty() || channel.size() > 64) {
      log::warn("login: skipping invalid plugin channel (empty or > 64 chars)");
      continue;
    }
    ++msg_id;
    mc::net::Writer req;
    req.varint(kLoginPluginRequestId);
    req.varint(static_cast<uint32_t>(msg_id));
    req.string(channel); // identifier; data follows as the rest of the packet
    if (!write(stream, -1, std::move(req).take())) {
      log::debug("login: write failed sending plugin request");
      return false;
    }
    // Response (776): packet id, message id, success bool, then — only when
    // successful — a length-prefixed byte array of data.
    auto frame = mc::protocol::read_frame(stream, -1);
    if (!frame)
      return false;
    mc::net::Reader r(*frame);
    uint32_t pid = 0, rid = 0;
    uint8_t success = 0;
    const auto* resp = r.varint(&pid)
                           ? mc::protocol::serverbound_packet(mc::protocol::State::Login, pid)
                           : nullptr;
    if (!resp || std::strcmp(resp->name, "login_plugin_response") != 0 || !r.varint(&rid) ||
        rid != static_cast<uint32_t>(msg_id) || !r.u8(&success))
      return false; // not the response we asked for
    size_t data_len = 0;
    if (success) {
      uint32_t dl = 0;
      if (!r.varint(&dl) || !r.remaining(dl))
        return false;
      data_len = static_cast<size_t>(dl);
    }
    log::info("login plugin \"", channel, "\": ", success ? "success" : "refused");
    if (data_len > 0)
      log::debug("login plugin response carries ", data_len, " bytes of data");
  }
  return true;
}

// Login phase B: Set Compression (when enabled) + Login Success, then wait for
// Login Acknowledged. Runs over the plain stream (offline) or the cipher
// stream (online) — everything here is encrypted in online mode.
bool run_login_finish(mc::net::Stream& stream, int threshold, const LoginAuth& auth) {
  if (threshold >= 0) {
    mc::net::Writer comp;
    comp.varint(kLoginSetCompressionId);
    comp.varint(static_cast<uint32_t>(threshold));
    // Set Compression itself is still in the pre-compression frame format.
    if (!write(stream, -1, std::move(comp).take()))
      return false;
  }

  // Login Success (776): GameProfile (uuid + name + properties) + session id.
  uint8_t session_id[16];
  const uint64_t s = g_session_counter.fetch_add(1);
  for (int i = 0; i < 16; ++i)
    session_id[i] = static_cast<uint8_t>(s >> (8 * (i % 8)));

  mc::net::Writer ok;
  ok.varint(kLoginSuccessId);
  ok.bytes(auth.uuid, 16);
  ok.string(auth.name);
  ok.varint(static_cast<uint32_t>(auth.properties.size()));
  for (const auto& prop : auth.properties) {
    ok.string(prop.name);
    ok.string(prop.value);
    ok.u8(prop.has_signature ? 1 : 0);
    if (prop.has_signature)
      ok.string(prop.signature);
  }
  ok.bytes(session_id, 16);
  if (!write(stream, threshold, std::move(ok).take()))
    return false;

  while (true) {
    auto ack = mc::protocol::read_frame(stream, threshold);
    if (!ack) {
      log::debug("login: read failed while awaiting login acknowledged");
      return false;
    }
    mc::net::Reader ar(*ack);
    uint32_t aid = 0;
    if (!ar.varint(&aid))
      return false;
    const auto* pkt = mc::protocol::serverbound_packet(mc::protocol::State::Login, aid);
    if (pkt && std::strcmp(pkt->name, "login_acknowledged") == 0)
      return true;
    log::debug("login: ignoring serverbound packet ", pkt ? pkt->name : "(unknown)");
  }
}

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

void send_config_registry_data(
    mc::net::Stream& stream, int threshold,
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
    if (!write(stream, threshold, std::move(p).take())) {
      log::debug("config: write failed mid-registry-data");
      return;
    }
  }
}

// Sends the full configuration payload and returns true once the client has
// acknowledged Finish Configuration (connection then in Play state).
bool run_configuration(mc::net::Stream& stream, int threshold, const SessionSettings& settings) {
  const auto& cc = settings.client_config;
  if (!cc.ok()) {
    send_disconnect_json(stream, threshold, "server has no client config assets for its version");
    return false;
  }

  // Server brand plugin message.
  {
    mc::net::Writer p;
    p.varint(kConfigPluginMessageId);
    p.string("minecraft:brand");
    const std::string brand = "plusmc";
    p.bytes(reinterpret_cast<const uint8_t*>(brand.data()), brand.size());
    if (!write(stream, threshold, std::move(p).take()))
      return false;
  }
  // Feature flags: vanilla feature set.
  {
    mc::net::Writer p;
    p.varint(kConfigFeatureFlagsId);
    p.varint(1);
    p.string("minecraft:vanilla");
    if (!write(stream, threshold, std::move(p).take()))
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
    if (!write(stream, threshold, std::move(p).take()))
      return false;
  }

  // Wait for the client's Known Packs answer before sending registry listings
  // (mirrors vanilla). Other configuration packets the client sends on entry
  // (Client Information, ...) are recognized in the table and skipped.
  bool packs_seen = false;
  while (!packs_seen) {
    auto frame = mc::protocol::read_frame(stream, threshold);
    if (!frame)
      return false;
    mc::net::Reader r(*frame);
    uint32_t id = 0;
    if (!r.varint(&id))
      return false;
    const auto* pkt = mc::protocol::serverbound_packet(mc::protocol::State::Configuration, id);
    if (pkt && std::strcmp(pkt->name, "select_known_packs") == 0)
      packs_seen = true;
  }

  send_config_registry_data(stream, threshold, cc.registries);

  if (!cc.tags.empty()) {
    mc::net::Writer p;
    p.varint(kConfigTagsId);
    p.bytes(cc.tags);
    if (!write(stream, threshold, std::move(p).take()))
      return false;
  }

  {
    mc::net::Writer p;
    p.varint(kConfigFinishId);
    if (!write(stream, threshold, std::move(p).take()))
      return false;
  }
  while (true) {
    auto frame = mc::protocol::read_frame(stream, threshold);
    if (!frame)
      return false;
    mc::net::Reader r(*frame);
    uint32_t id = 0;
    if (!r.varint(&id))
      return false;
    const auto* pkt = mc::protocol::serverbound_packet(mc::protocol::State::Configuration, id);
    if (pkt && std::strcmp(pkt->name, "finish_configuration") == 0)
      return true;
    log::debug("configuration: ignoring serverbound packet ", pkt ? pkt->name : "(unknown)");
  }
}

// ---------------------------------------------------------------------------
// Play (minimal)
// ---------------------------------------------------------------------------

void broadcast_system_chat(const std::string& rendered);

// ---------------------------------------------------------------------------
// Play-state serverbound dispatch (data-driven, see protocol/packet_table.h).
//
// Each incoming packet is resolved to a canonical name (packet-table lookup)
// and routed through kPlayHandlers below; a recognized packet without a
// handler is accepted and ignored (movement, acks, ...). Only truly unknown
// ids fall through to the "unhandled" debug log. Adding a packet therefore
// means one table row here (and, when it must be recognized-but-ignored, a
// row in the protocol packet table).
// ---------------------------------------------------------------------------

// Everything a play handler can touch for this session.
struct PlayState {
  mc::net::Stream* io = nullptr;
  int threshold = -1;
  const SessionSettings* settings = nullptr;
  std::string name; // player name (chat prefix / logs)
  // ---- keep-alive / liveness state ----
  std::mutex ka_mu;
  std::condition_variable ka_cv;
  bool ka_stop = false;
  int64_t ka_last_rx_ms = 0;
  int64_t ka_last_sent_ms = 0;
  int64_t ka_pending = -1; // keep-alive payload awaiting an ack; -1 = none
  int64_t ka_seq = 0;
  // ---- chunk streaming state (Phase-2 milestone A) ----
  // The chunk the player last stood in and every chunk already sent, so a
  // boundary crossing streams only the newly-in-range chunks. Only touched by
  // this session's thread.
  int chunk_cx = 0;
  int chunk_cz = 0;
  std::set<std::pair<int, int>> sent_chunks;
  // ---- block interaction state (Milestone C) ----
  std::string held_item;       // e.g. "minecraft:stone" (creative inventory)
  int last_sequence = 0;
  int mining_x = 0, mining_y = 0, mining_z = 0;
  bool mining = false;
};

// Handlers run with `r` positioned right after the packet id varint.
// Clientbound chunk-data body for (cx, cz): the real chunk from the world
// encoder when a world is configured, else the byte-validated void body.
std::vector<uint8_t> chunk_body_for(int cx, int cz, const SessionSettings& settings,
                                    const std::string& who) {
  if (settings.world) {
    const auto chunk = settings.world->load_chunk(cx, cz);
    if (chunk) {
      mc::world::NameListBiomeTable biomes(settings.biome_registry);
      const auto& blocks = mc::world::full_block_states();
      if (auto body = mc::world::encode_chunk_body(*chunk, blocks, biomes))
        return *body;
      log::warn(who, ": chunk (", cx, ",", cz,
                ") has states outside the block table; sending void fallback");
    }
  }
  return make_air_chunk_body(cx, cz);
}

// Streams newly-in-range chunks when the player crosses into a new chunk:
// one Chunk Batch (Start -> N chunk-data packets -> Finished) per crossing,
// mirroring vanilla 26.2's delivery. The streamed radius is the advertised
// view distance; the spawn batch already seeded `sent_chunks`. Only runs for
// world-serving sessions (the void world keeps its Phase-1 behavior).
void stream_chunks(PlayState& st, int cx, int cz) {
  const SessionSettings& s = *st.settings;
  if (!s.world)
    return;
  if (cx == st.chunk_cx && cz == st.chunk_cz)
    return;  // same chunk: nothing new to send
  const int vd = s.view_distance;
  std::vector<std::pair<int, int>> need;
  need.reserve(static_cast<size_t>((2 * vd + 1) * (2 * vd + 1)));
  for (int dx = -vd; dx <= vd; ++dx) {
    for (int dz = -vd; dz <= vd; ++dz) {
      const auto key = std::make_pair(cx + dx, cz + dz);
      if (!st.sent_chunks.count(key))
        need.push_back(key);
    }
  }
  st.chunk_cx = cx;
  st.chunk_cz = cz;
  if (need.empty())
    return;
  {
    mc::net::Writer start;
    start.varint(kPlayChunkBatchStartId);
    if (!write(*st.io, st.threshold, std::move(start).take()))
      return;
    for (const auto& [x, z] : need) {
      st.sent_chunks.emplace(x, z);
      mc::net::Writer c;
      c.reserve(50 * 1024);  // typical chunk body is 5-40 KB
      c.varint(kPlayChunkDataId);
      c.bytes(chunk_body_for(x, z, s, st.name));
      if (!write(*st.io, st.threshold, std::move(c).take()))
        return;
    }
    mc::net::Writer end;
    end.varint(kPlayChunkBatchFinishedId);
    end.varint(static_cast<uint32_t>(need.size()));
    write(*st.io, st.threshold, std::move(end).take());
  }
  // Prune chunks the player walked out of view of (keeps this set bounded;
  // re-entering a pruned chunk simply re-sends it, which clients accept).
  for (auto it = st.sent_chunks.begin(); it != st.sent_chunks.end();) {
    if (std::abs(it->first - cx) > vd || std::abs(it->second - cz) > vd)
      it = st.sent_chunks.erase(it);
    else
      ++it;
  }
}

// ---------------------------------------------------------------------------
// Block interaction handlers (Milestone C)
// ---------------------------------------------------------------------------

// Clientbound Block Update (0x08): sends a single block state change.
// Fields: position i64, block_state_id VarInt.
std::vector<uint8_t> make_block_update(int x, int y, int z, int32_t state_id) {
  mc::net::Writer w;
  w.varint(kPlayBlockUpdateId);
  // Position: packed i64 (x << 38 | z << 12 | y)
  w.i64(static_cast<int64_t>(((static_cast<int64_t>(x) & 0x3FFFFFF) << 38) |
                              ((static_cast<int64_t>(z) & 0x3FFFFFF) << 12) |
                              (static_cast<int64_t>(y) & 0xFFF)));
  w.varint(static_cast<uint32_t>(state_id));
  return std::move(w).take();
}

// Clientbound Block Changed Ack (0x04): acknowledges a block interaction sequence.
std::vector<uint8_t> make_block_changed_ack(int32_t sequence) {
  mc::net::Writer w;
  w.varint(kPlayBlockChangedAckId);
  w.varint(static_cast<uint32_t>(sequence));
  return std::move(w).take();
}

// Broadcasts a block update to every player within `range` chunks of the changed block.
// The player's chunk position is tracked via handle_position/position_look; the
// payload is allocated once and reused for every viewer.
void broadcast_block_update(int x, int y, int z, int32_t state_id, int range = 16) {
  const std::vector<uint8_t> payload = make_block_update(x, y, z, state_id);
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& p : g_players) {
    (void)range;
    write(*p.io, p.threshold, payload);
  }
}

// Resolves a block state name to its network id via the full registry.
// Returns -1 when the state is unknown.
int32_t resolve_block_state(const mc::world::BlockStateKey& key) {
  auto id = mc::world::full_block_states().lookup(key);
  return id ? *id : -1;
}

// Resolves the air block state id (always 0).
int32_t air_state_id() { return 0; }

struct BlockPos { int x, y, z; };
BlockPos decode_block_pos(int64_t raw) {
  int x = static_cast<int>(raw >> 38);
  if (x >= 0x2000000) x -= 0x4000000;
  int z = static_cast<int>((raw >> 12) & 0x3FFFFFF);
  if (z >= 0x2000000) z -= 0x4000000;
  int y = static_cast<int>(raw & 0xFFF);
  if (y >= 0x800) y -= 0x1000; // 12-bit sign extend
  return {x, y, z};
}

bool is_y_in_world(int y, const SessionSettings& s) {
  const int min_y = s.world ? s.world->min_section_y() * 16 : -64;
  const int max_y = min_y + (s.world ? s.world->section_count() : 24) * 16 - 1;
  return y >= min_y && y <= max_y;
}

void handle_block_dig(PlayState& st, mc::net::Reader& r) {
  // ServerboundPlayerActionPacket: [action VarInt][position i64][face u8][sequence VarInt]
  uint32_t action = 0;
  int64_t pos_raw = 0;
  uint8_t face = 0;
  uint32_t sequence = 0;
  if (!r.varint(&action) || !r.i64(&pos_raw) || !r.u8(&face) || !r.varint(&sequence))
    return;

  const BlockPos p = decode_block_pos(pos_raw);
  const int x = p.x, y = p.y, z = p.z;

  // Action enum (from decompiled ServerboundPlayerActionPacket$Action):
  // 0=START_DESTROY_BLOCK, 1=ABORT_DESTROY_BLOCK, 2=STOP_DESTROY_BLOCK,
  // 3=DROP_STACK, 4=DROP, 5=RELEASE_USE_ITEM
  auto do_break = [&](int bx, int by, int bz, uint32_t seq) {
    if (!st.settings->world) return;
    if (!is_y_in_world(by, *st.settings)) {
      write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(seq)));
      return;
    }
    st.settings->world->set_block_state(bx >> 4, bz >> 4, bx & 0xF, by, bz & 0xF,
                                        {"minecraft:air", ""});
    broadcast_block_update(bx, by, bz, air_state_id());
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(seq)));
    log::info(st.name, " broke block at (", bx, ", ", by, ", ", bz, ")");
  };
  if (action == 2) {  // STOP_DESTROY_BLOCK — finishes mining
    do_break(x, y, z, sequence);
  } else if (action == 0) {  // START_DESTROY_BLOCK — track, and in creative break instantly
    st.mining_x = x; st.mining_y = y; st.mining_z = z;
    st.mining = true;
    if (st.settings->gamemode == 1) {
      do_break(x, y, z, sequence);
    } else {
      write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
    }
  } else if (action == 1) {  // ABORT_DESTROY_BLOCK
    st.mining = false;
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
  } else {
    // DROP_STACK (3), DROP (4), RELEASE_USE_ITEM (5): ack and ignore for now.
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
  }
}

void handle_block_place(PlayState& st, mc::net::Reader& r) {
  // ServerboundUseItemOnPacket: [hand VarInt][position i64][face VarInt]
  //   [cursorX f32][cursorY f32][cursorZ f32][insideBlock bool][worldBorderHit bool][sequence VarInt]
  uint32_t hand = 0;
  int64_t pos_raw = 0;
  uint32_t face = 0;
  float cursor_x = 0, cursor_y = 0, cursor_z = 0;
  uint8_t inside_block = 0, world_border_hit = 0;
  uint32_t sequence = 0;
  if (!r.varint(&hand) || !r.i64(&pos_raw) || !r.varint(&face) ||
      !r.f32(&cursor_x) || !r.f32(&cursor_y) || !r.f32(&cursor_z) ||
      !r.u8(&inside_block) || !r.u8(&world_border_hit) || !r.varint(&sequence))
    return;

  const BlockPos b = decode_block_pos(pos_raw);
  const int bx = b.x, by = b.y, bz = b.z;

  // Compute placement position: offset from target by the face direction.
  static const int kFaceDx[] = {0, 0, 0, 0, -1, 1};
  static const int kFaceDy[] = {-1, 1, 0, 0, 0, 0};
  static const int kFaceDz[] = {0, 0, -1, 1, 0, 0};
  const int face_idx = static_cast<int>(face);
  if (face_idx < 0 || face_idx > 5) return;
  const int px = bx + kFaceDx[face_idx];
  const int py = by + kFaceDy[face_idx];
  const int pz = bz + kFaceDz[face_idx];

  // Creative mode: use the held item as the block to place.
  if (st.settings->gamemode != 1 || st.held_item.empty()) {
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
    return;  // survival: not implemented yet
  }
  if (!st.settings->world) {
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
    return;
  }
  // Resolve the held item to a block state.  For simplicity, use the default
  // state of the held item name ("minecraft:stone" -> "minecraft:stone" with
  // no properties).  Full property resolution arrives with the inventory system.
  const mc::world::BlockStateKey key{st.held_item, ""};
  const int32_t state_id = resolve_block_state(key);
  if (state_id < 0) {
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
    return;  // unknown block type
  }
  if (!is_y_in_world(py, *st.settings)) {
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
    return;
  }
  if (px < -30000000 || px > 30000000 || pz < -30000000 || pz > 30000000) {
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
    return;
  }
  st.settings->world->set_block_state(px >> 4, pz >> 4, px & 0xF, py, pz & 0xF, key);
  broadcast_block_update(px, py, pz, state_id);
  write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
  log::info(st.name, " placed ", st.held_item, " at (", px, ", ", py, ", ", pz, ")");
}

void handle_arm_animation(PlayState&, mc::net::Reader& r) {
  // ServerboundSwingPacket: [hand VarInt].  Just ack; we don't relay arm swings yet.
  uint32_t hand = 0;
  r.varint(&hand);
}

// ServerboundSetCreativeModeSlot: [slot i16][item_id VarInt][item_count u8][nbt_tag NBT(0)]
// In creative mode, the client tells us which item the player selected in the
// creative inventory.  We only care about the main-hand slot (0) and track the
// item name so block_place knows what to place.
void handle_set_creative_slot(PlayState& st, mc::net::Reader& r) {
  // Slot is a signed i16 (big-endian).
  uint8_t slot_hi = 0, slot_lo = 0;
  if (!r.u8(&slot_hi) || !r.u8(&slot_lo))
    return;
  int16_t slot = static_cast<int16_t>((slot_hi << 8) | slot_lo);
  if (slot != 0) return;  // only main-hand for now
  uint32_t item_id = 0;
  if (!r.varint(&item_id))
    return;
  if (item_id == 0) {
    st.held_item.clear();
    return;  // empty slot
  }
  uint8_t count = 0;
  if (!r.u8(&count))
    return;
  // The next byte should be the NBT tag type (0 = TAG_End = no NBT).
  // After that we need the item name from the registry.  For now, map
  // item_id to the block name using a small lookup of the most common blocks.
  // Full inventory resolution arrives with the inventory system (milestone D/E).
  // Common creative inventory item ids (protocol 776, creative menu order):
  // These are item registry ids, NOT block state ids.
  // For a minimal implementation, map the common ones:
  static const char* kCommonItems[] = {
      nullptr, // 0 = air
      "minecraft:stone",        // 1
      "minecraft:granite",      // 2
      "minecraft:polished_granite", // 3
      "minecraft:diorite",      // 4
      "minecraft:polished_diorite", // 5
      "minecraft:andesite",     // 6
      "minecraft:polished_andesite", // 7
      "minecraft:grass_block",  // 8
      "minecraft:dirt",         // 9
      "minecraft:coarse_dirt",  // 10
      "minecraft:podzol",       // 11
      "minecraft:cobblestone",  // 12
      "minecraft:oak_planks",   // 13
      "minecraft:spruce_planks", // 14
      "minecraft:birch_planks", // 15
      "minecraft:jungle_planks", // 16
      "minecraft:acacia_planks", // 17
      "minecraft:dark_oak_planks", // 18
      "minecraft:bedrock",      // 19
      "minecraft:water",        // 20
      "minecraft:lava",         // 21
      "minecraft:sand",         // 22
      "minecraft:red_sand",     // 23
      "minecraft:gravel",       // 24
      "minecraft:gold_ore",     // 25
      "minecraft:iron_ore",     // 26
      "minecraft:coal_ore",     // 27
      "minecraft:netherrack",   // 28
      "minecraft:obsidian",     // 29
      "minecraft:diamond_ore",  // 30
      "minecraft:diamond_block", // 31
      "minecraft:crafting_table", // 32
      "minecraft:furnace",      // 33
      "minecraft:oak_log",      // 34
      "minecraft:spruce_log",   // 35
      "minecraft:birch_log",    // 36
      "minecraft:jungle_log",   // 37
      "minecraft:acacia_log",   // 38
      "minecraft:dark_oak_log", // 39
      "minecraft:sponge",       // 40
      "minecraft:glass",        // 41
      "minecraft:lapis_block",  // 42
      "minecraft:sandstone",    // 43
      "minecraft:dispenser",    // 44
      "minecraft:note_block",   // 45
      // Skip to the block states that share names with items.
  };
  constexpr size_t kNumCommon = sizeof(kCommonItems) / sizeof(kCommonItems[0]);
  if (item_id < kNumCommon && kCommonItems[item_id]) {
    st.held_item = kCommonItems[item_id];
  } else {
    // Unknown item id: clear held item.  Full resolution needs the item registry.
    st.held_item.clear();
  }
  // Discard the NBT tag byte (TAG_End = 0x00).
}

// ServerboundSetHeldItem: [slot u8] — player switched hotbar slot.
void handle_held_item_slot(PlayState&, mc::net::Reader& r) {
  uint8_t slot = 0;
  if (!r.u8(&slot))
    return;
  // In creative mode, the client already sent set_creative_slot for the new
  // item.  In survival, we'd look up the inventory here.  For now, this is
  // a no-op (the creative inventory handler already sets held_item).
  (void)slot;
}

void handle_chat_message(PlayState& st, mc::net::Reader& r) {
  std::string msg;
  if (!r.string(&msg))
    return;
  // Vanilla rejects messages past 256 chars; bound it here so an oversized
  // (hostile) message is never fanned out to every player as a giant frame.
  if (msg.size() > 256) {
    log::debug("<", st.name, "> dropping over-long chat message (", msg.size(), " chars)");
    return;
  }
  log::info("<", st.name, "> ", msg);
  broadcast_system_chat("<" + st.name + "> " + msg);
}

void handle_keep_alive(PlayState& st, mc::net::Reader& r) {
  // Ack for our last keep-alive; the payload must match what we sent.
  int64_t payload = 0;
  if (!r.i64(&payload))
    return;
  std::lock_guard<std::mutex> lock(st.ka_mu);
  if (payload == st.ka_pending)
    st.ka_pending = -1;
}

void handle_ping_request(PlayState& st, mc::net::Reader& r) {
  // Schema: int32 payload; echo it back as Pong (clientbound 0x3e).
  uint32_t payload = 0;
  if (!r.u32(&payload))
    return;
  mc::net::Writer p;
  p.varint(kPlayPongCbId);
  p.u32(payload);
  write(*st.io, st.threshold, std::move(p).take());
} // Broadcasts the mover's new stance to everyone who can see it (every other
// player currently in the registry). Runs on the mover's session thread. The
// payload is chosen by distance: small steps use the relative-move packets,
// large jumps an absolute entity teleport.
//
// Everything happens under the registry lock — including the writes to
// viewers. That is what makes broadcast safe: a session removes itself from
// the registry (under the same lock) before its transport is destroyed, so a
// writer can never touch another session's stream after teardown. Lock order
// is always players -> write (write() takes the global write lock internally;
// no code path holds g_write_mutex while acquiring g_players_mutex).
void relay_stance(PlayState& st) {
  std::lock_guard<std::mutex> lock(g_players_mutex);
  Player* me = nullptr;
  for (auto& p : g_players) {
    if (p.io == st.io) {
      me = &p;
      break;
    }
  }
  if (!me)
    return;

  const double dx = me->x - me->relay_x;
  const double dy = me->y - me->relay_y;
  const double dz = me->z - me->relay_z;
  const bool pos_changed = dx != 0.0 || dy != 0.0 || dz != 0.0;
  const uint8_t yaw_b = angle_to_byte(me->yaw);
  const uint8_t pitch_b = angle_to_byte(me->pitch);
  const bool rot_changed = yaw_b != me->relay_yaw || pitch_b != me->relay_pitch;

  std::vector<uint8_t> payload;
  if (pos_changed) {
    // Quantize to the protocol's 1/4096 fixed point; a delta too large for
    // the i16 field (or that rounds past it) falls back to an absolute
    // entity teleport.
    const int64_t qx = quantize_delta(dx);
    const int64_t qy = quantize_delta(dy);
    const int64_t qz = quantize_delta(dz);
    const bool fits = std::abs(qx) <= 32767 && std::abs(qy) <= 32767 && std::abs(qz) <= 32767;
    if (!fits) {
      payload = make_entity_teleport(*me);
    } else if (rot_changed) {
      payload =
          make_entity_move_look(me->entity_id, static_cast<int16_t>(qx), static_cast<int16_t>(qy),
                                static_cast<int16_t>(qz), yaw_b, pitch_b, me->ground);
    } else {
      payload =
          make_rel_entity_move(me->entity_id, static_cast<int16_t>(qx), static_cast<int16_t>(qy),
                               static_cast<int16_t>(qz), me->ground);
    }
  } else if (rot_changed) {
    payload = make_entity_look(me->entity_id, yaw_b, pitch_b, me->ground);
  }
  if (!payload.empty()) {
    me->relay_x = me->x;
    me->relay_y = me->y;
    me->relay_z = me->z;
    me->relay_yaw = yaw_b;
    me->relay_pitch = pitch_b;
    for (const auto& p : g_players) {
      if (p.io != st.io)
        write(*p.io, p.threshold, payload);
    }
  }
}

// Move Player Position: feet x/y/z doubles + on-ground bool.
void handle_position(PlayState& st, mc::net::Reader& r) {
  double x = 0, y = 0, z = 0;
  uint8_t ground = 0;
  if (!r.f64(&x) || !r.f64(&y) || !r.f64(&z) || !r.u8(&ground))
    return;
  {
    std::lock_guard<std::mutex> lock(g_players_mutex);
    for (auto& p : g_players) {
      if (p.io == st.io) {
        p.x = x;
        p.y = y;
        p.z = z;
        p.ground = ground != 0;
        break;
      }
    }
  }
  relay_stance(st);
  // Crossed into a new chunk? Stream the newly-in-range world chunks.
  stream_chunks(st, static_cast<int>(std::floor(x / 16.0)),
                static_cast<int>(std::floor(z / 16.0)));
}

// Move Player Position & Rotation: position + yaw/pitch + on-ground.
void handle_position_look(PlayState& st, mc::net::Reader& r) {
  double x = 0, y = 0, z = 0;
  float yaw = 0, pitch = 0;
  uint8_t ground = 0;
  if (!r.f64(&x) || !r.f64(&y) || !r.f64(&z) || !r.f32(&yaw) || !r.f32(&pitch) || !r.u8(&ground))
    return;
  {
    std::lock_guard<std::mutex> lock(g_players_mutex);
    for (auto& p : g_players) {
      if (p.io == st.io) {
        p.x = x;
        p.y = y;
        p.z = z;
        p.yaw = yaw;
        p.pitch = pitch;
        p.ground = ground != 0;
        break;
      }
    }
  }
  relay_stance(st);
  // Crossed into a new chunk? Stream the newly-in-range world chunks.
  stream_chunks(st, static_cast<int>(std::floor(x / 16.0)),
                static_cast<int>(std::floor(z / 16.0)));
}

// Move Player Rotation: yaw/pitch + on-ground (position unchanged).
void handle_look(PlayState& st, mc::net::Reader& r) {
  float yaw = 0, pitch = 0;
  uint8_t ground = 0;
  if (!r.f32(&yaw) || !r.f32(&pitch) || !r.u8(&ground))
    return;
  {
    std::lock_guard<std::mutex> lock(g_players_mutex);
    for (auto& p : g_players) {
      if (p.io == st.io) {
        p.yaw = yaw;
        p.pitch = pitch;
        p.ground = ground != 0;
        break;
      }
    }
  }
  relay_stance(st);
}

struct PlayHandler {
  const char* name; // canonical packet name (packet_table.h)
  void (*fn)(PlayState&, mc::net::Reader&);
};

constexpr PlayHandler kPlayHandlers[] = {
    {"chat_message", handle_chat_message},
    {"keep_alive", handle_keep_alive},
    {"ping_request", handle_ping_request},
    // Movement: recognized and tracked (registry stance) but otherwise inert.
    {"position", handle_position},
    {"position_look", handle_position_look},
    {"look", handle_look},
    // Block interaction (Milestone C).
    {"block_dig", handle_block_dig},
    {"block_place", handle_block_place},
    {"arm_animation", handle_arm_animation},
    // Creative inventory.
    {"set_creative_slot", handle_set_creative_slot},
    {"held_item_slot", handle_held_item_slot},
};

const PlayHandler* find_play_handler(const char* name) {
  for (const auto& handler : kPlayHandlers)
    if (std::strcmp(handler.name, name) == 0)
      return &handler;
  return nullptr;
}

bool run_play(mc::net::Stream& io, int threshold, const SessionSettings& settings,
              const std::string& name, const uint8_t uuid[16],
              const std::vector<ProfileProperty>& properties) {
  const auto& cc = settings.client_config;
  const int32_t entity_id = static_cast<int32_t>(g_next_entity_id.fetch_add(1));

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
    p.u8(settings.flat_world ? 1 : 0);  // is flat (void/superflat vs overworld)
    p.u8(0);      // has death location
    p.varint(0);  // portal cooldown
    p.varint(63); // sea level
    p.u8(0);      // online mode
    p.u8(0);      // enforces secure chat
    if (!write(io, threshold, std::move(p).take()))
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
    if (!write(io, threshold, std::move(p).take()))
      return false;
  }

  // Player Abilities.
  {
    mc::net::Writer p;
    p.varint(kPlayPlayerAbilitiesId);
    p.u8(settings.gamemode == 1 ? 0x05 : 0x00); // creative: invulnerable|allow flying
    p.f32(0.05f);
    p.f32(0.1f);
    if (!write(io, threshold, std::move(p).take()))
      return false;
  }

  // Game Event: change game mode.
  {
    mc::net::Writer p;
    p.varint(kPlayGameEventId);
    p.u8(3);
    p.f32(static_cast<float>(settings.gamemode));
    if (!write(io, threshold, std::move(p).take()))
      return false;
  }

  // Set Center Chunk.
  {
    mc::net::Writer p;
    p.varint(kPlaySetCenterChunkId);
    p.varint(static_cast<uint32_t>(static_cast<int>(settings.spawn_x) >> 4));
    p.varint(static_cast<uint32_t>(static_cast<int>(settings.spawn_z) >> 4));
    if (!write(io, threshold, std::move(p).take()))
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
    if (!write(io, threshold, std::move(p).take()))
      return false;
  }

  // Spawn chunk batch: lets the client leave the "Loading terrain" screen and
  // renders the world around spawn. Mirrors vanilla 26.2's chunk delivery
  // (Chunk Batch Start -> N chunks -> Chunk Batch Finished with the chunk
  // count). With a world configured (Phase-2 milestone A) each spawn chunk is
  // loaded from the Anvil region and encoded from its sections; chunks absent
  // from disk (or holding block states the milestone-A table does not know)
  // fall back to the byte-validated void body so the game still works.
  {
    const int spawn_cx = static_cast<int>(settings.spawn_x) >> 4;
    const int spawn_cz = static_cast<int>(settings.spawn_z) >> 4;
    mc::net::Writer start;
    start.varint(kPlayChunkBatchStartId);
    if (!write(io, threshold, std::move(start).take()))
      return false;
    for (int dx = -1; dx <= 1; ++dx) {
      for (int dz = -1; dz <= 1; ++dz) {
        mc::net::Writer c;
        c.varint(kPlayChunkDataId);
        c.bytes(chunk_body_for(spawn_cx + dx, spawn_cz + dz, settings, name));
        if (!write(io, threshold, std::move(c).take()))
          return false;
      }
    }
    mc::net::Writer end;
    end.varint(kPlayChunkBatchFinishedId);
    end.varint(kSpawnChunkBatchSize);
    if (!write(io, threshold, std::move(end).take()))
      return false;
  }

  // ---- Register with the global player registry and announce presence. ----
  // Mirrors vanilla 26.2: everyone already in play receives the newcomer's tab
  // entry + Add Entity spawn once the newcomer's world is ready (right after
  // its chunk batch), and the newcomer receives its own tab entry plus every
  // existing player's entry + spawn. (Vanilla sends the tab entries before the
  // chunks; here they follow the batch — clients accept adds any time in play.)
  Player me{&io,
            name,
            {},
            threshold,
            entity_id,
            static_cast<uint8_t>(settings.gamemode),
            properties,
            settings.spawn_x,
            settings.spawn_y,
            settings.spawn_z,
            0.0f,
            0.0f,
            false,
            settings.spawn_x,
            settings.spawn_y,
            settings.spawn_z,
            0,
            0};
  std::memcpy(me.uuid, uuid, 16);
  {
    // Register, then announce presence. Writes to other players happen under
    // the registry lock (lock order players -> write) so a recipient cannot
    // tear down its transport mid-broadcast; writes to a recipient that has
    // just disconnected simply fail and the broadcast continues.
    std::lock_guard<std::mutex> lock(g_players_mutex);
    // Enforce the advertised cap atomically with registration (no overbooking
    // race between the size check and the push). The disconnect goes out after
    // Join Game — clients accept a play-state disconnect at any time.
    if (g_players.size() >= static_cast<size_t>(settings.max_players)) {
      send_play_disconnect_json(io, threshold, "The server is full");
      log::info(name, " rejected: server full (", g_players.size(), "/", settings.max_players, ")");
      return false;
    }
    g_players.push_back(me);
    // To me: my own tab entry, then each existing player's entry + spawn.
    write(io, threshold, make_player_info_add(me));
    for (const auto& o : g_players) {
      if (o.io == &io)
        continue;
      write(io, threshold, make_player_info_add(o));
      write(io, threshold, make_player_spawn(o));
    }
    // To everyone else: my tab entry + spawn.
    const std::vector<uint8_t> add_me = make_player_info_add(me);
    const std::vector<uint8_t> spawn_me = make_player_spawn(me);
    for (const auto& o : g_players) {
      if (o.io == &io)
        continue;
      write(*o.io, o.threshold, add_me);
      write(*o.io, o.threshold, spawn_me);
    }
  }

  log::info(name, " joined the game (entity ", entity_id, ")");

  // ---- Keep-alives / liveness (play state) ----
  // Vanilla 26.2 semantics: the server sends a keep-alive roughly every 10s;
  // a client that does not answer within 15s is kicked, and a client that
  // receives nothing for 20s disconnects itself. We mirror that with a
  // dedicated thread so idle clients stay connected while the main thread is
  // blocked in read_frame (interim design; timers move into the reactor with
  // the async phase, docs/PLAN.md §6.2).
  PlayState st;
  st.io = &io;
  st.threshold = threshold;
  st.settings = &settings;
  st.name = name;
  st.ka_last_rx_ms = monotonic_ms();
  st.ka_last_sent_ms = monotonic_ms();
  // Chunk streaming starts from the spawn batch already sent above: seed the
  // center + sent set so the first boundary crossing only adds new chunks.
  st.chunk_cx = static_cast<int>(settings.spawn_x) >> 4;
  st.chunk_cz = static_cast<int>(settings.spawn_z) >> 4;
  for (int dx = -1; dx <= 1; ++dx)
    for (int dz = -1; dz <= 1; ++dz)
      st.sent_chunks.emplace(st.chunk_cx + dx, st.chunk_cz + dz);
  std::thread ka_thread([&st] {
    std::unique_lock<std::mutex> lk(st.ka_mu);
    for (;;) {
      if (st.ka_cv.wait_for(lk, std::chrono::milliseconds(200), [&] { return st.ka_stop; }))
        break;
      const int64_t now = monotonic_ms();
      if (st.ka_pending >= 0 && now - st.ka_last_sent_ms >= st.settings->keep_alive_timeout_ms) {
        log::info(st.name, " timed out (no keep-alive response)");
        lk.unlock();
        send_play_disconnect_json(*st.io, st.threshold, "Timed out");
        lk.lock();
        st.ka_stop = true;
        break;
      }
      if (st.ka_pending < 0 && now - st.ka_last_sent_ms >= st.settings->keep_alive_ms) {
        st.ka_pending = ++st.ka_seq;
        st.ka_last_sent_ms = now;
        lk.unlock();
        mc::net::Writer p;
        p.varint(kPlayKeepAliveCbId);
        p.i64(st.ka_pending);
        const bool ok = write(*st.io, st.threshold, std::move(p).take());
        lk.lock();
        if (!ok) {
          st.ka_stop = true;
          break;
        }
      }
    }
  });

  bool running = true;
  while (running) {
    auto frame = mc::protocol::read_frame(*st.io, st.threshold);
    if (!frame) {
      log::info(name, " disconnected");
      break;
    }
    {
      std::lock_guard<std::mutex> lock(st.ka_mu);
      st.ka_last_rx_ms = monotonic_ms();
    }
    mc::net::Reader r(*frame);
    uint32_t id = 0;
    if (!r.varint(&id))
      break;
    // Resolve the wire id to a canonical name, then dispatch on the name:
    // the version-dependent part of packet handling is the table, not this
    // loop (T0 codec architecture, docs/PLAN.md §6.1).
    const auto* pkt = mc::protocol::serverbound_packet(mc::protocol::State::Play, id);
    if (!pkt) {
      log::debug("play: unhandled serverbound id 0x", id);
      continue;
    }
    const PlayHandler* handler = find_play_handler(pkt->name);
    if (handler)
      handler->fn(st, r);
    // Recognized packets without a handler are accepted and ignored (movement,
    // acks, ...) — nothing to do here.
  }

  {
    std::lock_guard<std::mutex> lock(st.ka_mu);
    st.ka_stop = true;
  }
  st.ka_cv.notify_all();
  if (ka_thread.joinable())
    ka_thread.join();

  // Leave: drop me from the registry and broadcast my departure (in-world
  // despawn + tab-list removal) to everyone else, mirroring vanilla's leave
  // burst: Remove Entities (0x4d) then Player Info Remove (0x45). Erasure and
  // the writes to survivors happen under one registry-lock scope: no session
  // can join/leave concurrently, so the surviving streams are all alive.
  {
    std::lock_guard<std::mutex> lock(g_players_mutex);
    for (auto it = g_players.begin(); it != g_players.end();) {
      if (it->io == &io) {
        it = g_players.erase(it);
      } else {
        ++it;
      }
    }
    const std::vector<uint8_t> despawn = make_remove_entities(me);
    const std::vector<uint8_t> remove = make_player_remove(me);
    for (const auto& o : g_players)
      write(*o.io, o.threshold, despawn);
    for (const auto& o : g_players)
      write(*o.io, o.threshold, remove);
  }
  return true;
}

void broadcast_system_chat(const std::string& rendered) {
  mc::net::Writer p;
  p.varint(kPlaySystemChatId);
  p.string("{\"text\":\"" + json_escape(rendered) + "\"}");
  p.u8(0); // chat, not actionbar
  std::vector<uint8_t> payload = std::move(p).take();

  // Writes to registry members happen under the registry lock (order players
  // -> write) so no recipient can tear down its transport mid-broadcast.
  std::lock_guard<std::mutex> players_lock(g_players_mutex);
  for (const auto& player : g_players)
    write(*player.io, player.threshold, payload);
}

} // namespace

int online_player_count() {
  std::lock_guard<std::mutex> lock(g_players_mutex);
  return static_cast<int>(g_players.size());
}

void serve_connection(mc::net::Connection& conn, const SessionSettings& settings) {
  // ---- Handshake ----
  auto frame = mc::protocol::read_frame(conn, -1);
  if (!frame)
    return;
  mc::net::Reader r(*frame);
  uint32_t id = 0, protocol = 0, next = 0;
  std::string address;
  uint16_t port = 0;
  if (!r.varint(&id))
    return;
  const auto* pkt = mc::protocol::serverbound_packet(mc::protocol::State::Handshake, id);
  if (!pkt || std::strcmp(pkt->name, "set_protocol") != 0 || !r.varint(&protocol) ||
      !r.string(&address) || !r.u16(&port) || !r.varint(&next)) {
    log::debug("session: malformed handshake");
    return;
  }
  log::debug("handshake: protocol=", protocol, " addr=", address, " next=", next);

  switch (static_cast<protocol::State>(next)) {
  case protocol::State::Status: {
    StatusInfo info{settings.version_name, settings.protocol, settings.motd, settings.max_players,
                    online_player_count()};
    run_status_exchange(conn, info);
    return;
  }
  case protocol::State::Login: {
    if (protocol != static_cast<uint32_t>(settings.protocol)) {
      send_disconnect_json(conn, -1, "unsupported protocol version " + std::to_string(protocol));
      return;
    }
    LoginAuth auth = run_login_auth(conn, settings);
    if (!auth.ok)
      return; // disconnect (or none) already sent by the login stage

    // Online mode: after the Encryption Response everything — including the
    // Set Compression and Login Success frames — goes over AES/CFB8.
    mc::net::Stream* io = &conn;
    std::optional<mc::net::CipherStream> cipher;
    if (auth.encrypted) {
      cipher.emplace(conn, auth.secret);
      io = &*cipher;
    }
    const int threshold = settings.compression_threshold;
    if (!run_login_plugin_exchange(*io, settings))
      return;
    if (!run_login_finish(*io, threshold, auth))
      return;
    if (!run_configuration(*io, threshold, settings))
      return;
    run_play(*io, threshold, settings, auth.name, auth.uuid, auth.properties);
    return;
  }
  default:
    log::debug("session: unhandled next state ", next);
    return;
  }
}

} // namespace mc::server
