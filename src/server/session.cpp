// SPDX-License-Identifier: GPL-3.0-or-later
#include "server/session.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/json_util.h"
#include "core/log.h"
#include "net/byte_buffer.h"
#include "net/cipher_stream.h"
#include "protocol/framing.h"
#include "protocol/ids.h"
#include "protocol/lp_vec.h"
#include "protocol/packet_table.h"
#include "server/commands.h"
#include "server/entity_packets.h"
#include "server/hosting.h"
#include "server/online_auth.h"
#include "server/status.h"
#include "server/void_chunk.h"
#include "world/anvil.h"
#include "world/block_states.h"
#include "world/chunk.h"
#include "world/inventory.h"
#include "world/item.h"
#include "world/item_registry.h"
#include "world/loot.h"
#include "world/recipe.h"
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
// World clock (overworld day time). Vanilla ticks every 50 ms and wraps at
// 24000 per day; we just store absolute ticks for SetTime. Starts at 0 (dawn)
// so day-cycle tests have a known origin.
std::atomic<int64_t> g_world_time{0};
// Global overworld clock totalTicks mirror used by /time command. Kept in
// sync with g_world_time; sent in SetTime's clockUpdates map (holder 0 =
// minecraft:overworld).
std::atomic<int64_t> g_clock_ticks{0};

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
  // `UPDATE_HAT`, the low bit of the HAT model part in the player's synched
  // customisation byte. Vanilla sends isModelPartShown(PlayerModelPart.HAT),
  // true for a normal player. Note this flag reaches only PlayerTabOverlay
  // (the tab-list head); in-world layers come from the entity data packet
  // (make_player_entity_data), not from here.
  w.u8(1); // hat: visible in the tab list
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

// Synched-data index of `Avatar.DATA_PLAYER_MODE_CUSTOMISATION` in 776. Ids are
// a running count up the class hierarchy (SynchedEntityData.defineId ->
// ClassTreeIdRegistry): Entity defines 8 accessors (0..7), LivingEntity 7 more
// (8..14), then Avatar.DATA_PLAYER_MAIN_HAND takes 15, leaving 16 here.
constexpr uint8_t kPlayerModelCustomisationIndex = 16;
// EntityDataSerializers registration order puts BYTE first, so its serializer
// id is 0.
constexpr uint32_t kByteSerializerId = 0;
// PlayerModelPart is a bitmask by enum ordinal: CAPE 0, JACKET 1, LEFT_SLEEVE 2,
// RIGHT_SLEEVE 3, LEFT_PANTS_LEG 4, RIGHT_PANTS_LEG 5, HAT 6. 0x7F shows every
// second-skin layer, which is what a stock client reports in Client Information.
constexpr uint8_t kModelPartAll = 0x7F;

// Clientbound Set Entity Data (0x63) carrying a player's second-skin-layer mask.
//
// `Avatar.defineSynchedData` initialises DATA_PLAYER_MODE_CUSTOMISATION to
// `(byte)0`, so a client that is never sent this value renders every player
// with no cape and no outer skin layer at all (hat/hair, jacket, sleeves,
// trousers) — which is exactly what a player sees when the server omits it.
// Vanilla syncs whatever the client reports in its Client Information packet;
// we have no configuration-state handling yet, so we send all-layers-shown.
std::vector<uint8_t> make_player_entity_data(const Player& p) {
  mc::net::Writer w;
  w.varint(kPlaySetEntityDataId);
  w.varint(static_cast<uint32_t>(p.entity_id));
  w.u8(kPlayerModelCustomisationIndex);
  w.varint(kByteSerializerId);
  w.u8(kModelPartAll);
  w.u8(0xFF); // end of synched data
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

// Drops `io` from the registry and tells every survivor the player left —
// Remove Entities (0x4d) then Player Info Remove (0x45), vanilla's leave burst.
// Erasure and the writes share one registry-lock scope, so a survivor's stream
// cannot be torn down mid-broadcast.
void drop_registry_entry(mc::net::Stream& io, const Player& p) {
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (auto it = g_players.begin(); it != g_players.end();) {
    if (it->io == &io)
      it = g_players.erase(it);
    else
      ++it;
  }
  const std::vector<uint8_t> despawn = make_remove_entities(p);
  const std::vector<uint8_t> remove = make_player_remove(p);
  for (const auto& o : g_players) {
    write(*o.io, o.threshold, despawn);
    write(*o.io, o.threshold, remove);
  }
}

// A registry entry is live exactly as long as this guard is. Removal is RAII
// rather than a tail block because the join burst has many `return false`
// paths after registration (a client that drops mid-burst makes a chunk write
// fail): without the guard, such a return strands a dangling `io` in g_players
// and the next broadcaster dereferences a destroyed transport.
struct RegistryEntry {
  mc::net::Stream* io;
  Player player;
  RegistryEntry(mc::net::Stream* stream, const Player& p) : io(stream), player(p) {}
  ~RegistryEntry() {
    drop_registry_entry(*io, player);
  }
  RegistryEntry(const RegistryEntry&) = delete;
  RegistryEntry& operator=(const RegistryEntry&) = delete;
};

int64_t monotonic_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void send_disconnect_json(mc::net::Stream& stream, int threshold, const std::string& reason) {
  // Only used in states where the disconnect packet id is 0x00 (login; status
  // is handled elsewhere). The login-state reason really IS a JSON text
  // component: ClientboundLoginDisconnectPacket encodes it with
  // ByteBufCodecs.lenientJson(...).apply(fromCodec(OPS, CODEC)).
  mc::net::Writer payload;
  payload.varint(0x00);
  payload.string("{\"text\":\"" + json_escape(reason) + "\"}");
  write(stream, threshold, std::move(payload).take());
}

// Play-state Disconnect (0x20): the reason is a Component encoded as network
// NBT (ClientboundDisconnectPacket uses ComponentSerialization
// .TRUSTED_CONTEXT_FREE_STREAM_CODEC, i.e. NbtOps). NOT the login-state JSON
// form — see Writer::component_text.
void send_play_disconnect_json(mc::net::Stream& stream, int threshold, const std::string& reason) {
  mc::net::Writer p;
  p.varint(kPlayDisconnectId);
  p.component_text(reason);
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
  //
  // ClientboundCustomPayloadPacket writes the payload Identifier followed by
  // the registered payload codec's body. For minecraft:brand that is
  // BrandPayload.STREAM_CODEC = CustomPacketPayload.codec(BrandPayload::write,
  // BrandPayload::new), i.e. FriendlyByteBuf.writeUtf -> [varint length][UTF-8].
  // Writing the raw bytes here (no length) made the client read the first
  // character as the length and fail with a DecoderException.
  {
    mc::net::Writer p;
    p.varint(kConfigPluginMessageId);
    p.string("minecraft:brand");
    p.string("plusmc"); // writeUtf: varint length + UTF-8 (max 64 bytes)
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
  struct ChunkKeyHash {
    size_t operator()(const std::pair<int, int>& p) const noexcept {
      // 64-bit mix: chunk coords fit int32 each; no UB shift.
      return (static_cast<uint64_t>(static_cast<uint32_t>(p.first)) << 32) |
             static_cast<uint32_t>(p.second);
    }
  };
  std::unordered_set<std::pair<int, int>, ChunkKeyHash> sent_chunks;
  // ---- block interaction state (Milestone C) ----
  // The player's inventory (Phase 3 milestone A). Creative slot writes and the
  // hotbar selection keep this in step with the client; placement and breaking
  // read the selected stack from it.
  mc::world::Inventory inventory{mc::world::kPlayerInventorySize};
  int held_slot = 0; // selected hotbar slot, 0..8
  int last_sequence = 0;
  int mining_x = 0, mining_y = 0, mining_z = 0;
  bool mining = false;
  // ---- window / menu state (Phase 3 milestone B) ----
  // The player inventory is menu 0. `state_id` is vanilla's revision counter:
  // the client echoes it on every container_click so the server can reject a
  // click made against a superseded view, so it must move on every mutation.
  // `cursor` is the stack held on the mouse (vanilla's "carried" item).
  int32_t state_id = 0;
  mc::world::ItemStack cursor;

  // ---- open container window (Phase 3 milestone C) ----
  // Window id 0 is the player inventory and is always conceptually open; any
  // other id is a container block menu the player opened (vanilla's
  // nextContainerCounter cycles these 1..100 and never returns to 0). While one
  // is open, `open` is set and *its* slot layout replaces the player menu's for
  // both clicks and updates: the container grid first, then the player's main
  // inventory and hotbar.
  struct OpenWindow {
    int id = 0;
    std::shared_ptr<mc::world::BlockContainer> container;
    int x = 0, y = 0, z = 0;
  };
  OpenWindow open;
  int next_window_id = 1;

  // ---- crafting menus (Phase 3 milestone D) ----
  // Every menu that can craft has a grid and a *derived* result slot at menu 0.
  // The player menu (window 0) carries a 2x2 grid at menu slots 1..4, exactly
  // like InventoryMenu; a crafting table opens a 3x3 at 1..9 with no armour or
  // offhand slots, exactly like CraftingMenu. The two grids are separate
  // containers (vanilla builds a fresh TransientCraftingContainer per menu), so
  // opening a crafting table cannot disturb what is in your own 2x2.
  mc::world::Inventory craft2x2{4};
  mc::world::Inventory craft3x3{9};
  mc::world::Inventory craft_result{1};
  // A smithing table's three inputs: template, base, addition (SmithingMenu
  // slots 0..2), with its derived result at slot 3.
  mc::world::Inventory smith_inputs{3};

  // Which block menu this session opened. They are mutually exclusive, so one
  // enum answers "which window is this" in a single place rather than growing a
  // flag per menu.
  enum class MenuKind { Player, CraftingTable, SmithingTable };
  MenuKind menu_kind = MenuKind::Player;

  bool crafting_table() const {
    return menu_kind == MenuKind::CraftingTable;
  }
  bool smithing_table() const {
    return menu_kind == MenuKind::SmithingTable;
  }
  // True for any menu this server opened, as opposed to the player's own.
  bool block_menu() const {
    return open.container != nullptr || menu_kind != MenuKind::Player;
  }

  mc::world::Inventory& craft_grid() {
    return crafting_table() ? craft3x3 : craft2x2;
  }
  const mc::world::Inventory& craft_grid() const {
    return crafting_table() ? craft3x3 : craft2x2;
  }
  int craft_grid_side() const {
    return crafting_table() ? 3 : 2;
  }

  // Whether the player is holding sneak, which is how vanilla tells "open the
  // chest" from "place a block against the chest". Tracked from player_input.
  bool sneaking = false;
};

// The stack in the player's selected hotbar slot. Placement uses it as the
// block source, breaking uses it for the drop's tool gate, and /give fills it.
const mc::world::ItemStack& held_stack(const PlayState& st) {
  return st.inventory.get(st.held_slot);
}

// The selected stack's item name, or "" when the hand is empty.
std::string held_item_name(const PlayState& st) {
  const mc::world::ItemStack& held = held_stack(st);
  if (held.empty())
    return {};
  return std::string(mc::world::ItemRegistry::instance().name_of(held.item));
}

std::string item_name_of(const mc::world::ItemStack& stack) {
  if (stack.empty())
    return {};
  return std::string(mc::world::ItemRegistry::instance().name_of(stack.item));
}

// The inventory slot a placement should use: the hand the client says it used
// (0 = main, 1 = offhand) when that hand holds a block item, else the other
// hand. Vanilla's ServerPlayerGameMode.useItemOn falls back like this, which is
// what makes placing a block from the offhand work with an empty main hand.
int placement_source_slot(const PlayState& st, uint32_t hand) {
  const int first = hand == 1 ? mc::world::kOffhandSlot : st.held_slot;
  const int second = hand == 1 ? st.held_slot : mc::world::kOffhandSlot;
  const int order[2] = {first, second};
  for (int slot : order) {
    const mc::world::ItemStack& stack = st.inventory.get(slot);
    if (!stack.empty() && mc::world::ItemRegistry::instance().is_block_item(stack.item))
      return slot;
  }
  return -1;
}

// Damages the main-hand tool by one for a block broken in survival and reports
// whether the item broke. Vanilla only damages items that carry a tool
// component (a bare hand, a torch or armour is unaffected).
bool damage_main_hand_tool(PlayState& st) {
  mc::world::ItemStack stack = st.inventory.get(st.held_slot);
  if (!stack.has_tool())
    return false;
  const bool broke = stack.damage_by(1);
  st.inventory.set(st.held_slot, stack);
  return broke;
}

// ---- Window protocol (Phase 3, milestones B and C) -------------------------
//
// The player inventory is menu 0 (InventoryMenu, its reserved id). The client is
// told the whole menu content when a window opens and then gets a single
// container_set_slot after each server-side mutation, which is how vanilla keeps
// an open inventory and the hotbar in step without re-sending everything.
//
// A container the player opened by right-clicking a block is menu 1, 2, ... and
// its slot layout is the container grid first, then the player's main inventory
// and hotbar — exactly vanilla's `ChestMenu`/`HopperMenu`/... layout, which is
// `AbstractContainerMenu`'s "container slots + 36 player slots". The player's
// armour/offhand/crafting slots are *not* part of such a menu.
//
// Slot numbers on the wire are *menu* numbers, never inventory numbers — see the
// two numberings in world/inventory.h; the mapping helpers do the translation.

void bump_state_id(PlayState& st) {
  ++st.state_id;
}

// The 46 player-menu slots in menu order. The inventory backs the armour,
// main, hotbar and offhand slots; the craft area (result at 0, the 2x2 grid at
// 1..4) is the menu's own, exactly like InventoryMenu's resultSlots/craftSlots.
std::vector<mc::world::ItemStack> player_menu_slots(const PlayState& st) {
  std::vector<mc::world::ItemStack> slots(static_cast<size_t>(mc::world::kPlayerMenuSize));
  slots[static_cast<size_t>(mc::world::kMenuResultSlot)] = st.craft_result.get(0);
  for (int i = 0; i < mc::world::kMenuCraftSlots; ++i)
    slots[static_cast<size_t>(mc::world::kMenuCraftFirstSlot + i)] = st.craft2x2.get(i);
  for (int menu = 0; menu < mc::world::kPlayerMenuSize; ++menu) {
    const int inv = mc::world::menu_slot_to_inventory_slot(menu);
    if (inv >= 0)
      slots[static_cast<size_t>(menu)] = st.inventory.get(inv);
  }
  return slots;
}

// The crafting table's 46 slots: result, the 3x3 grid, then main and hotbar.
// CraftingMenu has no armour, offhand or 2x2, so the layout is not the player
// menu's with a bigger grid — the player slot *numbers* shift too.
std::vector<mc::world::ItemStack> crafting_table_menu_slots(const PlayState& st) {
  std::vector<mc::world::ItemStack> slots;
  slots.reserve(static_cast<size_t>(mc::world::kCraftingMenuSize));
  slots.push_back(st.craft_result.get(0));
  for (int i = 0; i < 9; ++i)
    slots.push_back(st.craft3x3.get(i));
  for (int i = 0; i < mc::world::kMainSlots; ++i)
    slots.push_back(st.inventory.get(mc::world::kMainFirstSlot + i));
  for (int i = 0; i < mc::world::kHotbarSlots; ++i)
    slots.push_back(st.inventory.get(mc::world::kHotbarFirstSlot + i));
  return slots;
}

// The smithing table's 40 slots, in wire order: template, base, addition,
// result, then main and hotbar (SmithingMenu's item-combiner slots followed by
// the standard 36).
std::vector<mc::world::ItemStack> smithing_menu_slots(const PlayState& st) {
  std::vector<mc::world::ItemStack> slots;
  slots.reserve(static_cast<size_t>(mc::world::kSmithingMenuSize));
  for (int i = 0; i < mc::world::kSmithingInputSlots; ++i)
    slots.push_back(st.smith_inputs.get(i));
  slots.push_back(st.craft_result.get(0));
  for (int i = 0; i < mc::world::kMainSlots; ++i)
    slots.push_back(st.inventory.get(mc::world::kMainFirstSlot + i));
  for (int i = 0; i < mc::world::kHotbarSlots; ++i)
    slots.push_back(st.inventory.get(mc::world::kHotbarFirstSlot + i));
  return slots;
}

// The menu slots of whatever window is open, in wire order.
std::vector<mc::world::ItemStack> current_menu_slots(const PlayState& st) {
  if (!st.open.container) {
    switch (st.menu_kind) {
    case PlayState::MenuKind::CraftingTable:
      return crafting_table_menu_slots(st);
    case PlayState::MenuKind::SmithingTable:
      return smithing_menu_slots(st);
    case PlayState::MenuKind::Player:
      break;
    }
    return player_menu_slots(st);
  }
  const auto& container = *st.open.container;
  std::vector<mc::world::ItemStack> slots;
  // The whole container: a double chest's menu shows both halves' 54 slots.
  const int n = container.total_slots();
  slots.reserve(static_cast<size_t>(n) + mc::world::kMainSlots + mc::world::kHotbarSlots);
  for (int i = 0; i < n; ++i)
    slots.push_back(container.inventory.get(i));
  for (int i = 0; i < mc::world::kMainSlots; ++i)
    slots.push_back(st.inventory.get(mc::world::kMainFirstSlot + i));
  for (int i = 0; i < mc::world::kHotbarSlots; ++i)
    slots.push_back(st.inventory.get(mc::world::kHotbarFirstSlot + i));
  return slots;
}

// Resolves a menu slot of the open window into the inventory that backs it.
// Returns an invalid ref for slots the menu does not have.
struct SlotRef {
  mc::world::Inventory* inv = nullptr;
  int index = -1;
  bool valid() const {
    return inv != nullptr && index >= 0;
  }
};

// Whether the open window has a derived result slot — the player menu, a
// crafting table or a smithing table, as opposed to a storage container.
bool menu_has_result(const PlayState& st) {
  return !st.open.container;
}

// The menu slot the open menu's derived result is shown at. It is 0 for the
// player menu and a crafting table, but 3 for a smithing table (its three
// inputs come first), so nothing may hard-code it.
int menu_result_slot(const PlayState& st) {
  return st.smithing_table() ? mc::world::kSmithingResultSlot : mc::world::kMenuResultSlot;
}

// How many grid slots the open menu's craft area has (4 for the player's 2x2,
// 9 for a crafting table).
int craft_grid_slots(const PlayState& st) {
  return st.craft_grid_side() * st.craft_grid_side();
}

// True when this menu slot belongs to the craft area (the result, or a grid
// cell). Changing one of those re-derives the result.
bool is_craft_area_slot(const PlayState& st, int menu_slot) {
  if (!menu_has_result(st))
    return false;
  // A smithing table's inputs and result are its own four leading slots.
  if (st.smithing_table())
    return menu_slot >= 0 && menu_slot <= mc::world::kSmithingResultSlot;
  if (menu_slot == mc::world::kMenuResultSlot)
    return true;
  return menu_slot >= mc::world::kMenuCraftFirstSlot &&
         menu_slot < mc::world::kMenuCraftFirstSlot + craft_grid_slots(st);
}

SlotRef resolve_menu_slot(PlayState& st, int menu_slot) {
  if (menu_slot < 0)
    return {};
  if (st.open.container) {
    const int n = st.open.container->total_slots();
    if (menu_slot < n)
      return {&st.open.container->inventory, menu_slot};
    const int off = menu_slot - n;
    if (off < mc::world::kMainSlots)
      return {&st.inventory, mc::world::kMainFirstSlot + off};
    if (off < mc::world::kMainSlots + mc::world::kHotbarSlots)
      return {&st.inventory, mc::world::kHotbarFirstSlot + (off - mc::world::kMainSlots)};
    return {};
  }
  if (st.smithing_table()) {
    // SmithingMenu: template/base/addition 0..2, result 3, then main 4..30 and
    // hotbar 31..39.
    if (menu_slot < mc::world::kSmithingInputSlots)
      return {&st.smith_inputs, menu_slot};
    if (menu_slot == mc::world::kSmithingResultSlot)
      return {&st.craft_result, 0};
    const int player = menu_slot - mc::world::kSmithingMenuMainFirstSlot;
    if (player >= 0 && player < mc::world::kMainSlots)
      return {&st.inventory, mc::world::kMainFirstSlot + player};
    if (player >= mc::world::kMainSlots && player < mc::world::kMainSlots + mc::world::kHotbarSlots)
      return {&st.inventory, mc::world::kHotbarFirstSlot + (player - mc::world::kMainSlots)};
    return {};
  }
  // Crafting menus: the result at 0, the grid at 1..4 (player) or 1..9
  // (crafting table), then the player's slots at 10..45 for the table and
  // 5..45 for the player menu (armour first, head-first).
  if (menu_slot == mc::world::kMenuResultSlot)
    return {&st.craft_result, 0};
  const int grid_slots = craft_grid_slots(st);
  const int off = menu_slot - mc::world::kMenuCraftFirstSlot;
  if (off >= 0 && off < grid_slots)
    return {&st.craft_grid(), off};
  if (st.crafting_table()) {
    const int player = off - grid_slots; // 0..35: main then hotbar
    if (player >= 0 && player < mc::world::kMainSlots)
      return {&st.inventory, mc::world::kMainFirstSlot + player};
    if (player >= mc::world::kMainSlots && player < mc::world::kMainSlots + mc::world::kHotbarSlots)
      return {&st.inventory, mc::world::kHotbarFirstSlot + (player - mc::world::kMainSlots)};
    return {};
  }
  const int inv = mc::world::menu_slot_to_inventory_slot(menu_slot);
  if (inv < 0)
    return {};
  return {&st.inventory, inv};
}

// The grid as the recipe engine sees it.
mc::world::CraftingGrid craft_grid_view(const PlayState& st) {
  const int side = st.craft_grid_side();
  mc::world::CraftingGrid grid = mc::world::CraftingGrid::of(side, side);
  for (int i = 0; i < side * side; ++i)
    grid.items[static_cast<size_t>(i)] = st.craft_grid().get(i);
  return grid;
}

// Vanilla's CraftingMenu.slotChangedCraftingGrid: re-derive the result slot
// from the grid. It sends nothing itself — the caller batches slot 0 with the
// click's other updates, the way AbstractContainerMenu.broadcastChanges runs
// after slotsChanged.
void recompute_craft_result(PlayState& st) {
  st.craft_result.set_empty(0);
  if (auto match = mc::world::find_crafting_recipe(craft_grid_view(st)))
    st.craft_result.set(
        0, mc::world::ItemStack::of_id(match->recipe->result_item, match->result_count));
}

// SmithingMenu.createResult: the result the three inputs make. Smithing trims
// are not modelled, so a trim-only combination leaves the result empty where
// vanilla would show the trimmed item.
void recompute_smith_result(PlayState& st) {
  st.craft_result.set_empty(0);
  if (auto match = mc::world::find_smithing_recipe(st.smith_inputs.get(0), st.smith_inputs.get(1),
                                                   st.smith_inputs.get(2)))
    st.craft_result.set(
        0, mc::world::ItemStack::of_id(match->recipe->result_item, match->result_count));
}

// The derived result of whichever menu is open.
void recompute_menu_result(PlayState& st) {
  if (st.smithing_table())
    recompute_smith_result(st);
  else
    recompute_craft_result(st);
}

// ResultSlot.onTake: one item out of every non-empty grid cell. (Vanilla then
// puts each ingredient's crafting remainder back — a bucket, a bottle — which
// this milestone does not model; see docs/PHASE3.md.)
void consume_craft_grid(PlayState& st) {
  mc::world::Inventory& grid = st.craft_grid();
  for (int i = 0; i < grid.size(); ++i) {
    mc::world::ItemStack stack = grid.get(i);
    if (stack.empty())
      continue;
    if (--stack.count <= 0)
      stack.clear();
    grid.set(i, stack);
  }
}

// SmithingMenu.onTake: one item out of each of the three inputs.
void consume_smith_inputs(PlayState& st) {
  for (int i = 0; i < st.smith_inputs.size(); ++i) {
    mc::world::ItemStack stack = st.smith_inputs.get(i);
    if (stack.empty())
      continue;
    if (--stack.count <= 0)
      stack.clear();
    st.smith_inputs.set(i, stack);
  }
}

// Taking the result consumes one item from each of the menu's own input slots:
// every non-empty grid cell for a crafting menu, or each of the three smithing
// inputs.
void consume_menu_inputs(PlayState& st) {
  if (st.smithing_table())
    consume_smith_inputs(st);
  else
    consume_craft_grid(st);
}

// ItemCombinerMenu.removed -> clearContainer: a smithing table's inputs belong
// to the menu, so closing the window hands them back like a crafting grid.
void return_smith_inputs(PlayState& st) {
  for (int i = 0; i < st.smith_inputs.size(); ++i) {
    const mc::world::ItemStack stack = st.smith_inputs.get(i);
    if (stack.empty())
      continue;
    st.smith_inputs.set_empty(i);
    st.inventory.add(stack, st.held_slot);
  }
  st.craft_result.set_empty(0);
}

// Vanilla's CraftingMenu.removed() -> clearContainer(player, craftSlots): the
// grid belongs to the menu, so closing the window hands the contents back (and
// vanilla drops whatever does not fit; item entities are not modelled yet, so
// that remainder is lost — a documented limitation).
void return_craft_grid(PlayState& st) {
  mc::world::Inventory& grid = st.craft_grid();
  for (int i = 0; i < grid.size(); ++i) {
    const mc::world::ItemStack stack = grid.get(i);
    if (stack.empty())
      continue;
    grid.set_empty(i);
    st.inventory.add(stack, st.held_slot);
  }
  st.craft_result.set_empty(0);
}

// The stack a menu slot currently holds (empty for an unbacked slot).
mc::world::ItemStack menu_slot_value(PlayState& st, int menu_slot) {
  const SlotRef ref = resolve_menu_slot(st, menu_slot);
  return ref.valid() ? ref.inv->get(ref.index) : mc::world::ItemStack{};
}

// The container id every window packet must carry for the menu the player is
// looking at. Window 0 is the player inventory menu; a *crafting table* is its
// own window even though it has no block container behind it, so it has to be
// reported by `st.open.id` — writing 0 there makes open_screen name one window
// and container_set_content another, and a real client ignores the content
// (its containerMenu.containerId is the id open_screen gave it) and drops every
// click. Only "no menu but the player's own" is id 0.
int current_window_id(const PlayState& st) {
  if (st.block_menu())
    return st.open.id;
  return mc::protocol::kPlayerContainerId;
}

// container_set_content (0x12): [varint container id][varint state id][varint
// stack count][stacks...][carried stack]. Sent whole rather than incrementally
// so a client whose local prediction diverged resnaps to the server's truth.
bool send_container_content(PlayState& st) {
  mc::net::Writer w;
  w.varint(kPlayContainerSetContentId);
  w.varint(static_cast<uint32_t>(current_window_id(st)));
  w.varint(static_cast<uint32_t>(st.state_id));
  const std::vector<mc::world::ItemStack> slots = current_menu_slots(st);
  w.varint(static_cast<uint32_t>(slots.size()));
  for (const auto& s : slots)
    mc::world::write_item_stack(w, s);
  mc::world::write_item_stack(w, st.cursor);
  return write(*st.io, st.threshold, std::move(w).take());
}

// container_set_slot (0x14): [varint container id][varint state id][i16 slot]
// [stack]. `menu_slot` is validated against the open menu's size by the caller.
bool send_slot_update(PlayState& st, int menu_slot) {
  if (menu_slot < 0)
    return true;
  mc::net::Writer w;
  w.varint(kPlayContainerSetSlotId);
  w.varint(static_cast<uint32_t>(current_window_id(st)));
  w.varint(static_cast<uint32_t>(st.state_id));
  w.u16(static_cast<uint16_t>(static_cast<int16_t>(menu_slot)));
  mc::world::write_item_stack(w, menu_slot_value(st, menu_slot));
  return write(*st.io, st.threshold, std::move(w).take());
}

// set_cursor_item (0x60): [stack]. Just the stack — no container id or slot.
bool send_cursor_item(PlayState& st) {
  mc::net::Writer w;
  w.varint(kPlaySetCursorItemId);
  mc::world::write_item_stack(w, st.cursor);
  return write(*st.io, st.threshold, std::move(w).take());
}

// The open window's menu slot that shows a player *inventory* slot, or -1 when
// the slot is not part of the open menu (armour/offhand while a chest is up).
int menu_slot_of_inventory(const PlayState& st, int inv_slot) {
  if (!st.open.container) {
    if (st.smithing_table()) {
      // SmithingMenu: main at 4..30 and hotbar at 31..39; the armour and
      // offhand slots are not part of this menu at all, so they have no slot.
      if (inv_slot >= mc::world::kMainFirstSlot &&
          inv_slot < mc::world::kMainFirstSlot + mc::world::kMainSlots)
        return mc::world::kSmithingMenuMainFirstSlot + (inv_slot - mc::world::kMainFirstSlot);
      if (inv_slot >= mc::world::kHotbarFirstSlot &&
          inv_slot < mc::world::kHotbarFirstSlot + mc::world::kHotbarSlots)
        return mc::world::kSmithingMenuHotbarFirstSlot + (inv_slot - mc::world::kHotbarFirstSlot);
      return -1;
    }
    if (!st.crafting_table())
      return mc::world::inventory_slot_to_menu_slot(inv_slot);
    // CraftingMenu: main at 10..36 and hotbar at 37..45; the armour and offhand
    // slots are not part of this menu at all, so they have no menu slot.
    if (inv_slot >= mc::world::kMainFirstSlot &&
        inv_slot < mc::world::kMainFirstSlot + mc::world::kMainSlots)
      return mc::world::kCraftingMenuMainFirstSlot + (inv_slot - mc::world::kMainFirstSlot);
    if (inv_slot >= mc::world::kHotbarFirstSlot &&
        inv_slot < mc::world::kHotbarFirstSlot + mc::world::kHotbarSlots)
      return mc::world::kCraftingMenuHotbarFirstSlot + (inv_slot - mc::world::kHotbarFirstSlot);
    return -1;
  }
  const int n = st.open.container->total_slots();
  if (inv_slot >= mc::world::kMainFirstSlot &&
      inv_slot < mc::world::kMainFirstSlot + mc::world::kMainSlots)
    return n + (inv_slot - mc::world::kMainFirstSlot);
  if (inv_slot >= mc::world::kHotbarFirstSlot &&
      inv_slot < mc::world::kHotbarFirstSlot + mc::world::kHotbarSlots)
    return n + mc::world::kMainSlots + (inv_slot - mc::world::kHotbarFirstSlot);
  return -1;
}

// Records a server-side mutation of `inv_slot` and pushes it to the client
// through whichever window is open.
bool sync_slot(PlayState& st, int inv_slot) {
  const int menu = menu_slot_of_inventory(st, inv_slot);
  if (menu < 0)
    return true;
  bump_state_id(st);
  return send_slot_update(st, menu);
}

// Pushes a player-inventory slot to the *player menu* (window 0) at its
// InventoryMenu number, whatever window we think is open.
//
// Vanilla's handleSetCreativeModeSlot does exactly this — it writes through
// `inventoryMenu.getSlot(slot)` and then `inventoryMenu.broadcastChanges()`,
// whose synchronizer tags the packet with the inventory menu's own container
// id (0) and menu slot. Routing the same write through an open container
// window (whose player slots are numbered 54..89) is not merely untidy: the
// only screen that sends set_creative_mode_slot is the creative inventory
// screen, and the client applies a packet addressed to window 0 by indexing
// its own 46-slot inventoryMenu — a 54 there raises IndexOutOfBoundsException
// inside the packet handler and the client drops the connection.
bool sync_player_slot(PlayState& st, int inv_slot) {
  const int menu = mc::world::inventory_slot_to_menu_slot(inv_slot);
  if (menu < 0)
    return true;
  bump_state_id(st);
  mc::net::Writer w;
  w.varint(kPlayContainerSetSlotId);
  w.varint(static_cast<uint32_t>(mc::protocol::kPlayerContainerId));
  w.varint(static_cast<uint32_t>(st.state_id));
  w.u16(static_cast<uint16_t>(static_cast<int16_t>(menu)));
  mc::world::write_item_stack(w, st.inventory.get(inv_slot));
  return write(*st.io, st.threshold, std::move(w).take());
}

// Marks an open container changed so the world writes it out on the next flush.
void touch_container(PlayState& st) {
  if (st.open.container && st.settings->world)
    st.settings->world->mark_container_dirty(st.open.x, st.open.y, st.open.z);
}

// open_screen (0x3b). Layout from ClientboundOpenScreenPacket (26.2):
//   [container id: varint] [menu type: menu-registry id varint] [title component]
// i.e. StreamCodec.composite(CONTAINER_ID, getContainerId, registry(MENU),
// getType, TRUSTED_STREAM_CODEC, getTitle) — **the container id comes first**.
// The title is a network NBT component (ComponentSerialization.TRUSTED_STREAM_CODEC),
// the same encoding as system chat — not a JSON string.
//
// Writing the two ids the other way round (menu id first) does not fail loudly,
// which is why it survived so long: the client reads our menu id as *its* window
// id, so every click it sends back is addressed to a window the server does not
// have and gets dropped ("I can't put anything in / can't open it again"), and it
// reads our window id as the menu type, so it draws whatever screen the registry
// happens to hold at that index (window 5 = generic_9x6, so a plain single chest
// showed a full 54-slot double-chest screen). Worse, `ByteBufCodecs.registry`
// validates the id: the menu registry has 25 entries, so the 26th window opened
// in a session threw inside the packet handler and the client dropped the
// connection with "Failed to decode packet 'clientbound/minecraft:open_screen'".
bool send_open_screen(PlayState& st, int window_id, int menu_id, const char* title) {
  mc::net::Writer w;
  w.varint(kPlayOpenScreenId);
  w.varint(static_cast<uint32_t>(window_id)); // CONTAINER_ID
  w.varint(static_cast<uint32_t>(menu_id));   // menu registry id
  w.component_text(title);
  return write(*st.io, st.threshold, std::move(w).take());
}

// container_close (0x11, clientbound): [varint container id]. Sent when the
// server closes a window the player did not (a container block was broken, ...).
bool send_window_closed(PlayState& st, int window_id) {
  mc::net::Writer w;
  w.varint(kPlayContainerCloseId);
  w.varint(static_cast<uint32_t>(window_id));
  return write(*st.io, st.threshold, std::move(w).take());
}

// Closes the open container window, persisting it first. `notify_client` sends
// the clientbound container_close, which vanilla echoes when the player's own
// close is what triggered it too.
//
// The carried stack goes back to the player's inventory, exactly as vanilla's
// `ServerPlayer.doCloseContainer` does through `inventoryMenu.transferState`.
// Leaving it on the cursor instead would desync the two sides: the *client*
// returns the stack on its own when the window closes, so a server that kept it
// would disagree about both the cursor and the inventory until the next click
// is rejected as stale.
const char* menu_block_name(PlayState::MenuKind kind) {
  switch (kind) {
  case PlayState::MenuKind::CraftingTable:
    return "minecraft:crafting_table";
  case PlayState::MenuKind::SmithingTable:
    return "minecraft:smithing_table";
  case PlayState::MenuKind::Player:
    break;
  }
  return "";
}

void close_open_window(PlayState& st, bool notify_client) {
  if (!st.block_menu())
    return;
  touch_container(st);
  const int closed_id = st.open.id;
  log::debug("window ", closed_id, ": close ",
             st.open.container ? st.open.container->block
                               : std::string_view(menu_block_name(st.menu_kind)),
             notify_client ? "" : " (player)");
  // A block menu's own slots (a crafting table's grid, a smithing table's three
  // inputs) belong to the menu — vanilla's CraftingMenu.removed and
  // ItemCombinerMenu.removed clear them back to the player. The player menu's
  // own 2x2 does not: that menu lives for the whole session, so its grid
  // survives closing the inventory.
  const bool returned_own_slots = st.menu_kind != PlayState::MenuKind::Player;
  if (st.crafting_table())
    return_craft_grid(st);
  else if (st.smithing_table())
    return_smith_inputs(st);
  st.menu_kind = PlayState::MenuKind::Player;
  st.open = PlayState::OpenWindow{};
  if (!st.cursor.empty()) {
    const int leftover = st.inventory.add(st.cursor, st.held_slot);
    st.cursor.count = leftover;
    if (leftover <= 0)
      st.cursor.clear();
    bump_state_id(st);
    send_container_content(st);
    send_cursor_item(st);
  } else if (returned_own_slots) {
    // Those slots went back into the inventory, which the client cannot know:
    // its own screen is already gone. Re-state the player menu, which is what
    // the client's clientSideCloseContainer resyncs from anyway.
    bump_state_id(st);
    send_container_content(st);
  }
  if (notify_client)
    send_window_closed(st, closed_id);
}

// Opens a container as a fresh window and syncs it to the client: open_screen
// with the menu type, then the whole slot content and the cursor. Vanilla
// closes whatever menu is open first and returns the carried stack to the
// player's inventory; we keep it on the cursor instead, which loses nothing.
void open_container_window(PlayState& st,
                           const std::shared_ptr<mc::world::BlockContainer>& container, int x,
                           int y, int z) {
  if (st.open.container && st.open.container == container) {
    // Already looking at this container — which for a double chest includes the
    // *other* half, so the two blocks are one window rather than two. Refresh
    // its contents so a client that drifted recovers, and remember which part
    // the player clicked (the save path marks every part either way).
    //
    // Deliberately no open_screen and no clientbound close here: the client's
    // menu already is this container, and re-stating it would tear the screen
    // down and rebuild it (a visible flash on every click, and on a double
    // chest on every step between the halves). A close + open would also widen
    // the window in which the client has no screen at all, and a creative
    // player who opens the inventory in that gap ends up with a client screen
    // and a server window that disagree — what made set_creative_mode_slot
    // land outside the creative menu and drop the connection.
    st.open.x = x;
    st.open.y = y;
    st.open.z = z;
    send_container_content(st);
    send_cursor_item(st);
    return;
  }
  if (st.block_menu())
    close_open_window(st, true);
  st.open.id = st.next_window_id;
  // Vanilla's ServerPlayer.nextContainerCounter: window ids cycle 1..100. That
  // also keeps them a single-byte varint on the wire, which matters because
  // CONTAINER_ID is a varint, not a byte — an id of 128+ written as one byte
  // would have its high bit read as a continuation and corrupt the packet.
  st.next_window_id = st.next_window_id % 100 + 1;
  st.open.container = container;
  st.open.x = x;
  st.open.y = y;
  st.open.z = z;
  log::debug("window ", st.open.id, ": open ", container->block, " menu ", container->menu_id(),
             " at (", x, ",", y, ",", z, ")", container->is_double() ? " [double]" : "");
  bump_state_id(st);
  send_open_screen(st, st.open.id, container->menu_id(), container->spec.title);
  send_container_content(st);
  send_cursor_item(st);
}

// Opens a block menu that has no storage behind it but still owns its slot
// layout and its transient containers (a crafting table's grid, a smithing
// table's three inputs). Vanilla builds a new menu per open, so a reopened
// table never shows the last session's leftovers; close_open_window hands the
// previous menu's own slots back first. Re-right-clicking the table we already
// have open just re-states it, like a container, so the screen does not flash.
void open_block_menu_window(PlayState& st, PlayState::MenuKind kind, int x, int y, int z,
                            int menu_id, const char* title) {
  if (st.menu_kind == kind && st.open.x == x && st.open.y == y && st.open.z == z) {
    send_container_content(st);
    send_cursor_item(st);
    return;
  }
  if (st.block_menu())
    close_open_window(st, true);
  st.menu_kind = kind;
  st.open.id = st.next_window_id;
  st.next_window_id = st.next_window_id % 100 + 1;
  st.open.x = x;
  st.open.y = y;
  st.open.z = z;
  recompute_menu_result(st);
  log::debug("window ", st.open.id, ": open ", menu_block_name(kind), " menu ", menu_id, " at (", x,
             ",", y, ",", z, ")");
  bump_state_id(st);
  send_open_screen(st, st.open.id, menu_id, title);
  send_container_content(st);
  send_cursor_item(st);
}

void open_crafting_window(PlayState& st, int x, int y, int z) {
  open_block_menu_window(st, PlayState::MenuKind::CraftingTable, x, y, z,
                         mc::world::kMenuCraftingTypeId, "Crafting");
}

void open_smithing_window(PlayState& st, int x, int y, int z) {
  open_block_menu_window(st, PlayState::MenuKind::SmithingTable, x, y, z,
                         mc::world::kMenuSmithingTypeId, "Smithing");
}

// ServerboundContainerClosePacket (0x13): [varint container id]. The player closed
// the window (Esc, or the inventory key). Vanilla answers with the clientbound
// close, so stray clicks on the old id cannot be applied.
void handle_container_close(PlayState& st, mc::net::Reader& r) {
  uint32_t container_id = 0;
  if (!r.varint(&container_id))
    return;
  if (!st.block_menu())
    return;
  // Vanilla ignores a close for a window it does not have open. Accept the
  // player inventory's id (0) as well: the client closes whatever menu it had
  // focused, and a mismatch must never leave us holding a window the client
  // has already dropped — that is what wedges "right-click does nothing".
  if (container_id != static_cast<uint32_t>(st.open.id) &&
      container_id != static_cast<uint32_t>(mc::protocol::kPlayerContainerId))
    return;
  // No clientbound close: vanilla answers ServerboundContainerClosePacket with
  // ServerPlayer.doCloseContainer(), which does not send one (only the
  // *server*-initiated closeContainer() does). Echoing it here made the client
  // run clientSideCloseContainer() on whatever screen it had by then — so
  // pressing E on a chest (which vanilla turns into "close the chest and open
  // my inventory") closed the inventory screen the client had just opened.
  close_open_window(st, false);
}

// ServerboundPlayerInputPacket (0x2b): [u8 flags] — forward/backward/left/
// right/jump/shift/sprint. Only sneak is used: it is what tells "open the
// chest" apart from "place a block against the chest".
void handle_player_input(PlayState& st, mc::net::Reader& r) {
  uint8_t flags = 0;
  if (!r.u8(&flags))
    return;
  st.sneaking = (flags & 0x20) != 0;
}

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

// Chunk-send pacing. Vanilla's server sends `desiredChunksPerTick` chunks and
// waits for the client's ServerboundChunkBatchReceivedPacket before the next
// batch, so a slow client is never handed more mesh work than it can chew. We
// send a fixed budget per 50 ms tick instead of ack-driven backpressure: it is
// the same idea (see SessionSettings::chunks_per_tick for why it matters) with
// no reactor changes.
constexpr int kChunkTickMs = 50;

struct ChunkPacer {
  int per_tick = 9;
  int since_pause = 0;

  void note() {
    if (per_tick <= 0 || ++since_pause < per_tick)
      return;
    since_pause = 0;
    std::this_thread::sleep_for(std::chrono::milliseconds(kChunkTickMs));
  }
};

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
    return; // same chunk: nothing new to send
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
  // Set Chunk Cache Center. The client's chunk cache is a fixed-size grid sized
  // by Set Chunk Cache Radius and *centered* by this packet; any chunk outside
  // the current center + radius is dropped on arrival. Vanilla sends it from
  // ChunkMap whenever the player's chunk changes, so a client that never gets
  // it keeps its cache anchored at spawn no matter how far it walks — the
  // streamed chunks are then silently rejected and the world stops loading.
  {
    mc::net::Writer c;
    c.varint(kPlaySetCenterChunkId);
    c.varint(static_cast<uint32_t>(cx));
    c.varint(static_cast<uint32_t>(cz));
    if (!write(*st.io, st.threshold, std::move(c).take()))
      return;
  }
  if (need.empty())
    return;
  {
    mc::net::Writer start;
    start.varint(kPlayChunkBatchStartId);
    if (!write(*st.io, st.threshold, std::move(start).take()))
      return;
    ChunkPacer pacer{s.chunks_per_tick};
    for (const auto& [x, z] : need) {
      st.sent_chunks.emplace(x, z);
      mc::net::Writer c;
      c.reserve(50 * 1024); // typical chunk body is 5-40 KB
      c.varint(kPlayChunkDataId);
      c.bytes(chunk_body_for(x, z, s, st.name));
      if (!write(*st.io, st.threshold, std::move(c).take()))
        return;
      pacer.note();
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

// Resolves the air block state id (always 0).
int32_t air_state_id() {
  return 0;
}

// ---------------------------------------------------------------------------
// Block drops (Milestone F)
// ---------------------------------------------------------------------------

// Resolves an item name to its 26.2 network id (defined near /give below).
bool resolve_item_id(const std::string& normalized, int32_t* out_id);

// The item entity's Set Entity Data / Add Entity bytes are built by the
// byte-pinned builders in server/entity_packets.h (unit-tested directly).

// Spawns one dropped item stack in the world and tells every player in play
// about it (vanilla broadcasts drops to all viewers of the chunk; we have one
// shared registry, so "everyone" is the same set).
void spawn_item_drop(int bx, int by, int bz, const mc::world::BlockDrop& drop) {
  int32_t item_id = -1;
  if (!resolve_item_id(drop.item, &item_id) || item_id <= 0) {
    log::warn("drop: unknown item '", drop.item, "' (broken block not spawned)");
    return;
  }
  const int32_t eid = static_cast<int32_t>(g_next_entity_id.fetch_add(1));
  uint8_t uuid[16];
  const uint64_t tag = static_cast<uint64_t>(eid);
  for (int i = 0; i < 8; ++i)
    uuid[i] = static_cast<uint8_t>(tag >> (8 * i));
  for (int i = 0; i < 8; ++i)
    uuid[8 + i] = static_cast<uint8_t>(0x40 + i);
  uuid[6] = static_cast<uint8_t>((uuid[6] & 0x0F) | 0x40); // version 4 nibble
  uuid[8] = static_cast<uint8_t>((uuid[8] & 0x3F) | 0x80); // RFC 4122 variant

  const double dx = static_cast<double>(bx) + 0.5;
  const double dy = static_cast<double>(by) + 0.5;
  const double dz = static_cast<double>(bz) + 0.5;
  const std::vector<uint8_t> spawn = make_item_entity_spawn(eid, uuid, dx, dy, dz);
  const std::vector<uint8_t> data = make_item_entity_data(eid, item_id, drop.count);
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& p : g_players) {
    write(*p.io, p.threshold, spawn);
    write(*p.io, p.threshold, data);
  }
}

struct BlockPos {
  int x, y, z;
};
BlockPos decode_block_pos(int64_t raw) {
  int x = static_cast<int>(raw >> 38);
  if (x >= 0x2000000)
    x -= 0x4000000;
  int z = static_cast<int>((raw >> 12) & 0x3FFFFFF);
  if (z >= 0x2000000)
    z -= 0x4000000;
  int y = static_cast<int>(raw & 0xFFF);
  if (y >= 0x800)
    y -= 0x1000; // 12-bit sign extend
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
  auto floor_div16 = [](int v) -> int { return v >= 0 ? v / 16 : (v - 15) / 16; };
  auto local_coord = [](int v) -> int { return static_cast<int>(static_cast<unsigned>(v) & 0xFU); };
  auto do_break = [&](int bx, int by, int bz, uint32_t seq) {
    if (!st.settings->world)
      return;
    if (!is_y_in_world(by, *st.settings)) {
      write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(seq)));
      return;
    }
    // Resolve what the broken block was (before overwriting it), so surviving
    // players get the vanilla drop. Creative breaks yield nothing.
    uint8_t cur_gm = 0;
    {
      std::lock_guard<std::mutex> lock(g_players_mutex);
      for (const auto& pl : g_players)
        if (pl.io == st.io) {
          cur_gm = pl.gamemode;
          break;
        }
    }
    const int cx = floor_div16(bx);
    const int cz = floor_div16(bz);
    const mc::world::BlockStateKey broken =
        st.settings->world->get_block_state(cx, cz, local_coord(bx), by, local_coord(bz));
    std::vector<mc::world::BlockDrop> drops;
    if (cur_gm == 0 && broken.name != "minecraft:air")
      drops = mc::world::resolve_block_drops(broken, held_item_name(st));
    // A container block spills the contents of the half being destroyed in
    // every gamemode (vanilla's BlockEntity.preRemoveSideEffects ->
    // Containers.dropContents). For a double chest the *other* half keeps its
    // own items, which detach_container_part hands back to a fresh single
    // container. Any viewer of the destroyed half has their window closed.
    const std::vector<mc::world::ItemStack> spilled =
        st.settings->world->detach_container_part(bx, by, bz, broken);
    for (const mc::world::ItemStack& stack : spilled) {
      if (!stack.empty())
        drops.push_back(mc::world::BlockDrop{
            std::string(mc::world::ItemRegistry::instance().name_of(stack.item)), stack.count});
    }
    if (st.open.container) {
      const mc::world::BlockPosKey here{bx, by, bz};
      if (st.open.container->part_index(here) >= 0)
        close_open_window(st, true);
    }
    // Breaking the table you are using closes its menu (and hands its own slots
    // back), exactly as breaking a chest does.
    if (st.menu_kind != PlayState::MenuKind::Player && st.open.x == bx && st.open.y == by &&
        st.open.z == bz)
      close_open_window(st, true);
    st.settings->world->set_block_state(floor_div16(bx), floor_div16(bz), local_coord(bx), by,
                                        local_coord(bz), {"minecraft:air", ""});
    broadcast_block_update(bx, by, bz, air_state_id());
    // Un-pair the surviving half: vanilla's ChestBlock.updateShape turns a
    // chest back into a single one when the block its connected direction
    // points at is gone (Containers.updateNeighboursAfterDestroy).
    if (mc::world::is_double_block(broken.name) &&
        !mc::world::chest_type_is(broken.properties, "single")) {
      if (auto partner =
              mc::world::chest_partner_pos(mc::world::BlockPosKey{bx, by, bz}, broken.properties)) {
        const mc::world::BlockStateKey pb = st.settings->world->get_block_state(
            floor_div16(partner->x), floor_div16(partner->z), local_coord(partner->x), partner->y,
            local_coord(partner->z));
        if (pb.name == broken.name && !mc::world::chest_type_is(pb.properties, "single") &&
            mc::world::chest_facing(pb.properties) == mc::world::chest_facing(broken.properties)) {
          mc::world::BlockStateKey normalized{
              std::string(pb.name),
              mc::world::chest_props(mc::world::chest_facing(pb.properties), "single",
                                     mc::world::chest_waterlogged(pb.properties))};
          if (auto id = mc::world::full_block_states().lookup(normalized)) {
            st.settings->world->set_block_state(floor_div16(partner->x), floor_div16(partner->z),
                                                local_coord(partner->x), partner->y,
                                                local_coord(partner->z), normalized);
            broadcast_block_update(partner->x, partner->y, partner->z, *id);
          }
        }
      }
    }
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(seq)));
    for (const auto& d : drops)
      spawn_item_drop(bx, by, bz, d);
    // Survival wears the tool out; a tool that reaches max damage is destroyed
    // (vanilla's ItemStack.hurtAndBreak). Creative tools never wear.
    if (cur_gm == 0) {
      const bool was_tool = st.inventory.get(st.held_slot).has_tool();
      const bool broke = damage_main_hand_tool(st);
      if (was_tool)
        sync_slot(st, st.held_slot); // durability changed (or the tool broke)
      if (broke)
        log::info(st.name, " tool broke while mining at (", bx, ", ", by, ", ", bz, ")");
    }
    log::info(st.name, " broke block at (", bx, ", ", by, ", ", bz, ")");
  };
  if (action == 2) { // STOP_DESTROY_BLOCK — finishes mining
    do_break(x, y, z, sequence);
  } else if (action == 0) { // START_DESTROY_BLOCK — track, and in creative break instantly
    st.mining_x = x;
    st.mining_y = y;
    st.mining_z = z;
    st.mining = true;
    uint8_t cur_gm = 0;
    {
      std::lock_guard<std::mutex> lock(g_players_mutex);
      for (const auto& pl : g_players)
        if (pl.io == st.io) {
          cur_gm = pl.gamemode;
          break;
        }
    }
    if (cur_gm == 1) {
      do_break(x, y, z, sequence);
    } else {
      write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
    }
  } else if (action == 1) { // ABORT_DESTROY_BLOCK
    st.mining = false;
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
  } else {
    // DROP_STACK (3), DROP (4), RELEASE_USE_ITEM (5): ack and ignore for now.
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
  }
}

// ---- Placement state (vanilla Block.getStateForPlacement) ------------------
//
// A placed block is not "any state of that block": vanilla starts from the
// block's *default* state (src/world/default_block_states.h) and then applies
// the properties placement itself computes. For the families this server
// models that is the chest's `facing` (the player's look, reversed) and `type`
// (from the neighbour that makes the pair), plus `waterlogged` when the target
// cell holds water. Picking "the first state of that block in the id table"
// instead put down waterlogged chests (a full-looking chest) and never paired
// two of them.
struct PlacementState {
  mc::world::BlockStateKey key;
  int32_t id = -1;
  // A neighbouring chest this placement re-types so the two join (vanilla's
  // ChestBlock.updateShape runs on the neighbour when a chest appears next to
  // it). Unused when `retype` is false.
  bool retype = false;
  int rx = 0, ry = 0, rz = 0;
  mc::world::BlockStateKey retype_key;
  int32_t retype_id = -1;
};

// The state at world coordinates, via the session's world.
mc::world::BlockStateKey world_block_at(const SessionSettings& s, int x, int y, int z) {
  auto floor_div16 = [](int v) -> int { return v >= 0 ? v / 16 : (v - 15) / 16; };
  auto local_coord = [](int v) -> int { return static_cast<int>(static_cast<unsigned>(v) & 0xFU); };
  return s.world->get_block_state(floor_div16(x), floor_div16(z), local_coord(x), y,
                                  local_coord(z));
}

// Resolves the state a placement of `item` writes at (px, py, pz). Returns
// false when the item is not a block the registry knows.
bool compute_placement_state(const SessionSettings& s, const std::string& item, int px, int py,
                             int pz, float yaw, PlacementState* out) {
  auto def = mc::world::default_block_state(item);
  if (!def)
    return false;
  out->key = def->key;
  out->id = def->id;
  if (!mc::world::is_double_block(out->key.name))
    return true;

  // Facing: the block faces the player who placed it.
  const std::string facing = mc::world::placement_facing(yaw);
  // Waterlogged: vanilla takes the fluid state of the cell being placed into.
  const bool waterlogged = world_block_at(s, px, py, pz).name == "minecraft:water";

  // Type from the neighbours (ChestBlock.getChestType): a chest whose
  // clockwise neighbour is a single chest with the same facing becomes the
  // pair's LEFT half, its counter-clockwise neighbour the RIGHT half.
  auto candidate_facing = [&](std::string_view dir) -> std::string {
    int dx = 0, dz = 0;
    mc::world::horizontal_step(dir, &dx, &dz);
    const mc::world::BlockStateKey nb = world_block_at(s, px + dx, py, pz + dz);
    if (nb.name != item || !mc::world::chest_type_is(nb.properties, "single"))
      return "";
    return mc::world::chest_facing(nb.properties);
  };
  std::string type = "single";
  if (candidate_facing(mc::world::clockwise_direction(facing)) == facing)
    type = "left";
  else if (candidate_facing(mc::world::counter_clockwise_direction(facing)) == facing)
    type = "right";
  out->key.properties = mc::world::chest_props(facing, type, waterlogged);
  if (auto id = mc::world::full_block_states().lookup(out->key))
    out->id = *id;
  if (type == "single")
    return true;

  // The other half must be re-typed to the complementary type. Vanilla does
  // this through the neighbour's updateShape; the only neighbour that can
  // qualify is the one the new block's connected direction points at.
  const std::string partner_dir = type == "left" ? mc::world::clockwise_direction(facing)
                                                 : mc::world::counter_clockwise_direction(facing);
  int dx = 0, dz = 0;
  mc::world::horizontal_step(partner_dir, &dx, &dz);
  const int nx = px + dx, nz = pz + dz;
  const mc::world::BlockStateKey nb = world_block_at(s, nx, py, nz);
  if (nb.name == item && mc::world::chest_type_is(nb.properties, "single") &&
      mc::world::chest_facing(nb.properties) == facing) {
    out->retype = true;
    out->rx = nx;
    out->ry = py;
    out->rz = nz;
    out->retype_key.name = nb.name;
    out->retype_key.properties = mc::world::chest_props(
        facing, type == "left" ? "right" : "left", mc::world::chest_waterlogged(nb.properties));
    if (auto id = mc::world::full_block_states().lookup(out->retype_key))
      out->retype_id = *id;
  }
  return true;
}

void handle_block_place(PlayState& st, mc::net::Reader& r) {
  // ServerboundUseItemOnPacket: [hand VarInt][position i64][face VarInt]
  //   [cursorX f32][cursorY f32][cursorZ f32][insideBlock bool][worldBorderHit bool][sequence
  //   VarInt]
  uint32_t hand = 0;
  int64_t pos_raw = 0;
  uint32_t face = 0;
  float cursor_x = 0, cursor_y = 0, cursor_z = 0;
  uint8_t inside_block = 0, world_border_hit = 0;
  uint32_t sequence = 0;
  if (!r.varint(&hand) || !r.i64(&pos_raw) || !r.varint(&face) || !r.f32(&cursor_x) ||
      !r.f32(&cursor_y) || !r.f32(&cursor_z) || !r.u8(&inside_block) || !r.u8(&world_border_hit) ||
      !r.varint(&sequence))
    return;

  const BlockPos b = decode_block_pos(pos_raw);
  const int bx = b.x, by = b.y, bz = b.z;

  // Right-clicking a container block opens its menu (vanilla's
  // ServerPlayerGameMode.useItemOn -> ChestBlock.useWithoutItem). Sneaking
  // skips this, which is how a block can still be placed against a chest.
  if (!st.sneaking && st.settings->world) {
    auto floor_div16 = [](int v) -> int { return v >= 0 ? v / 16 : (v - 15) / 16; };
    auto local_coord = [](int v) -> int {
      return static_cast<int>(static_cast<unsigned>(v) & 0xFU);
    };
    const int ccx = floor_div16(bx);
    const int ccz = floor_div16(bz);
    const mc::world::BlockStateKey target =
        st.settings->world->get_block_state(ccx, ccz, local_coord(bx), by, local_coord(bz));
    // A crafting table and a smithing table are menus without a block entity:
    // no storage, but their own slots and a derived result
    // (CraftingTable/SmithingTable.useWithoutItem -> Player.openMenu).
    if (target.name == "minecraft:crafting_table") {
      open_crafting_window(st, bx, by, bz);
      write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
      return;
    }
    if (target.name == "minecraft:smithing_table") {
      open_smithing_window(st, bx, by, bz);
      write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
      return;
    }
    if (auto container = st.settings->world->container_at(bx, by, bz, target)) {
      open_container_window(st, container, bx, by, bz);
      write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
      return;
    }
  }

  // Compute placement position: offset from target by the face direction.
  static const int kFaceDx[] = {0, 0, 0, 0, -1, 1};
  static const int kFaceDy[] = {-1, 1, 0, 0, 0, 0};
  static const int kFaceDz[] = {0, 0, -1, 1, 0, 0};
  const int face_idx = static_cast<int>(face);
  if (face_idx < 0 || face_idx > 5) {
    // Invalid face: ack so the client's predictor does not stall.
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
    return;
  }
  const int px = bx + kFaceDx[face_idx];
  const int py = by + kFaceDy[face_idx];
  const int pz = bz + kFaceDz[face_idx];

  // Resolve current player's gamemode (per-player, not global setting) and
  // look direction (the chest's facing comes from where the player is looking).
  uint8_t cur_gm = 0;
  float yaw = 0;
  {
    std::lock_guard<std::mutex> lock(g_players_mutex);
    for (const auto& pl : g_players)
      if (pl.io == st.io) {
        cur_gm = pl.gamemode;
        yaw = pl.yaw;
        break;
      }
  } // The block comes from the stack in the hand the client used (or the other
  // hand, when that one cannot place) — not from a global "held item" string.
  // Non-block items cannot be placed, and in creative the stack is not consumed.
  const int src_slot = placement_source_slot(st, hand);
  if (src_slot < 0) {
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
    return;
  }
  const std::string place_item = item_name_of(st.inventory.get(src_slot));
  if (!st.settings->world) {
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
    return;
  }
  // Resolve the held item to the state vanilla would place: the block's
  // default state, plus the properties placement computes (chest facing/type/
  // waterlogged, and the neighbour that joins the pair).
  PlacementState place;
  if (!compute_placement_state(*st.settings, place_item, px, py, pz, yaw, &place) || place.id < 0) {
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
    return; // unknown block type
  }
  const int32_t state_id = place.id;
  const mc::world::BlockStateKey& key = place.key;
  if (!is_y_in_world(py, *st.settings)) {
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
    return;
  }
  if (px < -30000000 || px > 30000000 || pz < -30000000 || pz > 30000000) {
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
    return;
  }
  auto floor_div16 = [](int v) -> int { return v >= 0 ? v / 16 : (v - 15) / 16; };
  auto local_coord = [](int v) -> int { return static_cast<int>(static_cast<unsigned>(v) & 0xFU); };
  st.settings->world->set_block_state(floor_div16(px), floor_div16(pz), local_coord(px), py,
                                      local_coord(pz), key);
  broadcast_block_update(px, py, pz, state_id);
  // The neighbour that joins a double block re-types itself (vanilla's
  // ChestBlock.updateShape), so the client can draw both halves as one chest
  // and a later open reaches the combined container.
  if (place.retype && place.retype_id >= 0) {
    st.settings->world->set_block_state(floor_div16(place.rx), floor_div16(place.rz),
                                        local_coord(place.rx), place.ry, local_coord(place.rz),
                                        place.retype_key);
    broadcast_block_update(place.rx, place.ry, place.rz, place.retype_id);
  }
  write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
  // Survival consumes one item; creative leaves the stack alone. The slot sync
  // to the client arrives with the window protocol (milestone B).
  if (cur_gm != 1) {
    mc::world::ItemStack after = st.inventory.get(src_slot);
    after.shrink(1);
    st.inventory.set(src_slot, after);
    // Survival consumed a block: tell the client which slot changed (vanilla
    // answers a block place with the slot it decremented).
    sync_slot(st, src_slot);
  }
  log::info(st.name, " placed ", place_item, " at (", px, ", ", py, ", ", pz, ")");
}

void handle_arm_animation(PlayState&, mc::net::Reader& r) {
  // ServerboundSwingPacket: [hand VarInt].  Just ack; we don't relay arm swings yet.
  uint32_t hand = 0;
  r.varint(&hand);
}

// ServerboundSetCreativeModeSlot (0x38): [slot i16][ItemStack].
//
// The stack uses ItemStack.OPTIONAL_UNTRUSTED_STREAM_CODEC — the *delimited*
// DataComponentPatch — which is what lets us skip components we do not model
// (see world/item.h). Vanilla's window (ServerGamePacketListenerImpl
// .handleSetCreativeModeSlot) accepts slots 1..45 of the player *menu* and
// drops for a negative slot; slot 0 (the crafting result) is not writable.
// ---- Serverbound container_click (0x12) ------------------------------------
//
// Body (ServerboundContainerClickPacket, read out of the 26.2 codecs):
//   [varint container id][varint state id][i16 slot][i8 button]
//   [varint ContainerInput][varint changed-slot count]
//     count x ([i16 slot][HashedStack])
//   [HashedStack carried item]
//
// A HashedStack is `optional(ActualItem)`: a u8 present byte, then the ITEM
// registry varint, a varint count, and a HashedPatchMap — itself a
// varint-counted map of `component type -> i32 hash` followed by a
// varint-counted set of removed component types. The hashes exist so a server
// can *verify* the client's stack. We decode the item and count (everything
// this server models) and skip the hashes, since a package with components on
// the wire is not modelled yet.
bool read_hashed_stack(mc::net::Reader& r, mc::world::ItemStack* out) {
  *out = mc::world::ItemStack{};
  uint8_t present = 0;
  if (!r.u8(&present))
    return false;
  if (present == 0)
    return true;
  uint32_t item = 0, count = 0;
  if (!r.varint(&item) || !r.varint(&count))
    return false;
  uint32_t added = 0;
  if (!r.varint(&added))
    return false;
  for (uint32_t i = 0; i < added; ++i) {
    uint32_t type = 0, hash = 0;
    if (!r.varint(&type) || !r.u32(&hash))
      return false;
  }
  uint32_t removed = 0;
  if (!r.varint(&removed))
    return false;
  for (uint32_t i = 0; i < removed; ++i) {
    uint32_t type = 0;
    if (!r.varint(&type))
      return false;
  }
  *out = mc::world::ItemStack::of_id(static_cast<int32_t>(item), static_cast<int32_t>(count));
  return true;
}

// Drops a stack at the player's feet (a menu throw).
void drop_from_player(PlayState& st, const std::string& item_name, int count) {
  if (count <= 0 || item_name.empty())
    return;
  double px = 0, py = 0, pz = 0;
  {
    std::lock_guard<std::mutex> lock(g_players_mutex);
    for (const auto& pl : g_players)
      if (pl.io == st.io) {
        px = pl.x;
        py = pl.y;
        pz = pl.z;
        break;
      }
  }
  spawn_item_drop(static_cast<int>(std::floor(px)), static_cast<int>(std::floor(py)),
                  static_cast<int>(std::floor(pz)), mc::world::BlockDrop{item_name, count});
}

// Applies one click to the player menu. `changed` collects the inventory slots
// that moved; `full_resync` is set for the modes that are not modelled yet
// (drag, pickup-all), where the safe answer is to re-send the authoritative
// contents rather than guess.
// Handles a click on the crafting result slot. The result takes no items
// (ResultSlot.mayPlace is false) and taking it out *is* the craft: vanilla's
// `Slot.tryRemove` -> `ResultSlot.onTake` removes one item from every grid cell
// and lets slotsChanged re-derive the result slot.
//
//  * PICKUP with an empty cursor takes the whole result.
//  * PICKUP with the same item on the cursor tops the cursor up — as much as
//    fits (`min(result, room)`), which vanilla allows even when that is less
//    than a full craft's output.
//  * QUICK_MOVE moves the result into the player's main inventory and then the
//    hotbar, and *repeats* while the result keeps coming out the same item —
//    that server-side loop in AbstractContainerMenu.doClick is what makes a
//    shift-click on the output craft everything it can.
//  * CLONE (creative middle-click) copies the result without consuming
//    anything, exactly like Slot.safeClone.
//  * SWAP and THROW do nothing: the result slot refuses to be written to.
void craft_from_result_slot(PlayState& st, int button, int click_type, std::vector<int>* changed,
                            bool* full_resync) {
  auto touch_menu = [&](int menu_slot) {
    if (menu_slot >= 0 && std::find(changed->begin(), changed->end(), menu_slot) == changed->end())
      changed->push_back(menu_slot);
  };
  // Taking the result consumes from the menu's own input slots: every non-empty
  // grid cell for a crafting menu (ResultSlot.onTake), and each of the three
  // inputs for a smithing table (SmithingMenu's result slot onTake). A craft can
  // therefore change cells the recipe never mentioned, so all of them are
  // touched — leaving one out shows the client ingredients the server consumed.
  auto touch_inputs = [&] {
    if (st.smithing_table()) {
      for (int i = 0; i < mc::world::kSmithingInputSlots; ++i)
        touch_menu(i);
      return;
    }
    for (int i = 0; i < st.craft_grid().size(); ++i)
      touch_menu(mc::world::kMenuCraftFirstSlot + i);
  };
  const mc::world::ItemStack result = st.craft_result.get(0);
  if (result.empty())
    return;

  if (click_type == 0) { // PICKUP
    if (st.cursor.empty()) {
      // Right-clicking the output takes half of it (rounded up) and still
      // consumes a full set of ingredients — vanilla's `(count + 1) / 2`.
      const int take = button == 0 ? result.count : (result.count + 1) / 2;
      st.cursor = result;
      st.cursor.count = take;
      st.craft_result.set_empty(0);
    } else if (st.cursor.same_item(result)) {
      const int room = result.max_stack_size() - st.cursor.count;
      const int take = std::min(result.count, std::max(0, room));
      if (take <= 0)
        return; // a full cursor stack: nothing to do, and no ingredients used
      st.cursor.count += take;
      st.craft_result.set_empty(0);
    } else {
      return; // a different item on the cursor cannot be placed here
    }
    consume_menu_inputs(st);
    recompute_menu_result(st);
    touch_menu(menu_result_slot(st));
    touch_inputs(); // every input slot the take consumed
    return;
  }

  if (click_type == 1) { // QUICK_MOVE
    bool moved = false;
    for (int guard = 0; guard < 512; ++guard) {
      const mc::world::ItemStack before = st.craft_result.get(0);
      if (before.empty())
        break;
      int remaining =
          st.inventory.add_in_range(mc::world::kMainFirstSlot, mc::world::kMainSlots, before);
      if (remaining > 0) {
        mc::world::ItemStack rest = before;
        rest.count = remaining;
        remaining =
            st.inventory.add_in_range(mc::world::kHotbarFirstSlot, mc::world::kHotbarSlots, rest);
      }
      if (remaining == before.count)
        break; // the inventory is full: vanilla's moveItemStackTo returns false
      consume_menu_inputs(st);
      recompute_menu_result(st);
      moved = true;
      const mc::world::ItemStack after = st.craft_result.get(0);
      if (after.empty() || !after.same_item(before))
        break;
    }
    if (moved) {
      // The output was added to the player's inventory, which can be several
      // slots, so resend the whole menu rather than enumerate them. This also
      // carries the grid and result slots, so no per-slot list is needed.
      *full_resync = true;
    }
    return;
  }

  if (click_type == 5) { // CLONE (middle-click, creative)
    if (st.cursor.empty())
      st.cursor = result;
    return;
  }
}

// Vanilla's `AbstractContainerMenu.moveItemStackTo(stack, 10, 46, false)`: the
// player's main inventory first, then the hotbar. Returns the count left over
// (0 when the whole stack found a home).
int move_to_player_storage(PlayState& st, const mc::world::ItemStack& stack) {
  int remaining =
      st.inventory.add_in_range(mc::world::kMainFirstSlot, mc::world::kMainSlots, stack);
  if (remaining > 0) {
    mc::world::ItemStack rest = stack;
    rest.count = remaining;
    remaining =
        st.inventory.add_in_range(mc::world::kHotbarFirstSlot, mc::world::kHotbarSlots, rest);
  }
  return remaining;
}

// The first free smithing input slot this item belongs in, or -1. That is the
// slot gate the smithing menu's Slots apply (RecipePropertySet.SMITHING_*
// derived from the recipes), plus SmithingMenu.canMoveIntoInputSlots' "and the
// slot is empty" condition.
int smith_input_slot_for(const PlayState& st, int32_t item) {
  if (item <= 0)
    return -1;
  if (st.smith_inputs.get(mc::world::kSmithingTemplateSlot).empty() &&
      mc::world::is_smithing_slot_item(mc::world::SmithingSlot::Template, item))
    return mc::world::kSmithingTemplateSlot;
  if (st.smith_inputs.get(mc::world::kSmithingBaseSlot).empty() &&
      mc::world::is_smithing_slot_item(mc::world::SmithingSlot::Base, item))
    return mc::world::kSmithingBaseSlot;
  if (st.smith_inputs.get(mc::world::kSmithingAdditionSlot).empty() &&
      mc::world::is_smithing_slot_item(mc::world::SmithingSlot::Addition, item))
    return mc::world::kSmithingAdditionSlot;
  return -1;
}

// Vanilla's Slot.mayPlace, for the menus we model. The only restricted slots
// are a smithing table's three inputs, which each take only the items their
// property set names (RecipePropertySet.SMITHING_TEMPLATE/BASE/ADDITION). The
// client's own Slots enforce the same rule, so a server that accepted anything
// would disagree with the prediction the client sent and drift.
bool menu_slot_accepts(const PlayState& st, const SlotRef& ref, const mc::world::ItemStack& stack) {
  if (stack.empty())
    return true;
  if (st.smithing_table() && ref.inv == &st.smith_inputs)
    return mc::world::is_smithing_slot_item(static_cast<mc::world::SmithingSlot>(ref.index),
                                            stack.item);
  return true;
}

void apply_window_click(PlayState& st, int slot, int button, int click_type, bool creative,
                        std::vector<int>* changed, bool* full_resync) {
  auto touch_menu = [&](int menu_slot) {
    if (menu_slot >= 0 && std::find(changed->begin(), changed->end(), menu_slot) == changed->end())
      changed->push_back(menu_slot);
  };
  // Records the menu slot a resolved slot is shown at. The craft area and a
  // container grid keep their own numbering; a player-inventory slot goes
  // through the open window's layout.
  auto touch_ref = [&](const SlotRef& ref) {
    if (!ref.valid())
      return;
    if (ref.inv == &st.craft_result)
      touch_menu(menu_result_slot(st));
    else if (ref.inv == &st.craft2x2 || ref.inv == &st.craft3x3)
      touch_menu(mc::world::kMenuCraftFirstSlot + ref.index);
    else if (st.open.container && ref.inv != &st.inventory)
      touch_menu(ref.index);
    else
      touch_menu(menu_slot_of_inventory(st, ref.index));
  };

  // The result slot is derived, so it is never handled by the generic
  // take/place/merge logic below. Note it is not always slot 0 — a smithing
  // table's three inputs come first, so its result is slot 3.
  if (slot == menu_result_slot(st) && menu_has_result(st)) {
    craft_from_result_slot(st, button, click_type, changed, full_resync);
    return;
  }

  const SlotRef here = resolve_menu_slot(st, slot);

  switch (click_type) {
  case 0: { // PICKUP
    if (!here.valid())
      return; // outside the window, or an unbacked slot (crafting result/grid)
    mc::world::ItemStack stack = here.inv->get(here.index);
    if (button == 0) { // left: take all / place all / merge / swap
      if (st.cursor.empty()) {
        st.cursor = stack;
        here.inv->set_empty(here.index);
      } else if (stack.empty()) {
        if (!menu_slot_accepts(st, here, st.cursor))
          return; // mayPlace is false: the click is a no-op, like vanilla
        here.inv->set(here.index, st.cursor);
        st.cursor.clear();
      } else if (stack.can_merge_with(st.cursor)) {
        if (!menu_slot_accepts(st, here, st.cursor))
          return;
        const int move = std::min(stack.max_stack_size() - stack.count, st.cursor.count);
        stack.count += move;
        st.cursor.count -= move;
        if (st.cursor.count <= 0)
          st.cursor.clear();
        here.inv->set(here.index, stack);
      } else {
        if (!menu_slot_accepts(st, here, st.cursor))
          return; // a swap still has to satisfy the destination's mayPlace
        here.inv->set(here.index, st.cursor);
        st.cursor = stack;
      }
    } else { // right: take half / place one
      if (st.cursor.empty()) {
        const int half = (stack.count + 1) / 2;
        st.cursor = stack;
        st.cursor.count = half;
        stack.count -= half;
        if (stack.count <= 0)
          here.inv->set_empty(here.index);
        else
          here.inv->set(here.index, stack);
      } else if (stack.empty()) {
        if (!menu_slot_accepts(st, here, st.cursor))
          return;
        mc::world::ItemStack one = st.cursor;
        one.count = 1;
        here.inv->set(here.index, one);
        st.cursor.count -= 1;
        if (st.cursor.count <= 0)
          st.cursor.clear();
      } else if (stack.can_merge_with(st.cursor) && stack.count < stack.max_stack_size()) {
        if (!menu_slot_accepts(st, here, st.cursor))
          return;
        stack.count += 1;
        here.inv->set(here.index, stack);
        st.cursor.count -= 1;
        if (st.cursor.count <= 0)
          st.cursor.clear();
      }
    }
    touch_ref(here);
    return;
  }
  case 1: { // QUICK_MOVE (shift-click)
    if (!here.valid())
      return;
    mc::world::ItemStack stack = here.inv->get(here.index);
    if (stack.empty())
      return;
    int remaining = stack.count;
    if (st.open.container) {
      if (here.inv == &st.inventory) {
        // Player slot -> the container grid.
        remaining =
            st.open.container->inventory.add_in_range(0, st.open.container->total_slots(), stack);
      } else {
        // Container slot -> main inventory, then the hotbar (vanilla's order).
        remaining =
            st.inventory.add_in_range(mc::world::kMainFirstSlot, mc::world::kMainSlots, stack);
        if (remaining > 0) {
          mc::world::ItemStack rest = stack;
          rest.count = remaining;
          remaining =
              st.inventory.add_in_range(mc::world::kHotbarFirstSlot, mc::world::kHotbarSlots, rest);
        }
      }
    } else if (st.smithing_table()) {
      // ItemCombinerMenu.quickMoveStack. The three inputs and the result go to
      // the player's storage, and a shift-clicked inventory item that belongs in
      // an input slot goes there first (SmithingMenu.canMoveIntoInputSlots).
      if (here.inv == &st.smith_inputs) {
        remaining = move_to_player_storage(st, stack);
      } else {
        const int input = smith_input_slot_for(st, stack.item);
        remaining = input >= 0 ? st.smith_inputs.add_in_range(input, 1, stack)
                               : st.inventory.add_in_range(here.index < mc::world::kMainFirstSlot
                                                               ? mc::world::kMainFirstSlot
                                                               : mc::world::kHotbarFirstSlot,
                                                           here.index < mc::world::kMainFirstSlot
                                                               ? mc::world::kMainSlots
                                                               : mc::world::kHotbarSlots,
                                                           stack);
      }
    } else if (st.crafting_table()) {
      // CraftingMenu.quickMoveStack. A stack from the player's main inventory or
      // hotbar tries the 3x3 grid *first* — that is what makes a shift-click on
      // an ingredient auto-fill the grid — and only swaps main <-> hotbar when
      // the grid has no room for what is left. A grid stack goes to main, then
      // the hotbar.
      if (here.inv == &st.craft3x3) {
        remaining = move_to_player_storage(st, stack);
      } else {
        remaining = st.craft3x3.add_in_range(0, mc::world::kCraftingMenuGridSlots, stack);
        if (remaining > 0) {
          mc::world::ItemStack rest = stack;
          rest.count = remaining;
          remaining = here.index < mc::world::kMainFirstSlot
                          ? st.inventory.add_in_range(mc::world::kMainFirstSlot,
                                                      mc::world::kMainSlots, rest)
                          : st.inventory.add_in_range(mc::world::kHotbarFirstSlot,
                                                      mc::world::kHotbarSlots, rest);
        }
      }
    } else if (here.inv == &st.craft2x2 ||
               (here.index >= mc::world::kArmorFirstSlot &&
                here.index < mc::world::kArmorFirstSlot + mc::world::kArmorSlots) ||
               here.index == mc::world::kOffhandSlot) {
      // InventoryMenu.quickMoveStack: the 2x2, the armour and the offhand all go
      // to main + hotbar. Vanilla also *auto-equips* armour and the offhand from
      // a shift-click here; the item table does not carry the equipment slot an
      // item belongs to, so that part is not modelled (see docs/PHASE3.md).
      remaining = move_to_player_storage(st, stack);
    } else {
      // Main <-> hotbar: the player menu's own behaviour, and what vanilla does
      // here too. Note the player's 2x2 is deliberately *not* auto-filled —
      // only a crafting table's grid is.
      remaining =
          here.index < mc::world::kMainFirstSlot
              ? st.inventory.add_in_range(mc::world::kMainFirstSlot, mc::world::kMainSlots, stack)
              : st.inventory.add_in_range(mc::world::kHotbarFirstSlot, mc::world::kHotbarSlots,
                                          stack);
    }
    if (remaining == stack.count)
      return; // nowhere to put it
    if (remaining <= 0)
      here.inv->set_empty(here.index);
    else {
      stack.count = remaining;
      here.inv->set(here.index, stack);
    }
    // The destination rows moved too; resend rather than enumerate them.
    *full_resync = true;
    return;
  }
  case 2: { // SWAP with hotbar slot `button` (0..8) or, in the player menu, the offhand (40)
    if (!here.valid())
      return;
    int target_menu = -1;
    if (button >= 0 && button < mc::world::kHotbarSlots)
      target_menu = st.open.container
                        ? st.open.container->total_slots() + mc::world::kMainSlots + button
                        : mc::world::kMenuHotbarFirstSlot + button;
    else if (button == 40 && !st.open.container)
      target_menu = mc::world::kMenuOffhandSlot;
    if (target_menu < 0)
      return;
    const SlotRef target = resolve_menu_slot(st, target_menu);
    if (!target.valid() || (target.inv == here.inv && target.index == here.index))
      return;
    const mc::world::ItemStack a = here.inv->get(here.index);
    const mc::world::ItemStack b = target.inv->get(target.index);
    // Both directions have to satisfy the destination's mayPlace.
    if (!menu_slot_accepts(st, target, a) || !menu_slot_accepts(st, here, b))
      return;
    here.inv->set(here.index, b);
    target.inv->set(target.index, a);
    touch_ref(here);
    touch_ref(target);
    return;
  }
  case 3: { // CLONE (creative middle-click): copy the slot onto the cursor
    if (!creative || !here.valid())
      return;
    mc::world::ItemStack stack = here.inv->get(here.index);
    if (stack.empty())
      return;
    stack.count = stack.max_stack_size();
    st.cursor = stack;
    return;
  }
  case 4: {             // THROW: one (button 0) or the whole stack (button 1)
    if (slot == -999) { // thrown off the cursor
      if (st.cursor.empty())
        return;
      const int n = button == 0 ? 1 : st.cursor.count;
      drop_from_player(st, std::string(mc::world::ItemRegistry::instance().name_of(st.cursor.item)),
                       n);
      st.cursor.count -= n;
      if (st.cursor.count <= 0)
        st.cursor.clear();
      return;
    }
    if (!here.valid())
      return;
    mc::world::ItemStack stack = here.inv->get(here.index);
    if (stack.empty())
      return;
    const int n = button == 0 ? 1 : stack.count;
    drop_from_player(st, std::string(mc::world::ItemRegistry::instance().name_of(stack.item)), n);
    stack.count -= n;
    if (stack.count <= 0)
      here.inv->set_empty(here.index);
    else
      here.inv->set(here.index, stack);
    touch_ref(here);
    return;
  }
  default:
    // QUICK_CRAFT (drag) needs per-slot drag state and PICKUP_ALL needs a
    // gather over the whole menu; neither is tracked yet. Re-syncing is the
    // safe answer: the client's optimistic view is replaced by the server's.
    *full_resync = true;
    return;
  }
}

void handle_window_click(PlayState& st, mc::net::Reader& r) {
  uint32_t container_id = 0;
  uint8_t raw_button = 0;
  uint32_t state_id = 0, click_type = 0, changed_count = 0;
  uint16_t raw_slot = 0;
  if (!r.varint(&container_id) || !r.varint(&state_id) || !r.u16(&raw_slot) || !r.u8(&raw_button) ||
      !r.varint(&click_type) || !r.varint(&changed_count))
    return;
  const int slot = static_cast<int16_t>(raw_slot);
  const int button = static_cast<int8_t>(raw_button);
  // The slots the client says it changed, then its cursor. Both are HashedStacks:
  // structurally parsed (the reader must end up positioned correctly) but
  // semantically ignored, because we recompute the result from our own state.
  for (uint32_t i = 0; i < changed_count; ++i) {
    uint16_t changed_slot = 0;
    mc::world::ItemStack discard;
    if (!r.u16(&changed_slot) || !read_hashed_stack(r, &discard))
      return;
  }
  mc::world::ItemStack carried;
  if (!read_hashed_stack(r, &carried))
    return;
  // Only the window we actually have open is clickable: window 0 (the player
  // inventory) or the container menu the player opened. Anything else is a
  // stale click from a window we already closed, so drop it.
  const int open_id = current_window_id(st);
  if (container_id != static_cast<uint32_t>(open_id))
    return;
  // A click against a superseded revision — or one whose cursor disagrees with
  // ours — means the client is working from a stale view. Correct it instead of
  // applying the click to state it never saw. Only the item id and count are
  // comparable: the wire carries *hashes* for components, so a damaged stack
  // and a fresh one are indistinguishable here (the click still applies to our
  // own authoritative cursor, so this weakens anti-cheat, not correctness).
  if (state_id != static_cast<uint32_t>(st.state_id) || carried.item != st.cursor.item ||
      carried.count != st.cursor.count) {
    log::debug("window: stale click from ", st.name, " (state ", state_id, " vs ", st.state_id,
               ") — resyncing");
    bump_state_id(st);
    send_container_content(st);
    send_cursor_item(st);
    return;
  }
  bool creative = false;
  {
    std::lock_guard<std::mutex> lock(g_players_mutex);
    for (const auto& pl : g_players)
      if (pl.io == st.io) {
        creative = pl.gamemode == 1;
        break;
      }
  }
  std::vector<int> changed_slots;
  bool full_resync = false;
  apply_window_click(
      st, slot, button, static_cast<int>(click_type), creative, &changed_slots,
      &full_resync); // Anything that can move items in or out of the craft area re-derives the
  // result slot, the way vanilla's slotsChanged -> slotChangedCraftingGrid does.
  // Slot 0 is then part of the same update batch. A full resync does not name
  // the slots it touched, so the grid may have gained an ingredient without any
  // craft-area slot being listed (a shift-click auto-filling it, or an
  // unhandled click type) — re-derive unconditionally in that case.
  if (menu_has_result(st)) {
    const int result_slot = menu_result_slot(st);
    const bool touched =
        full_resync || std::any_of(changed_slots.begin(), changed_slots.end(), [&](int s) {
          return s != result_slot && is_craft_area_slot(st, s);
        });
    if (touched) {
      recompute_menu_result(st);
      if (std::find(changed_slots.begin(), changed_slots.end(), result_slot) == changed_slots.end())
        changed_slots.push_back(result_slot);
    }
  }
  // An open container's contents may have moved (even a quick-move, which
  // reports itself as a full resync rather than a slot list), so queue its
  // chunk for the next flush. Marking is a set insert, so doing it on every
  // click is cheaper than tracking exactly which slots moved.
  if (st.open.container)
    touch_container(st);
  // The revision only moves when *slot contents* moved: set_cursor_item carries
  // no state id, so a cursor-only click (a creative clone) must not advance it
  // or the client could never learn the new revision and every later click
  // would look stale.
  if (full_resync) {
    bump_state_id(st);
    send_container_content(st);
  } else if (!changed_slots.empty()) {
    bump_state_id(st);
    for (int menu_slot : changed_slots)
      send_slot_update(st, menu_slot);
  }
  send_cursor_item(st);
}

void handle_set_creative_slot(PlayState& st, mc::net::Reader& r) {
  uint16_t raw_slot = 0;
  if (!r.u16(&raw_slot))
    return;
  const int slot = static_cast<int16_t>(raw_slot);
  mc::world::ItemStack stack;
  if (!mc::world::read_item_stack(r, &stack))
    return; // truncated: drop the packet rather than guess
  // Negative slots are "drop this stack" in creative; item entities from
  // creative drops are not implemented yet. Slot 0 is the crafting result,
  // which takes no items.
  if (slot < 1 || slot > 45)
    return;
  // Vanilla rejects a stack larger than its own max stack size.
  if (!stack.empty() && stack.count > stack.max_stack_size())
    return;
  // Only the creative inventory screen sends this packet (its
  // CreativeInventoryListener is the sole caller of handleCreativeModeItemAdd),
  // so if we still think a container is open, the client has already left it.
  // Drop our stale view *silently* — a clientbound close would be applied to
  // the creative screen the client is actually showing and close that instead.
  if (st.block_menu())
    close_open_window(st, false);
  // The player menu's 2x2 grid (slots 1..4) is the menu's own craft area, so a
  // write there lands in the grid and re-derives the result (the creative
  // screen uses those four slots as its delete area and normally only clears
  // them, but the menu they address really is the player menu).
  if (slot >= mc::world::kMenuCraftFirstSlot &&
      slot < mc::world::kMenuCraftFirstSlot + mc::world::kMenuCraftSlots) {
    st.craft2x2.set(slot - mc::world::kMenuCraftFirstSlot, stack);
    recompute_craft_result(st);
    bump_state_id(st);
    send_slot_update(st, slot);
    send_slot_update(st, mc::world::kMenuResultSlot);
    return;
  }
  const int inv_slot = mc::world::menu_slot_to_inventory_slot(slot);
  if (inv_slot < 0)
    return;
  st.inventory.set(inv_slot, stack);
  // Echo the accepted slot back, to the player menu. In creative the client is
  // the source of truth for slot contents (it sends set_creative_slot for every
  // change), so the echo is what confirms the write; a rejected stack
  // (oversized, or a slot with no backing inventory slot) is corrected by the
  // resync instead.
  sync_player_slot(st, inv_slot);
}

// ServerboundSetCarriedItem (0x35): [slot i16] — the player selected a hotbar
// slot. Vanilla does not answer this with a packet (the client already knows),
// it just moves the player's selected slot.
void handle_set_carried_item(PlayState& st, mc::net::Reader& r) {
  uint16_t raw_slot = 0;
  if (!r.u16(&raw_slot))
    return;
  const int slot = static_cast<int16_t>(raw_slot);
  if (slot < 0 || slot >= mc::world::kHotbarSlots)
    return; // vanilla ignores out-of-range slots
  st.held_slot = slot;
}

// --- Command execution (Milestone D) ---
// Feedback helper: system chat (gray) or action-bar overlay.
void send_feedback(PlayState& st, const std::string& text, bool overlay = false) {
  mc::net::Writer p;
  p.varint(kPlaySystemChatId);
  // Network NBT component, not a JSON string: ClientboundSystemChatPacket uses
  // ComponentSerialization.TRUSTED_STREAM_CODEC (NbtOps).
  p.component_text(text, "gray");
  p.u8(overlay ? 1 : 0);
  write(*st.io, st.threshold, std::move(p).take());
}

// Broadcast a SetTime (0x71) clock update to all connected players.
// 26.2 shape (from decompiled ClientboundSetTimePacket):
//   gameTime i64 + varint mapSize + [holder varint + totalTicks varlong + partial f32 + rate f32].
// holder is the world_clock registry id: 0 = minecraft:overworld,
// 1 = minecraft:the_end (the only two clocks in the synced registry).
void broadcast_set_time(int64_t total_ticks) {
  g_world_time.store(total_ticks);
  g_clock_ticks.store(total_ticks);
  mc::net::Writer p;
  p.varint(kPlaySetTimeId);
  p.u64(static_cast<uint64_t>(total_ticks)); // gameTime (also used for day count on client ui)
  p.varint(1);                               // one clock entry
  p.varint(0);                               // holder 0 = overworld
  p.varlong(static_cast<uint64_t>(total_ticks));
  p.f32(0.0f); // partialTick
  p.f32(1.0f); // rate (1.0 = normal)
  std::vector<uint8_t> payload = std::move(p).take();
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& pl : g_players)
    write(*pl.io, pl.threshold, payload);
}

// Per-player gamemode change: update registry gamemode, send GameEvent +
// Abilities + PlayerInfoUpdate(gamemode) to the player and broadcast
// PlayerInfoUpdate to everyone else (tab list).
void apply_gamemode(PlayState& st, uint8_t gm) {
  int32_t eid = -1;
  uint8_t uuid_copy[16]{};
  std::string name_copy;
  {
    std::lock_guard<std::mutex> lock(g_players_mutex);
    for (auto& pl : g_players) {
      if (pl.io == st.io) {
        pl.gamemode = gm;
        eid = pl.entity_id;
        name_copy = pl.name;
        std::memcpy(uuid_copy, pl.uuid, 16);
        break;
      }
    }
  }
  (void)eid;
  (void)name_copy;
  // GameEvent change_game_mode (type 3).
  {
    mc::net::Writer p;
    p.varint(kPlayGameEventId);
    p.u8(static_cast<uint8_t>(kGameEventChangeGameMode));
    p.f32(static_cast<float>(gm));
    write(*st.io, st.threshold, std::move(p).take());
  }
  // Abilities.
  {
    mc::net::Writer p;
    p.varint(kPlayPlayerAbilitiesId);
    p.u8(gm == 1 ? 0x05 : (gm == 3 ? 0x04 : 0x00));
    p.f32(0.05f);
    p.f32(0.1f);
    write(*st.io, st.threshold, std::move(p).take());
  }
  // PlayerInfoUpdate gamemode action (bit 0x04). Only the gamemode payload.
  {
    mc::net::Writer p;
    p.varint(kPlayPlayerInfoUpdateId);
    p.u8(0x04); // gamemode only
    p.varint(1);
    p.bytes(uuid_copy, 16);
    p.varint(gm);
    std::vector<uint8_t> payload = std::move(p).take();
    // To self and broadcast to others (tab list).
    std::lock_guard<std::mutex> lock(g_players_mutex);
    for (const auto& pl : g_players) {
      write(*pl.io, pl.threshold, payload);
    }
  }
}

// Teleport the player: update registry stance, send PlayerPosition (0x48),
// and relay an entity teleport to viewers.
void do_teleport(PlayState& st, double x, double y, double z, float yaw, float pitch) {
  static std::atomic<int> s_teleport_id{1};
  const int tid = s_teleport_id.fetch_add(1);
  // Copy the player in the same lock scope that updates its stance: the
  // broadcast below then uses a self-contained copy instead of re-acquiring the
  // registry (which needed a sentinel to tell "found" from "disconnected").
  Player self;
  bool found = false;
  {
    std::lock_guard<std::mutex> lock(g_players_mutex);
    for (auto& pl : g_players) {
      if (pl.io == st.io) {
        pl.x = x;
        pl.y = y;
        pl.z = z;
        pl.yaw = yaw;
        pl.pitch = pitch;
        pl.relay_x = x;
        pl.relay_y = y;
        pl.relay_z = z;
        pl.relay_yaw = angle_to_byte(yaw);
        pl.relay_pitch = angle_to_byte(pitch);
        self = pl;
        found = true;
        break;
      }
    }
  }
  // PlayerPosition 0x48: id varint + PositionMoveRotation (Vec3 pos + Vec3 delta + yRot f32 + xRot
  // f32) + relatives INT set. Relatives uses ByteBufCodecs.INT (fixed 4-byte BE), not a varint —
  // empty is 0x00 00 00 00.
  {
    mc::net::Writer p;
    p.varint(kPlayPlayerPositionId);
    p.varint(static_cast<uint32_t>(tid));
    p.f64(x);
    p.f64(y);
    p.f64(z);
    p.f64(0);
    p.f64(0);
    p.f64(0);
    p.f32(yaw);
    p.f32(pitch);
    p.u32(0); // empty relatives set (INT, not varint)
    write(*st.io, st.threshold, std::move(p).take());
  }
  // Broadcast entity teleport to viewers so they see the jump immediately.
  if (found) {
    const auto payload = make_entity_teleport(self);
    std::lock_guard<std::mutex> lock(g_players_mutex);
    for (const auto& pl : g_players)
      if (pl.io != st.io)
        write(*pl.io, pl.threshold, payload);
  }
  // Stream new chunks if the holder crossed a chunk boundary.
  stream_chunks(st, static_cast<int>(std::floor(x / 16.0)), static_cast<int>(std::floor(z / 16.0)));
}

// /give implementation: validates the item id against the item registry and
// sends a feedback message. Hash-backed so /give is O(1) not O(1537).
bool resolve_item_id(const std::string& normalized, int32_t* out_id) {
  static const auto* kItemsMap = []() -> const std::unordered_map<std::string, int32_t>* {
    auto* m = new std::unordered_map<std::string, int32_t>();
    m->reserve(sizeof(mc::world::kItems) / sizeof(mc::world::kItems[0]) * 2);
    for (const auto& it : mc::world::kItems)
      m->emplace(std::string(it.name), it.id);
    return m;
  }();
  auto it = kItemsMap->find(normalized);
  if (it == kItemsMap->end())
    return false;
  *out_id = it->second;
  return true;
}

bool handle_command(PlayState& st, const std::string& raw_line) {
  // raw_line includes the leading '/'. Strip it, then tokenize.
  std::string line = raw_line;
  if (!line.empty() && line[0] == '/')
    line = line.substr(1);
  auto toks = mc::server::cmd::split_ws(line);
  if (toks.empty())
    return false;
  std::string cmd = toks[0];
  for (char& c : cmd)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

  // Hosting-panel gate (milestone F): once an ops.json exists, the gameplay
  // commands are operator-only. A fresh world (empty ops list) leaves every
  // player administrable, matching vanilla's "op yourself first" bootstrap.
  if (st.settings->require_op_for_commands &&
      !mc::server::list_contains_name(st.settings->ops, st.name)) {
    send_feedback(st, "You do not have permission to use this command");
    log::info(st.name, " denied command '/", cmd, "' (not an operator)");
    return true;
  }

  if (cmd == "gamemode" || cmd == "gm") {
    if (toks.size() < 2) {
      send_feedback(st, "Usage: /gamemode <survival|creative|adventure|spectator> [player]");
      return true;
    }
    int gm = mc::server::cmd::parse_gamemode_token(toks[1]);
    if (gm < 0) {
      send_feedback(st, "Unknown gamemode '" + toks[1] + "'");
      return true;
    }
    // Targeted gamemode: /gamemode <mode> <player>
    if (toks.size() >= 3) {
      const std::string target = toks[2];
      PlayState* target_st = nullptr;
      // Find target by name (case-insensitive). For now, only self-target
      // can actually change; others get a not-found / unsupported hint.
      // Full cross-player targeting arrives with permissions + ops.
      bool is_self = false;
      for (char _ : target)
        (void)_;
      {
        std::string lower_target = target, lower_self = st.name;
        for (char& c : lower_target)
          c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        for (char& c : lower_self)
          c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        is_self = (lower_target == lower_self);
      }
      if (!is_self) {
        // Resolve target existence for a faithful error message.
        bool found = false;
        {
          std::lock_guard<std::mutex> lock(g_players_mutex);
          for (const auto& pl : g_players) {
            std::string lt = target, lp = pl.name;
            for (char& c : lt)
              c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            for (char& c : lp)
              c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (lt == lp) {
              found = true;
              break;
            }
          }
        }
        if (!found) {
          send_feedback(st, "Player '" + target + "' not found");
        } else {
          send_feedback(st, "Changing other players' gamemode is not yet supported");
        }
        return true;
      }
      (void)target_st;
    }
    apply_gamemode(st, static_cast<uint8_t>(gm));
    static const char* kNames[] = {"Survival", "Creative", "Adventure", "Spectator"};
    send_feedback(st, std::string("Set own game mode to ") + kNames[gm]);
    log::info(st.name, " gamemode -> ", gm);
    return true;
  }
  if (cmd == "tp" || cmd == "teleport") {
    // Forms: /tp <x> <y> <z> [yaw pitch]
    //        /tp <player>            -> not yet (cross-player)
    //        /tp <player> <x> <y> <z> -> not yet
    if (toks.size() < 4) {
      send_feedback(st, "Usage: /tp <x> <y> <z> [yaw pitch]");
      return true;
    }
    double ox = 0, oy = 0, oz = 0;
    float oyaw = 0, opitch = 0;
    {
      std::lock_guard<std::mutex> lock(g_players_mutex);
      for (const auto& pl : g_players)
        if (pl.io == st.io) {
          ox = pl.x;
          oy = pl.y;
          oz = pl.z;
          oyaw = pl.yaw;
          opitch = pl.pitch;
          break;
        }
    }
    auto px = mc::server::cmd::parse_coord(toks[1], ox);
    auto py = mc::server::cmd::parse_coord(toks[2], oy);
    auto pz = mc::server::cmd::parse_coord(toks[3], oz);
    if (!px || !py || !pz) {
      send_feedback(st, "Invalid coordinates");
      return true;
    }
    float yaw = oyaw, pitch = opitch;
    if (toks.size() >= 5) {
      auto y = mc::server::cmd::parse_angle(toks[4], oyaw);
      if (!y) {
        send_feedback(st, "Invalid yaw");
        return true;
      }
      yaw = *y;
    }
    if (toks.size() >= 6) {
      auto p = mc::server::cmd::parse_angle(toks[5], opitch);
      if (!p) {
        send_feedback(st, "Invalid pitch");
        return true;
      }
      pitch = *p;
    }
    do_teleport(st, *px, *py, *pz, yaw, pitch);
    send_feedback(st, "Teleported to " + std::to_string(*px) + " " + std::to_string(*py) + " " +
                          std::to_string(*pz));
    log::info(st.name, " tp -> ", *px, " ", *py, " ", *pz);
    return true;
  }
  if (cmd == "give") {
    // /give <player> <item> [count]
    // For Milestone D only self-give is supported.
    if (toks.size() < 3) {
      send_feedback(st, "Usage: /give <player> <item> [count]");
      return true;
    }
    std::string target = toks[1];
    std::string lower_target = target, lower_self = st.name;
    for (char& c : lower_target)
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (char& c : lower_self)
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (lower_target != lower_self) {
      bool found = false;
      {
        std::lock_guard<std::mutex> lock(g_players_mutex);
        for (const auto& pl : g_players) {
          std::string lp = pl.name;
          for (char& c : lp)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
          if (lp == lower_target) {
            found = true;
            break;
          }
        }
      }
      if (!found)
        send_feedback(st, "Player '" + target + "' not found");
      else
        send_feedback(st, "Giving to other players is not yet supported");
      return true;
    }
    std::string norm = mc::server::cmd::normalize_id(toks[2]);
    int32_t iid = -1;
    if (!resolve_item_id(norm, &iid)) {
      send_feedback(st, "Unknown item '" + toks[2] + "'");
      return true;
    }
    int count = 1;
    if (toks.size() >= 4) {
      auto c = mc::server::cmd::parse_count(toks[3]);
      if (!c) {
        send_feedback(st, "Invalid count (1-64)");
        return true;
      }
      count = *c;
    } // Vanilla gives into the player's inventory (Inventory.add prefers the
    // selected slot, then any stack with room, then the first empty slot) and
    // tells the player what did not fit. The slot sync to the client arrives
    // with the window protocol (milestone B).
    mc::world::ItemStack stack = mc::world::ItemStack::of_id(iid, count);
    const int leftover = st.inventory.add(stack, st.held_slot);
    // Several slots may have changed (stacked into one, spilled into others),
    // so resend the content rather than guess which ones.
    bump_state_id(st);
    send_container_content(st);
    send_feedback(st, "Gave " + std::to_string(count - leftover) + " [" + norm + "] to " + st.name);
    if (leftover > 0) {
      // Vanilla drops what does not fit at the player's feet rather than
      // silently discarding it, so say that and actually do it.
      double px = 0, py = 0, pz = 0;
      {
        std::lock_guard<std::mutex> lock(g_players_mutex);
        for (const auto& pl : g_players)
          if (pl.io == st.io) {
            px = pl.x;
            py = pl.y;
            pz = pl.z;
            break;
          }
      }
      spawn_item_drop(static_cast<int>(std::floor(px)), static_cast<int>(std::floor(py)),
                      static_cast<int>(std::floor(pz)), mc::world::BlockDrop{norm, leftover});
      send_feedback(st, "Inventory full: " + std::to_string(leftover) + " item(s) dropped");
    }
    log::info(st.name, " give ", norm, " x", count - leftover);
    return true;
  }
  if (cmd == "time") {
    // /time set <value|day|night|noon|midnight> [world_clock]
    // /time add <value>
    // /time query <daytime|gametime|day>
    if (toks.size() < 2) {
      send_feedback(st, "Usage: /time <set|add|query> ...");
      return true;
    }
    std::string sub = toks[1];
    for (char& c : sub)
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (sub == "set") {
      if (toks.size() < 3) {
        send_feedback(st, "Usage: /time set <value|day|night|noon|midnight>");
        return true;
      }
      auto v = mc::server::cmd::parse_time_value(toks[2]);
      if (!v) {
        send_feedback(st, "Invalid time '" + toks[2] + "'");
        return true;
      }
      // Support comma/underscore separators already in parse_time_value.
      // For named times, parse_time_value returns the canonical tick.
      broadcast_set_time(*v);
      send_feedback(st, "Set time to " + std::to_string(*v));
      return true;
    }
    if (sub == "add") {
      if (toks.size() < 3) {
        send_feedback(st, "Usage: /time add <value>");
        return true;
      }
      auto v = mc::server::cmd::parse_time_value(toks[2]);
      if (!v) {
        send_feedback(st, "Invalid time '" + toks[2] + "'");
        return true;
      }
      int64_t cur = g_world_time.load();
      broadcast_set_time(cur + *v);
      send_feedback(st, "Added " + std::to_string(*v) + " to time (now " +
                            std::to_string(cur + *v) + ")");
      return true;
    }
    if (sub == "query") {
      if (toks.size() < 3) {
        send_feedback(st, "Usage: /time query <daytime|gametime|day>");
        return true;
      }
      std::string q = toks[2];
      for (char& c : q)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      int64_t cur = g_world_time.load();
      int64_t outv = 0;
      if (q == "daytime")
        outv = cur % 24000;
      else if (q == "gametime")
        outv = cur;
      else if (q == "day")
        outv = cur / 24000;
      else {
        send_feedback(st, "Unknown query '" + toks[2] + "' (daytime|gametime|day)");
        return true;
      }
      send_feedback(st, q + " is " + std::to_string(outv));
      return true;
    }
    send_feedback(st, "Unknown /time subcommand '" + toks[1] + "'");
    return true;
  }
  send_feedback(st, "Unknown command '/" + cmd + "'");
  return true;
}

void handle_chat_message(PlayState& st, mc::net::Reader& r) {
  std::string msg;
  if (!r.string(&msg))
    return;
  // Slash commands are routed here from the vanilla client's chat_message
  // packet (op-level handling is not yet enforced; all players can run the
  // Milestone D commands). In 26.2 the client also has a dedicated
  // chat_command packet; we handle that separately below.
  if (!msg.empty() && msg[0] == '/') {
    if (handle_command(st, msg))
      return;
  }
  // Vanilla rejects messages past 256 chars; bound it here so an oversized
  // (hostile) message is never fanned out to every player as a giant frame.
  if (msg.size() > 256) {
    log::debug("<", st.name, "> dropping over-long chat message (", msg.size(), " chars)");
    return;
  }
  log::info("<", st.name, "> ", msg);
  broadcast_system_chat("<" + st.name + "> " + msg);
}

void handle_chat_command(PlayState& st, mc::net::Reader& r) {
  // Serverbound Chat Command (0x07) in 776: a single string "command" (without
  // leading slash, without signing). The signed variant (0x08) is handled
  // separately and currently just extracts the command string.
  std::string cmd;
  if (!r.string(&cmd))
    return;
  // Normalize to slash form for the dispatcher.
  handle_command(st, "/" + cmd);
}

void handle_chat_command_signed(PlayState& st, mc::net::Reader& r) {
  // Serverbound Signed Chat Command (0x08): command + timestamp + salt +
  // signatures + lastSeen. We only need the command text for Milestone D.
  std::string cmd;
  if (!r.string(&cmd))
    return;
  // Skip the remainder (timestamp varlong-ish, salt, etc.) — the dispatcher
  // only needs the command string and we accept any signing state.
  handle_command(st, "/" + cmd);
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
  stream_chunks(st, static_cast<int>(std::floor(x / 16.0)), static_cast<int>(std::floor(z / 16.0)));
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
  stream_chunks(st, static_cast<int>(std::floor(x / 16.0)), static_cast<int>(std::floor(z / 16.0)));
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
    {"chat_command", handle_chat_command},
    {"chat_command_signed", handle_chat_command_signed},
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
    {"held_item_slot", handle_set_carried_item}, // ServerboundSetCarriedItem (0x35)
    // Window protocol: menu clicks and close (Phase 3 milestones B and C).
    {"window_click", handle_window_click},
    {"close_window", handle_container_close},
    // Sneak tracking (player_input) decides open-a-container vs place-against-it.
    {"player_input", handle_player_input},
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

  // Radius of the initial chunk burst: exactly the view distance the client is
  // told about in Login's `chunkRadius` field and in Set Chunk Cache Radius.
  // The two must agree — the client drops chunks outside its cache radius, and
  // nothing else can fill the gap because the on-demand streamer only fires on
  // a chunk-boundary crossing (impossible while the loading screen is up).
  const int spawn_radius = settings.view_distance > 0 ? settings.view_distance : 8;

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
    p.u8(0xFF);                        // previous gamemode: -1 (undefined)
    p.u8(0);                           // is debug
    p.u8(settings.flat_world ? 1 : 0); // is flat (void/superflat vs overworld)
    p.u8(0);                           // has death location
    p.varint(0);                       // portal cooldown
    p.varint(63);                      // sea level
    // online mode: vanilla sends `server.usesAuthentication()`. Hardcoding 0
    // told an authenticated client it was on an offline server, so the client's
    // own notion of the session disagreed with the Yggdrasil login it just did.
    p.u8(settings.online_mode ? 1 : 0);
    p.u8(0); // enforces secure chat (we do not sign or verify chat)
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
    p.u8(static_cast<uint8_t>(kGameEventChangeGameMode));
    p.f32(static_cast<float>(settings.gamemode));
    if (!write(io, threshold, std::move(p).take()))
      return false;
  }

  // ---- Register with the global player registry and announce presence. ----
  // Mirrors vanilla 26.2's placeNewPlayer: the newcomer receives every online
  // player's tab entry, then its own entry is broadcast to everyone (itself
  // included) — all of it *before* sendLevelInfo and the chunk batch. Ordering
  // matters but is not fatal: AbstractClientPlayer.getPlayerInfo() only
  // short-circuits when the cached value is non-null, so it re-looks-up the
  // entry until it arrives; until then the renderer falls back to
  // DefaultPlayerSkin (Steve/Alex), i.e. a visible default-skin flash on the
  // first frames rather than a permanently wrong skin.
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
  std::memcpy(me.uuid, uuid, 16); // Player's own identity; the leave path reuses it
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
    // To me: my own tab entry, then each existing player's entry + spawn +
    // synched data.
    write(io, threshold, make_player_info_add(me));
    // My own entity's synched data, with no Add Entity: the client creates the
    // local player itself. Its skin layers (and cape) stay hidden without this.
    write(io, threshold, make_player_entity_data(me));
    for (const auto& o : g_players) {
      if (o.io == &io)
        continue;
      write(io, threshold, make_player_info_add(o));
      write(io, threshold, make_player_spawn(o));
      write(io, threshold, make_player_entity_data(o));
    }
    // To everyone else: my tab entry + spawn + synched data.
    const std::vector<uint8_t> add_me = make_player_info_add(me);
    const std::vector<uint8_t> spawn_me = make_player_spawn(me);
    const std::vector<uint8_t> data_me = make_player_entity_data(me);
    for (const auto& o : g_players) {
      if (o.io == &io)
        continue;
      write(*o.io, o.threshold, add_me);
      write(*o.io, o.threshold, spawn_me);
      write(*o.io, o.threshold, data_me);
    }
  }

  // Presence is live from here until run_play returns, on every path: the
  // writes below (level info, the whole seed burst) can fail if the client
  // drops mid-join, and the guard is what keeps the registry free of dangling
  // transports in that case.
  RegistryEntry presence{&io, me};

  // Game Event: level chunks load start. Vanilla sends this in sendLevelInfo()
  // immediately after the default spawn position, and the client's
  // LevelLoadTracker only leaves its WaitingForServer state on this packet
  // (ClientPacketListener.handleGameEvent -> loadingPacketsReceived). Without
  // it the client stays on the "Loading terrain" screen forever and the join
  // eventually dies on the client's 30 s timeout, no matter how many chunks we
  // send. Ordered before the Set Center Chunk / chunk batch below, matching
  // vanilla's sendLevelInfo-before-chunk-tracking sequence.
  {
    mc::net::Writer p;
    p.varint(kPlayGameEventId);
    p.u8(static_cast<uint8_t>(kGameEventLevelChunksLoadStart));
    p.f32(0.0f);
    if (!write(io, threshold, std::move(p).take()))
      return false;
  }

  // Set Center Chunk.
  {
    auto floor_div16 = [](double v) -> int { return static_cast<int>(std::floor(v / 16.0)); };
    mc::net::Writer p;
    p.varint(kPlaySetCenterChunkId);
    p.varint(static_cast<uint32_t>(floor_div16(settings.spawn_x)));
    p.varint(static_cast<uint32_t>(floor_div16(settings.spawn_z)));
    if (!write(io, threshold, std::move(p).take()))
      return false;
  }

  // Set Chunk Cache Radius — the client sizes its chunk cache from this and
  // drops any chunk that falls outside it, so it must match the burst below.
  // (Vanilla additionally repeats it whenever the server view distance
  // changes; ours is fixed for the life of the session.)
  {
    mc::net::Writer p;
    p.varint(kPlaySetChunkCacheRadiusId);
    p.varint(static_cast<uint32_t>(spawn_radius));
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
  //
  // The burst MUST cover the whole advertised view distance. The client is told
  // its radius in Login and in Set Chunk Cache Radius, and it cannot move while
  // the loading screen is up — so the on-demand streamer (which only fires on a
  // chunk-boundary crossing) can never fill the gap. A smaller seed leaves the
  // client waiting for chunks that never arrive.
  {
    const int spawn_cx = static_cast<int>(std::floor(settings.spawn_x / 16.0));
    const int spawn_cz = static_cast<int>(std::floor(settings.spawn_z / 16.0));
    const int side = 2 * spawn_radius + 1;
    uint32_t sent = 0;
    mc::net::Writer start;
    start.varint(kPlayChunkBatchStartId);
    if (!write(io, threshold, std::move(start).take()))
      return false;
    // Pace the burst (see ChunkPacer): the client is on "Loading terrain" and
    // cannot move yet, so the pause costs it nothing but keeps its main thread
    // able to parse, light and mesh each batch before the next one lands.
    ChunkPacer pacer{settings.chunks_per_tick};
    for (int dx = -spawn_radius; dx <= spawn_radius; ++dx) {
      for (int dz = -spawn_radius; dz <= spawn_radius; ++dz) {
        mc::net::Writer c;
        c.reserve(50 * 1024); // typical chunk body is 5-40 KB
        c.varint(kPlayChunkDataId);
        c.bytes(chunk_body_for(spawn_cx + dx, spawn_cz + dz, settings, name));
        if (!write(io, threshold, std::move(c).take()))
          return false;
        ++sent;
        pacer.note();
      }
    }
    mc::net::Writer end;
    end.varint(kPlayChunkBatchFinishedId);
    end.varint(sent);
    if (!write(io, threshold, std::move(end).take()))
      return false;
    log::debug("spawn burst: ", sent, " chunks (", side, "x", side, " around ", spawn_cx, ",",
               spawn_cz, ")");
  }

  // Initial SetTime sync so the client's clock starts at the server's day.
  {
    mc::net::Writer p;
    p.varint(kPlaySetTimeId);
    int64_t cur = g_world_time.load();
    p.u64(static_cast<uint64_t>(cur));
    p.varint(1);
    p.varint(0);
    p.varlong(static_cast<uint64_t>(cur));
    p.f32(0.0f);
    p.f32(1.0f);
    write(io, threshold, std::move(p).take());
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
  st.chunk_cx = static_cast<int>(std::floor(settings.spawn_x / 16.0));
  st.chunk_cz = static_cast<int>(std::floor(settings.spawn_z / 16.0));
  for (int dx = -spawn_radius; dx <= spawn_radius; ++dx)
    for (int dz = -spawn_radius; dz <= spawn_radius; ++dz)
      st.sent_chunks.emplace(st.chunk_cx + dx, st.chunk_cz + dz);
  // ---- Window protocol: open the player inventory menu (id 0) ----
  // Vanilla does this from placeNewPlayer (initInventoryMenu +
  // sendAllPlayerInventory): the whole 46-slot content, then the cursor stack.
  // Without it the client never sees items the server grants it (/give) or
  // keeps after a placement, because those are server-side changes it cannot
  // predict.
  bump_state_id(st);
  if (!send_container_content(st) || !send_cursor_item(st))
    return false;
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
    // Trace every recognised serverbound packet at --debug: the window/menu
    // bugs are all about *order* (close before set_creative_slot, a click on a
    // window we dropped, ...), and a packet log is what makes that visible
    // without recompiling.
    log::debug("rx ", pkt->name);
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

  // `presence` goes out of scope here: it removes me from the registry and
  // broadcasts my departure (Remove Entities then Player Info Remove) under
  // the registry lock, exactly like vanilla's removePlayer leave burst.
  return true;
}

void broadcast_system_chat(const std::string& rendered) {
  mc::net::Writer p;
  p.varint(kPlaySystemChatId);
  p.component_text(rendered);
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

int64_t world_time_ticks() {
  return g_world_time.load();
}

void advance_world_time(int64_t delta_ticks) {
  if (delta_ticks <= 0)
    return;
  const int64_t before = g_world_time.load(std::memory_order_relaxed);
  const int64_t after = before + delta_ticks;
  g_world_time.store(after, std::memory_order_relaxed);
  g_clock_ticks.store(after, std::memory_order_relaxed);
  // Vanilla syncs the clock to clients about once a second (every 20 ticks),
  // not every tick — that keeps SetTime traffic bounded while the world still
  // advances at a full 20 TPS server-side.
  if (before / 20 != after / 20)
    broadcast_set_time(after);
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
    // Hosting-panel gate (milestone F): white-list.json. Vanilla rejects at
    // this point (after encryption is up, before Login Success), so the kick
    // reason reaches the client's login screen.
    if (settings.whitelist_enabled &&
        !mc::server::list_contains_name(settings.whitelist, auth.name)) {
      send_disconnect_json(*io, -1, "You are not whitelisted on this server!");
      log::info(auth.name, " rejected: not on the whitelist");
      return;
    }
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
