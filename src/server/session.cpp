// SPDX-License-Identifier: GPL-3.0-or-later
#include "server/session.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <random>
#include <optional>
#include <set>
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
#include "world/attribute_table.h"
#include "world/block_states.h"
#include "world/block_tick.h"
#include "world/chunk.h"
#include "world/brewing.h"
#include "world/cooking.h"
#include "world/damage.h"
#include "world/consume.h"
#include "world/effect.h"
#include "world/enchantment.h"
#include "world/experience_orb.h"
#include "world/block_items.h"
#include "world/crop.h"
#include "world/fire.h"
#include "world/fluid.h"
#include "world/leaves.h"
#include "world/random_tick.h"
#include "world/interaction.h"
#include "world/inventory.h"
#include "world/item.h"
#include "world/item_registry.h"
#include "world/loot.h"
#include "world/mob.h"
#include "world/mob_spawn.h"
#include "world/potion.h"
#include "world/potion_projectile.h"
#include "world/recipe.h"
#include "world/recipe_book.h"
#include "world/registry.h"
#include "world/survival.h"
#include "world/tnt.h"
#include "world/use_components.h"
#include "world/weather.h"
#include "world/world_light.h"

namespace mc::server {

namespace {

using namespace mc::protocol; // packet id constants
using mc::core::json_escape;

void send_disconnect_json(mc::net::Stream& stream, int threshold, const std::string& reason);

// The light recorder main.cpp wrapped the served world in (world/world_light.h),
// defined beside `set_server_world` far below; the chunk-send path asks for it
// and the light pass drains it.
std::shared_ptr<mc::world::LightWorld> light_world();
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
  // ---- open window (Phase 3 milestones C/E) ----
  // The container this player has open, so the world tick can push a furnace's
  // counters and slots to exactly the sessions looking at it (vanilla's
  // `AbstractContainerMenu.addSlotListener`). `open_window` is the wire window
  // id (0 = the player menu) and `container_state_id` aliases the session's
  // `PlayState::state_id`.
  std::weak_ptr<mc::world::BlockContainer> open_container{};
  int open_window = 0;
  std::shared_ptr<std::atomic<int>> container_state_id{};
  // ---- experience (Phase 3 milestone E) ----
  // Player.experienceLevel / totalExperience / experienceProgress, plus the
  // last values sent. Vanilla's `lastSentExp = -1` ("force a resend") is the
  // -1 sentinel here, so a fresh join sends the bar once and nothing after that
  // until it actually moves.
  int xp_level = 0;
  int xp_total = 0;
  float xp_progress = 0.0f;
  int xp_sent_level = -1;
  int xp_sent_total = -1;
  float xp_sent_progress = -1.0f;
  // ---- experience orbs (Phase 3 milestone E follow-up) ----
  // Player.takeXpDelay, decremented by the world tick: two ticks between two
  // orbs collected by the same player, which is what paces a merged stack out
  // one orb at a time instead of draining it in a single tick.
  int take_xp_delay = 0;
  // Player.isDeadOrDying. The survival state lives on the session (which the
  // world tick cannot reach); this is the flag it needs — a dead player pulls
  // no orbs in and collects none (ExperienceOrb.followNearbyPlayer).
  bool dead = false;
  // The same mirroring for `Entity.isOnFire`: the burning countdown belongs to
  // the session's survival state, but the world tick needs the flag to decide
  // whether a water bottle extinguishes this player. The session keeps it in
  // step with the shared flag it sends.
  bool on_fire = false;
  // The player's view distance in chunks. The weather tick samples the chunks
  // around each player, and this is the square the session was sent in its spawn
  // burst (`SessionSettings::view_distance`), so the two agree by construction.
  int view_distance = 8;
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

// The world the tick loop advances. main.cpp owns it and set_server_world stores
// it; the declarations live up here (rather than beside set_server_world) because
// the tick and the mob spawn path both read it.
std::mutex g_server_world_mutex;
std::shared_ptr<mc::world::WorldInterface> g_server_world;

// The light recorder, when the registered world is wrapped in one: main.cpp
// wraps every world it serves (world/world_light.h), so every block write — a
// placement, a break, a fire spreading, a blast, a crop ageing — marks the
// chunks whose light it can move, and the light pass drains that set once a
// tick. Null when a world was registered bare (a test handing over a plain
// MemoryWorld), in which case nothing records and nothing relights. Set under
// `g_server_world_mutex`, with `g_server_world`, before any connection exists.
std::shared_ptr<mc::world::LightWorld> g_light_world;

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
  // `Mth.packDegrees`: `(byte) Mth.floor(degrees * 256.0f / 360.0f)` — a double
  // narrowed to an int and then to Java's *signed* byte, where both narrowings
  // wrap. Writing that as `static_cast<int8_t>` is undefined behaviour in C++
  // whenever the value lands outside the signed byte, and the value is a float
  // straight off the wire: yaw 180 is the everyday 128, and a client can as
  // easily send a NaN or a 1e30. So both steps are spelled out — clamp into int
  // range the way Java's `(int)` cast does, then keep the low eight bits, which
  // is exactly what `(byte)` keeps.
  const double v = static_cast<double>(degrees) * 256.0 / 360.0;
  const double floored = std::floor(v);
  if (std::isnan(floored))
    return 0; // Java: `(int) NaN` is 0
  const double clamped =
      std::min(std::max(floored, -2147483648.0), 2147483647.0);
  return static_cast<uint8_t>(static_cast<int32_t>(clamped) & 0xFF);
}

// A uuid to hang an entity this server invents on. The low half is the entity
// id, so it is stable and unique; the tail differs per entity kind only so two
// kinds that never share an id can still be told apart in a packet capture.
void invent_uuid(int32_t entity_id, uint8_t tail_base, uint8_t uuid[16]) {
  const uint64_t tag = static_cast<uint64_t>(static_cast<uint32_t>(entity_id));
  for (int i = 0; i < 8; ++i)
    uuid[i] = static_cast<uint8_t>(tag >> (8 * i));
  for (int i = 0; i < 8; ++i)
    uuid[8 + i] = static_cast<uint8_t>(tail_base + i);
  uuid[6] = static_cast<uint8_t>((uuid[6] & 0x0F) | 0x40); // version 4 nibble
  uuid[8] = static_cast<uint8_t>((uuid[8] & 0x3F) | 0x80); // RFC 4122 variant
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
  //
  // It is shared with the registry (Player::container_state_id) rather than
  // owned here, because the world tick advances furnaces from the server's tick
  // thread and has to send their viewers a *current* revision: a tick that sent
  // a stale one would make every following click look stale and resync.
  std::shared_ptr<std::atomic<int>> state_id = std::make_shared<std::atomic<int>>(0);
  int state_id_value() const {
    return state_id->load(std::memory_order_relaxed);
  }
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
  // A stonecutter's single input, and the index of the recipe the player picked
  // out of the list for it (StonecutterMenu's `selectedRecipeIndex` DataSlot,
  // sent to the client as container_set_data). -1 means "nothing selected",
  // which is what a fresh input resets it to.
  mc::world::Inventory stonecutter_input{1};
  int stonecutter_selected = -1;
  // The item the recipe list was built for. StonecutterMenu.slotsChanged only
  // rebuilds the list (and drops the selection) when the input's *item*
  // changes, not its count.
  int32_t stonecutter_input_item = 0;

  // Which block menu this session opened. They are mutually exclusive, so one
  // enum answers "which window is this" in a single place rather than growing a
  // flag per menu.
  enum class MenuKind { Player, CraftingTable, SmithingTable, Stonecutter };
  MenuKind menu_kind = MenuKind::Player;

  bool crafting_table() const {
    return menu_kind == MenuKind::CraftingTable;
  }
  bool smithing_table() const {
    return menu_kind == MenuKind::SmithingTable;
  }
  bool stonecutter() const {
    return menu_kind == MenuKind::Stonecutter;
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
  // Whether the player is sprinting (serverbound player_command), which is what
  // decides whether moving costs exhaustion (ServerPlayer.checkMovementStatistics).
  bool sprinting = false;

  // ---- survival (Phase 3 milestone F) ----
  // Health, food, air, the fall distance and the damage cooldown. Every
  // mutation of this struct happens on *this* session's thread: the packet loop
  // advances it, the movement handler adds fall damage, /damage and /kill hit
  // it, and the packet-driven tick below runs it. That is why it lives here and
  // not in the global registry, where the furnace tick's thread would have to
  // share it.
  mc::world::SurvivalState survival;
  // Entity.tickCount. An *infinite* status effect ticks against this rather
  // than against its own duration (MobEffectInstance.tickServer), so a
  // `/effect give <x> regeneration infinite` heals on the same 50-tick cadence
  // as a timed one. Advanced once per survival tick, and deliberately not reset
  // by death: it is the entity's lifetime counter, not part of the health
  // state.
  int64_t tick_count = 0;
  // The last position the server saw, for the fall/fall-damage bookkeeping and
  // for drop placement (registry stance is only updated on movement packets).
  double last_x = 0.0, last_y = 0.0, last_z = 0.0;
  bool have_last_pos = false;

  // ---- combat (Phase 3 milestone I) ----
  // Player.attackStrengthTicker and Player.onGround. The ticker advances on the
  // packet-driven survival clock and resets on every attack; the two together
  // decide the damage scale (`0.2 + scale^2 * 0.8`) and whether the hit can be
  // critical (a full charge, falling, not on the ground).
  int attack_strength_ticks = 0;
  bool on_ground = false;

  // ---- item use (eating) (Phase 3 milestone F) ----
  // LivingEntity.useItemRemaining + the stack the use started with. The use is
  // ticked from the packet-driven tick ("every packet" is the only clock a
  // session thread has), completing after the item's consume_ticks.
  int use_ticks_left = 0;
  int32_t use_item_id = mc::world::kAirItemId;
  int use_hotbar_slot = -1;
  int64_t use_remaining_ms = 0; // the fraction of a tick the use still owes

  // ---- item cooldowns (minecraft:use_cooldown) ----
  // Player's own ItemCooldowns (ServerItemCooldowns on the server side), keyed
  // by cooldown group rather than by item. Ticked once per player tick, and
  // emptied on respawn because ServerPlayer.restoreFrom does not carry it over.
  mc::world::ItemCooldowns cooldowns;

  // The four armour stacks this session last told its own client and the
  // others about, in inventory order. The equipment update is a *diff* against
  // this (so a piece taken off reaches the other players as an empty stack),
  // exactly like ServerEntity's own equipment tracking.
  mc::world::ItemStack sent_armor[mc::world::kArmorSlots];

  // ---- death / respawn (Phase 3 milestone F) ----
  // ServerPlayer's lastDeathLocation (where the drops land) and the flag that
  // says the death sequence already ran, so it runs exactly once.
  bool death_announced = false;
  int32_t death_x = 0, death_y = 0, death_z = 0;
  // The source of the killing blow, for the death message.
  mc::world::DamageSource last_damage{};
  // LivingEntity.lastHurtByMob / getKillCredit: the last *attacker* (a source
  // with an entity behind it), and how many of this player's own ticks have run
  // since. Vanilla clears the credit once 100 ticks pass, which is what stops a
  // long-ago mob hit being blamed for a later fall.
  mc::world::DamageSource last_attacker{};
  bool has_last_attacker = false;
  int ticks_since_last_attacker = 0;

  // ---- the packet-driven survival clock ----
  // Wall-clock milliseconds of the last survival tick plus the sub-tick
  // remainder; every recognized serverbound packet advances the clock, and the
  // vanilla client sends one every game tick, so this is a 20 Hz tick that
  // needs no thread of its own (and no lock: it runs on the session thread).
  int64_t survival_tick_ms = 0;
  int64_t survival_remainder_ms = 0;

  // The on-fire bit this player's client was last told about. `Entity
  // .setSharedFlagOnFire` writes the shared flags through
  // `SynchedEntityData.set`, which only sends on a *change*, so the packet that
  // draws the flames is a diff and this is the other half of it.
  bool fire_flag_sent = false;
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
    // `is_block_item` is the item table's own flag, which the generator takes
    // from this same block-item table, so the two agree by construction.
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

// ItemStack.hurtAndBreak(1, player, slot) for the slot the client used, for an
// item that is damageable without being a *tool* — flint and steel is the one
// such use this server has (the mining path's damage_main_hand_tool asks the
// FLAG_TOOL bit, which a flint and steel does not set). Returns true when the
// item broke. A creative player's items never wear (`hasInfiniteMaterials`),
// which is the caller's gate, as it is for mining.
bool damage_item_at(PlayState& st, int slot) {
  mc::world::ItemStack stack = st.inventory.get(slot);
  const mc::world::GeneratedItem* info = mc::world::ItemRegistry::instance().by_id(stack.item);
  if (stack.empty() || info == nullptr || (info->flags & mc::world::kItemIsDamageable) == 0)
    return false;
  const bool broke = stack.damage_by(1);
  st.inventory.set(slot, stack);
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
  st.state_id->fetch_add(1, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// Experience (Phase 3 milestone E)
// ---------------------------------------------------------------------------
//
// Vanilla keeps three numbers on the player and mirrors them in one packet:
// `experienceLevel` and `totalExperience` (Ints — the level, and the lifetime
// total that only ever grows) plus `experienceProgress` (a Float, the fraction
// of the way into the current level). `set_experience` (0x67) carries them as
//   [f32 experienceProgress][varint experienceLevel][varint totalExperience]
// — ClientboundSetExperiencePacket.write's order, which is *not* the order the
// decompiled constructor takes them in (progress, total, level), so the two
// readings disagree about which varint is which. The write is the wire.

// Player.getXpNeededForNextLevel.
int xp_needed_for_next_level(int level) {
  if (level >= 30)
    return 112 + (level - 30) * 9;
  if (level >= 15)
    return 37 + (level - 15) * 5;
  return 7 + level * 2;
}

// Runs `fn` on this session's registry entry under the registry lock. False
// when the session is no longer registered (it is tearing down), which every
// caller treats as "nothing to do".
template <typename Fn>
bool with_me(PlayState& st, Fn&& fn) {
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (auto& pl : g_players)
    if (pl.io == st.io) {
      fn(pl);
      return true;
    }
  return false;
}

// IntMath.saturatedAdd, as Player.giveExperienceLevels uses it.
int saturated_add(int value, int amount) {
  const int64_t sum = static_cast<int64_t>(value) + amount;
  if (sum > INT32_MAX)
    return INT32_MAX;
  if (sum < INT32_MIN)
    return INT32_MIN;
  return static_cast<int>(sum);
}

// Player.giveExperienceLevels, minus the level-up sound (sounds are not
// modelled): a negative level wipes the bar, exactly as vanilla's does.
void give_experience_levels_raw(Player& pl, int amount) {
  pl.xp_level = saturated_add(pl.xp_level, amount);
  if (pl.xp_level < 0) {
    pl.xp_level = 0;
    pl.xp_progress = 0.0f;
    pl.xp_total = 0;
  }
}

// ServerPlayer.setExperienceValues(): `lastSentExp = -1` in vanilla — send only
// when one of the three actually moved, so an idle player is not spammed.
//
// Called with g_players_mutex held (the caller already has the registry entry,
// and the lock order is players -> write).
void send_experience_if_changed(Player& pl) {
  if (pl.xp_sent_level == pl.xp_level && pl.xp_sent_total == pl.xp_total &&
      pl.xp_sent_progress == pl.xp_progress)
    return;
  pl.xp_sent_level = pl.xp_level;
  pl.xp_sent_total = pl.xp_total;
  pl.xp_sent_progress = pl.xp_progress;
  mc::net::Writer w;
  w.varint(kPlaySetExperienceId);
  w.f32(pl.xp_progress);
  w.varint(static_cast<uint32_t>(pl.xp_level));
  w.varint(static_cast<uint32_t>(pl.xp_total));
  write(*pl.io, pl.threshold, std::move(w).take());
}

void maybe_send_experience(PlayState& st) {
  with_me(st, [](Player& pl) { send_experience_if_changed(pl); });
}

// Player.giveExperiencePoints: add to the bar, roll levels over, and cap the
// lifetime total at what an int holds (Mth.clamp(..., 0, Integer.MAX_VALUE)).
void give_experience_points_raw(Player& pl, int amount) {
  pl.xp_progress +=
      static_cast<float>(amount) / static_cast<float>(xp_needed_for_next_level(pl.xp_level));
  const int64_t total = static_cast<int64_t>(pl.xp_total) + amount;
  pl.xp_total = static_cast<int>(std::max<int64_t>(0, std::min<int64_t>(INT32_MAX, total)));
  while (pl.xp_progress < 0.0f) {
    const float remaining = pl.xp_progress * static_cast<float>(xp_needed_for_next_level(pl.xp_level));
    if (pl.xp_level > 0) {
      give_experience_levels_raw(pl, -1);
      pl.xp_progress =
          1.0f + remaining / static_cast<float>(xp_needed_for_next_level(pl.xp_level));
      continue;
    }
    give_experience_levels_raw(pl, -1);
    pl.xp_progress = 0.0f;
  }
  while (pl.xp_progress >= 1.0f) {
    pl.xp_progress =
        (pl.xp_progress - 1.0f) * static_cast<float>(xp_needed_for_next_level(pl.xp_level));
    give_experience_levels_raw(pl, 1);
    pl.xp_progress /= static_cast<float>(xp_needed_for_next_level(pl.xp_level));
  }
}

void give_experience_points(PlayState& st, int amount) {
  with_me(st, [&](Player& pl) { give_experience_points_raw(pl, amount); });
  maybe_send_experience(st);
}

void give_experience_levels(PlayState& st, int amount) {
  with_me(st, [&](Player& pl) { give_experience_levels_raw(pl, amount); });
  maybe_send_experience(st);
}

// ServerPlayer.setExperiencePoints: a *fraction* of the current level's bar,
// clamped to just short of the next level (vanilla clamps to (limit-1)/limit,
// which is why `/xp set <player> <n> points` cannot fill the bar completely).
void set_experience_points(PlayState& st, int amount) {
  with_me(st, [&](Player& pl) {
    const float limit = static_cast<float>(xp_needed_for_next_level(pl.xp_level));
    pl.xp_progress = std::max(0.0f, std::min(static_cast<float>(amount) / limit, (limit - 1.0f) / limit));
  });
  maybe_send_experience(st);
}

// ServerPlayer.setExperienceLevels.
void set_experience_levels(PlayState& st, int amount) {
  with_me(st, [&](Player& pl) { pl.xp_level = amount; });
  maybe_send_experience(st);
}

// The player's bar in *points* (the `/xp query <player> points` answer):
// floor(experienceProgress * getXpNeededForNextLevel()).
int experience_points(PlayState& st) {
  int points = 0;
  with_me(st, [&](Player& pl) {
    points = static_cast<int>(std::floor(pl.xp_progress *
                                         static_cast<float>(xp_needed_for_next_level(pl.xp_level))));
  });
  return points;
}

int experience_level(PlayState& st) {
  int level = 0;
  with_me(st, [&](Player& pl) { level = pl.xp_level; });
  return level;
}

// ---------------------------------------------------------------------------
// Experience orbs as entities (Phase 3 milestone E follow-up)
// ---------------------------------------------------------------------------
//
// Experience is not a number added to a bar: a payout is orbs, dropped where
// the XP was earned, that fly to the nearest player and are *collected* there.
// That is ExperienceOrb.award, and the bar moves in playerTouch ->
// giveExperiencePoints and nowhere else.
//
// The registry below holds the live orbs, the simulation is in
// world/experience_orb.{h,cpp} (unit-tested without a client) and the tick is
// driven by tick_world beside the furnaces — an orb belongs to the world, not
// to any one session, and the session that earned it may well disconnect
// before it lands.
//
// Item drops are deliberately *not* in here: they are still spawn-and-forget
// (see spawn_item_drop), so the two kinds of entity look alike on the wire
// while only the orbs have a server-side body.

std::mutex g_orbs_mutex;
std::vector<mc::world::ExperienceOrb> g_orbs;

// Chunk / local coordinates for a world position: what the world interface's
// get_block_state wants (the same conversion the furnace tick uses).
int tick_chunk_of(int v) {
  return v >= 0 ? v / 16 : (v - 15) / 16;
}
int tick_local_of(int v) {
  return static_cast<int>(static_cast<unsigned>(v) & 0xFU);
}

// The draws the launch velocity and the award-time merge group come from
// (ExperienceOrb's constructor and tryMergeToExisting both call
// level.getRandom()). Thread-local: a session awards an orb on its own thread
// while the tick thread advances them.
std::mt19937& orb_rng() {
  static thread_local std::mt19937 rng{std::random_device{}()};
  return rng;
}
double orb_unit() {
  return std::uniform_real_distribution<double>(0.0, 1.0)(orb_rng());
}

// The stand-in for `!level.noCollision(box)`: does this block stop a moving
// entity? The block registry carries names and states, not collision shapes, so
// this asks the generated `BlockState.blocksMotion()` table
// (world/collision_table.h) — the predicate the motion-blocking heightmaps are
// built from and the closest boolean that data can answer.
//
// It is a real improvement on the old "not air and not a fluid" test: a torch, a
// flower, grass, a sapling, a rail, redstone wire, a button, a crop, fire, a
// ladder and a cobweb are all things vanilla lets an entity through, and the old
// test made every one of them a full cube — a torch you could stand on. What no
// boolean can model is a *partial* shape (a snow layer is passable here where
// vanilla lets an entity stand on it), which is a shape table's problem, not
// this one's. The mobs (milestone I), orbs, potions, TNT and fire's `is_sturdy`
// share it: it is the same question.
bool entity_block_is_solid(const mc::world::WorldInterface& world, int x, int y, int z) {
  const mc::world::BlockStateKey state =
      world.get_block_state(tick_chunk_of(x), tick_chunk_of(z), tick_local_of(x), y,
                            tick_local_of(z));
  return mc::world::block_blocks_motion(state.name);
}

// The world as the fire rules read it (world/fire.h): the block at a position,
// and `BlockState.isFaceSturdy(..., UP)` answered with the same "not air and not
// a fluid" predicate the mobs, orbs and potions collide with.
//
// The returned struct holds references to `world`, so it must not outlive it
// (every caller uses it immediately).
mc::world::FireWorld fire_world_for(const mc::world::WorldInterface& world) {
  mc::world::FireWorld fire;
  fire.get_block = [&world](int x, int y, int z) {
    return world.get_block_state(tick_chunk_of(x), tick_chunk_of(z), tick_local_of(x), y,
                                 tick_local_of(z));
  };
  fire.is_sturdy = [&world](int x, int y, int z) { return entity_block_is_solid(world, x, y, z); };
  return fire;
}

// AABB.ofSize(pos, 1, 1, 1) against an orb's own box: the query
// ExperienceOrb.tryMergeToExisting runs before it spawns a new entity.
bool orb_in_unit_box(const mc::world::ExperienceOrb& orb, double x, double y, double z) {
  const mc::world::OrbBox box = mc::world::orb_box(orb);
  return box.min_x < x + 0.5 && box.max_x > x - 0.5 && box.min_y < y + 0.5 &&
         box.max_y > y - 0.5 && box.min_z < z + 0.5 && box.max_z > z - 0.5;
}

// ExperienceOrb.award: split `amount` into orbs at the block, merging each rung
// into a live orb that can take it (same value, sharing a random id residue
// class, inside a 1x1x1 box) before creating a new one. Broadcasts the orbs it
// actually created; a merged orb needs no packet, because its count is not
// synched data.
void award_experience_orbs(int bx, int by, int bz, int amount) {
  if (amount <= 0)
    return;
  const double x = static_cast<double>(bx) + 0.5;
  const double y = static_cast<double>(by) + 0.5;
  const double z = static_cast<double>(bz) + 0.5;
  std::vector<std::vector<uint8_t>> packets;
  {
    std::lock_guard<std::mutex> lock(g_orbs_mutex);
    for (int value : mc::world::split_orb_award(amount)) {
      const int group = static_cast<int>(orb_rng()() % mc::world::kOrbGroupsPerArea);
      bool merged = false;
      for (mc::world::ExperienceOrb& orb : g_orbs) {
        const int64_t diff = static_cast<int64_t>(orb.entity_id) - group;
        if (orb.removed || orb.value != value || diff % mc::world::kOrbGroupsPerArea != 0 ||
            !orb_in_unit_box(orb, x, y, z))
          continue;
        ++orb.count; // the stacked orb shares this entity
        orb.age = 0; // `orb2.age = 0`: a merged orb gets its full lifetime back
        merged = true;
        break;
      }
      if (merged)
        continue;
      mc::world::ExperienceOrb orb;
      orb.entity_id = static_cast<int32_t>(g_next_entity_id.fetch_add(1));
      orb.x = x;
      orb.y = y;
      orb.z = z;
      mc::world::orb_launch(orb, orb_unit(), orb_unit(), orb_unit());
      orb.value = value;
      uint8_t uuid[16];
      invent_uuid(orb.entity_id, 0x60, uuid);
      packets.push_back(make_experience_orb_spawn(orb.entity_id, uuid, orb.x, orb.y, orb.z, orb.vx,
                                                 orb.vy, orb.vz));
      packets.push_back(make_experience_orb_data(orb.entity_id, orb.value));
      g_orbs.push_back(orb);
    }
  }
  if (packets.empty())
    return;
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& p : g_players)
    for (const auto& payload : packets)
      write(*p.io, p.threshold, payload);
}

// Tells a joining (or re-syncing) client about the orbs already in the world,
// the way ServerEntity.sendPairingData pairs a new viewer with the entities
// around it. Without this a player that joins after a payout never sees them.
void send_live_orbs(PlayState& st) {
  std::lock_guard<std::mutex> lock(g_orbs_mutex);
  for (const mc::world::ExperienceOrb& orb : g_orbs) {
    uint8_t uuid[16];
    invent_uuid(orb.entity_id, 0x60, uuid);
    write(*st.io, st.threshold,
          make_experience_orb_spawn(orb.entity_id, uuid, orb.x, orb.y, orb.z, orb.vx, orb.vy,
                                    orb.vz));
    write(*st.io, st.threshold, make_experience_orb_data(orb.entity_id, orb.value));
  }
}

// The orb half of the world tick: advance every live orb, then tell the clients
// what changed — the new position and velocity of each orb that moved, the
// despawns, and the pickups, with the experience each was worth credited to the
// player who took it. Runs on the server's tick thread while session threads
// award orbs, hence the registry lock.
void tick_experience_orbs(int64_t delta_ticks,
                         const std::shared_ptr<mc::world::WorldInterface>& world) {
  constexpr int64_t kMaxCatchUpTicks = 20; // one second, like the survival clock
  if (delta_ticks > kMaxCatchUpTicks)
    delta_ticks = kMaxCatchUpTicks;

  // Everyone in play as an orb sees them. Player.takeXpDelay rides along on the
  // copy — it is a *tick* countdown, so it is advanced by the sub-tick loop
  // below and written back at the end of the batch, not once per batch.
  mc::world::OrbEnvironment env;
  {
    std::lock_guard<std::mutex> lock(g_players_mutex);
    for (const Player& p : g_players) {
      env.players.push_back(mc::world::OrbPlayer{
          p.entity_id, p.x, p.y, p.z,
          /*can_collect=*/!p.dead && p.gamemode != 3, /*take_xp_delay=*/p.take_xp_delay});
    }
  }
  if (world)
    env.is_solid = [w = world](int x, int y, int z) { return entity_block_is_solid(*w, x, y, z); };

  // One sync per orb per batch, not one per sub-tick.
  struct OrbSync {
    int32_t entity_id = 0;
    double x = 0.0, y = 0.0, z = 0.0;
    double vx = 0.0, vy = 0.0, vz = 0.0;
    bool on_ground = false;
  };
  std::vector<OrbSync> syncs;
  std::vector<mc::world::OrbCollection> collections;
  std::vector<int32_t> removed;
  {
    std::lock_guard<std::mutex> lock(g_orbs_mutex);
    if (g_orbs.empty())
      return;
    for (int64_t i = 0; i < delta_ticks; ++i) {
      // Player.tick, once per tick: the pickup delay counts down here, so two
      // ticks of it are two ticks however many a single batch covers.
      for (mc::world::OrbPlayer& op : env.players)
        if (op.take_xp_delay > 0)
          --op.take_xp_delay;
      const mc::world::OrbTickReport report = mc::world::tick_orbs(g_orbs, env);
      // Player.takeXpDelay = 2 in playerTouch, set before the sub-tick loop can
      // take a second orb out of the same merged stack.
      for (const mc::world::OrbCollection& c : report.collections)
        for (mc::world::OrbPlayer& op : env.players)
          if (op.entity_id == c.player_entity_id)
            op.take_xp_delay = mc::world::kOrbPickupDelay;
      collections.insert(collections.end(), report.collections.begin(), report.collections.end());
      removed.insert(removed.end(), report.removed.begin(), report.removed.end());
      for (int32_t id : report.moved) {
        for (const mc::world::ExperienceOrb& orb : g_orbs) {
          if (orb.entity_id != id)
            continue;
          const OrbSync sync{orb.entity_id, orb.x, orb.y,  orb.z,
                             orb.vx,        orb.vy, orb.vz, orb.on_ground};
          bool replaced = false;
          for (OrbSync& existing : syncs)
            if (existing.entity_id == id) {
              existing = sync;
              replaced = true;
              break;
            }
          if (!replaced)
            syncs.push_back(sync);
          break;
        }
      }
    }
  }
  // The pickup delay the sub-tick loop ran has to go back to the player it came
  // from, before the "nothing to send" exit: a batch whose only work was a
  // countdown still has a delay to persist.
  {
    std::lock_guard<std::mutex> lock(g_players_mutex);
    for (Player& p : g_players)
      for (const mc::world::OrbPlayer& op : env.players)
        if (op.entity_id == p.entity_id) {
          p.take_xp_delay = op.take_xp_delay;
          break;
        }
  }
  if (syncs.empty() && collections.empty() && removed.empty())
    return;

  // The fan-out, under the registry lock (lock order players -> write), like
  // every other broadcast in this file.
  std::lock_guard<std::mutex> lock(g_players_mutex);
  std::vector<uint8_t> despawn;
  if (!removed.empty())
    despawn = make_remove_entity_ids(removed);
  for (const auto& p : g_players) {
    for (const OrbSync& s : syncs)
      write(*p.io, p.threshold,
            make_entity_position_sync(s.entity_id, s.x, s.y, s.z, s.vx, s.vy, s.vz, s.on_ground));
    if (!despawn.empty())
      write(*p.io, p.threshold, despawn);
    for (const mc::world::OrbCollection& c : collections)
      write(*p.io, p.threshold,
            make_take_item_entity(c.orb_entity_id, c.player_entity_id, 1));
  }
  // The experience itself: Player.giveExperiencePoints, which only the
  // collector's own client is told about (set_experience is per-player).
  for (const mc::world::OrbCollection& c : collections) {
    for (Player& p : g_players) {
      if (p.entity_id != c.player_entity_id)
        continue;
      give_experience_points_raw(p, c.value);
      send_experience_if_changed(p);
      log::debug(p.name, " picked up ", c.value, " experience (level ", p.xp_level, ")");
      break;
    }
  }
}

// Mirrors this session's open window into the registry, which is how the world
// tick finds the sessions looking at a furnace (vanilla's slot listeners).
void registry_set_open_window(PlayState& st,
                              const std::shared_ptr<mc::world::BlockContainer>& container,
                              int window) {
  with_me(st, [&](Player& pl) {
    pl.open_container = container;
    pl.open_window = window;
    pl.container_state_id = st.state_id;
  });
}

// FurnaceResultSlot.checkTakeAchievements ->
// AbstractFurnaceBlockEntity.awardUsedRecipesAndPopExperience: taking the output
// pays out every craft recorded since the last take, as orbs popped at the
// furnace. The orbs are real entities (award_experience_orbs) and the bar moves
// when the player collects them a moment later, not here.
void award_cooking_experience(PlayState& st, mc::world::BlockContainer& c) {
  if (!c.is_cooking())
    return;
  // One draw per recipe entry that has a fractional part — createExperience's
  // single `level.getRandom().nextFloat()`.
  static thread_local std::mt19937 rng{std::random_device{}()};
  std::uniform_real_distribution<double> unit(0.0, 1.0);
  const std::vector<mc::world::CookingAward> awards =
      mc::world::take_cooking_awards(c.furnace, [&] { return unit(rng); });
  int total = 0;
  for (const mc::world::CookingAward& award : awards)
    total += award.experience;
  if (total <= 0)
    return;
  const int bx = c.parts.empty() ? 0 : c.parts[0].x;
  const int by = c.parts.empty() ? 0 : c.parts[0].y;
  const int bz = c.parts.empty() ? 0 : c.parts[0].z;
  award_experience_orbs(bx, by, bz, total);
  // Clearing RecipesUsed is part of the block entity's state, so the chunk has
  // to be written again even though no slot moved.
  if (st.settings->world)
    st.settings->world->mark_container_dirty(bx, by, bz);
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

// The stonecutter's 38 slots, in wire order: input, result, then main and
// hotbar (StonecutterMenu: its two slots then the standard 36).
std::vector<mc::world::ItemStack> stonecutter_menu_slots(const PlayState& st) {
  std::vector<mc::world::ItemStack> slots;
  slots.reserve(static_cast<size_t>(mc::world::kStonecutterMenuSize));
  slots.push_back(st.stonecutter_input.get(0));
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
    case PlayState::MenuKind::Stonecutter:
      return stonecutter_menu_slots(st);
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
// player menu and a crafting table, 3 for a smithing table (its three inputs
// come first) and 1 for a stonecutter (its input comes first), so nothing may
// hard-code it.
int menu_result_slot(const PlayState& st) {
  if (st.smithing_table())
    return mc::world::kSmithingResultSlot;
  if (st.stonecutter())
    return mc::world::kStonecutterResultSlot;
  return mc::world::kMenuResultSlot;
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
  // A smithing table's inputs and result are its own four leading slots, and a
  // stonecutter's are its two.
  if (st.smithing_table())
    return menu_slot >= 0 && menu_slot <= mc::world::kSmithingResultSlot;
  if (st.stonecutter())
    return menu_slot >= 0 && menu_slot <= mc::world::kStonecutterResultSlot;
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
  if (st.stonecutter()) {
    // StonecutterMenu: input 0, result 1, then main 2..28 and hotbar 29..37.
    if (menu_slot == mc::world::kStonecutterInputSlot)
      return {&st.stonecutter_input, 0};
    if (menu_slot == mc::world::kStonecutterResultSlot)
      return {&st.craft_result, 0};
    const int player = menu_slot - mc::world::kStonecutterMenuMainFirstSlot;
    if (player >= 0 && player < mc::world::kMainSlots)
      return {&st.inventory, mc::world::kMainFirstSlot + player};
    if (player >= mc::world::kMainSlots && player < mc::world::kMainSlots + mc::world::kHotbarSlots)
      return {&st.inventory, mc::world::kHotbarFirstSlot + (player - mc::world::kMainSlots)};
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

// Defined further down; the stonecutter's selection has to be pushed to the
// client from here, before either of them.
int current_window_id(const PlayState& st);
bool send_container_data(PlayState& st, int data_slot, int value);

// StonecutterMenu.setupRecipeList: a *different* input item means a different
// recipe list, so any selection is dropped. The list itself lives on the client
// (it filters the list `update_recipes` carried by the input item), so the
// server only tracks the index — and an index is only meaningful against the
// list for the item that produced it.
void reset_stonecutter_selection(PlayState& st) {
  st.stonecutter_selected = -1;
  st.craft_result.set_empty(0);
}

// StonecutterMenu.setupResultSlot(index): the selected recipe's output for the
// input. Vanilla assembles it from a SingleRecipeInput, so the input stack's
// count does not change the result.
void recompute_stonecutter_result(PlayState& st) {
  // setupRecipeList runs *first* in slotsChanged: a different input item is a
  // different list, so the selection goes before the result is derived. Doing
  // it here covers every path that can change the input (a click, a shift-click,
  // a /give into the slot) — and the client has to be told, because it holds the
  // index in a data slot and would otherwise keep showing a result the server
  // no longer has.
  if (st.stonecutter_input.get(0).item != st.stonecutter_input_item) {
    st.stonecutter_input_item = st.stonecutter_input.get(0).item;
    reset_stonecutter_selection(st);
    if (st.stonecutter())
      send_container_data(st, mc::world::kStonecutterSelectedRecipeDataSlot, -1);
    return;
  }
  st.craft_result.set_empty(0);
  if (st.stonecutter_input.get(0).empty() || st.stonecutter_selected < 0)
    return;
  const std::vector<const mc::world::GeneratedRecipe*> recipes =
      mc::world::stonecutting_recipes_for(st.stonecutter_input.get(0).item);
  if (static_cast<size_t>(st.stonecutter_selected) >= recipes.size())
    return;
  const mc::world::GeneratedRecipe* recipe = recipes[static_cast<size_t>(st.stonecutter_selected)];
  st.craft_result.set(0, mc::world::ItemStack::of_id(recipe->result_item, recipe->result_count));
}

// The derived result of whichever menu is open.
void recompute_menu_result(PlayState& st) {
  if (st.smithing_table())
    recompute_smith_result(st);
  else if (st.stonecutter())
    recompute_stonecutter_result(st);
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

// StonecutterMenu.onTake: one item out of the input, after which the result is
// re-derived from the same selection.
void consume_stonecutter_input(PlayState& st) {
  mc::world::ItemStack stack = st.stonecutter_input.get(0);
  if (stack.empty())
    return;
  if (--stack.count <= 0)
    stack.clear();
  st.stonecutter_input.set(0, stack);
}

// Taking the result consumes one item from each of the menu's own input slots:
// every non-empty grid cell for a crafting menu, each of the three smithing
// inputs, or the stonecutter's one input.
void consume_menu_inputs(PlayState& st) {
  if (st.smithing_table())
    consume_smith_inputs(st);
  else if (st.stonecutter())
    consume_stonecutter_input(st);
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

// StonecutterMenu.removed: the input belongs to the menu, so closing hands it
// back, exactly like a crafting grid.
void return_stonecutter_input(PlayState& st) {
  const mc::world::ItemStack stack = st.stonecutter_input.get(0);
  if (!stack.empty()) {
    st.stonecutter_input.set_empty(0);
    st.inventory.add(stack, st.held_slot);
  }
  st.stonecutter_selected = -1;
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
  w.varint(static_cast<uint32_t>(st.state_id_value()));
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
  w.varint(static_cast<uint32_t>(st.state_id_value()));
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

// container_set_data (0x13): [varint container id][i16 data slot][i16 value].
// Note the two *shorts* — this packet is the odd one out among the window
// packets, which use varints for their ids. It carries the stonecutter's
// selected recipe index (its only data slot).
bool send_container_data(PlayState& st, int data_slot, int value) {
  mc::net::Writer w;
  w.varint(kPlayContainerSetDataId);
  w.varint(static_cast<uint32_t>(current_window_id(st)));
  w.u16(static_cast<uint16_t>(static_cast<int16_t>(data_slot)));
  w.u16(static_cast<uint16_t>(static_cast<int16_t>(value)));
  return write(*st.io, st.threshold, std::move(w).take());
}

// The data slots of the two menus that have any: the furnace family's four
// (milestone E — the flame, then the progress bar, in the block entity's
// ContainerData order) and the brewing stand's two (the brew ticks remaining,
// then the fuel uses remaining). Sent when the container opens, because the
// client has no other way to learn them: a furnace that was mid-burn when the
// player looked shows its real flame and progress rather than an empty bar, and
// a stand mid-brew shows a half-filled progress bar.
void send_container_timers(PlayState& st) {
  if (!st.open.container)
    return;
  if (st.open.container->is_cooking()) {
    const mc::world::FurnaceState& f = st.open.container->furnace;
    send_container_data(st, mc::world::kFurnaceDataLitRemaining, f.lit_time_remaining);
    send_container_data(st, mc::world::kFurnaceDataLitTotal, f.lit_total_time);
    send_container_data(st, mc::world::kFurnaceDataCookingSpent, f.cooking_timer);
    send_container_data(st, mc::world::kFurnaceDataCookingTotal, f.cooking_total_time);
    return;
  }
  if (st.open.container->is_brewing()) {
    const mc::world::BrewingState& b = st.open.container->brewing;
    send_container_data(st, mc::world::kBrewingDataBrewTime, b.brew_time);
    send_container_data(st, mc::world::kBrewingDataFuel, b.fuel);
  }
}

// The open window's menu slot that shows a player *inventory* slot, or -1 when
// the slot is not part of the open menu (armour/offhand while a chest is up).
int menu_slot_of_inventory(const PlayState& st, int inv_slot) {
  if (!st.open.container) {
    if (st.stonecutter()) {
      // StonecutterMenu: main at 2..28 and hotbar at 29..37.
      if (inv_slot >= mc::world::kMainFirstSlot &&
          inv_slot < mc::world::kMainFirstSlot + mc::world::kMainSlots)
        return mc::world::kStonecutterMenuMainFirstSlot + (inv_slot - mc::world::kMainFirstSlot);
      if (inv_slot >= mc::world::kHotbarFirstSlot &&
          inv_slot < mc::world::kHotbarFirstSlot + mc::world::kHotbarSlots)
        return mc::world::kStonecutterMenuHotbarFirstSlot + (inv_slot - mc::world::kHotbarFirstSlot);
      return -1;
    }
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
  w.varint(static_cast<uint32_t>(st.state_id_value()));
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
  case PlayState::MenuKind::Stonecutter:
    return "minecraft:stonecutter";
  case PlayState::MenuKind::Player:
    break;
  }
  return "";
}

void close_open_window(PlayState& st, bool notify_client) {
  if (!st.block_menu())
    return;
  touch_container(st);
  registry_set_open_window(st, nullptr, 0);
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
  else if (st.stonecutter())
    return_stonecutter_input(st);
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
    send_container_timers(st);
    registry_set_open_window(st, st.open.container, st.open.id);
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
  send_container_timers(st);
  registry_set_open_window(st, st.open.container, st.open.id);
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

void open_stonecutter_window(PlayState& st, int x, int y, int z) {
  open_block_menu_window(st, PlayState::MenuKind::Stonecutter, x, y, z,
                         mc::world::kMenuStonecutterTypeId, "Stonecutter");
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
// A chunk the server sends has to carry light: the client renders what the
// packet says and asks for nothing (there is no client-side light computation).
// A column read from disk carries whatever light the file stored; a column this
// server created — the in-memory world, a chunk the void fallback answers for,
// or one a write materialised — has none at all until the engine computes it.
// So this is the "give a chunk light when it has none" half of the milestone,
// and the check is what keeps it to *once* per chunk: the result is written into
// the world's own column, where every later send (and every relight) sees it.
//
void schedule_fluid_tick(int x, int y, int z, mc::world::FluidKind kind, int delay);

// It costs one full recompute of the chunk and the 3x3 ring around it (~7 ms for
// a full-height overworld column, near-free for the void world's air), which is
// why it is here on the send path, once, rather than anywhere a tick repeats.
void ensure_chunk_light(int cx, int cz) {
  const std::shared_ptr<mc::world::LightWorld> light = light_world();
  if (!light || light->has_chunk_light(cx, cz))
    return;
  mc::world::relight_world_chunk(cx, cz, *light->inner());
}

void schedule_fluids_in_chunk(const mc::world::Chunk& chunk) {
  for (const mc::world::Section& section : chunk.sections) {
    if (!section.has_blocks || section.block_cells.size() != mc::world::kBlockCellsPerSection)
      continue;
    for (int cell = 0; cell < mc::world::kBlockCellsPerSection; ++cell) {
      const int palette_index = section.block_cells[static_cast<size_t>(cell)];
      if (palette_index < 0 || static_cast<size_t>(palette_index) >= section.block_palette.size())
        continue;
      const mc::world::BlockStateKey& state = section.block_palette[static_cast<size_t>(palette_index)];
      const mc::world::FluidState fluid = mc::world::fluid_state_of(state);
      if (!fluid.empty())
        schedule_fluid_tick(chunk.x * 16 + (cell & 15), section.y * 16 + (cell / 256),
                            chunk.z * 16 + ((cell / 16) & 15), fluid.kind,
                            mc::world::fluid_tick_delay(fluid.kind));
    }
  }
}

std::vector<uint8_t> chunk_body_for(int cx, int cz, const SessionSettings& settings,
                                    const std::string& who) {
  if (settings.world) {
    ensure_chunk_light(cx, cz);
    const auto chunk = settings.world->load_chunk(cx, cz);
    if (chunk) {
      // Materialised Anvil fluids need their first LevelTicks entry too; queue
      // them while the chunk is already in hand. The queue deduplicates this
      // when several viewers receive the same column.
      schedule_fluids_in_chunk(*chunk);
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

void schedule_fluid_tick(int x, int y, int z, mc::world::FluidKind kind, int delay);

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
  invent_uuid(eid, 0x40, uuid);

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

// ---------------------------------------------------------------------------
// Mobs (Phase 3 milestone I)
// ---------------------------------------------------------------------------
//
// The first entities in this engine that act. The simulation is
// world/mob.{h,cpp} — pure, and unit-tested without a session — and the
// pathfinder under it is world/pathfinding.{h,cpp}. This is the registry, the
// wire fan-out, and the two places where the world tick and a session thread
// have to meet:
//
//   * a mob's melee damage is *queued* (see PendingMobDamage) and applied by the
//     victim's own session thread, because a player's health lives in
//     PlayState::survival, which is deliberately owned by that one thread;
//   * a player's attack runs on the session thread and mutates the mob registry
//     under g_mobs_mutex.
//
// Lock order for this file, extended by the mobs: g_mobs_mutex -> g_orbs_mutex
// -> g_players_mutex -> g_write_mutex. Nothing takes a mob lock while holding a
// player lock, and the mob tick releases the registry before it raises any
// packet or drops any loot.

std::mutex g_mobs_mutex;
std::vector<mc::world::Mob> g_mobs;

// One queued mob-on-player hit. `mob_entity_id` is the *causing* entity of the
// damage source, which is what the client's damage_event draws and what the
// death message names.
struct PendingMobDamage {
  int32_t player_entity_id = 0;
  int32_t mob_entity_id = 0;
  float damage = 0.0f;
  std::string mob_name;
};
std::mutex g_mob_damage_mutex;
std::vector<PendingMobDamage> g_pending_mob_damage;

// The simulation's randomness: the same thread-local generator shape the orbs
// use, so a session's /summon and the tick thread do not share an engine.
std::mt19937& mob_rng() {
  static thread_local std::mt19937 rng{std::random_device{}()};
  return rng;
}
double mob_unit() {
  return std::uniform_real_distribution<double>(0.0, 1.0)(mob_rng());
}
int mob_between(int lo, int hi) {
  if (hi <= lo)
    return lo;
  return lo + static_cast<int>(mob_rng()() % static_cast<uint32_t>(hi - lo + 1));
}

std::shared_ptr<mc::world::WorldInterface> server_world() {
  std::lock_guard<std::mutex> lock(g_server_world_mutex);
  return g_server_world;
}

// ---------------------------------------------------------------------------
// The world's weather
//
// Weather is a *level* property, not a session's: one `Weather` is the whole
// server (world/weather.h), the tick thread advances it, and sessions read it
// from their own threads — the fire tick's `isRainingAt`, a player's or a mob's
// `isInRain`, the `/weather` command — which is what the lock is for.
//
// The two world questions precipitation asks (`motion_blocking_height` and
// `biome_name_at`) are built as callbacks per call rather than held, because
// `set_server_world` can swap the world between ticks.
// ---------------------------------------------------------------------------

std::mutex g_weather_mutex;
mc::world::Weather g_weather;
// `Level.randValue`: the LCG `Level.getBlockRandomPos` advances, so the sampled
// columns are the level's own sequence rather than the tick's RNG. Seeded from
// the weather's random on the first tick, like vanilla's `random.nextInt()` at
// level construction.
mc::world::BlockRandomPos g_weather_rand;
bool g_weather_rand_seeded = false;
// The `randomTickSpeed` gamerule: how many precipitation samples a chunk draws
// per tick (vanilla's default of 3, its one-in-48 gate each).
std::atomic<int> g_random_tick_speed{3};

// The weather's own RNG, thread-local like the orb and fire ones.
std::mt19937& weather_rng() {
  static thread_local std::mt19937 rng{std::random_device{}()};
  return rng;
}

int weather_next_int(int bound) {
  if (bound <= 0)
    return 0;
  return static_cast<int>(std::uniform_int_distribution<int>(0, bound - 1)(weather_rng()));
}

float weather_next_float() {
  return std::uniform_real_distribution<float>(0.0f, 1.0f)(weather_rng());
}

mc::world::WeatherRandom weather_random_source() {
  return mc::world::WeatherRandom{weather_next_int, weather_next_float};
}

// The level's weather, copied out under the lock. A `Weather` is a handful of
// scalars, and a reader that needs several answers (a fire tick's five
// `isRainingAt`s, a player's feet and head) should take one snapshot rather
// than lock once per call.
mc::world::Weather weather_snapshot() {
  std::lock_guard<std::mutex> lock(g_weather_mutex);
  return g_weather;
}

// `Level.isRaining()`.
bool weather_is_raining() {
  std::lock_guard<std::mutex> lock(g_weather_mutex);
  return g_weather.is_raining();
}

// The two level questions `Level.precipitationAt` asks.
mc::world::PrecipitationQuery precipitation_query_for(
    const std::shared_ptr<mc::world::WorldInterface>& world) {
  mc::world::PrecipitationQuery query;
  query.motion_blocking_height = [world](int x, int z) {
    return world->motion_blocking_height(x, z);
  };
  query.biome_at = [world](int x, int y, int z) { return world->biome_name_at(x, y, z); };
  return query;
}

// `ServerLevel.tickPrecipitation`'s world: the same two reads plus the block
// it lands in and the write that fills a cauldron.
mc::world::PrecipitationLevel precipitation_level_for(
    const std::shared_ptr<mc::world::WorldInterface>& world) {
  mc::world::PrecipitationLevel level;
  level.motion_blocking_height = [world](int x, int z) {
    return world->motion_blocking_height(x, z);
  };
  level.biome_at = [world](int x, int y, int z) { return world->biome_name_at(x, y, z); };
  level.get_block = [world](int x, int y, int z) {
    return world->get_block_state(tick_chunk_of(x), tick_chunk_of(z), tick_local_of(x), y,
                                  tick_local_of(z));
  };
  level.set_block = [world](int x, int y, int z, const mc::world::BlockStateKey& state) {
    const std::optional<int32_t> id = mc::world::full_block_states().lookup(state);
    if (!id)
      return;
    world->set_block_state(tick_chunk_of(x), tick_chunk_of(z), tick_local_of(x), y,
                           tick_local_of(z), state);
    // `Level.setBlockAndUpdate`: a precipitation write is always sent.
    broadcast_block_update(x, y, z, *id);
  };
  return level;
}

// `Level.isRainingAt(pos)`, for the entity and fire paths (which run on their
// own threads). The weather is snapshotted first and the world is then only
// asked outside that lock.
bool weather_is_raining_at(const std::shared_ptr<mc::world::WorldInterface>& world, int x, int y,
                           int z) {
  if (!world)
    return false;
  const mc::world::Weather weather = weather_snapshot();
  if (!weather.is_raining())
    return false; // cheap out: no biome read while the sky is clear
  return mc::world::is_raining_at(weather, precipitation_query_for(world),
                                  mc::world::kOverworldSeaLevel, x, y, z);
}

// Clientbound Game Event: `[varint id][u8 reason][f32 param]`
// (ClientboundGameEventPacket.write).
std::vector<uint8_t> make_game_event_packet(int event, float value) {
  mc::net::Writer w;
  w.varint(kPlayGameEventId);
  w.u8(static_cast<uint8_t>(event));
  w.f32(value);
  return std::move(w).take();
}

// That packet to every player in play: the weather is the level's, so there is
// no range to limit it to (vanilla broadcasts it to the whole dimension).
void broadcast_game_event(int event, float value) {
  const std::vector<uint8_t> bytes = make_game_event_packet(event, value);
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const Player& p : g_players)
    if (p.io)
      write(*p.io, p.threshold, bytes);
}

// `WeatherCommand.getDuration` when no duration was given: the mode's own
// distribution samples one (`UniformInt.sample`).
int weather_sample_default(int min, int max) {
  return min + weather_next_int(max - min + 1);
}

// `MinecraftServer.setWeatherParameters`: what `/weather` writes. The level
// itself changes over the following ticks, as the ramped levels climb — which is
// what makes `/weather rain` take a second to look like rain.
void set_weather_parameters(int clear_time, int weather_time, bool raining, bool thundering) {
  std::lock_guard<std::mutex> lock(g_weather_mutex);
  g_weather.set_parameters(clear_time, weather_time, raining, thundering);
}

// Everyone in play, as the simulation sees them. Creative and spectator
// players are not targetable (EntitySelector.NO_CREATIVE_OR_SPECTATOR), and
// neither is a corpse.
mc::world::MobEnvironment mob_environment(const std::shared_ptr<mc::world::WorldInterface>& world) {
  mc::world::MobEnvironment env;
  {
    std::lock_guard<std::mutex> lock(g_players_mutex);
    env.players.reserve(g_players.size());
    for (const Player& p : g_players) {
      mc::world::MobPlayer mp;
      mp.entity_id = p.entity_id;
      mp.x = p.x;
      mp.y = p.y;
      mp.z = p.z;
      mp.can_be_targeted = !p.dead && p.gamemode != 1 && p.gamemode != 3;
      env.players.push_back(mp);
    }
  }
  if (world) {
    env.is_solid = [w = world](int x, int y, int z) { return entity_block_is_solid(*w, x, y, z); };
    // The fire a mob is standing in (world/fire.h), read through the same
    // world.
    env.get_block = [w = world](int x, int y, int z) {
      return w->get_block_state(tick_chunk_of(x), tick_chunk_of(z), tick_local_of(x), y,
                                tick_local_of(z));
    };
    // Whether rain reaches a cell (world/weather.h): a burning mob is put out by
    // it, and a fire it stands in cannot spread there.
    env.is_raining_at = [w = world](int x, int y, int z) {
      return weather_is_raining_at(w, x, y, z);
    };
  }
  env.unit_random = mob_unit;
  return env;
}

mc::world::Mob* find_mob_locked(int32_t entity_id) {
  for (mc::world::Mob& mob : g_mobs)
    if (mob.entity_id == entity_id)
      return &mob;
  return nullptr;
}

void broadcast_mob_spawn(const mc::world::Mob& mob, bool* include_data) {
  uint8_t uuid[16];
  invent_uuid(mob.entity_id, 0x50, uuid);
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& p : g_players) {
    write(*p.io, p.threshold,
          make_mob_spawn(mob.entity_id, uuid, static_cast<uint32_t>(mob.type->entity_type_id),
                         mob.x, mob.y, mob.z, mob.yaw, 0.0f, mob.yaw));
    if (include_data && *include_data)
      write(*p.io, p.threshold, make_mob_health(mob.entity_id, mob.health));
  }
}

// Tells a joining client about the mobs already in the world, the way
// ServerEntity.sendPairingData pairs a new viewer with the entities around it.
void send_live_mobs(PlayState& st) {
  std::lock_guard<std::mutex> lock(g_mobs_mutex);
  for (const mc::world::Mob& mob : g_mobs) {
    uint8_t uuid[16];
    invent_uuid(mob.entity_id, 0x50, uuid);
    write(*st.io, st.threshold,
          make_mob_spawn(mob.entity_id, uuid, static_cast<uint32_t>(mob.type->entity_type_id),
                         mob.x, mob.y, mob.z, mob.yaw, 0.0f, mob.yaw));
    write(*st.io, st.threshold, make_mob_health(mob.entity_id, mob.health));
  }
}

// Mob.getBaseExperienceReward (the type's xpReward or the 1..3 animal roll)
// plus the drops, then the despawn. Called from both the world tick (a mob that
// fell to its death) and a session thread (one a player killed), always with
// the registry lock released.
void resolve_mob_death(const mc::world::MobDeath& death) {
  if (death.type == nullptr)
    return;
  const int bx = static_cast<int>(std::floor(death.x));
  const int by = static_cast<int>(std::floor(death.y));
  const int bz = static_cast<int>(std::floor(death.z));
  for (const mc::world::BlockDrop& drop : mc::world::resolve_mob_drops(
           death.type->name, death.killed_by_player, mob_unit))
    spawn_item_drop(bx, by, bz, drop);
  // ExperienceOrb.award at the death position: the same orbs a furnace or a
  // player's own XP travels in, so the bar only moves on collection.
  award_experience_orbs(bx, by, bz, mob_between(death.type->xp_min, death.type->xp_max));
}

// Spawns one mob of `type` at a position and tells everyone. Runs on a session
// thread (a command); the tick thread picks the mob up on its next tick.
int32_t spawn_mob(const mc::world::GeneratedMob& type, double x, double y, double z, float yaw) {
  const auto world = server_world();
  const mc::world::MobEnvironment env = mob_environment(world);
  mc::world::Mob mob;
  mob.entity_id = static_cast<int32_t>(g_next_entity_id.fetch_add(1));
  mc::world::mob_place(mob, type, env, x, y, z, yaw);
  {
    std::lock_guard<std::mutex> lock(g_mobs_mutex);
    g_mobs.push_back(mob);
  }
  bool include_data = true;
  broadcast_mob_spawn(mob, &include_data);
  log::info("summoned ", type.name, " as entity ", mob.entity_id, " at ", mob.x, " ", mob.y, " ",
            mob.z);
  return mob.entity_id;
}

// The mob half of the world tick: advance the population, then tell the clients
// what changed — where the mobs are, who got hit, who died (and what they left
// behind). Runs on the server's tick thread while sessions spawn and damage
// mobs, hence the registry lock.
void tick_mobs_world(int64_t delta_ticks, const std::shared_ptr<mc::world::WorldInterface>& world) {
  constexpr int64_t kMaxCatchUpTicks = 20; // one second, like the orb clock
  if (delta_ticks > kMaxCatchUpTicks)
    delta_ticks = kMaxCatchUpTicks;
  const mc::world::MobEnvironment env = mob_environment(world);

  // One sync per mob per batch, not one per sub-tick.
  struct MobSync {
    int32_t entity_id = 0;
    double x = 0.0, y = 0.0, z = 0.0;
    double vx = 0.0, vy = 0.0, vz = 0.0;
    float yaw = 0.0f;
    bool on_ground = false;
  };
  std::vector<MobSync> syncs;
  std::vector<int32_t> hurt;
  // The flames a burning mob is drawn with: one entry per mob whose shared
  // on-fire flag changed, carrying the value to send (the flag is read here,
  // under the registry lock, because the mob may be gone by broadcast time).
  struct FireSync {
    int32_t entity_id = 0;
    bool on_fire = false;
  };
  std::vector<FireSync> fire_syncs;
  std::vector<mc::world::MobAttack> attacks;
  std::vector<mc::world::MobDeath> deaths;
  // `Mob.checkDespawn`'s discards: no death event, no loot, no experience — just
  // the id, for the remove_entities the deaths share below.
  std::vector<int32_t> despawned;
  {
    std::lock_guard<std::mutex> lock(g_mobs_mutex);
    if (g_mobs.empty())
      return;
    for (int64_t i = 0; i < delta_ticks; ++i) {
      const mc::world::MobTickReport report = mc::world::tick_mobs(g_mobs, env);
      hurt.insert(hurt.end(), report.hurt.begin(), report.hurt.end());
      for (int32_t id : report.caught_fire) {
        const mc::world::Mob* mob = find_mob_locked(id);
        if (mob == nullptr)
          continue;
        const FireSync sync{id, mob->burning.on_fire()};
        bool replaced = false;
        for (FireSync& existing : fire_syncs)
          if (existing.entity_id == id) {
            existing = sync;
            replaced = true;
            break;
          }
        if (!replaced)
          fire_syncs.push_back(sync);
      }
      attacks.insert(attacks.end(), report.attacks.begin(), report.attacks.end());
      deaths.insert(deaths.end(), report.deaths.begin(), report.deaths.end());
      despawned.insert(despawned.end(), report.despawned.begin(), report.despawned.end());
      for (int32_t id : report.moved) {
        const mc::world::Mob* mob = find_mob_locked(id);
        if (mob == nullptr)
          continue;
        const MobSync sync{mob->entity_id, mob->x, mob->y,      mob->z,
                           mob->vx,        mob->vy, mob->vz,    mob->yaw,
                           mob->on_ground};
        bool replaced = false;
        for (MobSync& existing : syncs)
          if (existing.entity_id == id) {
            existing = sync;
            replaced = true;
            break;
          }
        if (!replaced)
          syncs.push_back(sync);
      }
    }
  }

  // The dead leave loot and experience behind (never under the registry lock:
  // both paths broadcast).
  for (const mc::world::MobDeath& death : deaths)
    resolve_mob_death(death);

  // Queue the hits for the victims' own session threads, and drop anything owed
  // to a player who has left (their id is never reused, so a stale entry would
  // otherwise sit in the queue forever).
  if (!attacks.empty()) {
    std::lock_guard<std::mutex> lock(g_mob_damage_mutex);
    for (const mc::world::MobAttack& attack : attacks) {
      bool present = false;
      for (const mc::world::MobPlayer& p : env.players)
        if (p.entity_id == attack.player_entity_id) {
          present = true;
          break;
        }
      if (!present)
        continue;
      PendingMobDamage pending;
      pending.player_entity_id = attack.player_entity_id;
      pending.mob_entity_id = attack.mob_entity_id;
      pending.damage = attack.damage;
      pending.mob_name = attack.mob_name;
      g_pending_mob_damage.push_back(std::move(pending));
    }
    for (auto it = g_pending_mob_damage.begin(); it != g_pending_mob_damage.end();) {
      bool present = false;
      for (const mc::world::MobPlayer& p : env.players)
        if (p.entity_id == it->player_entity_id) {
          present = true;
          break;
        }
      it = present ? it + 1 : g_pending_mob_damage.erase(it);
    }
  }

  if (syncs.empty() && hurt.empty() && fire_syncs.empty() && deaths.empty() && despawned.empty())
    return;

  std::vector<uint8_t> despawn;
  if (!deaths.empty() || !despawned.empty()) {
    std::vector<int32_t> ids;
    ids.reserve(deaths.size() + despawned.size());
    for (const mc::world::MobDeath& death : deaths)
      ids.push_back(death.entity_id);
    ids.insert(ids.end(), despawned.begin(), despawned.end());
    despawn = make_remove_entity_ids(ids);
  }
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& p : g_players) {
    for (const MobSync& s : syncs)
      write(*p.io, p.threshold,
            make_entity_position_sync(s.entity_id, s.x, s.y, s.z, s.vx, s.vy, s.vz, s.on_ground));
    for (int32_t id : hurt)
      write(*p.io, p.threshold, make_hurt_animation(id, 0.0f));
    // The flames a caught mob is drawn with (Entity.setSharedFlagOnFire).
    for (const FireSync& s : fire_syncs)
      write(*p.io, p.threshold, make_shared_flags(s.entity_id, s.on_fire));
    for (const mc::world::MobDeath& death : deaths)
      write(*p.io, p.threshold, make_entity_event(death.entity_id, kEntityEventDeath));
    if (!despawn.empty())
      write(*p.io, p.threshold, despawn);
  }
}

// ---------------------------------------------------------------------------
// Natural spawning (Phase 4 milestone C)
// ---------------------------------------------------------------------------
//
// `NaturalSpawner` itself is world/mob_spawn.{h,cpp} — pure, and unit-tested
// without a session — so what is left here is the driver
// `ServerChunkCache.tickChunks` is: once a tick, build the `SpawnState` from
// every entity, filter the categories by the difficulty and the 400-tick
// persistent pass, walk the candidate chunks a player is watching, create what
// the spawner decided, and tell every client.
//
// The candidate chunks are `ChunkMap.collectSpawningChunks`'s: the chunks within
// `SPAWN_DISTANCE_CHUNK` of a player — the same geometric square
// `DistanceManager.getNaturalSpawnChunkCount` counts, which is what the global
// cap scales by — kept only where the world really has that column to tick
// (vanilla's `holder.getTickingChunk() != null`) and some non-spectator player is
// within `SPAWN_DISTANCE_BLOCK` of its middle. Vanilla shuffles them and so does
// this: when the per-category cap runs out mid-pass, the order decides which
// chunks got an attempt and which did not.

// The server-wide switch: vanilla's `SPAWN_MOBS` gamerule. main.cpp sets it from
// PLUSMC_MOB_SPAWNING; on by default.
std::atomic<bool> g_natural_spawning{true};
// `LevelData.RespawnData`: the world spawn point, which the spawn pass keeps
// clear to 24 blocks. main.cpp publishes the world's own spawn here — the same
// three numbers every session is spawned at.
std::atomic<double> g_server_spawn_x{8.0};
std::atomic<double> g_server_spawn_y{100.0};
std::atomic<double> g_server_spawn_z{8.0};

// `Level.random.nextInt(bound)` for this pass, from the mobs' own generator.
int spawn_next_int(int bound) {
  if (bound <= 0)
    return 0;
  return static_cast<int>(std::uniform_int_distribution<int>(0, bound - 1)(mob_rng()));
}

// Everyone in play, as `NaturalSpawner.createState` and
// `ChunkMap.collectSpawningChunks` see them. `spectator` is the only player
// question either asks of this list: NO_SPECTATORS skips them without also
// skipping a creative player, who counts for spawning exactly as they do in
// vanilla.
std::vector<mc::world::SpawnPlayer> spawn_players() {
  std::lock_guard<std::mutex> lock(g_players_mutex);
  std::vector<mc::world::SpawnPlayer> players;
  players.reserve(g_players.size());
  for (const Player& p : g_players) {
    mc::world::SpawnPlayer sp;
    sp.x = p.x;
    sp.y = p.y;
    sp.z = p.z;
    sp.spectator = p.gamemode == 3;
    players.push_back(sp);
  }
  return players;
}

// The world a spawn pass reads, as a `SpawnEnvironment`: every member is a
// `ServerLevel` question this server answers from the world interface.
mc::world::SpawnEnvironment spawn_environment_for(
    const std::shared_ptr<mc::world::WorldInterface>& world) {
  mc::world::SpawnEnvironment env;
  env.get_block = [w = world](int x, int y, int z) {
    return w->get_block_state(tick_chunk_of(x), tick_chunk_of(z), tick_local_of(x), y,
                              tick_local_of(z));
  };
  // `Level.getBrightness(LightLayer, pos)`, per layer.
  env.light_level = [w = world](mc::world::LightLayer layer, int x, int y, int z) {
    return w->light_level(layer, x, y, z);
  };
  env.biome_name = [w = world](int x, int y, int z) { return w->biome_name_at(x, y, z); };
  // `chunk.getHeight(Heightmap.Types.WORLD_SURFACE, x, z)` — the *non-air*
  // heightmap, which the engine keeps on disk and refreshes on every write, so
  // the y a spawn attempt is drawn up to is the same one vanilla draws up to (a
  // flower raises it where the motion-blocking map would not).
  env.world_surface_height = [w = world](int x, int z) { return w->world_surface_height(x, z); };
  // `Level.canSeeSky(pos)` is `getBrightness(LightLayer.SKY, pos) >= 15`, not a
  // heightmap question, so it is the light engine's answer here too.
  env.can_see_sky = [w = world](int x, int y, int z) {
    return w->light_level(mc::world::LightLayer::kSky, x, y, z) >= 15;
  };
  // `ServerLevel.canSpawnEntitiesInChunk(pos)`: vanilla asks the distance
  // manager whether the chunk is ticking for entities. This engine has no
  // tickets, so the honest test is whether the world holds the column at all —
  // a chunk it generated or loaded can tick, one it does not have cannot.
  env.can_spawn_entities_in_chunk = [w = world](int cx, int cz) {
    return w->load_chunk(cx, cz).has_value();
  };
  env.spawn_point_x = g_server_spawn_x.load();
  env.spawn_point_y = g_server_spawn_y.load();
  env.spawn_point_z = g_server_spawn_z.load();
  env.min_y = world->min_section_y() * 16;
  const mc::world::Weather weather = weather_snapshot();
  env.thundering = weather.is_thundering();
  env.sky_darken = mc::world::sky_darken_for(world_time_ticks(), weather.rain_level_at(1.0f),
                                             weather.thunder_level_at(1.0f));
  env.next_int = spawn_next_int;
  env.unit_random = mob_unit;
  return env;
}

// `collectSpawningChunks` and `getNaturalSpawnChunkCount` in one walk of the
// same square: the count is the geometric union of every player's
// `SPAWN_DISTANCE_CHUNK` square (what the tracker holds, whether or not the
// world has the column), and the candidates are the deduplicated part of it the
// world can tick (that half is asked per candidate, where the world is in
// hand) and a non-spectator player is close enough to.
struct SpawnChunks {
  int spawnable_chunk_count = 0;
  std::vector<std::pair<int, int>> candidates;
};

SpawnChunks collect_spawn_chunks(const std::vector<mc::world::SpawnPlayer>& players) {
  SpawnChunks out;
  std::set<std::pair<int, int>> tracked;
  std::set<std::pair<int, int>> candidates;
  for (const mc::world::SpawnPlayer& p : players) {
    const int pcx = tick_chunk_of(static_cast<int>(std::floor(p.x)));
    const int pcz = tick_chunk_of(static_cast<int>(std::floor(p.z)));
    for (int dx = -mc::world::kSpawnDistanceChunk; dx <= mc::world::kSpawnDistanceChunk; ++dx) {
      for (int dz = -mc::world::kSpawnDistanceChunk; dz <= mc::world::kSpawnDistanceChunk; ++dz) {
        const std::pair<int, int> key{pcx + dx, pcz + dz};
        tracked.insert(key);
        if (p.spectator)
          continue;
        // `playerIsCloseEnoughForSpawning`:
        // `ChunkMap.euclideanDistanceSquared(pos, player.position()) < 128^2`,
        // measured from the chunk's middle in x/z only.
        const double centre_x = static_cast<double>(key.first * 16 + 8);
        const double centre_z = static_cast<double>(key.second * 16 + 8);
        const double ddx = centre_x - p.x;
        const double ddz = centre_z - p.z;
        if (ddx * ddx + ddz * ddz >=
            static_cast<double>(mc::world::kSpawnDistanceBlock) *
                static_cast<double>(mc::world::kSpawnDistanceBlock))
          continue;
        candidates.insert(key);
      }
    }
  }
  out.spawnable_chunk_count = static_cast<int>(tracked.size());
  out.candidates.assign(candidates.begin(), candidates.end());
  // `Util.shuffle(spawningChunks, level.getRandom())`.
  std::shuffle(out.candidates.begin(), out.candidates.end(), mob_rng());
  return out;
}

// Creates the mobs one pass produced and tells every client, in one broadcast
// per player rather than one per mob (`ServerEntity.sendPairingData`'s spawn +
// its first health update, which is what `/summon` writes too).
void spawn_natural_mobs(const std::vector<mc::world::SpawnedMob>& spawns) {
  if (spawns.empty())
    return;
  const auto world = server_world();
  const mc::world::MobEnvironment menv = mob_environment(world);
  struct Created {
    int32_t entity_id = 0;
    const mc::world::GeneratedMob* type = nullptr;
    double x = 0.0, y = 0.0, z = 0.0;
    float yaw = 0.0f;
  };
  std::vector<Created> created;
  created.reserve(spawns.size());
  {
    std::lock_guard<std::mutex> lock(g_mobs_mutex);
    for (const mc::world::SpawnedMob& spawn : spawns) {
      if (spawn.type == nullptr)
        continue;
      mc::world::Mob mob;
      mob.entity_id = static_cast<int32_t>(g_next_entity_id.fetch_add(1));
      mc::world::mob_place(mob, *spawn.type, menv, spawn.x, spawn.y, spawn.z, spawn.yaw);
      Created c;
      c.entity_id = mob.entity_id;
      c.type = mob.type;
      c.x = mob.x;
      c.y = mob.y;
      c.z = mob.z;
      c.yaw = mob.yaw;
      created.push_back(c);
      g_mobs.push_back(mob);
    }
  }
  if (created.empty())
    return;
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& p : g_players) {
    if (!p.io)
      continue;
    for (const Created& c : created) {
      uint8_t uuid[16];
      invent_uuid(c.entity_id, 0x50, uuid);
      write(*p.io, p.threshold,
            make_mob_spawn(c.entity_id, uuid, static_cast<uint32_t>(c.type->entity_type_id), c.x,
                           c.y, c.z, c.yaw, 0.0f, c.yaw));
      write(*p.io, p.threshold, make_mob_health(c.entity_id, c.type->max_health));
    }
  }
}

// One tick of `ServerChunkCache.tickChunks`' spawning half. Called once per
// tick from the world tick, not once per catch-up tick: vanilla skips lost
// ticks outright, and running a lag batch's twenty ticks of spawning back to
// back would dump twenty times the population into the world in one step.
void tick_natural_spawning(const std::shared_ptr<mc::world::WorldInterface>& world) {
  if (!world || !g_natural_spawning.load())
    return;
  const std::vector<mc::world::SpawnPlayer> players = spawn_players();
  bool any_watcher = false;
  for (const mc::world::SpawnPlayer& p : players)
    if (!p.spectator)
      any_watcher = true;
  if (!any_watcher)
    return;
  const SpawnChunks chunks = collect_spawn_chunks(players);
  if (chunks.candidates.empty())
    return;

  // `NaturalSpawner.createState`: the population the caps and the spawn costs
  // are measured against, taken from every entity the world holds.
  std::vector<mc::world::SpawnEntity> entities;
  {
    std::lock_guard<std::mutex> lock(g_mobs_mutex);
    entities.reserve(g_mobs.size());
    for (const mc::world::Mob& mob : g_mobs) {
      if (mob.type == nullptr)
        continue;
      mc::world::SpawnEntity e;
      e.type_name = mob.type->name;
      e.category = mob.type->category;
      e.x = static_cast<int>(std::floor(mob.x));
      e.y = static_cast<int>(std::floor(mob.y));
      e.z = static_cast<int>(std::floor(mob.z));
      e.persistence_required = mob.persistence_required;
      entities.push_back(e);
    }
  }
  const mc::world::SpawnEnvironment env = spawn_environment_for(world);
  mc::world::SpawnState state =
      mc::world::SpawnState::build(chunks.spawnable_chunk_count, entities, players, env);
  // `this.level.getGameTime() % 400L == 0L`: the pass the persistent categories
  // (CREATURE) ride. `spawn_enemies` is always true: this engine's server-wide
  // difficulty is fixed at normal — the same `kDifficultyNormal` the world tick's
  // fire odds read, and what every session is configured with — so the PEACEFUL
  // gate never fires (world/mob_spawn.h's own note).
  const bool persistent_pass = world_time_ticks() % 400 == 0;
  const std::vector<uint8_t> categories =
      mc::world::filtered_spawning_categories(state, /*spawn_enemies=*/true, persistent_pass);
  if (categories.empty())
    return;

  std::vector<mc::world::SpawnedMob> spawned;
  for (const std::pair<int, int>& chunk : chunks.candidates) {
    if (!env.can_spawn_entities_in_chunk(chunk.first, chunk.second))
      continue;
    std::vector<mc::world::SpawnedMob> here =
        mc::world::spawn_for_chunk(state, categories, chunk.first, chunk.second, env);
    spawned.insert(spawned.end(), here.begin(), here.end());
  }
  spawn_natural_mobs(spawned);
}

// ---------------------------------------------------------------------------
// Thrown potions and lingering clouds (Phase 3 milestone G follow-up)
// ---------------------------------------------------------------------------
//
// A splash potion is not a consumable: `use` throws an entity and the entity is
// what applies the effects. The simulation is world/potion_projectile.{h,cpp}
// — pure, and unit-tested without a session — and this is the registry, the two
// spawn paths (a throw, and the cloud a lingering one leaves), the world tick
// and the wire fan-out.
//
// Effects land in two different places, and the difference is the same one the
// mobs have: a *player*'s effects live in PlayState::survival, which belongs to
// that player's session thread, so an application for a player is queued and
// applied by the session's own tick (drain_potion_effects, beside
// drain_mob_damage); a *mob* has no effect set at all, so its instantaneous
// effects are applied on the tick thread, under g_mobs_mutex, through the same
// hurt_mob a sword goes through.

// Defined with the rest of the player-state readers, far below; the throw needs
// all three and is defined up here with the rest of the potion state.
void player_position(const PlayState& st, double* x, double* y, double* z);
void player_eye_position(const PlayState& st, double* x, double* y, double* z);
void player_rotation(const PlayState& st, float* yaw, float* pitch);
int32_t current_entity_id(const PlayState& st);
// The effect sink (its save is beside the survival tick) and the level-event
// fan-out: a broken potion's splash sound and colour go out through the same
// broadcast the brewing stand's brew does.
void apply_effect_outcome(PlayState& st, const mc::world::EffectOutcome& outcome);
void broadcast_level_event(int event, int x, int y, int z, int data);

// The two thrown-potion items. `SplashPotionItem` and `LingeringPotionItem` are
// item *classes* rather than data, so no report names them; these are the same
// registry lookups every other item id in this file uses.
int32_t splash_potion_item_id() {
  return mc::world::ItemRegistry::instance().id_of("minecraft:splash_potion").value_or(0);
}
int32_t lingering_potion_item_id() {
  return mc::world::ItemRegistry::instance().id_of("minecraft:lingering_potion").value_or(0);
}

std::mutex g_potions_mutex;
std::vector<mc::world::PotionProjectile> g_projectiles;
std::vector<mc::world::AreaEffectCloud> g_clouds;

// The synched data last sent per cloud, so `SynchedEntityData.set`'s "only when
// the value differs" is reproduced rather than approximated: a cloud that is
// merely shrinking must not re-send its radius every tick, and the waiting flag
// must not flicker. Keyed by entity id.
struct CloudSentData {
  float radius = 0.0f;
  bool waiting = false;
  bool sent = false;
};
std::unordered_map<int32_t, CloudSentData> g_cloud_sent;

// One queued effect for a player, applied by their own session thread.
struct PendingPotionEffect {
  int32_t player_entity_id = 0;
  mc::world::PotionApplication application;
};
std::mutex g_potion_effect_mutex;
std::vector<PendingPotionEffect> g_pending_potion_effects;

// The draws a throw's uncertainty triangle spread consumes (three axes, two
// `nextDouble` calls each). Thread-local, like the orb and mob rolls.
std::mt19937& potion_rng() {
  static thread_local std::mt19937 rng{std::random_device{}()};
  return rng;
}
double potion_unit() {
  return std::uniform_real_distribution<double>(0.0, 1.0)(potion_rng());
}

// Whether a thrown potion (or a cloud) may see this player: `alive` is
// LivingEntity.isAffectedByPotions. A creative or spectator player is a valid
// victim — a splash potion is not a *target* scan, so NO_CREATIVE_OR_SPECTATOR
// does not apply here (only the mobs' targeting uses that selector).
void append_player_targets(std::vector<mc::world::PotionTarget>* out) {
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const Player& p : g_players) {
    mc::world::PotionTarget target{p.entity_id, /*is_player=*/true, p.x, p.y, p.z,
                                   0.3, 1.8, /*alive=*/!p.dead};
    // `LivingEntity.isOnFire`, mirrored from the session thread that owns it.
    target.on_fire = p.on_fire;
    out->push_back(target);
  }
}

// The mobs a potion can reach. `inverted_heal_and_harm` is the type's own tag
// (the zombie is the one mob here in `minecraft:inverted_healing_and_harm`), and
// `alive` is the same is_alive the mob tick uses.
void append_mob_targets(std::vector<mc::world::PotionTarget>* out) {
  std::lock_guard<std::mutex> lock(g_mobs_mutex);
  for (const mc::world::Mob& mob : g_mobs) {
    if (mob.type == nullptr)
      continue;
    mc::world::PotionTarget target;
    target.entity_id = mob.entity_id;
    target.is_player = false;
    target.x = mob.x;
    target.y = mob.y;
    target.z = mob.z;
    target.half_width = mob.half_width();
    target.height = mob.body_height();
    target.alive = mob.is_alive();
    target.on_fire = mob.burning.on_fire();
    target.inverted_heal_and_harm =
        (mob.type->flags & mc::world::kMobInvertedHealAndHarm) != 0;
    out->push_back(target);
  }
}

// Everyone a potion may reach, players first (the order only decides which
// application is reported first).
mc::world::PotionEnvironment potion_environment(
    const std::shared_ptr<mc::world::WorldInterface>& world) {
  mc::world::PotionEnvironment env;
  append_player_targets(&env.targets);
  append_mob_targets(&env.targets);
  // The same stand-in for `ClipContext.Block.COLLIDER` the orbs and mobs use: a
  // block is solid or it is not, so a potion breaks on a torch (see the header).
  if (world)
    env.is_solid = [w = world](int x, int y, int z) { return entity_block_is_solid(*w, x, y, z); };
  return env;
}

// Spawns a thrown potion at the thrower's eyes and tells everyone. Runs on the
// thrower's session thread; the tick thread picks it up next tick.
//
// `yaw`/`pitch` are the *use packet's* own angles, which is what vanilla throws
// with: `handleUseItem` snaps the player to them (`absSnapRotationTo`) before it
// calls `useItem`, so the bottle leaves along the look the client just reported
// rather than along the last movement packet's. The thrower's velocity is not
// modelled (this server tracks position and ground state, not per-tick movement
// — see docs/PHASE3.md), so only their `on_ground` flag contributes.
int32_t throw_potion_entity(PlayState& st, const mc::world::StackPotionContents& contents,
                            mc::world::PotionProjectileKind kind, float duration_scale, float yaw,
                            float pitch) {
  double px = 0.0, py = 0.0, pz = 0.0;
  player_eye_position(st, &px, &py, &pz);
  mc::world::PotionProjectile projectile;
  projectile.entity_id = static_cast<int32_t>(g_next_entity_id.fetch_add(1));
  const double draws[6] = {potion_unit(), potion_unit(), potion_unit(),
                           potion_unit(), potion_unit(), potion_unit()};
  mc::world::throw_potion(projectile, kind, contents, duration_scale,
                          /*owner_entity_id=*/current_entity_id(st), px, py, pz, yaw, pitch,
                          /*owner_vx=*/0.0, /*owner_vy=*/0.0, /*owner_vz=*/0.0,
                          /*owner_on_ground=*/st.on_ground, draws);
  float spawn_yaw = 0.0f, spawn_pitch = 0.0f;
  mc::world::potion_spawn_rotation(projectile, &spawn_yaw, &spawn_pitch);
  uint8_t uuid[16];
  invent_uuid(projectile.entity_id, 0x70, uuid);
  const uint32_t type_id = kind == mc::world::PotionProjectileKind::kLingering
                               ? mc::protocol::kLingeringPotionEntityTypeId
                               : mc::protocol::kSplashPotionEntityTypeId;
  mc::world::ItemStack thrown;
  const mc::world::ItemStack& held = held_stack(st);
  thrown.item = held.item;
  thrown.count = 1;
  thrown.potion_contents = contents;
  std::vector<std::vector<uint8_t>> packets;
  packets.push_back(make_potion_spawn(projectile.entity_id, uuid, type_id, projectile.x,
                                      projectile.y, projectile.z, spawn_yaw, spawn_pitch,
                                      projectile.vx, projectile.vy, projectile.vz));
  packets.push_back(make_throwable_item_data(projectile.entity_id, thrown));
  {
    std::lock_guard<std::mutex> lock(g_potions_mutex);
    g_projectiles.push_back(projectile);
  }
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& p : g_players)
    for (const auto& payload : packets)
      write(*p.io, p.threshold, payload);
  return projectile.entity_id;
}

// Spawns a lingering potion's cloud where the bottle broke and tells everyone.
int32_t spawn_effect_cloud(const mc::world::PotionImpact& impact) {
  // `new AreaEffectCloud(level, this.getX(), this.getY(), this.getZ())`: the
  // potion's own position at the break, which `setPos(hitResult.getLocation())`
  // has already moved onto the impact point — so the cloud sits *on the face of
  // the block the bottle broke on*, not at a block corner.
  mc::world::AreaEffectCloud cloud = mc::world::make_lingering_cloud(
      static_cast<int32_t>(g_next_entity_id.fetch_add(1)), impact.x, impact.y, impact.z,
      impact.contents, impact.duration_scale, impact.owner_entity_id);
  uint8_t uuid[16];
  invent_uuid(cloud.entity_id, 0x80, uuid);
  const std::vector<uint8_t> spawn = make_cloud_spawn(cloud.entity_id, uuid, cloud.x, cloud.y,
                                                     cloud.z);
  const std::vector<uint8_t> data = make_cloud_data(
      cloud.entity_id, cloud.radius, cloud.waiting, mc::world::cloud_particle_color(cloud.contents));
  {
    std::lock_guard<std::mutex> lock(g_potions_mutex);
    g_clouds.push_back(cloud);
    g_cloud_sent[cloud.entity_id] = CloudSentData{cloud.radius, cloud.waiting, true};
  }
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& p : g_players) {
    write(*p.io, p.threshold, spawn);
    write(*p.io, p.threshold, data);
  }
  return cloud.entity_id;
}

// Tells a joining (or re-syncing) client about the potions already in flight and
// the clouds still standing, the way ServerEntity.sendPairingData pairs a new
// viewer with the entities around it.
void send_live_potions(PlayState& st) {
  std::lock_guard<std::mutex> lock(g_potions_mutex);
  for (const mc::world::PotionProjectile& projectile : g_projectiles) {
    float yaw = 0.0f, pitch = 0.0f;
    mc::world::potion_spawn_rotation(projectile, &yaw, &pitch);
    uint8_t uuid[16];
    invent_uuid(projectile.entity_id, 0x70, uuid);
    const uint32_t type_id = projectile.kind == mc::world::PotionProjectileKind::kLingering
                                 ? mc::protocol::kLingeringPotionEntityTypeId
                                 : mc::protocol::kSplashPotionEntityTypeId;
    mc::world::ItemStack thrown;
    thrown.item = projectile.kind == mc::world::PotionProjectileKind::kLingering
                      ? lingering_potion_item_id()
                      : splash_potion_item_id();
    thrown.count = 1;
    thrown.potion_contents = projectile.contents;
    write(*st.io, st.threshold,
          make_potion_spawn(projectile.entity_id, uuid, type_id, projectile.x, projectile.y,
                            projectile.z, yaw, pitch, projectile.vx, projectile.vy,
                            projectile.vz));
    write(*st.io, st.threshold, make_throwable_item_data(projectile.entity_id, thrown));
  }
  for (const mc::world::AreaEffectCloud& cloud : g_clouds) {
    uint8_t uuid[16];
    invent_uuid(cloud.entity_id, 0x80, uuid);
    write(*st.io, st.threshold,
          make_cloud_spawn(cloud.entity_id, uuid, cloud.x, cloud.y, cloud.z));
    write(*st.io, st.threshold,
          make_cloud_data(cloud.entity_id, cloud.radius, cloud.waiting,
                          mc::world::cloud_particle_color(cloud.contents)));
  }
}

// The name of the player behind an entity id, or "" when the id is not one of
// them. A thrown potion's harm is credited to its *thrower* (vanilla's
// `indirectMagic(source, owner)`), which is what `killed_by_player` and the
// loot gate read. Lock order: called with at most g_mobs_mutex held, and
// mobs -> players is the file's order.
std::string player_name_for_entity(int32_t entity_id) {
  if (entity_id < 0)
    return {};
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const Player& p : g_players)
    if (p.entity_id == entity_id)
      return p.name;
  return {};
}

// Applies one application to a *mob*, on the tick thread, with the mob registry
// lock already held. A *lasting* effect is dropped: a mob has no effect set
// (world/effect.h's boundary), so only the instantaneous half — the harm or the
// heal of an instant damage or health effect — can land.
//
// A *death* is deliberately not resolved here: it belongs to the world tick
// (world/mob.cpp's tick_mobs), exactly as a sword kill's does, so the loot, the
// experience and the despawn all take the one path.
void apply_potion_to_mob_locked(const mc::world::PotionApplication& application,
                                int32_t attacker_entity_id, std::string_view attacker_name,
                                std::vector<std::vector<uint8_t>>* packets) {
  mc::world::Mob* mob = find_mob_locked(application.entity_id);
  if (mob == nullptr || mob->type == nullptr || !mob->is_alive())
    return;
  // A water bottle's extinguish: `LivingEntity.extinguishFire`, and the shared
  // flag the client draws the flames from (a mob has no effect set, so this is
  // the whole application).
  if (application.extinguish) {
    if (mob->burning.on_fire()) {
      mob->burning.extinguish();
      packets->push_back(make_shared_flags(mob->entity_id, false));
    }
    return;
  }
  if (!application.instantaneous)
    return; // no effect set to hold it
  if (!application.harm) {
    // `MobEffect.applyInstantaneousEffect`'s heal half. HealOrHarmMobEffect's
    // `heal` branch is the only instant heal in vanilla, so there is nothing to
    // call into: the mob's health moves here, clamped at its own maximum.
    mob->health = std::min(mob->health + application.amount, mob->type->max_health);
    packets->push_back(make_mob_health(mob->entity_id, mob->health));
    return;
  }
  // The harm half goes through hurt_mob, so armour, the invulnerability window
  // and the death path are the same ones a sword uses.
  const mc::world::MobHurtResult result =
      mc::world::hurt_mob(*mob, application.amount, attacker_entity_id, attacker_name,
                          /*knockback=*/0.0, 0.0, 0.0, /*bypasses_armor=*/false);
  if (!result.accepted)
    return;
  packets->push_back(make_hurt_animation(mob->entity_id, 0.0f));
  packets->push_back(make_mob_health(mob->entity_id, mob->health));
}

// Queues one application for a *player*. Their health and effect set live in
// PlayState::survival, which belongs to that one session thread, so the tick
// thread only ever hands the data over; the session's own tick calls
// drain_potion_effects below, next to drain_mob_damage and on the same clock.
void queue_potion_effect(int32_t player_entity_id,
                         const mc::world::PotionApplication& application) {
  PendingPotionEffect pending;
  pending.player_entity_id = player_entity_id;
  pending.application = application;
  std::lock_guard<std::mutex> lock(g_potion_effect_mutex);
  g_pending_potion_effects.push_back(std::move(pending));
}

// Applies the applications the world tick queued for this player, through the
// same sink every other effect uses (`apply_effect_outcome`), so armour,
// enchantment protection, absorption, the effect set and the effect packets are
// all identical to a drunk potion's or an `/effect give`'s.
void drain_potion_effects(PlayState& st) {
  const int32_t eid = current_entity_id(st);
  if (eid < 0)
    return;
  std::vector<mc::world::PotionApplication> mine;
  {
    std::lock_guard<std::mutex> lock(g_potion_effect_mutex);
    for (auto it = g_pending_potion_effects.begin(); it != g_pending_potion_effects.end();) {
      if (it->player_entity_id != eid) {
        ++it;
        continue;
      }
      mine.push_back(it->application);
      it = g_pending_potion_effects.erase(it);
    }
  }
  for (const mc::world::PotionApplication& application : mine) {
    if (st.death_announced)
      return; // a corpse takes no effects (isAffectedByPotions)
    // A water bottle's extinguish (`LivingEntity.extinguishFire`): the countdown
    // and the shared flag the client draws the flames from, on this session's
    // own stream.
    if (application.extinguish) {
      if (st.survival.burning.on_fire()) {
        st.survival.burning.extinguish();
        st.fire_flag_sent = false;
        if (st.settings->world) {
          std::lock_guard<std::mutex> lock(g_players_mutex);
          for (Player& p : g_players)
            if (p.entity_id == eid)
              p.on_fire = false;
        }
        write(*st.io, st.threshold, mc::server::make_shared_flags(eid, false));
      }
      continue;
    }
    mc::world::EffectOutcome outcome;
    if (application.instantaneous) {
      // `applyInstantaneousEffect`: the harm is a damage source of the type the
      // potion carries (`indirect_magic`, with the thrower as its cause) and the
      // heal is `LivingEntity.heal` — the same two events `apply_potion_contents`
      // produces for a drink.
      mc::world::EffectEvent event;
      event.effect = application.effect;
      event.amount = application.amount;
      event.kind = application.harm ? mc::world::EffectEventKind::kDamage
                                    : mc::world::EffectEventKind::kHeal;
      event.damage_type = application.harm ? application.damage_type : nullptr;
      // `indirectMagic(source, owner)`: the *thrower* is the cause, so the hit
      // names them and their death message comes from the potion.
      if (application.harm) {
        event.causing_entity_id = application.owner_entity_id;
        event.causing_name = player_name_for_entity(application.owner_entity_id);
      }
      outcome.events.push_back(event);
    } else if (!st.survival.effects.add(application.instance, outcome)) {
      continue; // an identical or weaker instance under a stronger one: nothing to report
    }
    apply_effect_outcome(st, outcome);
  }
}

// Routes one application to the sink its target has. The caller owns the mob
// registry lock decision: the mob half is taken *inside* this function, per
// application, so a batch of impacts never holds the lock across a broadcast.
void apply_potion_application(const mc::world::PotionApplication& application) {
  if (application.is_player) {
    queue_potion_effect(application.entity_id, application);
    return;
  }
  // The thrower is the *causing* entity of the harm (vanilla's
  // `indirectMagic(source, owner)`), so it is only resolved for a hit that
  // actually hurts.
  const std::string attacker_name =
      application.harm ? player_name_for_entity(application.owner_entity_id) : std::string();
  const int32_t attacker_entity_id =
      (application.harm && !attacker_name.empty()) ? application.owner_entity_id : -1;
  std::vector<std::vector<uint8_t>> packets;
  {
    std::lock_guard<std::mutex> lock(g_mobs_mutex);
    apply_potion_to_mob_locked(application, attacker_entity_id, attacker_name, &packets);
  }
  if (packets.empty())
    return;
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& p : g_players)
    for (const auto& payload : packets)
      write(*p.io, p.threshold, payload);
}

// ---- the block-tick loop -----------------------------------------------------
//
// `FireBlock.tick` is a *scheduled* tick: the block schedules its own next tick
// at `30 + nextInt(10)` and reschedules at the top of every one, so a lit fire
// needs a queue to sit in. `g_block_ticks` is that queue (world/block_tick.h),
// bucketed by chunk, and `tick_block_ticks` is the loop that drains it once per
// world tick. Sessions schedule into it from their own threads (lighting fire),
// which is what the mutex is for.
std::mutex g_block_ticks_mutex;
mc::world::BlockTickQueue g_block_ticks;
// Fluids use a separate queue because LevelTicks stores the fluid type with the
// position; a block may carry a waterlogged fluid while its own block tick is
// also scheduled.
std::mutex g_fluid_ticks_mutex;
mc::world::FluidTickQueue g_fluid_ticks;

// The draws a fire tick takes. Thread-local, like the orb RNG: the tick thread
// owns the simulation.
std::mt19937& fire_rng() {
  static thread_local std::mt19937 rng{std::random_device{}()};
  return rng;
}

// `RandomSource.nextInt(bound)`. The tick's draws all come through here so the
// module stays free of any one RNG.
int fire_next_int(int bound) {
  if (bound <= 0)
    return 0;
  return static_cast<int>(std::uniform_int_distribution<int>(0, bound - 1)(fire_rng()));
}

// `RandomSource.nextFloat()`, which only the rain douse takes.
float fire_next_float() {
  return std::uniform_real_distribution<float>(0.0f, 1.0f)(fire_rng());
}

// The draws `FireBlock.tick` takes (world/fire.h's `FireRandom`).
mc::world::FireRandom fire_random_source() {
  return mc::world::FireRandom{fire_next_int, fire_next_float};
}

// `Level.scheduleTick`. Called from a session thread as well as the tick thread.
void schedule_block_tick(int x, int y, int z, int delay) {
  std::lock_guard<std::mutex> lock(g_block_ticks_mutex);
  g_block_ticks.schedule(x, y, z, delay);
}

// `FireBlock.onPlace`'s scheduling, for a fire the session places itself (flint
// and steel) rather than one the module writes during a tick.
void schedule_new_fire(int x, int y, int z) {
  schedule_block_tick(x, y, z, mc::world::kFireTickMinDelay +
                                  fire_next_int(mc::world::kFireTickDelaySpread));
}

void schedule_fluid_tick(int x, int y, int z, mc::world::FluidKind kind, int delay) {
  std::lock_guard<std::mutex> lock(g_fluid_ticks_mutex);
  g_fluid_ticks.schedule(x, y, z, kind, delay);
}

// `TntBlock.prime`, defined with the rest of the TNT section far below: the fire
// tick's TNT branch needs it here, and so does flint and steel.
void prime_tnt_block(double x, double y, double z, int32_t owner_entity_id,
                     int fuse = mc::world::kPrimedTntFuse);

// The world a random tick mutates, defined with the rest of the random-tick pass
// below: the scheduled-tick loop's leaf branch needs it here.
mc::world::RandomTickLevel random_tick_level_for(
    const std::shared_ptr<mc::world::WorldInterface>& world);

// The world a fire tick mutates (world/fire.h's FireLevel): the same reads
// `fire_world_for` gives the placement rules, plus the write that lands the block
// in the world and tells the clients (when the tick asks for it — the age-only
// write does not) and the schedule that keeps the block ticking.
//
// The returned struct holds the `shared_ptr` by value, so it stays valid for the
// whole tick; every caller uses it immediately.
mc::world::FireLevel fire_level_for(std::shared_ptr<mc::world::WorldInterface> world) {
  mc::world::FireLevel level;
  level.get_block = [world](int x, int y, int z) {
    return world->get_block_state(tick_chunk_of(x), tick_chunk_of(z), tick_local_of(x), y,
                                  tick_local_of(z));
  };
  level.is_sturdy = [world](int x, int y, int z) { return entity_block_is_solid(*world, x, y, z); };
  level.set_block = [world](int x, int y, int z, const mc::world::BlockStateKey& state, bool notify) {
    const std::optional<int32_t> id = mc::world::full_block_states().lookup(state);
    if (!id)
      return;
    const int cx = tick_chunk_of(x), cz = tick_chunk_of(z);
    const int lx = tick_local_of(x), lz = tick_local_of(z);
    // `Level.setBlock` reaches its neighbour updates only when the block really
    // changed, and only a flag-3 write asks for them: the age-up write is
    // vanilla's flag 260 (`UPDATE_SKIP_BLOCK_ENTITY_SIDEEFFECTS |
    // UPDATE_INVISIBLE`), which touches neither the clients nor the neighbours —
    // which is why `notify` is the gate here. The one neighbour with a state that
    // depends on this one is a leaf (world/leaves.h): a log a fire consumes stops
    // anchoring the canopy, so the leaves around it have to be told to re-derive
    // their distance.
    const bool notify_neighbours =
        notify && world->get_block_state(cx, cz, lx, y, lz).name != state.name;
    world->set_block_state(cx, cz, lx, y, lz, state);
    if (notify)
      broadcast_block_update(x, y, z, *id);
    if (notify_neighbours)
      mc::world::leaves_notify_neighbours_of_change(random_tick_level_for(world), x, y, z, state);
  };
  level.schedule_tick = [](int x, int y, int z, int delay) {
    schedule_block_tick(x, y, z, delay);
  };
  // The weather the rain branches ask (world/weather.h), read at call time
  // rather than captured: a fire tick is instantaneous, so the snapshot it sees
  // is the level's current one. `is_raining_at` is the *per cell* half — a fire
  // is only rained out where the biome precipitates and nothing roofs it.
  level.is_raining = []() { return weather_is_raining(); };
  level.is_raining_at = [world](int x, int y, int z) {
    return weather_is_raining_at(world, x, y, z);
  };
  // `FireBlock.checkBurnOut`'s last branch: a TNT neighbour it consumed (or
  // replaced with fire) is primed. `TntBlock.prime` takes the block's centre
  // and no source — a fire is nobody's flint and steel — and the block itself
  // is already gone by the time this runs.
  level.prime_tnt = [](int x, int y, int z) {
    prime_tnt_block(static_cast<double>(x) + 0.5, static_cast<double>(y),
                    static_cast<double>(z) + 0.5, /*owner_entity_id=*/-1);
  };
  return level;
}

// One pass of the per-chunk block-tick loop: drain everything due this tick and
// run `FireBlock.tick` on each. A position whose block is no longer fire is
// dropped, which is `LevelTicks` refusing a scheduled tick whose block has since
// changed (`level.getBlockState(pos).is(tick.type())`) — it is also what keeps a
// doused fire from leaving a live entry behind.
void tick_block_ticks(int64_t delta_ticks, const std::shared_ptr<mc::world::WorldInterface>& world) {
  if (!world)
    return;
  constexpr int64_t kMaxCatchUpTicks = 20; // one second, like the orb clock
  if (delta_ticks > kMaxCatchUpTicks)
    delta_ticks = kMaxCatchUpTicks;
  // The server's difficulty, as every session reports it (the fire spread odds
  // are the only thing here that reads it; see world/survival.h).
  const int difficulty = mc::world::kDifficultyNormal;
  for (int64_t i = 0; i < delta_ticks; ++i) {
    std::vector<mc::world::BlockTickPos> due;
    {
      std::lock_guard<std::mutex> lock(g_block_ticks_mutex);
      due = g_block_ticks.advance();
    }
    if (due.empty())
      continue;
    mc::world::FireLevel level = fire_level_for(world);
    mc::world::RandomTickLevel tick_level = random_tick_level_for(world);
    for (const mc::world::BlockTickPos& pos : due) {
      const mc::world::BlockStateKey state = level.get_block(pos.x, pos.y, pos.z);
      // `LevelTicks.run` drops an entry whose block is no longer the one that
      // scheduled it, so a position is dispatched by what is there *now*: a
      // fire ticks as fire, a leaf as a leaf, anything else is dropped.
      if (mc::world::fire_is_fire(state))
        mc::world::fire_tick(level, fire_random_source(), difficulty, pos.x, pos.y, pos.z);
      else if (mc::world::leaves_is_leaves(state.name))
        mc::world::leaves_scheduled_tick(tick_level, state, pos.x, pos.y, pos.z);
    }
  }
}

// `FlowingFluid.tick`, drained beside LevelTicks. Fluid writes use the same
// broadcast path as placement and fire, and the queue is bounded by one entry
// per fluid position so a source cannot fan out duplicate work.
void tick_fluid_ticks(int64_t delta_ticks, const std::shared_ptr<mc::world::WorldInterface>& world) {
  if (!world) return;
  if (delta_ticks > 20) delta_ticks = 20;
  mc::world::FluidLevel level;
  level.get_block = [world](int x, int y, int z) {
    return world->get_block_state(tick_chunk_of(x), tick_chunk_of(z), tick_local_of(x), y, tick_local_of(z));
  };
  level.can_hold_fluid = [](const mc::world::BlockStateKey& state) {
    if (state.name == "minecraft:air" || state.name == "minecraft:water" || state.name == "minecraft:lava" || state.name == "minecraft:bubble_column") return true;
    return mc::world::block_property(state.properties, "waterlogged") == "false" &&
           !mc::world::block_blocks_motion(state.name);
  };
  level.set_block = [world](int x, int y, int z, const mc::world::BlockStateKey& state) {
    const int cx = tick_chunk_of(x), cz = tick_chunk_of(z), lx = tick_local_of(x), lz = tick_local_of(z);
    if (world->get_block_state(cx, cz, lx, y, lz) == state) return;
    world->set_block_state(cx, cz, lx, y, lz, state);
    if (auto id = mc::world::full_block_states().lookup(state)) broadcast_block_update(x, y, z, *id);
  };
  level.schedule_tick = [](int x, int y, int z, int delay) {
    // The kind is supplied by the outer dispatch; this callback is rebound below.
    (void)x; (void)y; (void)z; (void)delay;
  };
  for (int64_t tick = 0; tick < delta_ticks; ++tick) {
    std::vector<std::pair<mc::world::FluidKind, mc::world::FluidTickPos>> due;
    {
      std::lock_guard<std::mutex> lock(g_fluid_ticks_mutex);
      due = g_fluid_ticks.advance();
    }
    for (const auto& [kind, pos] : due) {
      const mc::world::FluidKind tick_kind = kind;
      level.schedule_tick = [tick_kind](int x, int y, int z, int delay) {
        schedule_fluid_tick(x, y, z, tick_kind, delay);
      };
      mc::world::fluid_tick(level, kind, pos.x, pos.y, pos.z);
    }
  }
}

// ---- the random-tick pass ----------------------------------------------------
//
// `ServerLevel.tickChunk`'s other half (world/random_tick.h): the `randomTickSpeed`
// samples per randomly-ticking chunk section. It sits next to the scheduled-tick
// loop above and runs after it, which is vanilla's own order inside a tick
// (`LevelTicks.tick` in `ServerLevel.tick`, then `ServerChunkCache.tickChunks` ->
// `tickChunk`).
//
// The two halves of `tickChunk` share `Level.randValue` in vanilla, and they do
// here too: `g_weather_rand` is that stream (see the weather section), seeded
// once. What does *not* match vanilla is the granularity — the precipitation half
// runs for every chunk, then this half does, where vanilla does both per chunk —
// so the two halves' draws interleave differently than a vanilla server's would.
std::mt19937& random_tick_rng() {
  static thread_local std::mt19937 rng{std::random_device{}()};
  return rng;
}

int random_tick_next_int(int bound) {
  if (bound <= 0)
    return 0;
  return static_cast<int>(std::uniform_int_distribution<int>(0, bound - 1)(random_tick_rng()));
}

float random_tick_next_float() {
  return std::uniform_real_distribution<float>(0.0f, 1.0f)(random_tick_rng());
}

double random_tick_roll() {
  return std::uniform_real_distribution<double>(0.0, 1.0)(random_tick_rng());
}

mc::world::RandomTickRandom random_tick_random_source() {
  return mc::world::RandomTickRandom{random_tick_next_int, random_tick_next_float};
}

// `Level.randValue`, the one LCG `Level.getBlockRandomPos` reads: seeded lazily
// from the level's random (`RandomSource.createThreadLocalInstance().nextInt()`)
// and then advanced one step per sampled position, whichever half of `tickChunk`
// asks.
mc::world::BlockRandomPos& level_rand() {
  if (!g_weather_rand_seeded) {
    g_weather_rand.value = weather_next_int(INT32_MAX);
    g_weather_rand_seeded = true;
  }
  return g_weather_rand;
}

// The chunks a player has loaded: the view square around each player's own
// chunk, deduplicated. The weather tick samples these columns and the
// random-tick pass samples these chunks, and both are the same set vanilla ticks
// (the chunks with a player in range).
// A sorted, deduplicated vector rather than a std::set: the two tick passes
// call this for every player's view square (up to (2d+1)^2 chunks each), so the
// set's per-node allocation dominated the construction. Sorting one packed
// vector is the same dedup for a fraction of the cost.
std::vector<std::pair<int, int>> player_view_chunks() {
  std::vector<std::pair<int, int>> chunks;
  std::lock_guard<std::mutex> lock(g_players_mutex);
  size_t count = 0;
  for (const Player& p : g_players) {
    const size_t side = static_cast<size_t>(2 * p.view_distance + 1);
    count += side * side;
  }
  chunks.reserve(count);
  for (const Player& p : g_players) {
    const int cx = static_cast<int>(std::floor(p.x / 16.0));
    const int cz = static_cast<int>(std::floor(p.z / 16.0));
    for (int dx = -p.view_distance; dx <= p.view_distance; ++dx)
      for (int dz = -p.view_distance; dz <= p.view_distance; ++dz)
        chunks.emplace_back(cx + dx, cz + dz);
  }
  std::sort(chunks.begin(), chunks.end());
  chunks.erase(std::unique(chunks.begin(), chunks.end()), chunks.end());
  return chunks;
}

// The world a random tick mutates (world/random_tick.h's `RandomTickLevel`),
// built the same way `fire_level_for` is.
//
// `raw_brightness` is the crop's light gate, and it is now the real thing:
// `Level.getRawBrightness(pos, 0)` = `max(blockLight, skyLight - skyDarken)`,
// read from the chunk's own light arrays (world/world_light.h's bridge), with
// the sky darken the level's clock and weather imply. Before milestone B this
// was modelled from the column's motion-blocking height — "at or above it is
// daylight, below it is dark" — which put a torch-lit cave crop and an open
// field at night on the wrong side of the gate. The darken is sampled once per
// level built rather than per cell: it is a property of the level's clock and
// weather, and the gate is asked for every sampled crop cell in every loaded
// chunk.
mc::world::RandomTickLevel random_tick_level_for(
    const std::shared_ptr<mc::world::WorldInterface>& world) {
  mc::world::RandomTickLevel level;
  level.min_section_y = world->min_section_y();
  level.section_count = world->section_count();
  level.ticking_sections = [world](int cx, int cz) { return world->random_tick_sections(cx, cz); };
  level.get_block = [world](int x, int y, int z) {
    return world->get_block_state(tick_chunk_of(x), tick_chunk_of(z), tick_local_of(x), y,
                                  tick_local_of(z));
  };
  level.set_block = [world](int x, int y, int z, const mc::world::BlockStateKey& state,
                            bool notify) {
    const std::optional<int32_t> id = mc::world::full_block_states().lookup(state);
    if (!id)
      return;
    world->set_block_state(tick_chunk_of(x), tick_chunk_of(z), tick_local_of(x), y,
                           tick_local_of(z), state);
    if (notify)
      broadcast_block_update(x, y, z, *id);
  };
  {
    const mc::world::Weather weather = weather_snapshot();
    const int sky_darken = mc::world::sky_darken_for(world_time_ticks(), weather.rain_level_at(1.0f),
                                                     weather.thunder_level_at(1.0f));
    level.raw_brightness = [world, sky_darken](int x, int y, int z) {
      return world->raw_brightness(x, y, z, sky_darken);
    };
  }
  level.schedule_tick = [](int x, int y, int z, int delay) {
    schedule_block_tick(x, y, z, delay);
  };
  // `Level.dropResources(state, pos)`: what a decayed leaf leaves behind. The
  // rolled resolver is the decay's (world/loot.h): vanilla rolls every pool, so a
  // leaf drops its sapling 5% of the time rather than always.
  level.drop_resources = [world](int x, int y, int z, const mc::world::BlockStateKey& state) {
    for (const mc::world::BlockDrop& drop :
         mc::world::resolve_block_drops_rolled(state, "", random_tick_roll)) {
      if (drop.count > 0)
        spawn_item_drop(x, y, z, drop);
    }
  };
  return level;
}

// The pass itself: every tick, every sampled position of every chunk a player
// has loaded. `randomTickSpeed` 0 turns it off entirely (the gamerule's off
// state, and the tests' deterministic one).
void tick_random_ticks(int64_t delta_ticks,
                       const std::shared_ptr<mc::world::WorldInterface>& world) {
  if (!world)
    return;
  const int tick_speed = g_random_tick_speed.load(std::memory_order_relaxed);
  if (tick_speed <= 0)
    return;
  constexpr int64_t kMaxCatchUpTicks = 20; // one second, like the other clocks
  if (delta_ticks > kMaxCatchUpTicks)
    delta_ticks = kMaxCatchUpTicks;
  const std::vector<std::pair<int, int>> chunks = player_view_chunks();
  if (chunks.empty())
    return;
  const mc::world::RandomTickLevel level = random_tick_level_for(world);
  for (int64_t i = 0; i < delta_ticks; ++i) {
    for (const auto& [cx, cz] : chunks)
      mc::world::tick_chunk_random_blocks(level, random_tick_random_source(), level_rand(),
                                          tick_speed, cx, cz);
  }
}

// ---- the light pass (Phase 4 milestone B) ------------------------------------
//
// The engine (world/light.h) recomputes *one chunk* from scratch; the bridge
// (world/world_light.h) is the caller that loads the 3x3 it reads, writes the
// result into the world's own column, and reports what moved in packet terms.
// This is the server half: which chunks a tick relights, and who hears about it.
//
// **Why a set and a budget rather than a relight per write.** Vanilla keeps an
// incremental light engine with per-section queues; this engine is the whole-vo
// recompute, so the cost of a change is the cost of a chunk (measured on the
// fixture overworld column at ~7 ms, after the per-palette memo in `light.cpp`).
// A player digging through a wall writes several blocks a tick, and each of
// those writes can reach five chunks, so relighting every marked chunk the
// moment it was marked would put a multiple of a tick's budget inside a tick.
// Instead the recorder (`LightWorld`) deduplicates the chunks a tick's writes
// reached and this drains them under a per-tick cap, keeping the rest for the
// next tick. The latency is invisible (light lands within a few ticks of an
// edit) and the tick stays bounded, which is the same trade vanilla makes when
// it spends a limited budget on its own queued light updates.
//
// The set is a `std::set` inside the recorder, so a chunk written twenty times
// in one tick costs one relight.
constexpr int kLightChunksPerTick = 2;

// The chunks a tick's budget could not reach, carried to the next tick. Only the
// tick loop ever touches this (the recorder's own set is the hand-off, and it is
// thread-safe), and it is a set for the same reason that one is: a chunk written
// again while it waits is still one relight.
std::set<std::pair<int, int>> g_light_pending;

// The clientbound light update: the four masks and the arrays, built by
// `make_light_update` in server/entity_packets.h (where the byte layout is
// pinned by a unit test). Sent to every player whose view distance covers the
// chunk, which is the same set the chunk itself was sent to (`sent_chunks`
// prunes on the same radius) — a player who has not received the chunk has
// nothing to apply the light to.
void broadcast_light_update(int cx, int cz, const mc::world::Chunk& chunk,
                            const mc::world::LightChange& change) {
  const std::vector<uint8_t> payload = make_light_update(cx, cz, chunk, change);
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& p : g_players) {
    // The player's own chunk, from the stance the movement packets keep up to
    // date — the same square `player_view_chunks` walks for the weather tick.
    const int pcx = tick_chunk_of(static_cast<int>(std::floor(p.x)));
    const int pcz = tick_chunk_of(static_cast<int>(std::floor(p.z)));
    if (std::abs(pcx - cx) > p.view_distance || std::abs(pcz - cz) > p.view_distance)
      continue;
    write(*p.io, p.threshold, payload);
  }
}

// One tick's worth of relighting: drain up to `kLightChunksPerTick` of the
// chunks the recorder marked, send each one's diff, and push the rest back for
// the next tick.
void tick_light(int64_t delta_ticks, const std::shared_ptr<mc::world::LightWorld>& light) {
  (void)delta_ticks; // the cap is per tick, not per game tick: see above
  if (!light)
    return;
  for (const auto& pos : light->take_dirty_chunks())
    g_light_pending.insert(pos);
  if (g_light_pending.empty())
    return;
  const auto& world = light->inner();
  int done = 0;
  for (auto it = g_light_pending.begin(); it != g_light_pending.end() && done < kLightChunksPerTick;) {
    const int cx = it->first, cz = it->second;
    it = g_light_pending.erase(it);
    ++done;
    const mc::world::LightChange change = mc::world::relight_world_chunk(cx, cz, *world);
    if (!change.any())
      continue;
    // The packet carries the sections that moved, so it needs the arrays the
    // relight just wrote: one more load of the column, taken *after* the world
    // lock the relight held has been released. The copy is the price of not
    // holding a live chunk reference across a world operation (see the note on
    // `modify_chunk` in world/world_interface.h).
    const auto chunk = world->load_chunk(cx, cz);
    if (!chunk)
      continue;
    broadcast_light_update(cx, cz, *chunk, change);
  }
}

// ---- the weather tick --------------------------------------------------------
//
// `ServerLevel.tick`'s two weather steps. `advanceWeatherCycle` first, and the
// clients hear about every change: the rain and thunder levels ramp one step a
// tick for a hundred ticks, so a fade is a hundred small packets (exactly what a
// vanilla client receives, and what lets it interpolate the sky). Then
// `tickChunk`'s precipitation sample, over every chunk a player has loaded.
//
// The sample is per chunk, not per position: `tickChunk` draws
// `randomTickSpeed` times a tick and only one draw in 48 reaches
// `tickPrecipitation`. That rarity is vanilla's own — a cauldron takes about an
// hour of in-game rain to fill — so `PLUSMC_RANDOM_TICK_SPEED` exists to make
// the path observable in a test without waiting it out.
void tick_player_chunk_precipitation(const std::shared_ptr<mc::world::WorldInterface>& world,
                                     const std::vector<std::pair<int, int>>& chunks) {
  const mc::world::Weather weather = weather_snapshot();
  if (!weather.is_raining())
    return;
  const int tick_speed = g_random_tick_speed.load(std::memory_order_relaxed);
  if (tick_speed <= 0)
    return;
  // The chunks the players have loaded: the view square around each player's
  // own chunk, which is exactly the set its session sent in the spawn burst and
  // keeps in step on every boundary crossing. A chunk two players share is
  // sampled once (vanilla ticks each chunk of its tick distance once too). The
  // caller builds the list once per tick and reuses it across catch-up ticks.
  if (chunks.empty())
    return;
  const mc::world::PrecipitationLevel level = precipitation_level_for(world);
  std::lock_guard<std::mutex> lock(g_weather_mutex);
  for (const auto& [cx, cz] : chunks)
    mc::world::tick_chunk_precipitation(level, weather_random_source(), weather, level_rand(),
                                        mc::world::kOverworldSeaLevel, tick_speed, cx, cz);
}

// One tick of the level's weather: the cycle, the three broadcasts, and the
// precipitation pass. Runs on the server's tick thread, before the block ticks
// so a fire that this tick rains out is doused before it spreads.
void tick_weather(int64_t delta_ticks, const std::shared_ptr<mc::world::WorldInterface>& world) {
  constexpr int64_t kMaxCatchUpTicks = 20; // one second, like the other clocks
  if (delta_ticks > kMaxCatchUpTicks)
    delta_ticks = kMaxCatchUpTicks;
  // Built once for the whole batch: the view squares cannot change between the
  // catch-up ticks of one call, so re-reading every player's position per tick
  // was pure waste.
  const std::vector<std::pair<int, int>> chunks =
      world ? player_view_chunks() : std::vector<std::pair<int, int>>{};
  for (int64_t i = 0; i < delta_ticks; ++i) {
    mc::world::Weather::Advance change;
    {
      std::lock_guard<std::mutex> lock(g_weather_mutex);
      // Seeds `Level.randValue` on first use; both halves of `tickChunk` draw
      // from it (see `level_rand`).
      (void)level_rand();
      change = g_weather.advance(weather_random_source());
    }
    // `advanceWeatherCycle`'s broadcasts, in its order: the two level changes
    // whenever a level moved, then the start/stop flip with its own three
    // packets (the flip re-sends both levels, which is what vanilla does).
    if (change.rain_level_changed)
      broadcast_game_event(kGameEventRainLevelChange, change.rain_level);
    if (change.thunder_level_changed)
      broadcast_game_event(kGameEventThunderLevelChange, change.thunder_level);
    if (change.rain_started || change.rain_stopped) {
      broadcast_game_event(change.rain_started ? kGameEventStartRaining : kGameEventStopRaining,
                           0.0f);
      broadcast_game_event(kGameEventRainLevelChange, change.rain_level);
      broadcast_game_event(kGameEventThunderLevelChange, change.thunder_level);
    }
    if (world)
      tick_player_chunk_precipitation(world, chunks);
  }
}



// `AbstractThrownPotion.onHitBlock`'s douse: a water bottle puts out the fire at
// each of the six positions the module reported. A fire block is destroyed
// (`Level.destroyBlock(pos, false, this)` — no drops), a lit campfire takes the
// 1009 level event and has its `lit` cleared, and a candle just loses `lit`.
void douse_potion_blocks(const std::shared_ptr<mc::world::WorldInterface>& world,
                         const std::vector<mc::world::FireBlockPos>& positions) {
  if (!world)
    return;
  for (const mc::world::FireBlockPos& pos : positions) {
    const mc::world::BlockStateKey state = world->get_block_state(
        tick_chunk_of(pos.x), tick_chunk_of(pos.z), tick_local_of(pos.x), pos.y,
        tick_local_of(pos.z));
    switch (mc::world::fire_douse_kind(state)) {
    case mc::world::DouseKind::kNone:
      break;
    case mc::world::DouseKind::kFire: {
      world->set_block_state(tick_chunk_of(pos.x), tick_chunk_of(pos.z), tick_local_of(pos.x),
                             pos.y, tick_local_of(pos.z), {"minecraft:air", ""});
      broadcast_block_update(pos.x, pos.y, pos.z, air_state_id());
      break;
    }
    case mc::world::DouseKind::kCampfire: {
      // `level.levelEvent(null, 1009, pos, 0)` then `setBlockAndUpdate(lit=false)`.
      broadcast_level_event(1009, pos.x, pos.y, pos.z, 0);
      const mc::world::BlockStateKey doused = mc::world::fire_doused_state(state);
      if (auto id = mc::world::full_block_states().lookup(doused)) {
        world->set_block_state(tick_chunk_of(pos.x), tick_chunk_of(pos.z), tick_local_of(pos.x),
                               pos.y, tick_local_of(pos.z), doused);
        broadcast_block_update(pos.x, pos.y, pos.z, *id);
      }
      break;
    }
    case mc::world::DouseKind::kCandle: {
      const mc::world::BlockStateKey doused = mc::world::fire_doused_state(state);
      if (auto id = mc::world::full_block_states().lookup(doused)) {
        world->set_block_state(tick_chunk_of(pos.x), tick_chunk_of(pos.z), tick_local_of(pos.x),
                               pos.y, tick_local_of(pos.z), doused);
        broadcast_block_update(pos.x, pos.y, pos.z, *id);
      }
      break;
    }
    }
  }
}

// One broken bottle: the splash sound and the potion's own colour, the despawn,
// the effects (a splash's, a lingering potion's cloud instead, or a water
// bottle's douse and extinguish).
void handle_potion_impact(const mc::world::PotionImpact& impact,
                          const std::shared_ptr<mc::world::WorldInterface>& world) {
  // `AbstractThrownPotion.onHit`: `level.levelEvent(2002/2007, blockPosition,
  // PotionContents.getColor(...))` and then `discard()`.
  broadcast_level_event(static_cast<int>(impact.level_event), impact.block_x, impact.block_y,
                        impact.block_z, static_cast<int>(impact.color));
  // `onHitBlock` runs *before* the level event above in vanilla's call order
  // (the block hit is resolved first), which matters only for the packet order a
  // client sees: the douse goes out first here too.
  if (impact.as_water && !impact.douse.empty())
    douse_potion_blocks(world, impact.douse);
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& p : g_players)
    write(*p.io, p.threshold,
          make_remove_entity_ids({impact.projectile_entity_id}));
}

// The potion half of the world tick: advance every bottle in flight and every
// cloud still standing, then tell the clients what moved, what broke and which
// effects landed. Runs on the server's tick thread, and — like the mobs — after
// the entity work, because a potion's harm can kill a mob and a mob's death is
// resolved by tick_mobs on the *next* batch, exactly as a sword kill's is.
void tick_potions_world(int64_t delta_ticks,
                        const std::shared_ptr<mc::world::WorldInterface>& world) {
  constexpr int64_t kMaxCatchUpTicks = 20; // one second, like the orb and mob clocks
  if (delta_ticks > kMaxCatchUpTicks)
    delta_ticks = kMaxCatchUpTicks;
  if (delta_ticks <= 0)
    return;
  {
    std::lock_guard<std::mutex> lock(g_potions_mutex);
    if (g_projectiles.empty() && g_clouds.empty())
      return;
  }
  const mc::world::PotionEnvironment env = potion_environment(world);

  struct ProjectileSync {
    int32_t entity_id = 0;
    double x = 0.0, y = 0.0, z = 0.0;
    double vx = 0.0, vy = 0.0, vz = 0.0;
  };
  struct CloudSync {
    int32_t entity_id = 0;
    float radius = 0.0f;
    bool waiting = false;
    uint32_t color = 0;
  };
  std::vector<ProjectileSync> syncs;
  std::vector<int32_t> removed;
  std::vector<mc::world::PotionImpact> impacts;
  std::vector<mc::world::PotionApplication> applications;
  std::vector<CloudSync> cloud_syncs;
  std::vector<int32_t> clouds_removed;

  for (int64_t i = 0; i < delta_ticks; ++i) {
    mc::world::PotionTickReport potion_report;
    mc::world::CloudTickReport cloud_report;
    {
      std::lock_guard<std::mutex> lock(g_potions_mutex);
      potion_report = mc::world::tick_potions(g_projectiles, env);
      // Entity.tick's `++tickCount` runs before serverTick, which is why the
      // cloud's age advances here rather than inside the simulation.
      for (mc::world::AreaEffectCloud& cloud : g_clouds)
        ++cloud.age;
      cloud_report = mc::world::tick_clouds(g_clouds, env);
      for (int32_t id : potion_report.moved) {
        for (const mc::world::PotionProjectile& projectile : g_projectiles) {
          if (projectile.entity_id != id)
            continue;
          ProjectileSync sync;
          sync.entity_id = id;
          sync.x = projectile.x;
          sync.y = projectile.y;
          sync.z = projectile.z;
          sync.vx = projectile.vx;
          sync.vy = projectile.vy;
          sync.vz = projectile.vz;
          syncs.push_back(sync);
          break;
        }
      }
      // SynchedEntityData.set only fires when the value differs from what was
      // last sent, so a cloud that is merely shrinking quietly is not re-sent
      // every tick. The particle colour is recomputed rather than tracked: it is
      // a pure function of the contents, so it never changes for one cloud and
      // re-sending it with the pair is idempotent.
      for (const mc::world::AreaEffectCloud& cloud : g_clouds) {
        CloudSentData& sent = g_cloud_sent[cloud.entity_id];
        if (sent.sent && sent.radius == cloud.radius && sent.waiting == cloud.waiting)
          continue;
        sent.radius = cloud.radius;
        sent.waiting = cloud.waiting;
        sent.sent = true;
        cloud_syncs.push_back(CloudSync{cloud.entity_id, cloud.radius, cloud.waiting,
                                        mc::world::cloud_particle_color(cloud.contents)});
      }
      for (int32_t id : cloud_report.removed) {
        clouds_removed.push_back(id);
        g_cloud_sent.erase(id);
      }
    }
    removed.insert(removed.end(), potion_report.removed.begin(), potion_report.removed.end());
    impacts.insert(impacts.end(), potion_report.impacts.begin(), potion_report.impacts.end());
    applications.insert(applications.end(), cloud_report.applications.begin(),
                        cloud_report.applications.end());
  }

  // The broken bottles: the sound, the despawn, the effects and any cloud,
  // resolved with the potion registry lock released (spawn_effect_cloud and the
  // mob paths both take locks of their own).
  for (const mc::world::PotionImpact& impact : impacts) {
    handle_potion_impact(impact, world);
    if (impact.spawns_cloud)
      spawn_effect_cloud(impact);
    for (const mc::world::PotionApplication& application : impact.applications)
      apply_potion_application(application);
  }
  for (const mc::world::PotionApplication& application : applications)
    apply_potion_application(application);

  if (syncs.empty() && cloud_syncs.empty() && removed.empty() && clouds_removed.empty())
    return;
  std::vector<int32_t> gone = removed;
  gone.insert(gone.end(), clouds_removed.begin(), clouds_removed.end());
  std::vector<uint8_t> despawn =
      gone.empty() ? std::vector<uint8_t>() : make_remove_entity_ids(gone);
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& p : g_players) {
    for (const ProjectileSync& sync : syncs)
      write(*p.io, p.threshold,
            make_entity_position_sync(sync.entity_id, sync.x, sync.y, sync.z, sync.vx, sync.vy,
                                      sync.vz, /*on_ground=*/false));
    for (const CloudSync& sync : cloud_syncs)
      write(*p.io, p.threshold,
            make_cloud_data(sync.entity_id, sync.radius, sync.waiting, sync.color));
    if (!despawn.empty())
      write(*p.io, p.threshold, despawn);
  }
}

// ---------------------------------------------------------------------------
// TNT (Phase 3 follow-up)
// ---------------------------------------------------------------------------
//
// `TntBlock`'s priming rules, `PrimedTnt`'s fuse and `ServerExplosion`'s blast.
// The rules themselves are world/tnt.{h,cpp} — pure, and unit-tested without a
// session — and this is the entity registry, the wire (the spawn, the fuse, a
// position sync per tick, a block update per destroyed cell), the drops and the
// damage. A *mob* is hurt on the tick thread under g_mobs_mutex, exactly as a
// potion's harm is; a *player*'s health lives in PlayState::survival, which
// belongs to that player's own session thread, so the hit is queued (see
// PendingExplosionDamage) and lands in that thread's tick.
//
// The explosion runs with no TNT lock held, because a blast can prime more TNT
// (chained TNT is a short fuse, not a queued one) and each of those takes the
// registry. The file's lock order extended by this section:
// g_tnt_mutex -> g_players_mutex -> g_write_mutex, with g_mobs_mutex never
// nested inside g_tnt_mutex (and vice versa).
std::mutex g_tnt_mutex;
std::vector<mc::world::PrimedTnt> g_primed_tnt;

// The fuse last sent per primed entity, so `SynchedEntityData.set`'s "only when
// the value differs" is reproduced instead of a packet every tick of a batch.
std::unordered_map<int32_t, int32_t> g_tnt_fuse_sent;

// One queued explosion hit on a player (`ServerExplosion.hurtEntities`). The
// blast computes both halves on the tick thread: the damage, and the knockback
// vanilla hands the client in the explode packet — which this server sends as a
// set_entity_motion instead (the packet's particle and sound registries do not
// exist here; docs/PHASE3.md).
struct PendingExplosionDamage {
  int32_t player_entity_id = 0;
  int32_t tnt_entity_id = 0;
  // The player whose TNT it was, or -1: vanilla's `explosion(source, cause)`
  // chooses `player_explosion` only when both are non-null.
  int32_t owner_entity_id = -1;
  std::string owner_name;
  float damage = 0.0f;
  double push_x = 0.0, push_y = 0.0, push_z = 0.0;
};
std::mutex g_explosion_damage_mutex;
std::vector<PendingExplosionDamage> g_pending_explosion_damage;

// The simulation's own randomness, the same thread-local shape the orbs, the
// mobs and the fire use, so a session's flint and steel and the tick thread do
// not share an engine.
std::mt19937& tnt_rng() {
  static thread_local std::mt19937 rng{std::random_device{}()};
  return rng;
}
double tnt_unit() {
  return std::uniform_real_distribution<double>(0.0, 1.0)(tnt_rng());
}
// `RandomSource.nextInt(bound)`.
int tnt_int(int bound) {
  if (bound <= 0)
    return 0;
  return static_cast<int>(std::uniform_int_distribution<int>(0, bound - 1)(tnt_rng()));
}

// The block state the client draws a primed TNT as (`Blocks.TNT
// .defaultBlockState()`, i.e. `unstable=false`). Looked up once.
int32_t tnt_block_state_id() {
  static const int32_t id = [] {
    const std::optional<int32_t> found =
        mc::world::full_block_states().lookup(mc::world::BlockStateKey{"minecraft:tnt", "unstable=false"});
    return found.value_or(0);
  }();
  return id;
}

// `EntityTypeTags.REDIRECTABLE_PROJECTILE`-style pushes aside: `ServerExplosion
// .hurtEntities`' last step is `entity.push(knockback)`, which is a velocity
// change and nothing else. A mob's delta movement is ours to write; a player's
// travels as set_entity_motion (see the drain).
//
// `TntBlock.prime`: the block at (x, y, z) becomes a primed entity at the
// block's centre. `owner_entity_id` is the player whose flint and steel lit it
// (`PrimedTnt.getOwner`), or -1 for a fire or another explosion; `fuse` is 80
// for everything except a block a blast caught, which gets
// `getRandomShortFuse` instead.
//
// The caller removes the block: vanilla's three callers each do it themselves
// (flint and steel writes air, `checkBurnOut` has already consumed the block,
// and an explosion destroys it), which is why nothing here touches the world.
void prime_tnt_block(double x, double y, double z, int32_t owner_entity_id, int fuse) {
  mc::world::PrimedTnt tnt;
  tnt.entity_id = static_cast<int32_t>(g_next_entity_id.fetch_add(1));
  tnt.owner_entity_id = owner_entity_id;
  tnt.x = x;
  tnt.y = y;
  tnt.z = z;
  // `PrimedTnt`'s constructor: `nextDouble() * 2pi` into the launch.
  mc::world::primed_tnt_launch(tnt, tnt_unit() * 6.283185307179586);
  tnt.fuse = fuse;
  uint8_t uuid[16];
  invent_uuid(tnt.entity_id, 0x60, uuid);
  const std::vector<uint8_t> spawn =
      make_primed_tnt_spawn(tnt.entity_id, uuid, tnt.x, tnt.y, tnt.z, tnt.vx, tnt.vy, tnt.vz);
  const std::vector<uint8_t> data =
      make_primed_tnt_data(tnt.entity_id, tnt.fuse, tnt_block_state_id());
  {
    std::lock_guard<std::mutex> lock(g_tnt_mutex);
    g_primed_tnt.push_back(tnt);
    g_tnt_fuse_sent[tnt.entity_id] = tnt.fuse;
  }
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& p : g_players) {
    write(*p.io, p.threshold, spawn);
    write(*p.io, p.threshold, data);
  }
}

// `Entity.distanceToSqr(Vec3)` from an entity's feet position to the centre.
double explosion_distance_sqr(double x, double y, double z, double center_x, double center_y,
                              double center_z) {
  const double dx = x - center_x;
  const double dy = y - center_y;
  const double dz = z - center_z;
  return dx * dx + dy * dy + dz * dz;
}

// `ServerExplosion.getSeenPercent`'s clip: nothing solid (a Block.COLLIDER in
// vanilla) on the segment from a sample point of the entity's box to the blast
// centre. Empty for a null world, which reads as "fully exposed" — the same
// answer `eye_line_of_sight` gives with no predicate.
std::function<bool(double, double, double, double, double, double)> explosion_clip_miss(
    const std::shared_ptr<mc::world::WorldInterface>& world) {
  if (!world)
    return {};
  return [world](double from_x, double from_y, double from_z, double to_x, double to_y,
                 double to_z) {
    return mc::world::eye_line_of_sight(
        [w = world](int x, int y, int z) { return entity_block_is_solid(*w, x, y, z); }, from_x,
        from_y, from_z, to_x, to_y, to_z);
  };
}

// `ServerExplosion.MAX_DROPS_PER_COMBINED_STACK`: the cap a blast's combined
// drop stack fills to (`ItemEntity.merge(stack, input, 16)`).
constexpr int kExplosionMaxDropsPerCombinedStack = 16;

// One `ServerExplosion.StackCollector`: a combined drop stack and the position
// of the block that created it (the first one, which is where vanilla pops it).
struct ExplosionDropStack {
  mc::world::BlockPosKey pos;
  std::string item;
  int count = 0;
};

// `ServerExplosion.addOrAppendStack`. `StackCollector.tryMerge` is
// `ItemEntity.areMergable(stack, input)` — which bounds the total by the
// *input's* max stack size — followed by `ItemEntity.merge(stack, input, 16)`, so
// a collector fills to 16 and a full one sends the remainder to the next; the
// leftover opens a new collector at `pos`.
void explosion_collect_drop(std::vector<ExplosionDropStack>& stacks, const std::string& item,
                            int count, const mc::world::BlockPosKey& pos) {
  if (count <= 0)
    return;
  const mc::world::ItemRegistry& items = mc::world::ItemRegistry::instance();
  const std::optional<int32_t> id = items.id_of(item);
  // A name the registry does not carry can still be dropped; 64 is the vanilla
  // default it would have had.
  const int max_stack = id ? items.max_stack_size(*id) : 64;
  for (ExplosionDropStack& collector : stacks) {
    if (collector.item != item)
      continue; // ItemStack.isSameItemSameComponents
    if (count + collector.count > max_stack)
      continue; // ItemEntity.areMergable: the input's max stack size bounds it
    const int delta = std::min(
        std::min(max_stack, kExplosionMaxDropsPerCombinedStack) - collector.count, count);
    if (delta > 0) {
      collector.count += delta;
      count -= delta;
    }
    if (count == 0)
      return;
  }
  stacks.push_back(ExplosionDropStack{pos, item, count});
}

// One explosion, the three steps of `ServerExplosion.explode()` in order: the
// ray-cast, the entities, the blocks. The wire is a block update per destroyed
// cell and an item entity per surviving drop; the chained TNT is primed rather
// than destroyed (`TntBlock.wasExploded`).
void explode_tnt(const std::shared_ptr<mc::world::WorldInterface>& world, double center_x,
                 double center_y, double center_z, float power, int32_t tnt_entity_id,
                 int32_t owner_entity_id, const std::string& owner_name) {
  // 1. `calculateExplodedPositions`: the 1352 shell rays, then vanilla's
  //    `Util.shuffle(targetBlocks, level.random)` over the cells they marked.
  std::vector<mc::world::BlockPosKey> blown;
  if (world) {
    mc::world::ExplosionLevel level;
    level.get_block = [world](int x, int y, int z) {
      return world->get_block_state(tick_chunk_of(x), tick_chunk_of(z), tick_local_of(x), y,
                                    tick_local_of(z));
    };
    const int min_y = world->min_section_y() * 16;
    const int max_y = min_y + world->section_count() * 16 - 1;
    level.in_bounds = [min_y, max_y](int x, int y, int z) {
      return y >= min_y && y <= max_y && x >= -30000000 && x <= 30000000 && z >= -30000000 &&
             z <= 30000000;
    };
    level.next_float = tnt_unit;
    blown = mc::world::explosion_blocks(level, center_x, center_y, center_z, power);
    // `interactWithBlocks` shuffles the target list before it walks it, so the
    // cell a combined drop stack pops from is random rather than the lowest
    // coordinate. The shuffle draws from the same stream the rays did, and
    // after them, exactly as `level.random` is consumed in vanilla.
    mc::world::explosion_shuffle(blown, tnt_int);
  }

  // 2. `hurtEntities`. The reach is the two-radius cube around the centre, and
  //    the exposure sample is the module's `explosion_seen_percent`.
  if (power >= 1.0e-5f) {
    const double double_radius = power * 2.0;
    const auto clip_miss = explosion_clip_miss(world);
    const double min_x = center_x - double_radius - 1.0;
    const double max_x = center_x + double_radius + 1.0;
    const double min_y = center_y - double_radius - 1.0;
    const double max_y = center_y + double_radius + 1.0;
    const double min_z = center_z - double_radius - 1.0;
    const double max_z = center_z + double_radius + 1.0;

    // The players, queued for their own session threads. `getEyePosition` is
    // the push's origin, the feet position the distance. A creative or
    // spectator player is skipped the way `Player.isSpectator` and the flying
    // creative case are: vanilla still pushes them, so the push is queued
    // either way and the damage sink is what refuses it.
    {
      std::lock_guard<std::mutex> lock(g_players_mutex);
      for (const Player& p : g_players) {
        if (p.dead)
          continue;
        if (p.x < min_x || p.x > max_x || p.y < min_y || p.y > max_y || p.z < min_z || p.z > max_z)
          continue;
        const double dist_sqr = explosion_distance_sqr(p.x, p.y, p.z, center_x, center_y, center_z);
        if (std::sqrt(dist_sqr) / double_radius > 1.0)
          continue;
        const double eye_y = p.y + 1.62;
        const float exposure = mc::world::explosion_seen_percent(
            p.x - 0.3, p.y, p.z - 0.3, p.x + 0.3, p.y + 1.8, p.z + 0.3, center_x, center_y,
            center_z, clip_miss);
        const mc::world::ExplosionPush push = mc::world::explosion_knockback(
            center_x, center_y, center_z, p.x, eye_y, p.z, dist_sqr, power, exposure,
            /*knockback_resistance=*/0.0);
        PendingExplosionDamage pending;
        pending.player_entity_id = p.entity_id;
        pending.tnt_entity_id = tnt_entity_id;
        pending.owner_entity_id = owner_entity_id;
        pending.owner_name = owner_name;
        pending.damage = mc::world::explosion_entity_damage(power, dist_sqr, exposure);
        pending.push_x = push.x;
        pending.push_y = push.y;
        pending.push_z = push.z;
        std::lock_guard<std::mutex> damage_lock(g_explosion_damage_mutex);
        g_pending_explosion_damage.push_back(std::move(pending));
      }
    }

    // The primed TNT the blast reaches. `PrimedTnt.hurtServer` is `false` — it
    // is the one entity here nothing can hurt — but `Entity.push` still applies,
    // so a blast shoves the TNT beside it off its block. Its own origin is its
    // position (`getEntityDamageAmount`'s `entity instanceof PrimedTnt ?
    // entity.position() : entity.getEyePosition()`), and the push is applied
    // outside the mob lock, since g_tnt_mutex never nests inside g_mobs_mutex.
    {
      std::lock_guard<std::mutex> lock(g_tnt_mutex);
      for (mc::world::PrimedTnt& other : g_primed_tnt) {
        if (other.entity_id == tnt_entity_id)
          continue;
        const double dist_sqr =
            explosion_distance_sqr(other.x, other.y, other.z, center_x, center_y, center_z);
        if (std::sqrt(dist_sqr) / double_radius > 1.0)
          continue;
        const float exposure = mc::world::explosion_seen_percent(
            other.x - mc::world::kPrimedTntHalfWidth, other.y,
            other.z - mc::world::kPrimedTntHalfWidth, other.x + mc::world::kPrimedTntHalfWidth,
            other.y + mc::world::kPrimedTntHeight, other.z + mc::world::kPrimedTntHalfWidth,
            center_x, center_y, center_z, clip_miss);
        const mc::world::ExplosionPush push = mc::world::explosion_knockback(
            center_x, center_y, center_z, other.x, other.y, other.z, dist_sqr, power, exposure,
            /*knockback_resistance=*/0.0);
        other.vx += push.x;
        other.vy += push.y;
        other.vz += push.z;
      }
    }

    // The mobs, on this thread. A mob's death is not resolved here: it belongs
    // to the world tick, exactly as a sword kill's does.
    std::vector<std::vector<uint8_t>> packets;
    {
      std::lock_guard<std::mutex> lock(g_mobs_mutex);
      for (mc::world::Mob& mob : g_mobs) {
        if (mob.type == nullptr || !mob.is_alive())
          continue;
        if (mob.x < min_x || mob.x > max_x || mob.y < min_y || mob.y > max_y || mob.z < min_z ||
            mob.z > max_z)
          continue;
        const double dist_sqr = explosion_distance_sqr(mob.x, mob.y, mob.z, center_x, center_y,
                                                       center_z);
        if (std::sqrt(dist_sqr) / double_radius > 1.0)
          continue;
        const double half = mob.half_width();
        const double height = mob.body_height();
        const float exposure = mc::world::explosion_seen_percent(
            mob.x - half, mob.y, mob.z - half, mob.x + half, mob.y + height, mob.z + half,
            center_x, center_y, center_z, clip_miss);
        // `LivingEntity.hurtServer(level, damageSource, getEntityDamageAmount(...))
        // with no knockback of its own: the blast's push is applied below, the
        // way `Entity.push` does it.
        const mc::world::MobHurtResult result = mc::world::hurt_mob(
            mob, mc::world::explosion_entity_damage(power, dist_sqr, exposure), owner_entity_id,
            owner_name, /*knockback=*/0.0, 0.0, 0.0, /*bypasses_armor=*/false);
        const mc::world::ExplosionPush push = mc::world::explosion_knockback(
            center_x, center_y, center_z, mob.x, mc::world::mob_eye_y(mob), mob.z, dist_sqr, power,
            exposure, /*knockback_resistance=*/0.0);
        mob.vx += push.x;
        mob.vy += push.y;
        mob.vz += push.z;
        mob.on_ground = false;
        if (!result.accepted)
          continue;
        packets.push_back(make_hurt_animation(mob.entity_id, 0.0f));
        packets.push_back(make_mob_health(mob.entity_id, mob.health));
      }
    }
    if (!packets.empty()) {
      std::lock_guard<std::mutex> lock(g_players_mutex);
      for (const auto& p : g_players)
        for (const auto& payload : packets)
          write(*p.io, p.threshold, payload);
    }
  }

  // 3. The blocks. `interactWithBlocks` destroys every marked cell (the air
  //    cells the ray also marked are skipped here — there is nothing to break
  //    or to drop), `TntBlock.wasExploded` primes a caught block instead, and
  //    `ApplyExplosionDecay` thins every dropped stack.
  //
  //    The drops are *collected* first and popped at the end, which is what
  //    combines same-item drops from different cells into 16-capped stacks
  //    (`ServerExplosion.StackCollector`). Spawning each cell's drops on the
  //    spot — what this did before — left a blast over a field of stone with one
  //    item entity per block rather than one per sixteen.
  if (!world)
    return;
  std::vector<mc::world::BlockPosKey> chained;
  std::vector<ExplosionDropStack> stacks;
  const mc::world::RandomTickLevel tick_level = random_tick_level_for(world);
  for (const mc::world::BlockPosKey& pos : blown) {
    const mc::world::BlockStateKey state = world->get_block_state(
        tick_chunk_of(pos.x), tick_chunk_of(pos.z), tick_local_of(pos.x), pos.y,
        tick_local_of(pos.z));
    if (state.name == "minecraft:air" || state.name == "minecraft:cave_air" ||
        state.name == "minecraft:void_air")
      continue; // nothing there, and nothing to drop
    const bool tnt_block = state.name == "minecraft:tnt";
    // `dropFromExplosion` is false for TNT (and only TNT here), so a chained
    // block yields nothing to drop.
    if (!tnt_block) {
      for (const mc::world::BlockDrop& drop : mc::world::resolve_block_drops(state, "")) {
        const int kept = mc::world::explosion_drop_count(drop.count, power, tnt_unit);
        if (kept > 0)
          explosion_collect_drop(stacks, drop.item, kept, pos);
      }
    }
    world->set_block_state(tick_chunk_of(pos.x), tick_chunk_of(pos.z), tick_local_of(pos.x),
                           pos.y, tick_local_of(pos.z), mc::world::BlockStateKey{"minecraft:air", ""});
    broadcast_block_update(pos.x, pos.y, pos.z, air_state_id());
    // The neighbour half of that write (`ServerExplosion` destroys through
    // `Level.setBlock(..., 3)`): a trunk a blast takes out stops anchoring its
    // canopy, so the leaves around this cell learn about it here and start their
    // own countdown. The level is the loop's, built once rather than per cell.
    mc::world::leaves_notify_neighbours_of_change(tick_level, pos.x, pos.y, pos.z,
                                                  mc::world::BlockStateKey{"minecraft:air", ""});
    if (tnt_block)
      chained.push_back(pos);
  }
  // `for (StackCollector stack : stacks) Block.popResource(level, stack.pos, stack.stack)`.
  for (const ExplosionDropStack& stack : stacks)
    spawn_item_drop(stack.pos.x, stack.pos.y, stack.pos.z,
                    mc::world::BlockDrop{stack.item, stack.count});
  // The chained blasts, primed after the destruction so the new entities land in
  // a world that has already been rearranged. `TntBlock.wasExploded` gives each
  // a `getRandomShortFuse` instead of the full 80, and the owner is the blast's
  // own indirect source.
  for (const mc::world::BlockPosKey& pos : chained) {
    const int short_fuse = mc::world::primed_tnt_short_fuse(mc::world::kPrimedTntFuse,
                                                            tnt_int(20));
    prime_tnt_block(pos.x + 0.5, pos.y, pos.z + 0.5, owner_entity_id, short_fuse);
  }
}

// One tick of every primed TNT: `PrimedTnt.tick` (gravity, the collide-and-slide
// move, the drag, the fuse) and, for any that reached zero, the discard and the
// explosion. The batch runs with the registry lock held only for the simulation
// — the fan-out and the blasts take it again on their own.
struct TntSync {
  int32_t entity_id = 0;
  double x = 0.0, y = 0.0, z = 0.0, vx = 0.0, vy = 0.0, vz = 0.0;
  bool on_ground = false;
};
struct TntFuseSync {
  int32_t entity_id = 0;
  int32_t fuse = 0;
};

void tick_primed_tnt_world(int64_t delta_ticks,
                           const std::shared_ptr<mc::world::WorldInterface>& world) {
  constexpr int64_t kMaxTntCatchUpTicks = 20; // one second, like the orb clock
  if (delta_ticks > kMaxTntCatchUpTicks)
    delta_ticks = kMaxTntCatchUpTicks;
  if (delta_ticks <= 0)
    return;
  std::vector<mc::world::PrimedTnt> blasts;
  std::vector<TntSync> syncs;
  std::vector<TntFuseSync> fuses;
  {
    std::lock_guard<std::mutex> lock(g_tnt_mutex);
    if (g_primed_tnt.empty())
      return;
    mc::world::TntEnvironment env;
    if (world)
      env.is_solid = [world](int x, int y, int z) {
        return entity_block_is_solid(*world, x, y, z);
      };
    env.unit_random = tnt_unit;
    std::vector<mc::world::PrimedTnt> alive;
    alive.reserve(g_primed_tnt.size());
    for (mc::world::PrimedTnt tnt : g_primed_tnt) {
      bool fired = false;
      for (int64_t i = 0; i < delta_ticks; ++i)
        if (mc::world::tick_primed_tnt(tnt, env)) {
          fired = true;
          break;
        }
      if (fired) {
        blasts.push_back(tnt);
        g_tnt_fuse_sent.erase(tnt.entity_id);
        continue;
      }
      TntSync sync;
      sync.entity_id = tnt.entity_id;
      sync.x = tnt.x;
      sync.y = tnt.y;
      sync.z = tnt.z;
      sync.vx = tnt.vx;
      sync.vy = tnt.vy;
      sync.vz = tnt.vz;
      sync.on_ground = false;
      syncs.push_back(sync);
      const auto sent = g_tnt_fuse_sent.find(tnt.entity_id);
      if (sent == g_tnt_fuse_sent.end() || sent->second != tnt.fuse) {
        g_tnt_fuse_sent[tnt.entity_id] = tnt.fuse;
        fuses.push_back(TntFuseSync{tnt.entity_id, tnt.fuse});
      }
      alive.push_back(tnt);
    }
    g_primed_tnt = std::move(alive);
  }

  {
    std::vector<int32_t> gone;
    gone.reserve(blasts.size());
    for (const mc::world::PrimedTnt& tnt : blasts)
      gone.push_back(tnt.entity_id);
    // A bomb's discard is `Entity.discard` (remove_entities), then the blast:
    // the block updates that follow must not race the corpse.
    const std::vector<uint8_t> despawn =
        gone.empty() ? std::vector<uint8_t>() : make_remove_entity_ids(gone);
    std::lock_guard<std::mutex> lock(g_players_mutex);
    for (const auto& p : g_players) {
      for (const TntSync& s : syncs)
        write(*p.io, p.threshold,
              make_entity_position_sync(s.entity_id, s.x, s.y, s.z, s.vx, s.vy, s.vz,
                                        s.on_ground));
      for (const TntFuseSync& f : fuses)
        write(*p.io, p.threshold,
              make_primed_tnt_data(f.entity_id, f.fuse, 0, /*with_block_state=*/false));
      if (!despawn.empty())
        write(*p.io, p.threshold, despawn);
    }
  }

  for (const mc::world::PrimedTnt& tnt : blasts) {
    const std::string owner_name = player_name_for_entity(tnt.owner_entity_id);
    // `PrimedTnt.explode`: `getY(0.0625)` is the centre of the 0.98-high cube.
    explode_tnt(world, tnt.x, tnt.y + 0.0625 * mc::world::kPrimedTntHeight, tnt.z,
                mc::world::kTntExplosionPower, tnt.entity_id,
                owner_name.empty() ? -1 : tnt.owner_entity_id, owner_name);
  }
}

// Tells a joining client about the TNT already fizzing in the world, the way
// ServerEntity.sendPairingData pairs a new viewer with the entities around it —
// at the fuse it has left, not at 80.
void send_live_tnt(PlayState& st) {
  std::lock_guard<std::mutex> lock(g_tnt_mutex);
  for (const mc::world::PrimedTnt& tnt : g_primed_tnt) {
    uint8_t uuid[16];
    invent_uuid(tnt.entity_id, 0x60, uuid);
    write(*st.io, st.threshold,
          make_primed_tnt_spawn(tnt.entity_id, uuid, tnt.x, tnt.y, tnt.z, tnt.vx, tnt.vy,
                                tnt.vz));
    write(*st.io, st.threshold,
          make_primed_tnt_data(tnt.entity_id, tnt.fuse, tnt_block_state_id()));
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

// Defined with the rest of the player-state readers below; the block handlers need
// the eye position for their range checks and are defined before it.
void player_position(const PlayState& st, double* x, double* y, double* z);
// Likewise, for the handlers whose vanilla body is gated on the game mode (the
// creative-only slot write).
uint8_t current_gamemode(const PlayState& st);

// Player.getEyeY: where a range check measures from — the feet position plus the
// standing eye height (PLAYER_DIMENSIONS eyeHeight 1.62).
void player_eye_position(const PlayState& st, double* x, double* y, double* z) {
  player_position(st, x, y, z);
  *y += 1.62;
}

// Player.isWithinBlockInteractionRange(pos, 1.0), which *both* block paths check
// first: `ServerGamePacketListenerImpl.handleUseItemOn` before it opens a menu or
// places anything, and `ServerPlayerGameMode.handleBlockBreakAction` before it
// starts, aborts or finishes a dig. A refused packet is acknowledged like any
// other (vanilla acks the sequence either way) and changes nothing.
bool block_in_reach(const PlayState& st, int bx, int by, int bz,
                    double buffer = mc::world::kBlockInteractionBuffer) {
  double ex = 0.0, ey = 0.0, ez = 0.0;
  player_eye_position(st, &ex, &ey, &ez);
  return mc::world::block_within_interaction_range(bx, by, bz, ex, ey, ez, buffer);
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

  // ServerPlayerGameMode.handleBlockBreakAction's first line: the block has to be
  // inside the player's block interaction range. It applies to the three dig
  // actions (the drop and release ones below carry a meaningless position).
  if (action <= 2 && !block_in_reach(st, x, y, z)) {
    log::debug(st.name, " dig refused: (", x, ", ", y, ", ", z, ") is out of reach");
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
    return;
  }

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
    // The neighbour half of that write (`Level.setBlock(..., 3)`): with no
    // general neighbour-update pass, a leaf next to the block that just went away
    // learns about it here and schedules its own distance update — which is how a
    // chopped trunk's canopy starts coming down (world/leaves.h).
    mc::world::leaves_notify_neighbours_of_change(
        random_tick_level_for(st.settings->world), bx, by, bz,
        mc::world::BlockStateKey{"minecraft:air", ""});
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
    // Block.playerDestroy charges the food bar for the swing (0.005 a block, so
    // 800 blocks is one food point) — for every game mode, including creative.
    mc::world::add_exhaustion(st.survival, 0.005f);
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
  // The item resolves to the block it is an item *of* (world/block_items.h):
  // `minecraft:wheat_seeds` places `minecraft:wheat`, `minecraft:carrot` places
  // `minecraft:carrots`, and the item named `minecraft:wheat` places nothing.
  const std::string_view block_name = mc::world::block_item_block(item);
  if (block_name.empty())
    return false;
  // A leaf placed by a player is PERSISTENT: it is a decoration, not a canopy,
  // so `LeavesBlock.getStateForPlacement` sets the flag and the leaf then takes
  // its distance from the wood around it and never decays (world/leaves.h). The
  // default state's `persistent=false, distance=7` would otherwise start
  // decaying the moment it landed.
  if (s.world && mc::world::leaves_is_leaves(block_name)) {
    out->key =
        mc::world::leaves_placement_state(random_tick_level_for(s.world), block_name, px, py, pz);
    if (auto id = mc::world::full_block_states().lookup(out->key))
      out->id = *id;
    return true;
  }
  auto def = mc::world::default_block_state(std::string(block_name));
  if (!def)
    return false;
  out->key = def->key;
  out->id = def->id;
  // `LiquidBlockContainer` placement preserves a fluid already occupying the
  // target. Every generated waterloggable default carries waterlogged=false;
  // flip it before resolving the network id, not only for chests.
  if (world_block_at(s, px, py, pz).name == "minecraft:water" &&
      mc::world::block_property(out->key.properties, "waterlogged") == "false") {
    out->key.properties = mc::world::with_property(out->key.properties, "waterlogged", "true");
    if (auto waterlogged_id = mc::world::full_block_states().lookup(out->key))
      out->id = *waterlogged_id;
  }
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
    // Compared against the *block* the item places, not the item's own name:
    // every item in this family shares its name with its block today, but
    // `minecraft:wheat_seeds` already shows the two can diverge.
    if (nb.name != block_name || !mc::world::chest_type_is(nb.properties, "single"))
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
  if (nb.name == block_name && mc::world::chest_type_is(nb.properties, "single") &&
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

  // ServerGamePacketListenerImpl.handleUseItemOn's two sanity checks, in its own
  // order (line 1316 then 1320), both before anything is opened or placed: the
  // block has to be inside the player's block interaction range
  // (`isWithinBlockInteractionRange(pos, 1.0)`), and the cursor has to sit on the
  // block it claims to have hit (the per-axis `|location - atCenterOf(pos)| <
  // 1.0000001` at line 1321, which is what stops a client from naming a block on
  // the other side of the world). Both refusals still ack the sequence: vanilla
  // calls `ackBlockChangesUpTo` *before* either check, so a client's pending
  // prediction is always answered rather than left to hang.
  if (!block_in_reach(st, bx, by, bz)) {
    log::debug(st.name, " placement refused: (", bx, ", ", by, ", ", bz, ") is out of reach");
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
    return;
  }
  if (!mc::world::cursor_within_block(cursor_x, cursor_y, cursor_z)) {
    log::debug(st.name, " placement refused: cursor (", cursor_x, ", ", cursor_y, ", ",
               cursor_z, ") is not on ", bx, ", ", by, ", ", bz);
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
    return;
  }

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
    if (target.name == "minecraft:stonecutter") {
      open_stonecutter_window(st, bx, by, bz);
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
  }
  if (!st.settings->world) {
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
    return;
  }
  // `FlintAndSteelItem.useOn`, which is not a block placement at all: it lights
  // the block it clicked when that block can be lit, and otherwise puts *fire*
  // in the cell past the face — and either way it wears the flint and steel out
  // by one rather than consuming it. It sits above the placement path because
  // flint and steel is not a placeable block and would be refused there, and it
  // reads the *hand the client used* rather than `placement_source_slot` below
  // because that helper only ever returns a slot holding a block item — which
  // flint and steel is not.
  const int use_slot = hand == 1 ? mc::world::kOffhandSlot : st.held_slot;
  const std::string use_item = item_name_of(st.inventory.get(use_slot));
  if (use_item == "minecraft:flint_and_steel") {
    mc::world::WorldInterface& world = *st.settings->world;
    auto floor_div16 = [](int v) -> int { return v >= 0 ? v / 16 : (v - 15) / 16; };
    auto local_coord = [](int v) -> int {
      return static_cast<int>(static_cast<unsigned>(v) & 0xFU);
    };
    const mc::world::BlockStateKey clicked =
        world.get_block_state(floor_div16(bx), floor_div16(bz), local_coord(bx), by,
                              local_coord(bz));
    // `TntBlock.useItemOn`: flint and steel (or a fire charge) on TNT primes it
    // and takes the block away, wearing the item by one — this is checked
    // *before* the lit/fire branches, because a TNT block is neither of them.
    // The client's predictor has already put air there, and the block update is
    // what tells every other viewer.
    if (clicked.name == "minecraft:tnt") {
      prime_tnt_block(static_cast<double>(bx) + 0.5, static_cast<double>(by),
                      static_cast<double>(bz) + 0.5, current_entity_id(st),
                      mc::world::kPrimedTntFuse);
      world.set_block_state(floor_div16(bx), floor_div16(bz), local_coord(bx), by,
                            local_coord(bz), mc::world::BlockStateKey{"minecraft:air", ""});
      broadcast_block_update(bx, by, bz, air_state_id());
      if (cur_gm != 1) {
        damage_item_at(st, use_slot);
        sync_slot(st, use_slot);
      }
      log::info(st.name, " primed TNT at (", bx, ", ", by, ", ", bz, ")");
      write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
      return;
    }
    // A campfire or a candle lights in place (`state.setValue(LIT, true)`);
    // nothing else here can be lit, so the fire branch is next. Vanilla plays
    // the strike sound either way, which this server has no packet for.
    if (mc::world::fire_can_light(clicked)) {
      const mc::world::BlockStateKey lit = mc::world::fire_lit_state(clicked);
      if (auto id = mc::world::full_block_states().lookup(lit)) {
        world.set_block_state(floor_div16(bx), floor_div16(bz), local_coord(bx), by,
                              local_coord(bz), lit);
        broadcast_block_update(bx, by, bz, *id);
        if (cur_gm != 1) {
          damage_item_at(st, use_slot);
          sync_slot(st, use_slot);
        }
      }
      write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
      return;
    }
    const mc::world::FireWorld fire = fire_world_for(world);
    if (mc::world::fire_can_be_placed_at(fire, px, py, pz)) {
      const mc::world::BlockStateKey state = mc::world::fire_placement_state(fire, px, py, pz);
      if (auto id = mc::world::full_block_states().lookup(state)) {
        world.set_block_state(floor_div16(px), floor_div16(pz), local_coord(px), py,
                              local_coord(pz), state);
        broadcast_block_update(px, py, pz, *id);
        // `FireBlock.onPlace`: the fire starts its own clock, 30 + nextInt(10)
        // ticks out. Soul fire never schedules itself, so it is left inert.
        if (state.name == mc::world::kFireBlock)
          schedule_new_fire(px, py, pz);
        if (cur_gm != 1) {
          damage_item_at(st, use_slot);
          sync_slot(st, use_slot);
        }
      }
    }
    else {
      // Neither the clicked block can be lit nor the cell past its face take a
      // fire. Vanilla answers `InteractionResult.FAIL` here, silently.
      log::debug(st.name, " flint and steel: ", clicked.name, " at (", bx, ",", by, ",", bz,
                 ") cannot be lit and no fire can go at (", px, ",", py, ",", pz, ")");
    }
    // `InteractionResult.FAIL` still acknowledges, or the client's predictor
    // stalls on a click that placed nothing.
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
    return;
  }
  // The block comes from the stack in the hand the client used (or the other
  // hand, when that one cannot place) — not from a global "held item" string.
  // Non-block items cannot be placed, and in creative the stack is not consumed.
  const int src_slot = placement_source_slot(st, hand);
  if (src_slot < 0) {
    write(*st.io, st.threshold, make_block_changed_ack(static_cast<int32_t>(sequence)));
    return;
  }
  const std::string place_item = item_name_of(st.inventory.get(src_slot));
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
  if (key.name == "minecraft:water" || key.name == "minecraft:lava")
    schedule_fluid_tick(px, py, pz, mc::world::fluid_state_of(key).kind,
                        mc::world::fluid_tick_delay(mc::world::fluid_state_of(key).kind));
  // The neighbour half of that write (`BlockItem.place` lands a block through
  // `Level.setBlock(..., 3)`): a log placed beside a canopy is a new anchor, so
  // the leaves around it re-derive their distance instead of decaying on their
  // next random tick (world/leaves.h).
  mc::world::leaves_notify_neighbours_of_change(random_tick_level_for(st.settings->world), px, py,
                                               pz, key);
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
    // A stonecutter has one input slot at menu 0. Touching the *craft grid*
    // numbers here would be worse than useless: they name the result and the
    // first three player slots in this menu, so the client would be told about
    // slots that did not move while the one that did (the input) stayed stale.
    if (st.stonecutter()) {
      touch_menu(mc::world::kStonecutterInputSlot);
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
  if (st.stonecutter() && ref.inv == &st.stonecutter_input)
    return mc::world::is_stonecutter_input(stack.item);
  // The furnace family's two restricted slots (milestone E): the output takes
  // nothing (FurnaceResultSlot.mayPlace is false) and the fuel slot takes only
  // a fuel or a bucket (FurnaceFuelSlot + canPlaceItem(1) — a plain bucket is
  // allowed only while the slot does not already hold one, so a lava-bucket
  // cycle never destroys the bucket).
  if (st.open.container && st.open.container->is_cooking() &&
      ref.inv == &st.open.container->inventory) {
    if (ref.index == mc::world::kFurnaceResultSlot)
      return false;
    if (ref.index == mc::world::kFurnaceFuelSlot) {
      const bool slot_holds_bucket =
          mc::world::is_bucket_item(st.open.container->inventory.get(mc::world::kFurnaceFuelSlot).item);
      return mc::world::is_fuel(stack.item) ||
             (mc::world::is_bucket_item(stack.item) && !slot_holds_bucket);
    }
  }
  // The brewing stand's three slot kinds (milestone G follow-up). A bottle slot
  // takes the three potions and a plain glass bottle (BrewingStandMenu
  // .PotionSlot, which is how a bottle is put in to be filled), the ingredient
  // slot only what a mix names, and the fuel slot only the brewing fuel tag.
  if (st.open.container && st.open.container->is_brewing() &&
      ref.inv == &st.open.container->inventory) {
    if (ref.index < mc::world::kBrewingBottleSlots)
      return mc::world::brewing_is_bottle_slot_item(stack.item);
    if (ref.index == mc::world::kBrewingIngredientSlot)
      return mc::world::brewing_is_ingredient(stack.item);
    if (ref.index == mc::world::kBrewingFuelSlot)
      return mc::world::brewing_is_fuel(stack.item);
  }
  return true;
}

// Vanilla keeps `mayPlace` and `getMaxStackSize` on the same Slot object; this
// server's SlotRef is only a place in a menu, so the cap is a second function of
// the menu.
//
// Only one slot in the menus we model caps below its item's own stack limit: a
// brewing stand's bottle slots, which are `PotionSlot`s and report 1
// (BrewingStandMenu.PotionSlot.getMaxStackSize). That is observable, not
// cosmetic — a glass bottle stacks to 64, and without the cap the server would
// let a click put 64 of them in one slot while the client, which caps it at 1,
// predicts one and then disagrees about what the slot holds on the next
// revision check.
int menu_slot_capacity(const PlayState& st, const SlotRef& ref, int32_t item) {
  if (st.open.container && st.open.container->is_brewing() &&
      ref.inv == &st.open.container->inventory && ref.index < mc::world::kBrewingBottleSlots)
    return 1;
  return mc::world::ItemRegistry::instance().max_stack_size(item);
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
    // A menu's *own* slots keep their own numbering — the craft result, the
    // grid, a smithing table's three inputs and a stonecutter's input are the
    // leading slots of their menus. Only a player-inventory slot is translated
    // through the open window's layout.
    //
    // Running the menu's own slots through that translation is not a near miss:
    // `st.smith_inputs` index 0 and `st.stonecutter_input` index 0 are inventory
    // 0, which is *hotbar 0*, so the client would be told that hotbar 0 changed
    // (a re-send of an unchanged stack) while the input slot it really moved was
    // never re-stated — the client would keep showing the item the player just
    // took out.
    if (ref.inv == &st.craft_result)
      touch_menu(menu_result_slot(st));
    else if (ref.inv == &st.craft2x2 || ref.inv == &st.craft3x3)
      touch_menu(mc::world::kMenuCraftFirstSlot + ref.index);
    else if (ref.inv == &st.smith_inputs)
      touch_menu(ref.index);
    else if (ref.inv == &st.stonecutter_input)
      touch_menu(mc::world::kStonecutterInputSlot);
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
        // `carried.split(slot.getMaxStackSize())`: a slot that caps below the
        // item's own stack limit (a brewing stand's bottle slots) takes that
        // many and leaves the rest on the cursor.
        const int room = menu_slot_capacity(st, here, st.cursor.item);
        if (st.cursor.count > room) {
          mc::world::ItemStack placed = st.cursor;
          placed.count = room;
          here.inv->set(here.index, placed);
          st.cursor.count -= room;
        } else {
          here.inv->set(here.index, st.cursor);
          st.cursor.clear();
        }
      } else if (stack.can_merge_with(st.cursor)) {
        if (!menu_slot_accepts(st, here, st.cursor))
          return;
        const int move =
            std::min(menu_slot_capacity(st, here, stack.item) - stack.count, st.cursor.count);
        if (move <= 0)
          return; // the slot is full at its own cap, not the item's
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
      } else if (stack.can_merge_with(st.cursor) &&
                 stack.count < menu_slot_capacity(st, here, stack.item)) {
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
    if (st.open.container && st.open.container->is_brewing()) {
      // BrewingStandMenu.quickMoveStack. A stand slot goes to the player's
      // storage. An inventory item goes to the one stand slot that accepts it —
      // the fuel slot first, then the ingredient slot (a fuel that is also an
      // ingredient, blaze powder, fills both), then a bottle slot — and only a
      // stack no stand slot takes shuffles main <-> hotbar, which is what the
      // nested conditionals in vanilla amount to.
      mc::world::Inventory& stand = st.open.container->inventory;
      if (here.inv != &st.inventory) {
        remaining = move_to_player_storage(st, stack);
      } else if (mc::world::brewing_is_fuel(stack.item)) {
        remaining = stand.add_in_range(mc::world::kBrewingFuelSlot, 1, stack);
        if (remaining > 0) {
          mc::world::ItemStack rest = stack;
          rest.count = remaining;
          remaining = stand.add_in_range(mc::world::kBrewingIngredientSlot, 1, rest);
        }
      } else if (mc::world::brewing_is_ingredient(stack.item)) {
        remaining = stand.add_in_range(mc::world::kBrewingIngredientSlot, 1, stack);
      } else if (mc::world::brewing_is_bottle_slot_item(stack.item)) {
        // A bottle slot holds exactly one item (PotionSlot.getMaxStackSize), so
        // each empty slot takes one and a stack of glass bottles fills up to
        // three of them rather than all 64 into the first.
        for (int s = 0; s < mc::world::kBrewingBottleSlots && remaining > 0; ++s) {
          if (!stand.get(s).empty())
            continue; // a slot that already holds one is at its cap: no merge
          mc::world::ItemStack one = stack;
          one.count = 1;
          stand.set(s, one);
          remaining -= 1;
        }
      } else {
        remaining =
            here.index < mc::world::kMainFirstSlot
                ? st.inventory.add_in_range(mc::world::kMainFirstSlot, mc::world::kMainSlots, stack)
                : st.inventory.add_in_range(mc::world::kHotbarFirstSlot, mc::world::kHotbarSlots,
                                            stack);
      }
    } else if (st.open.container) {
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
    // `Slot.safeClone` hands out `slot.getMaxStackSize()`, so a middle-clicked
    // bottle slot gives one bottle rather than a full stack of glass bottles.
    stack.count = menu_slot_capacity(st, here, stack.item);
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

// Defined with the rest of the survival/equipment code below; a click that
// touches an armour slot has to push the new numbers immediately.
void send_player_attributes(PlayState& st);
void broadcast_equipment(PlayState& st);
void push_armor_change(PlayState& st);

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
  if (state_id != static_cast<uint32_t>(st.state_id_value()) || carried.item != st.cursor.item ||
      carried.count != st.cursor.count) {
    log::debug("window: stale click from ", st.name, " (state ", state_id, " vs ", st.state_id_value(),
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
  // A take from a cooking container's output slot has to pay the craft it held
  // (FurnaceResultSlot.onTake). The output is an ordinary container slot rather
  // than a derived result, so the signal is "its count went down" — which is
  // exactly what every taking click mode (pickup, quick-move, swap, throw) does
  // and what CLONE (middle-click) does not, so it needs no per-mode list.
  mc::world::BlockContainer* cooking_container =
      (st.open.container && st.open.container->is_cooking()) ? st.open.container.get() : nullptr;
  const int cooking_output_before =
      cooking_container ? cooking_container->inventory.get(mc::world::kFurnaceResultSlot).count : 0;
  apply_window_click(
      st, slot, button, static_cast<int>(click_type), creative, &changed_slots,
      &full_resync); // Anything that can move items in or out of the craft area re-derives the
  // result slot, the way vanilla's slotsChanged -> slotChangedCraftingGrid does.
  // Slot 0 is then part of the same update batch. A full resync does not name
  // the slots it touched, so the grid may have gained an ingredient without any
  // craft-area slot being listed (a shift-click auto-filling it, or an
  // unhandled click type) — re-derive unconditionally in that case.
  if (cooking_container && cooking_container->inventory.get(mc::world::kFurnaceResultSlot).count <
                               cooking_output_before)
    award_cooking_experience(st, *cooking_container);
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
  // Equipping (or taking off) a piece changes two things the slot list cannot
  // express: the `minecraft:armor` attribute modifiers the client draws its
  // armour bar from, and what the other players see. LivingEntity does this
  // from detectEquipmentUpdates on every tick; here it is after the click that
  // moved the piece.
  push_armor_change(st);
  send_cursor_item(st);
}

// ---- recipe book (Phase 3 milestone D2) ------------------------------------

// place_ghost_recipe (0x3f): [varint container id][RecipeDisplay]. Vanilla
// sends it when a book click could not be placed; the client draws the recipe's
// ingredients as ghosts in the grid (RecipeBookComponent.setupGhostRecipe) so
// the player can see what is missing.
bool send_place_ghost_recipe(PlayState& st, const mc::world::RecipeBookDisplay& display) {
  mc::net::Writer w;
  w.varint(kPlayPlaceGhostRecipeId);
  mc::world::write_place_ghost_recipe(w, current_window_id(st), display);
  return write(*st.io, st.threshold, std::move(w).take());
}

// The crafting displays go into a grid (the player menu's 2x2 or a crafting
// table's 3x3) and a furnace display into a cooking menu's input slot: both are
// RecipeBookMenus, which is what `handlePlacement` is reached through. A
// stonecutter or smithing display belongs to a menu that is *not* a
// RecipeBookMenu (no book, no placement), so it is never placeable.
bool placeable_in_grid(const mc::world::RecipeBookDisplay& display) {
  return display.kind == mc::world::DisplayKind::CraftingShaped ||
         display.kind == mc::world::DisplayKind::CraftingShapeless;
}

bool placeable_in_furnace(const mc::world::RecipeBookDisplay& display) {
  return display.kind == mc::world::DisplayKind::Furnace;
}

// craft_recipe_request (0x27, wiki "Place Recipe"):
// [varint window id][varint RecipeDisplayId][u8 use max items]. The id indexes
// the list this server sent in recipe_book_add. The window has to be the menu
// the client is looking at — the two checks
// ServerGamePacketListenerImpl.handlePlaceRecipe makes before it hands off to
// ServerPlaceRecipe.
void handle_place_recipe(PlayState& st, mc::net::Reader& r) {
  uint32_t window = 0, display_id = 0;
  uint8_t use_max_items = 0;
  if (!r.varint(&window) || !r.varint(&display_id) || !r.u8(&use_max_items))
    return;
  // The player menu's 2x2 and a crafting table's 3x3 are the crafting menus
  // (RecipeBookMenu); a smithing table's inputs and a stonecutter's input are
  // not grids, so a book click must not be poured into them.
  if (st.smithing_table() || st.stonecutter())
    return;
  if (static_cast<int>(window) != current_window_id(st))
    return;
  const mc::world::RecipeBookDisplay* display =
      mc::world::recipe_book_display(static_cast<int32_t>(display_id));
  if (!display)
    return;
  // A furnace, blast furnace or smoker has a book of its own, and its
  // AbstractFurnaceMenu is a RecipeBookMenu: clicking a smelting entry fills
  // the *input* slot (and clears the goods already sitting in the output).
  const bool cooking_menu = st.open.container && st.open.container->is_cooking();
  if (cooking_menu) {
    if (!placeable_in_furnace(*display))
      return;
  } else if (!placeable_in_grid(*display)) {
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
  std::vector<mc::world::ItemStack> spilled;
  const mc::world::PlaceOutcome outcome =
      cooking_menu
          ? mc::world::place_furnace_recipe_from_book(*display, st.open.container->inventory,
                                                      st.inventory, st.held_slot,
                                                      use_max_items != 0, creative, &spilled)
          : mc::world::place_recipe_from_book(*display, st.craft_grid_side(),
                                              st.craft_grid_side(), st.craft_grid(), st.inventory,
                                              st.held_slot, use_max_items != 0, creative, &spilled);
  // A refusal moved nothing, so there is nothing to report and nothing to sync.
  if (outcome == mc::world::PlaceOutcome::Refused)
    return;
  // A cooking container is block state, so the click has to be persisted too.
  if (cooking_menu)
    touch_container(st);
  // What the grid held and could not take back is dropped at the player's feet
  // (only reachable in creative, where vanilla allows dropping to clear).
  for (const mc::world::ItemStack& stack : spilled)
    drop_from_player(st, std::string(mc::world::ItemRegistry::instance().name_of(stack.item)),
                     stack.count);
  // The placed recipe is what the grid now makes, so re-derive the result slot
  // the way every other craft-area change does.
  recompute_menu_result(st);
  // Every grid cell plus the inventory slots the ingredients came from moved,
  // so send the menu whole rather than enumerating slots — the same choice the
  // unmodelled click modes (drag, gather) make.
  bump_state_id(st);
  send_container_content(st);
  if (outcome == mc::world::PlaceOutcome::Ghost)
    send_place_ghost_recipe(st, *display);
}

// recipe_book (0x2e, wiki "Change Recipe Book Settings"):
// [varint RecipeBookType][u8 open][u8 filtering]. Vanilla keeps these on the
// player's recipe book and re-sends them at the next join; this server has no
// player data yet, so the packet is accepted and dropped (docs/PHASE3.md).
void handle_recipe_book_change_settings(PlayState& st, mc::net::Reader& r) {
  (void)st;
  uint32_t book_type = 0;
  uint8_t open = 0, filtering = 0;
  if (!r.varint(&book_type) || !r.u8(&open) || !r.u8(&filtering))
    return;
  log::debug("recipe book settings: type=", book_type, " open=", open,
             " filtering=", filtering);
}

// displayed_recipe (0x2f, wiki "Set Seen Recipe"): [varint RecipeDisplayId].
// Vanilla clears that entry's "unlocked" highlight; every entry this server
// sends goes out un-highlighted, so there is nothing to clear.
void handle_recipe_book_seen_recipe(PlayState& st, mc::net::Reader& r) {
  (void)st;
  uint32_t display_id = 0;
  if (!r.varint(&display_id))
    return;
  log::debug("recipe book: seen display ", display_id);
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
  // ...and only a creative player may write one at all: the whole body of
  // `ServerGamePacketListenerImpl.handleSetCreativeModeSlot` sits inside
  // `if (this.player.hasInfiniteMaterials())`, i.e. `abilities.instabuild`
  // (Player.java:1197), which is exactly what a creative game mode grants.
  // Without this gate a survival client could conjure any item into any slot
  // of its own inventory with one packet, since the slot and count checks above
  // say nothing about *whose* client is allowed to speak.
  if (current_gamemode(st) != 1)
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
  // The creative screen's armour slots (5..8) write here too, so the attribute
  // modifiers and the other players' view have to follow a write as well as a
  // click.
  push_armor_change(st);
}

// ServerboundContainerButtonClickPacket (0x11): [varint container id][varint
// button id]. A menu button the screen draws is the only thing this packet
// carries, and the only such menu we model is the stonecutter: the client sends
// the index of the recipe the player picked out of the list it built for the
// input. StonecutterMenu.clickMenuButton selects it — a DataSlot, which
// broadcastChanges pushes to the client — and re-derives the result slot.
void handle_container_button_click(PlayState& st, mc::net::Reader& r) {
  uint32_t container_id = 0, button = 0;
  if (!r.varint(&container_id) || !r.varint(&button))
    return;
  if (static_cast<int>(container_id) != current_window_id(st))
    return; // a click on a window we no longer have (vanilla's container id check)
  if (!st.stonecutter())
    return;
  // Re-derive first: it applies the setupRecipeList reset if the input item
  // changed since the last click, which is what makes the index below an index
  // into *this* item's list rather than the previous one's.
  recompute_stonecutter_result(st);
  const std::vector<const mc::world::GeneratedRecipe*> recipes =
      mc::world::stonecutting_recipes_for(st.stonecutter_input.get(0).item);
  const int index = static_cast<int>(button);
  if (index < 0 || static_cast<size_t>(index) >= recipes.size())
    return; // clickMenuButton's range check: an unknown button changes nothing
  st.stonecutter_selected = index;
  recompute_stonecutter_result(st);
  send_container_data(st, mc::world::kStonecutterSelectedRecipeDataSlot, index);
  bump_state_id(st);
  send_slot_update(st, mc::world::kStonecutterResultSlot);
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

// ---------------------------------------------------------------------------
// Survival: health, hunger, damage, death and respawn (Phase 3 milestone F)
// ---------------------------------------------------------------------------
//
// The state and every rule it follows live in world/survival.h (unit-tested on
// its own); what happens here is the session's half:
//
//   * the vanilla *player attribute set* is sent once at join (and again after
//      a respawn) so the client's own copy of max_health, movement_speed and
//      the armour modifiers matches the server's;
//   * every point of damage funnels through `damage_player`, which is where
//      `set_health`, `damage_event`, the hurt animation and the death sequence
//      are raised;
//   * `step_survival` is the 20 Hz tick (food, air, regeneration, starvation and
//      drowning) and `tick_survival_on_packet` is the clock that drives it.
//
// The clock deserves a note. Vanilla ticks every player once a game tick from
// the level's tick loop; this server has no per-player tick, and the survival
// state is session-owned (so the furnace tick's thread cannot reach it), so the
// *packet* is the tick: a vanilla client sends an input packet every game tick
// (movement, `flying`, or both), and any recognized packet advances a wall-clock
// accumulator by however many 50 ms ticks have passed. An idle-but-connected
// client keeps ticking; a client that stops sending entirely stops starving,
// which is the honest limitation to know about.

// The four armour stacks in inventory order (feet, legs, chest, head).
void armor_slots(const PlayState& st, mc::world::ItemStack* out) {
  for (int i = 0; i < mc::world::kArmorSlots; ++i)
    out[i] = st.inventory.get(mc::world::kArmorFirstSlot + i);
}

uint8_t current_gamemode(const PlayState& st) {
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& pl : g_players)
    if (pl.io == st.io)
      return pl.gamemode;
  return static_cast<uint8_t>(st.settings->gamemode);
}

int32_t current_entity_id(const PlayState& st) {
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& pl : g_players)
    if (pl.io == st.io)
      return pl.entity_id;
  return -1;
}

void player_position(const PlayState& st, double* x, double* y, double* z) {
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& pl : g_players)
    if (pl.io == st.io) {
      *x = pl.x;
      *y = pl.y;
      *z = pl.z;
      return;
    }
  *x = st.settings->spawn_x;
  *y = st.settings->spawn_y;
  *z = st.settings->spawn_z;
}

// Player.isWithinAttackRange's reach in ServerGamePacketListenerImpl
// .handleAttack: Attributes.ENTITY_INTERACTION_RANGE (3.0 — `AttackRange
// .defaultFor(player)` uses it whenever the weapon has no ATTACK_RANGE component)
// plus the 3.0-block buffer the handler passes for lag.
constexpr double kPlayerAttackReach =
    mc::world::kPlayerEntityInteractionRange + mc::world::kPlayerInteractionLagBuffer;

// The player's yaw in degrees, for the knockback direction (Player.attack
// pushes along the attacker's look vector) and the mob's facing.
float player_yaw(const PlayState& st) {
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& pl : g_players)
    if (pl.io == st.io)
      return pl.yaw;
  return 0.0f;
}

// The player's whole rotation, for the teleports that have to preserve it:
// `do_teleport` writes the registry stance from the angles it is given, so a
// caller that passed anything other than the current ones would be forcing a
// look direction on the player.
void player_rotation(const PlayState& st, float* yaw, float* pitch) {
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& pl : g_players)
    if (pl.io == st.io) {
      *yaw = pl.yaw;
      *pitch = pl.pitch;
      return;
    }
  *yaw = 0.0f;
  *pitch = 0.0f;
}

// The status-effect modifiers on one attribute, as AttributeInstance
// .calculateValue wants them. Kept next to the attack path because that is the
// first place to read an attribute this way; survival_context below does the
// same lookup inline for the attributes it reads.
std::vector<mc::world::EffectAttributeModifier> effect_modifiers_for(const PlayState& st,
                                                                    const char* attribute) {
  std::vector<mc::world::EffectAttributeModifier> out;
  mc::world::effect_attribute_modifiers(st.survival.effects, attribute, &out);
  return out;
}

// ---------------------------------------------------------------------------
// Player -> mob (Phase 3 milestone I)
// ---------------------------------------------------------------------------
//
// ServerboundAttackPacket (0x01) is just [varint entity id] — the client only
// sends it when it believes it is in range and swinging at a living entity.
// ServerGamePacketListenerImpl.handleAttack then checks the range and the
// entity kind and calls Player.attack, which is what this mirrors:
//
//   * the reach gate: Player.isWithinAttackRange against the mob's box, with the
//     same 3.0-block lag buffer the packet handler passes;
//   * the sight gate: the swing only lands on a mob the player's own eyes reach
//     (`eye_line_of_sight`, the same segment test the mobs use). Vanilla's
//     *server* does not check this — `handleAttack` checks the range and the
//     entity kind and nothing else, because the line of sight is enforced by the
//     client's own crosshair raycast, which stops at the first block it meets.
//     With no client worth trusting (this server's clients are bots and tests),
//     the rule is applied where the damage is: stricter than vanilla's server,
//     and equal to what vanilla's client does for an honest player;
//   * the damage: the *entity's* `minecraft:attack_damage` attribute — the 1.0
//     base, the weapon's modifier and a Strength/Weakness effect's — scaled by
//     the attack charge (Player.baseDamageScaleFactor is `0.2 + scale^2 * 0.8`,
//     so an uncharged swing does a fifth of the damage) and times 1.5 on a
//     critical hit (a full charge, falling, off the ground). Vanilla's
//     `magicBoost` term — EnchantmentHelper.modifyDamage, i.e. Sharpness — is
//     not here: its entries all gate on entity-type or projectile predicates
//     this server has no registry for (docs/PHASE3.md);
//   * the sprint knockback, and the reset of the attack ticker.
//
// The *death* is deliberately not handled here: it belongs to the world tick
// (see world/mob.cpp's tick_mobs), so a mob killed here leaves its loot, its
// experience and its despawn to the next tick, exactly like vanilla's
// LivingEntity.die running on the server thread rather than in the packet
// handler.
void handle_attack(PlayState& st, mc::net::Reader& r) {
  uint32_t target = 0;
  if (!r.varint(&target))
    return;
  const int32_t player_eid = current_entity_id(st);
  if (player_eid < 0 || st.survival.dead || st.death_announced)
    return;
  double px = 0.0, py = 0.0, pz = 0.0;
  player_position(st, &px, &py, &pz);
  // Player.getEyeY: the standing eye height (PLAYER_DIMENSIONS eyeHeight 1.62).
  const double eye_y = py + 1.62;
  const float yaw_degrees = player_yaw(st);
  const double yaw = static_cast<double>(yaw_degrees) * 3.14159265358979323846 / 180.0;
  const double knock_x = -std::sin(yaw);
  const double knock_z = std::cos(yaw);

  std::vector<std::vector<uint8_t>> packets;
  {
    std::lock_guard<std::mutex> lock(g_mobs_mutex);
    mc::world::Mob* mob = find_mob_locked(static_cast<int32_t>(target));
    if (mob == nullptr || mob->type == nullptr || !mob->is_alive())
      return;
    if (!mc::world::mob_within_player_reach(*mob, px, eye_y, pz, kPlayerAttackReach))
      return;
    // ...and it has to be able to see it. Without a world there is nothing to
    // hide behind, so the gate is skipped rather than guessing.
    if (st.settings->world) {
      const std::shared_ptr<mc::world::WorldInterface>& world = st.settings->world;
      const bool visible = mc::world::eye_line_of_sight(
          [w = world](int x, int y, int z) { return entity_block_is_solid(*w, x, y, z); }, px,
          eye_y, pz, mob->x, mc::world::mob_eye_y(*mob), mob->z);
      if (!visible)
        return;
    }

    const mc::world::ItemStack& held = held_stack(st);
    // Player.attack reads the two attributes off the *entity*, so a Strength
    // effect's +3 a level and a Weakness's -4 land on the weapon's damage and a
    // Haste's +10% attack speed shortens the swing. The held item's own modifier
    // is ADD_VALUE and ItemStack::attack_damage/attack_speed already folded it
    // into the base, so the effects are applied on top of that.
    const double attack_damage = mc::world::apply_attribute_modifiers(
        held.attack_damage(), effect_modifiers_for(st, "minecraft:attack_damage"));
    const double attack_speed = mc::world::apply_attribute_modifiers(
        held.attack_speed(), effect_modifiers_for(st, "minecraft:attack_speed"));
    const float delay = 20.0f / std::max(0.1f, static_cast<float>(attack_speed));
    const float scale = std::min(
        1.0f, std::max(0.0f, (static_cast<float>(st.attack_strength_ticks) + 0.5f) / delay));
    const bool full_strength = scale > 0.9f;
    float damage = static_cast<float>(attack_damage) * (0.2f + scale * scale * 0.8f);
    const bool critical =
        full_strength && !st.sprinting && st.survival.fall_distance > 0.0 && !st.on_ground;
    if (critical)
      damage *= 1.5f;
    const double knockback = (st.sprinting && full_strength) ? 0.5 : 0.0;

    // Player.attack's source is `damageSources().playerAttack(this)`.
    const mc::world::GeneratedDamageType* type = mc::world::damage_type_by_name("player_attack");
    const int32_t type_id = type ? mc::world::damage_type_id_of(*type) : -1;
    const bool bypasses_armor =
        type != nullptr && mc::world::damage_has_tag(*type, mc::world::kDamageTagBypassesArmor);
    const mc::world::MobHurtResult result = mc::world::hurt_mob(
        *mob, damage, player_eid, st.name, knockback, knock_x, knock_z, bypasses_armor);
    if (!result.accepted)
      return;
    st.attack_strength_ticks = 0;

    if (type_id >= 0)
      packets.push_back(make_damage_event(mob->entity_id, type_id, player_eid, player_eid));
    packets.push_back(make_hurt_animation(mob->entity_id, yaw_degrees));
    packets.push_back(make_mob_health(mob->entity_id, mob->health));
    log::debug(st.name, " hit ", mob->type->name, " for ", result.applied, " (", mob->health,
               " left)");
  }
  // Level.broadcastDamageEvent sends the hit to everyone in play.
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& p : g_players)
    for (const auto& payload : packets)
      write(*p.io, p.threshold, payload);
}

// Everything the survival rules need from the world. The armour slots are read
// fresh every tick so equipping a chestplate changes the next hit's numbers,
// and every attribute an active effect modifies is folded in through
// AttributeInstance.calculateValue — which is why Strength lands on the melee
// damage and Health Boost on the health cap rather than being decorative.
mc::world::SurvivalContext survival_context(const PlayState& st) {
  const uint8_t gamemode = current_gamemode(st);
  const mc::world::ActiveEffects& effects = st.survival.effects;
  // AttributeInstance.calculateValue for one attribute: the base with the
  // effects' modifiers applied. Every attribute the survival layer reads goes
  // through here, so an effect's numbers land wherever vanilla's would.
  const auto attribute_with_effects = [&effects](const char* attribute, double base) {
    std::vector<mc::world::EffectAttributeModifier> modifiers;
    mc::world::effect_attribute_modifiers(effects, attribute, &modifiers);
    return mc::world::apply_attribute_modifiers(base, modifiers);
  };
  mc::world::SurvivalContext ctx;
  // Attributes.max_health's base, plus Health Boost's +4 a level.
  ctx.max_health = static_cast<float>(
      attribute_with_effects("minecraft:max_health", mc::world::kDefaultMaxHealth));
  ctx.difficulty = st.settings->difficulty;
  // Player abilities: creative and spectator are invulnerable, and may fly
  // (which is what skips fall damage in Player.causeFallDamage).
  ctx.invulnerable = gamemode == 1 || gamemode == 3;
  ctx.may_fly = gamemode == 1 || gamemode == 3;
  mc::world::ItemStack slots[mc::world::kArmorSlots];
  armor_slots(st, slots);
  ctx.armor = mc::world::armor_values(slots, mc::world::kArmorSlots);

  // Attributes.max_absorption: 0 without the Absorption effect, which is what
  // makes `setAbsorptionAmount`'s clamp 0 and absorption hearts impossible.
  ctx.max_absorption = static_cast<float>(
      attribute_with_effects("minecraft:max_absorption", 0.0));
  // Attributes.safe_fall_distance: 3.0 plus Jump Boost's +1 a level.
  ctx.safe_fall_distance = attribute_with_effects("minecraft:safe_fall_distance", 3.0);
  // MobEffectUtil.hasWaterBreathing: Water Breathing or Conduit Power. This is
  // what finally makes the drowning branch reachable in play rather than only
  // in a unit test — and, with it as the *only* gate, what makes taking it away
  // while submerged start the air draining again.
  ctx.can_breathe_underwater = mc::world::effects_grant_water_breathing(effects);
  ctx.resistance_multiplier = mc::world::resistance_damage_multiplier(effects);

  // EnchantmentHelper.runIterationOnEquipment's slots. Feet/legs/chest/head are
  // in inventory order; a sword with Protection does not exist, but a
  // mainhand enchanted book's enchantments would still be consulted exactly as
  // vanilla consults them, so both hands are carried too.
  static constexpr uint8_t kSlotBits[mc::world::kArmorSlots] = {
      mc::world::kEnchantSlotFeet, mc::world::kEnchantSlotLegs,
      mc::world::kEnchantSlotChest, mc::world::kEnchantSlotHead};
  ctx.equipment_count = 0;
  ctx.equipment[ctx.equipment_count++] = {mc::world::kEnchantSlotMainhand, held_stack(st)};
  ctx.equipment[ctx.equipment_count++] = {
      mc::world::kEnchantSlotOffhand, st.inventory.get(mc::world::kOffhandSlot)};
  for (int i = 0; i < mc::world::kArmorSlots; ++i)
    ctx.equipment[ctx.equipment_count++] = {
        kSlotBits[i], st.inventory.get(mc::world::kArmorFirstSlot + i)};
  return ctx;
}

// set_health (0x68), only when one of the three numbers it carries moved — the
// same `lastSentHealth`/`lastSentFood`/`lastFoodSaturationZero` guard
// ServerPlayer.doTick uses.
void maybe_send_health(PlayState& st) {
  if (!st.survival.health_packet_due())
    return;
  st.survival.mark_health_sent();
  write(*st.io, st.threshold,
        make_set_health(st.survival.health, st.survival.food, st.survival.saturation));
}

// The vanilla player attribute set: Player.createAttributes, i.e. the living
// attributes plus the player's own, filtered to the ones marked `.syncable(true)`
// — the client is told exactly what ServerEntity.sendPairingData would tell it.
// Base values are the defaults from Attributes' RangedAttribute constructors
// with Player's overrides applied.
struct PlayerAttribute {
  const char* name;
  double base;
};
constexpr PlayerAttribute kPlayerAttributes[] = {
    {"minecraft:air_drag_modifier", 1.0},
    {"minecraft:armor", 0.0},
    {"minecraft:armor_toughness", 0.0},
    {"minecraft:attack_speed", 4.0},
    {"minecraft:below_name_distance", 10.0},
    {"minecraft:block_break_speed", 1.0},
    {"minecraft:block_interaction_range", 4.5},
    {"minecraft:bounciness", 0.0},
    {"minecraft:burning_time", 1.0},
    {"minecraft:camera_distance", 4.0},
    {"minecraft:entity_interaction_range", 3.0},
    {"minecraft:explosion_knockback_resistance", 0.0},
    {"minecraft:fall_damage_multiplier", 1.0},
    {"minecraft:friction_modifier", 1.0},
    {"minecraft:gravity", 0.08},
    {"minecraft:jump_strength", 0.42},
    {"minecraft:luck", 0.0},
    {"minecraft:max_absorption", 0.0},
    {"minecraft:max_health", mc::world::kDefaultMaxHealth},
    {"minecraft:mining_efficiency", 0.0},
    {"minecraft:movement_efficiency", 0.0},
    {"minecraft:movement_speed", 0.1},
    {"minecraft:name_tag_distance", 64.0},
    {"minecraft:oxygen_bonus", 0.0},
    {"minecraft:safe_fall_distance", 3.0},
    {"minecraft:scale", 1.0},
    {"minecraft:sneaking_speed", 0.3},
    {"minecraft:step_height", 0.6},
    {"minecraft:submerged_mining_speed", 0.2},
    {"minecraft:sweeping_damage_ratio", 0.0},
    {"minecraft:water_movement_efficiency", 0.0},
};

int32_t attribute_id(std::string_view name) {
  for (int i = 0; i < mc::world::kAttributeCount; ++i)
    if (name == mc::world::kAttributes[i].name)
      return mc::world::kAttributes[i].id;
  return -1;
}

void send_player_attributes(PlayState& st) {
  const int32_t eid = current_entity_id(st);
  if (eid < 0)
    return;
  std::vector<AttributeValue> values;
  values.reserve(std::size(kPlayerAttributes) + 2);
  for (const PlayerAttribute& attribute : kPlayerAttributes) {
    const int32_t id = attribute_id(attribute.name);
    if (id < 0)
      continue; // an attribute this build's table does not know: skip it rather
                // than shift every id after it (see world/attribute_table.h)
    AttributeValue value;
    value.id = id;
    value.base = attribute.base;
    values.push_back(std::move(value));
  }
  // The armour pieces ride along as attribute modifiers, which is how the
  // client's armour bar learns the number (LivingEntity.detectEquipmentUpdates
  // installs the same shape server-side).
  mc::world::ItemStack slots[mc::world::kArmorSlots];
  armor_slots(st, slots);
  std::vector<mc::world::ArmorModifier> armor_points, armor_toughness;
  mc::world::armor_modifiers(slots, mc::world::kArmorSlots, &armor_points, &armor_toughness);
  for (AttributeValue& value : values) {
    const std::vector<mc::world::ArmorModifier>* source = nullptr;
    if (value.id == attribute_id("minecraft:armor"))
      source = &armor_points;
    else if (value.id == attribute_id("minecraft:armor_toughness"))
      source = &armor_toughness;
    if (source) {
      for (const mc::world::ArmorModifier& modifier : *source) {
        AttributeModifierValue entry;
        entry.id = modifier.id;
        entry.amount = modifier.amount;
        value.modifiers.push_back(std::move(entry));
      }
    }
    // Status effects ride along on the same attribute — LivingEntity
    // .onEffectAdded calls `effect.addAttributeModifiers(getAttributes(),
    // amplifier)` and ServerEntity sends the whole syncable set — which is how
    // the client's own movement speed learns Speed's +20% a level. The base is
    // deliberately left alone: an ADD_MULTIPLIED_TOTAL modifier multiplies the
    // *client's* value, exactly as it does the server's.
    for (const PlayerAttribute& attribute : kPlayerAttributes) {
      if (attribute_id(attribute.name) != value.id)
        continue;
      std::vector<mc::world::EffectAttributeModifier> effect_modifiers;
      mc::world::effect_attribute_modifiers(st.survival.effects, attribute.name,
                                            &effect_modifiers);
      for (const mc::world::EffectAttributeModifier& modifier : effect_modifiers) {
        AttributeModifierValue entry;
        entry.id = modifier.id;
        entry.amount = modifier.amount;
        entry.operation = modifier.operation;
        value.modifiers.push_back(std::move(entry));
      }
      break;
    }
  }
  write(*st.io, st.threshold, make_update_attributes(eid, values));
}

// The equipment everyone else can see (Set Equipment). Vanilla sends this from
// ServerEntity when a slot changes; the diff against `sent_armor` is what makes
// that "when it changes" — and why taking a piece *off* reaches the others as
// an empty stack (an entry can carry one; ServerEntity sends those too).
void broadcast_equipment(PlayState& st) {
  // Inventory order is feet, legs, chest, head; the slot ids are not.
  static constexpr uint8_t kIds[mc::world::kArmorSlots] = {kEquipmentFeet, kEquipmentLegs,
                                                           kEquipmentChest, kEquipmentHead};
  std::vector<EquipmentEntry> entries;
  for (int i = 0; i < mc::world::kArmorSlots; ++i) {
    const mc::world::ItemStack& stack = st.inventory.get(mc::world::kArmorFirstSlot + i);
    const mc::world::ItemStack& sent = st.sent_armor[i];
    if (stack.item == sent.item && stack.count == sent.count)
      continue;
    st.sent_armor[i] = stack;
    entries.push_back(EquipmentEntry{kIds[i], stack});
  }
  if (entries.empty())
    return;
  const int32_t eid = current_entity_id(st);
  if (eid < 0)
    return;
  const std::vector<uint8_t> payload = make_set_equipment(eid, entries);
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& pl : g_players)
    if (pl.io != st.io) // vanilla does not send a player its own equipment
      write(*pl.io, pl.threshold, payload);
}

// LivingEntity.detectEquipmentUpdates, as the session sees it: when the four
// armour slots no longer match what was last pushed, send the client its new
// armour attributes (the bar's numbers) and everyone else the new equipment.
// Anything that can move an armour stack calls this: a menu click, a creative
// slot write, a respawn (which empties the slots).
void push_armor_change(PlayState& st) {
  bool changed = false;
  for (int i = 0; i < mc::world::kArmorSlots && !changed; ++i) {
    const mc::world::ItemStack& live = st.inventory.get(mc::world::kArmorFirstSlot + i);
    changed = live.item != st.sent_armor[i].item || live.count != st.sent_armor[i].count;
  }
  if (!changed)
    return;
  send_player_attributes(st);
  broadcast_equipment(st);
}

// damage_event (0x19) + the drowning bubbles, to everyone; vanilla's
// `broadcastAndSend` reaches tracking players *and* the entity itself.
void broadcast_damage_event(const PlayState& st, const mc::world::DamageSource& source,
                            uint8_t extra_event = 0xFF) {
  const int32_t eid = current_entity_id(st);
  if (eid < 0 || !source.type)
    return;
  const int32_t type_id = mc::world::damage_type_id_of(*source.type);
  if (type_id < 0)
    return;
  const std::vector<uint8_t> packet =
      make_damage_event(eid, type_id, source.causing_entity_id, source.direct_entity_id,
                        source.has_position, source.x, source.y, source.z);
  std::vector<uint8_t> event;
  if (extra_event != 0xFF)
    event = make_entity_event(eid, extra_event);
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& pl : g_players) {
    write(*pl.io, pl.threshold, packet);
    if (!event.empty())
      write(*pl.io, pl.threshold, event);
  }
}

void broadcast_entity_event(const PlayState& st, uint8_t event) {
  const int32_t eid = current_entity_id(st);
  if (eid < 0)
    return;
  const std::vector<uint8_t> payload = make_entity_event(eid, event);
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& pl : g_players)
    write(*pl.io, pl.threshold, payload);
}

// Death: ServerPlayer.die, as far as this server models it. The inventory and
// the death screen are the parts a player notices:
//
//   * the killing damage_event and the death event (3) go to everyone;
//   * player_combat_kill puts the client on the death screen and carries the
//     translated message (the client resolves `death.attack.*` from its own
//     language file, which is why the key and arguments are sent, not text);
//   * set_health reports 0 — the client will not show the screen otherwise;
//   * the death location is remembered for the respawn packet's optional field.
//
// The drops are *not* spawned here: the inventory lives on this session's
// thread and death can be raised from the middle of any handler, so the drop is
// deferred to the respawn click (see respawn_player). That is the one place
// this implementation knowingly differs from vanilla's ordering.
void kill_player(PlayState& st, const mc::world::DamageSource& source) {
  if (st.death_announced)
    return;
  st.death_announced = true;
  st.last_damage = source;

  double px = 0, py = 0, pz = 0;
  player_position(st, &px, &py, &pz);
  st.death_x = static_cast<int32_t>(std::floor(px));
  st.death_y = static_cast<int32_t>(std::floor(py));
  st.death_z = static_cast<int32_t>(std::floor(pz));

  // The death message (CombatTracker.getDeathMessage -> the damage source's
  // localized message) as a translated component: the death screen for the
  // victim, and the same component in chat for everyone.
  const mc::world::DeathMessage message = mc::world::death_message_for(
      source, st.name, st.has_last_attacker ? std::string_view(st.last_attacker.causing_name)
                                            : std::string_view{});
  std::vector<std::string> args{message.victim};
  if (message.has_attacker)
    args.push_back(message.attacker);
  write(*st.io, st.threshold,
        make_player_combat_kill(current_entity_id(st), message.key, args));
  {
    mc::net::Writer p;
    p.varint(kPlaySystemChatId);
    p.component_translate(message.key, args);
    p.u8(0); // chat, not actionbar
    const std::vector<uint8_t> payload = std::move(p).take();
    std::lock_guard<std::mutex> lock(g_players_mutex);
    for (const auto& pl : g_players)
      write(*pl.io, pl.threshold, payload);
  }

  st.survival.health = 0.0f;
  st.survival.dead = true;
  // The world tick looks the player up in the registry, so death has to be
  // visible there too: a corpse pulls no orbs in and collects none.
  with_me(st, [](Player& pl) { pl.dead = true; });
  broadcast_entity_event(st, kEntityEventDeath);
  maybe_send_health(st);
  // An open container is closed: a dead player cannot keep clicking a furnace.
  if (st.block_menu())
    close_open_window(st, true);
  log::info(st.name, " died (", source.type ? source.type->name : "unknown", ")");
}

// The dimension type id of the overworld, from the client-config registry
// listing (the same lookup run_play does for Login).
int overworld_dimension_type_id(const SessionSettings& settings) {
  for (const auto& [id, entries] : settings.client_config.registries) {
    if (id != "minecraft:dimension_type")
      continue;
    for (size_t i = 0; i < entries.size(); ++i)
      if (entries[i] == "minecraft:overworld")
        return static_cast<int>(i);
  }
  return 0;
}

// A registry damage type by name, as a source with no attacker. Null-safe: an
// unknown name yields a source that apply_damage refuses.
mc::world::DamageSource source_of_type(const char* name) {
  mc::world::DamageSource source;
  source.type = mc::world::damage_type_by_name(name);
  return source;
}

// The damage sink. Every source of damage to this player goes through here:
// /damage and /kill, fall damage, drowning, starvation. `extra_event` is the
// entity event to broadcast with the damage (the drowning bubbles), or 0xFF.
void damage_player(PlayState& st, const mc::world::DamageSource& source, float amount,
                   uint8_t extra_event = 0xFF) {
  if (st.death_announced)
    return;
  const mc::world::SurvivalContext ctx = survival_context(st);
  const mc::world::DamageResult result =
      mc::world::apply_damage(st.survival, source, amount, ctx);
  if (!result.accepted)
    return;
  // LivingEntity.hurt records the attacker before the death runs, so the
  // death-message fallback can name whoever last hit this player.
  if (source.has_cause()) {
    st.last_attacker = source;
    st.has_last_attacker = true;
    st.ticks_since_last_attacker = 0;
  }
  // Vanilla announces the hit before it applies the death: the damage event
  // goes to everyone (Level.broadcastDamageEvent broadcasts *and* sends), and
  // the hurt animation only to the victim (ServerPlayer.indicateDamage).
  broadcast_damage_event(st, source, extra_event);
  write(*st.io, st.threshold, make_hurt_animation(current_entity_id(st)));
  maybe_send_health(st);
  if (result.died)
    kill_player(st, source);
}

// Player.causeFallDamage: spend the fall distance a landing just ended and
// charge minecraft:fall for it. Called from the move packets with the packet's
// own dy and on-ground flag, exactly like ServerGamePacketListenerImpl
// .handleMovePlayer's doCheckFallDamage.
void apply_fall_damage(PlayState& st, double dy, bool on_ground) {
  // The eye-in-water and climbable checks are the world's job; with no fluid or
  // climbing model the accumulation is unconditional, so a landing is the only
  // thing that spends the distance.
  const double spent = mc::world::spend_fall_distance(st.survival, dy, on_ground, false);
  if (spent <= 0.0)
    return;
  const mc::world::SurvivalContext ctx = survival_context(st);
  const int damage = mc::world::fall_damage(spent, ctx.safe_fall_distance,
                                            ctx.fall_damage_multiplier, ctx.may_fly);
  if (damage <= 0)
    return;
  damage_player(st, source_of_type("fall"), static_cast<float>(damage));
}

// Respawn, triggered by client_command PERFORM_RESPAWN (0x0c, action 0):
// PlayerList.respawn + ServerGameCommandListener.resetPosition, in the order
// the client needs them. The inventory is dropped *here* (see kill_player), and
// the whole menu is re-sent because the client threw its copy away when the
// screen appeared.
// Defined with the rest of the effect plumbing, further down: respawn is the
// first thing that has to take a set of effects away.
void send_all_effects_removed(PlayState& st);

void respawn_player(PlayState& st) {
  if (!st.survival.dead && st.survival.is_alive())
    return; // vanilla refuses to respawn a living player

  // Drop what the player was carrying, at the death position (ServerPlayer
  // .dropAllDeathLoot; a spectator keeps everything).
  if (current_gamemode(st) != 3) {
    for (int slot = 0; slot < st.inventory.size(); ++slot) {
      const mc::world::ItemStack stack = st.inventory.get(slot);
      if (stack.empty())
        continue;
      const std::string name = std::string(mc::world::ItemRegistry::instance().name_of(stack.item));
      if (!name.empty())
        spawn_item_drop(st.death_x, st.death_y, st.death_z,
                        mc::world::BlockDrop{name, stack.count});
    }
  }
  st.inventory.clear_all();
  st.cursor.clear();
  // A respawned player is a *new* ServerPlayer, so the cooldown map starts
  // empty (restoreFrom copies the attributes, the inventory and the effects and
  // nothing else). The client's own map is empty for the same reason — it built
  // a new LocalPlayer — so nothing needs to be sent for it.
  st.cooldowns.clear();
  for (mc::world::Inventory* extra : {&st.craft2x2, &st.craft3x3, &st.craft_result, &st.smith_inputs,
                                      &st.stonecutter_input})
    extra->clear_all();
  st.use_ticks_left = 0;

  // Player.restoreFrom(oldPlayer, false) is the respawn path that does *not*
  // carry the effects across (`restoreAll` is the one that copies them), so the
  // dead player's status effects end here. They are announced before the reset
  // because the remove packets carry the ids: a client that kept the icons would
  // show a Strength bonus the server no longer applies.
  send_all_effects_removed(st);
  // Health, food, air and the cooldown window back to full; "keep inventory" is
  // not modelled, so the reset is the plain one (Player.restoreFrom(old,
  // false) -> setHealth(getMaxHealth) with a fresh FoodData). The SurvivalState
  // defaults *are* those values (including the lastSent* sentinels and the empty
  // effect set), so the struct is simply replaced.
  st.survival = mc::world::SurvivalState{};
  with_me(st, [](Player& pl) { pl.dead = false; });
  st.death_announced = false;

  CommonSpawnInfo info;
  info.dimension_type_id = static_cast<uint32_t>(overworld_dimension_type_id(*st.settings));
  info.dimension = "minecraft:overworld";
  info.game_mode = current_gamemode(st);
  info.previous_game_mode = -1;
  info.is_debug = false;
  info.is_flat = st.settings->flat_world;
  // ServerPlayer.restoreFrom carries the death location across, and this server
  // sets one on every death, so the field is always present.
  info.has_death_location = true;
  info.death_x = st.death_x;
  info.death_y = st.death_y;
  info.death_z = st.death_z;
  info.portal_cooldown = 0;
  info.sea_level = 63;
  write(*st.io, st.threshold, make_respawn(info, kRespawnKeepAttributeModifiers));
  do_teleport(st, st.settings->spawn_x, st.settings->spawn_y, st.settings->spawn_z, 0.0f, 0.0f);
  send_player_attributes(st);
  // The armour went with the drops, so the other players are told the slots are
  // empty (the diff against `sent_armor` still holds the old pieces).
  broadcast_equipment(st);
  maybe_send_health(st);
  bump_state_id(st);
  send_container_content(st);
  send_cursor_item(st);
  log::info(st.name, " respawned at the world spawn");
}

// --- using an item: eating (Phase 3 milestone F) ---
//
// In 26.2 eating runs through `minecraft:consumable`, not `minecraft:food`:
// `use` starts the consume (Consumable.startConsuming -> Player.startUsingItem),
// the use is ticked down over `consumeTicks()`, and completing it runs
// Consumable.onConsume. The distinction matters: the four fish buckets carry
// food values and no consumable, so they are not edible, which is exactly what
// the item table's `consume_ticks` column records (0 = `use` does nothing).
//
// Not modelled: the eating animation and sound (both client-side). The two
// components that run *around* the consume are modelled: the cooldown that gates
// it (`minecraft:use_cooldown`, checked in handle_use_item below) and the use
// remainder it leaves behind (`minecraft:use_remainder`, applied by
// apply_after_use_components).
//
// `Consumable.onConsume` fires three things in a fixed order and all three are
// here, because a poisonous potato's poison landing after its nutrition is an
// order a player notices:
//
//   1. the `ConsumableListener` components — for food that is FoodProperties,
//      i.e. FoodData.eat;
//   2. `on_consume_effects` (world/consume.h), which is where a golden apple's
//      Absorption and Regeneration come from;
//   3. `ItemStack.consume(1, user)`, the stack shrinking.
//
// A fourth step belongs to `ItemStack.finishUsingItem` rather than to
// `onConsume` and runs after all three: `applyAfterUseComponentSideEffects`, the
// remainder and the cooldown (world/use_components.h).

// `player.getRandom()`, for the probability roll an apply_effects row is gated
// on and for the sixteen rolls a chorus fruit's teleport makes. Thread-local
// and unseeded per call, like the orb and mob rolls, because the consume path
// runs on the session's own thread.
std::mt19937& consume_rng() {
  static thread_local std::mt19937 rng{std::random_device{}()};
  return rng;
}

// One `RandomSource.nextFloat()`: a float in [0, 1), which is what the
// probability gate is compared against (see world/consume.h).
double consume_unit() {
  return std::uniform_real_distribution<float>(0.0f, 1.0f)(consume_rng());
}

// One `RandomSource.nextDouble()`, which is the *other* method the consume path
// reads: `TeleportRandomlyConsumeEffect` rolls `user.getRandom().nextDouble()`
// for each of the three coordinates, so the hop samples a double and not the
// float the probability gate does.
double consume_unit_double() {
  return std::uniform_real_distribution<double>(0.0, 1.0)(consume_rng());
}

// Player.PLAYER_DIMENSIONS: the box a teleport has to fit in.
constexpr double kPlayerHalfWidth = 0.3;
constexpr double kPlayerHeight = 1.8;

// TeleportRandomlyConsumeEffect.apply (the chorus fruit hop): sixteen rolls
// across the effect's diameter, each handed to `LivingEntity.randomTeleport`,
// stopping at the first that finds a landing — the search itself is
// world/consume.h's `random_teleport`. What is left here is the player's own
// state: the y clamp the effect applies before it teleports, the fall distance a
// teleport resets (`user.resetFallDistance`), and the particle event vanilla
// broadcasts to everyone tracking the entity.
bool consume_random_teleport(PlayState& st, float diameter) {
  if (!st.settings->world || st.death_announced)
    return false;
  double px = 0.0, py = 0.0, pz = 0.0;
  player_position(st, &px, &py, &pz);
  const int min_y = st.settings->world->min_section_y() * 16;
  const int max_y = min_y + st.settings->world->section_count() * 16 - 1;
  const std::shared_ptr<mc::world::WorldInterface>& world = st.settings->world;
  mc::world::RandomTeleportQuery query;
  query.min_y = min_y;
  query.blocks_motion = [w = world](int x, int y, int z) {
    return entity_block_is_solid(*w, x, y, z);
  };
  // `Level.containsAnyLiquid`: the two fluid blocks this world has.
  query.liquid = [w = world](int x, int y, int z) {
    const std::string& name = w->get_block_state(tick_chunk_of(x), tick_chunk_of(z),
                                                 tick_local_of(x), y, tick_local_of(z)).name;
    return name == "minecraft:water" || name == "minecraft:lava";
  };
  for (int attempt = 0; attempt < 16; ++attempt) {
    const double x = px + (consume_unit_double() - 0.5) * static_cast<double>(diameter);
    const double y = std::clamp(py + (consume_unit_double() - 0.5) * static_cast<double>(diameter),
                                static_cast<double>(min_y), static_cast<double>(max_y));
    const double z = pz + (consume_unit_double() - 0.5) * static_cast<double>(diameter);
    mc::world::RandomTeleportTarget target;
    if (!mc::world::random_teleport(query, x, y, z, kPlayerHalfWidth, kPlayerHeight, &target))
      continue;
    st.survival.fall_distance = 0.0;
    float yaw = 0.0f, pitch = 0.0f;
    player_rotation(st, &yaw, &pitch);
    do_teleport(st, target.x, target.y, target.z, yaw, pitch);
    broadcast_entity_event(st, mc::protocol::kEntityEventTeleportParticles);
    log::debug(st.name, " teleported to ", target.x, " ", target.y, " ", target.z,
               " after ", attempt + 1, " attempt(s)");
    return true;
  }
  return false;
}

// Defined with the rest of the effect plumbing, further down: the effects a
// consume granted go to the same sinks every other effect does, and the packet
// builders live next to the state they describe.
void apply_effect_outcome(PlayState& st, const mc::world::EffectOutcome& outcome);
void send_effect_removed(PlayState& st, int32_t effect);

// `Consumable.onConsume`'s step 2: the item's `on_consume_effects`. Each row goes
// through the same sinks every other effect does — the set operations land in the
// effect set and the packets come out of apply_effect_outcome, and a chorus
// fruit's hop goes through do_teleport, so every viewer sees it. `play_sound` is
// the one kind with nothing to do: this server has no sound registry and sends no
// sound packets, so an ominous bottle is silent by construction (docs/PHASE3.md).
void apply_consume_effects(PlayState& st, int32_t item) {
  const mc::world::GeneratedConsumeEffect* rows = nullptr;
  const int count = mc::world::consume_effects_for_item(item, &rows);
  for (int i = 0; i < count; ++i) {
    const mc::world::GeneratedConsumeEffect& effect = rows[i];
    switch (effect.kind) {
      case mc::world::kConsumeKindApplyEffects: {
        // The probability roll is inside this call, because vanilla refuses the
        // whole list — not one entry of it — when the roll fails.
        mc::world::EffectOutcome outcome;
        mc::world::apply_consume_status_effects(effect, consume_unit(), st.survival.effects,
                                                outcome);
        apply_effect_outcome(st, outcome);
        break;
      }
      case mc::world::kConsumeKindRemoveEffects: {
        std::vector<int32_t> removed;
        mc::world::remove_consume_status_effects(effect, st.survival.effects, &removed);
        for (int32_t id : removed)
          send_effect_removed(st, id);
        if (!removed.empty())
          send_player_attributes(st);
        break;
      }
      case mc::world::kConsumeKindClearAllEffects: {
        std::vector<int32_t> removed;
        // removeAllEffects reports what it took away and *then* empties the set,
        // so the ids are read off the set while they are still in it.
        if (mc::world::clear_all_consume_effects(st.survival.effects, &removed)) {
          for (int32_t id : removed)
            send_effect_removed(st, id);
          send_player_attributes(st);
        }
        break;
      }
      case mc::world::kConsumeKindTeleportRandomly:
        consume_random_teleport(st, effect.value);
        break;
      case mc::world::kConsumeKindPlaySound:
        break; // no sound model; the row's sound is carried in the table only
      default:
        break;
    }
  }
}

// cooldown (0x16). ServerItemCooldowns is the entire send path: the full
// duration when a range starts, and 0 when it runs out. Per player, like the
// effect packets — an item cooldown is nobody else's business.
void send_cooldown(PlayState& st, const std::string& group, int32_t duration) {
  write(*st.io, st.threshold, make_cooldown(group, duration));
}

// `ItemStack.applyAfterUseComponentSideEffects`, which `ItemStack
// .finishUsingItem` runs after `Consumable.onConsume` has returned: the use
// remainder and then the cooldown. Both are read from the stack as it was
// *before* the use, which is why the caller passes the pre-use count and the
// table row for the item rather than re-reading the (now shrunken) stack.
//
// `used` is the stack as it stands after Consumable's own three steps.
void apply_after_use_components(PlayState& st, const mc::world::GeneratedItem& info,
                                int slot, int count_before, bool infinite,
                                const mc::world::ItemStack& used) {
  if (info.remainder_item != 0) {
    const mc::world::RemainderResult remainder =
        mc::world::convert_into_remainder(used, count_before, infinite, info.remainder_item,
                                          info.remainder_count);
    // Either the used stack unchanged or the remainder that took its place; in
    // the first case this writes back exactly what is already there.
    st.inventory.set(slot, remainder.hand);
    if (!remainder.extra.empty()) {
      // ServerPlayer.handleExtraItemsCreatedOnUse: the remainder goes into the
      // inventory, or onto the ground when there is no room for it. The slot it
      // lands in is wherever `Inventory.add` found space, so the whole menu is
      // resynced rather than guessed at — this path needs a stack of two or
      // more consumables in hand, so it is rare enough that one extra packet is
      // cheaper than tracking which slots moved.
      const int leftover = st.inventory.add(remainder.extra, slot);
      if (leftover > 0)
        drop_from_player(st, std::string(mc::world::ItemRegistry::instance().name_of(
                                             remainder.extra.item)),
                         leftover);
      send_container_content(st);
    }
  }
  if (info.cooldown_ticks > 0) {
    // UseCooldown.apply: the range is added on the *player*, keyed by the
    // item's cooldown group, and the client is told the full duration so it can
    // draw the sweep.
    const std::string group = mc::world::cooldown_group_of(info);
    st.cooldowns.add(group, info.cooldown_ticks);
    send_cooldown(st, group, info.cooldown_ticks);
  }
}

void complete_item_use(PlayState& st) {
  const int slot = st.use_hotbar_slot;
  const int32_t item = st.use_item_id;
  st.use_hotbar_slot = -1;
  st.use_item_id = mc::world::kAirItemId;
  if (slot < 0 || slot >= mc::world::kHotbarSlots || item == mc::world::kAirItemId)
    return;
  mc::world::ItemStack stack = st.inventory.get(slot);
  if (stack.empty() || stack.item != item)
    return; // the stack changed under the use: the consume is abandoned
  const mc::world::GeneratedItem* info = mc::world::ItemRegistry::instance().by_id(item);
  if (!info || info->consume_ticks == 0)
    return;
  const int count_before = stack.count;
  mc::world::eat(st.survival, info->nutrition, info->saturation);
  // `Consumable.onConsume`'s step 1 is the stack's own `ConsumableListener`
  // components, and a potion's contents are one of them: `FoodProperties` is
  // the other, and a stack has at most one of the two — so a drink takes the
  // same place in the order as the eat above, and its `on_consume_effects` list
  // (an ominous bottle's play_sound, a honey bottle's poison removal) still runs
  // after it. The contents are read off the stack *before* the shrink below,
  // which is where vanilla reads them too.
  if (stack.potion_contents) {
    mc::world::EffectOutcome outcome;
    mc::world::apply_potion_contents(*stack.potion_contents, st.survival.effects, outcome);
    // `damageSources().indirectMagic(source, owner)` with the *drinker* as both:
    // a drunk potion's harm names them as its causing entity.
    for (mc::world::EffectEvent& event : outcome.events)
      if (event.kind == mc::world::EffectEventKind::kDamage) {
        event.causing_entity_id = current_entity_id(st);
        event.causing_name = st.name;
      }
    apply_effect_outcome(st, outcome);
  }
  apply_consume_effects(st, item);
  // Consumable.onConsume's last step is `stack.consume(1, user)`, which a
  // creative player's instabuild ability skips — and that skipped shrink is
  // also what makes the remainder below not appear for them.
  const bool infinite = current_gamemode(st) == 1;
  if (!infinite)
    stack.shrink(1);
  st.inventory.set(slot, stack);
  apply_after_use_components(st, *info, slot, count_before, infinite, stack);
  sync_slot(st, slot);
  maybe_send_health(st);
  log::debug(st.name, " ate ", info->name, " (food ", st.survival.food, ")");
}

// ServerboundUseItem (0x43): [varint hand][varint sequence][f32 yRot][f32 xRot].
void handle_use_item(PlayState& st, mc::net::Reader& r) {
  uint32_t hand = 0, sequence = 0;
  float yaw = 0.0f, pitch = 0.0f;
  if (!r.varint(&hand) || !r.varint(&sequence) || !r.f32(&yaw) || !r.f32(&pitch))
    return;
  if (hand != 0)
    return; // offhand use is not modelled
  if (st.death_announced || !st.survival.is_alive())
    return;
  const mc::world::ItemStack& held = held_stack(st);
  if (held.empty())
    return;
  const mc::world::GeneratedItem* info = mc::world::ItemRegistry::instance().by_id(held.item);
  if (!info)
    return;
  // ServerPlayerGameMode.useItem's cooldown gate, which vanilla evaluates before
  // the item gets to do anything at all: while the held stack's cooldown group
  // is locked the use is refused (the client is drawing a sweep over the icon,
  // and the item really is unusable until it finishes).
  if (st.cooldowns.is_on_cooldown(mc::world::cooldown_group_of(*info)))
    return;
  const uint8_t gamemode = current_gamemode(st);
  // `ThrowablePotionItem.use`: a splash or a lingering potion is not *drunk*, it
  // is thrown — the item spawns an `AbstractThrownPotion` along the player's
  // rotation and then consumes the bottle. This is the one item path that
  // reaches the world before `minecraft:consumable` is consulted, which is why
  // it sits above the consume_ticks gate, and why a potion with no food and no
  // consumable still does something here.
  if (const std::optional<mc::world::PotionProjectileKind> thrown =
          mc::world::throwable_potion_kind(info->name)) {
    // ServerPlayerGameMode.useItem's first gate: a spectator's use is a PASS.
    if (gamemode == 3)
      return;
    // The component is read off the stack before the shrink, which is where
    // vanilla reads it (`createPotion(level, owner, itemStack)`).
    mc::world::StackPotionContents contents;
    if (held.potion_contents)
      contents = *held.potion_contents;
    throw_potion_entity(st, contents, *thrown, info->potion_duration_scale, yaw, pitch);
    // `itemStack.consume(1, player)` — and `ItemStack.consume` is a no-op for a
    // player with infinite materials, so a creative throw leaves the stack
    // alone. There is no remainder: neither thrown potion carries one.
    if (gamemode != 1) {
      mc::world::ItemStack stack = held;
      stack.shrink(1);
      st.inventory.set(st.held_slot, stack);
      sync_slot(st, st.held_slot);
    }
    return;
  }
  if (info->consume_ticks == 0)
    return; // not a consumable
  // Consumable.canConsume's gate is the *food* one, and it exists only when the
  // stack has a food component: `FoodProperties food = stack.get(FOOD); if (food
  // != null && user instanceof Player) return player.canEat(food
  // .canAlwaysEat()); return true;`. A consumable with no food — a milk bucket,
  // an ominous bottle — is therefore drinkable on a full stomach, which is
  // exactly what a milk bucket is for.
  if ((info->flags & mc::world::kItemIsFood) != 0 &&
      !mc::world::can_eat(st.survival, (info->flags & mc::world::kItemCanAlwaysEat) != 0,
                          gamemode == 1 || gamemode == 3))
    return; // Player.canEat: full and not always-edible
  st.use_ticks_left = info->consume_ticks;
  st.use_item_id = held.item;
  st.use_hotbar_slot = st.held_slot;
}

// One survival tick: LivingEntity.baseTick's air block, then FoodData.tick,
// then the invulnerability/hurt counters. The starvation and drowning damage
// go back through the damage pipeline, because vanilla's do too (so armour,
// absorption and the death path all still apply).
// Applies the mob hits the world tick queued for this player (milestone I).
// The tick thread cannot touch PlayState::survival — it belongs to this thread
// — so the attack travels as data and lands here, on the same clock and through
// the same damage sink as every other source of damage.
void drain_mob_damage(PlayState& st) {
  const int32_t eid = current_entity_id(st);
  if (eid < 0)
    return;
  std::vector<PendingMobDamage> mine;
  {
    std::lock_guard<std::mutex> lock(g_mob_damage_mutex);
    for (auto it = g_pending_mob_damage.begin(); it != g_pending_mob_damage.end();) {
      if (it->player_entity_id != eid) {
        ++it;
        continue;
      }
      mine.push_back(*it);
      it = g_pending_mob_damage.erase(it);
    }
  }
  for (const PendingMobDamage& hit : mine) {
    mc::world::DamageSource source;
    source.type = mc::world::damage_type_by_name("mob_attack");
    source.causing_entity_id = hit.mob_entity_id;
    source.causing_name = hit.mob_name;
    damage_player(st, source, hit.damage);
  }
}

// Applies the explosion hits the world tick queued for this player, on the same
// clock and through the same sink as a mob's melee. `ServerExplosion`'s blast
// resolves the damage and the knockback together, and both land here: the damage
// through `damage_player` (armour, absorption, the death path), the push as the
// set_entity_motion vanilla's `Entity.push` would have marked for sync.
//
// The damage *type* is vanilla's `Explosion.getDefaultDamageSource` choice:
// `minecraft:player_explosion` — the one with a death message that names the
// player — only when the primed TNT had an owner, which is exactly the
// `cause != null && entity != null` test in `DamageSources.explosion`.
void drain_explosion_damage(PlayState& st) {
  const int32_t eid = current_entity_id(st);
  if (eid < 0)
    return;
  std::vector<PendingExplosionDamage> mine;
  {
    std::lock_guard<std::mutex> lock(g_explosion_damage_mutex);
    for (auto it = g_pending_explosion_damage.begin(); it != g_pending_explosion_damage.end();) {
      if (it->player_entity_id != eid) {
        ++it;
        continue;
      }
      mine.push_back(*it);
      it = g_pending_explosion_damage.erase(it);
    }
  }
  for (const PendingExplosionDamage& hit : mine) {
    const bool owned = hit.owner_entity_id >= 0 && !hit.owner_name.empty();
    mc::world::DamageSource source;
    source.type =
        mc::world::damage_type_by_name(owned ? "player_explosion" : "explosion");
    source.direct_entity_id = hit.tnt_entity_id;
    source.causing_entity_id = owned ? hit.owner_entity_id : -1;
    source.causing_name = hit.owner_name;
    damage_player(st, source, hit.damage);
    if (st.death_announced)
      continue; // a corpse is not pushed anywhere
    write(*st.io, st.threshold,
          make_set_entity_motion(eid, hit.push_x, hit.push_y, hit.push_z));
  }
}

// --- status effects (Phase 3 milestone G) ---
//
// ServerPlayer.onEffectAdded / onEffectUpdated / onEffectsRemoved each send
// their packet to *this player only*, and that is not a shortcut: another
// client learns about someone else's effect from the entity data the particle
// list rides in (DATA_EFFECT_PARTICLES), not from an effect list of its own.
// Nothing here broadcasts.
void send_mob_effect(PlayState& st, const mc::world::MobEffectInstance& instance, bool blend) {
  const int32_t eid = current_entity_id(st);
  if (eid < 0 || !instance.def())
    return;
  write(*st.io, st.threshold,
        make_update_mob_effect(eid, instance.effect, instance.amplifier, instance.duration,
                               instance.ambient, instance.visible, instance.show_icon, blend));
}

void send_effect_removed(PlayState& st, int32_t effect) {
  const int32_t eid = current_entity_id(st);
  if (eid < 0)
    return;
  write(*st.io, st.threshold, make_remove_mob_effect(eid, effect));
}

// onEffectsRemoved: one remove packet per active effect. Called *before* the
// set is cleared, because the ids are what the packets carry.
void send_all_effects_removed(PlayState& st) {
  for (const mc::world::MobEffectInstance& instance : st.survival.effects.all())
    send_effect_removed(st, instance.effect);
}

// Applies everything an effect tick — or an effect landing — asked for, then the
// packets that describe it. Damage goes through damage_player so armour,
// enchantment protection, absorption and death all still apply: a Wither effect
// is a real killer, not a number subtracted off the health field.
void apply_effect_outcome(PlayState& st, const mc::world::EffectOutcome& outcome) {
  const mc::world::SurvivalContext attributes = survival_context(st);
  for (const mc::world::EffectEvent& event : outcome.events) {
    switch (event.kind) {
      case mc::world::EffectEventKind::kHeal:
        mc::world::heal(st.survival, event.amount, attributes.max_health);
        break;
      case mc::world::EffectEventKind::kDamage:
        // An unknown name yields a source apply_damage refuses, so a typo in the
        // effect's damage type cannot turn into free damage.
        if (event.damage_type) {
          mc::world::DamageSource source = source_of_type(event.damage_type);
          source.causing_entity_id = event.causing_entity_id;
          source.causing_name = event.causing_name;
          damage_player(st, source, event.amount);
        }
        break;
      case mc::world::EffectEventKind::kEat:
        mc::world::eat(st.survival, event.food, event.saturation);
        break;
      case mc::world::EffectEventKind::kExhaustion:
        mc::world::add_exhaustion(st.survival, event.amount);
        break;
      case mc::world::EffectEventKind::kAbsorb:
        // AbsorptionMobEffect.onEffectStarted -> setAbsorptionAmount, which
        // clamps to the MAX_ABSORPTION attribute the same effect contributes.
        st.survival.absorption =
            std::min(std::max(st.survival.absorption, event.amount), attributes.max_absorption);
        break;
    }
  }
  if (!outcome.added.empty() || !outcome.updated.empty() || !outcome.removed.empty()) {
    // A change to the effect set can change any attribute an effect modifies,
    // so the client is told the new numbers alongside the new icons
    // (onEffectUpdated's `doRefreshAttributes`).
    send_player_attributes(st);
  }
  for (int32_t effect : outcome.added)
    if (const mc::world::MobEffectInstance* instance = st.survival.effects.get(effect))
      send_mob_effect(st, *instance, /*blend=*/true);
  for (int32_t effect : outcome.updated)
    if (const mc::world::MobEffectInstance* instance = st.survival.effects.get(effect))
      send_mob_effect(st, *instance, /*blend=*/false);
  for (int32_t effect : outcome.removed)
    send_effect_removed(st, effect);
}

// LivingEntity.addEffect, packet side included: the instance lands, its
// onEffectStarted side effects are applied, and the client is told.
bool add_player_effect(PlayState& st, const mc::world::MobEffectInstance& instance) {
  mc::world::EffectOutcome outcome;
  const bool changed = st.survival.effects.add(instance, outcome);
  apply_effect_outcome(st, outcome);
  return changed;
}

void step_survival(PlayState& st) {
  // Entity.baseTick's `++tickCount`, the counter an infinite status effect
  // ticks against. It advances even for a corpse, because it is the entity's
  // age rather than part of its health.
  ++st.tick_count;
  if (st.survival.invulnerable_time > 0.0f)
    --st.survival.invulnerable_time;
  // Player.tick's `++attackStrengthTicker`, clamped to the current weapon's
  // delay (Player.getCurrentItemAttackStrengthDelay uses the *held* item, so
  // switching weapons mid-swing is what the client shows too).
  {
    const float attack_speed = static_cast<float>(mc::world::apply_attribute_modifiers(
        held_stack(st).attack_speed(), effect_modifiers_for(st, "minecraft:attack_speed")));
    const float delay = 20.0f / std::max(0.1f, attack_speed);
    if (static_cast<float>(st.attack_strength_ticks) < delay)
      ++st.attack_strength_ticks;
  }
  // Player.tick's `this.cooldowns.tick()`, which advances the player's cooldown
  // clock and drops the ranges that have run out. Each dropped group takes its
  // sweep off this client's hotbar icon (`ServerItemCooldowns.onCooldownEnded`
  // sends a duration of 0). A dead player's clock keeps running, exactly as
  // vanilla's does — the death check below is further down.
  for (const std::string& expired : st.cooldowns.tick())
    send_cooldown(st, expired, 0);
  // LivingEntity.tick: the kill credit ages out after 100 ticks.
  if (st.has_last_attacker && ++st.ticks_since_last_attacker > 100) {
    st.has_last_attacker = false;
    st.last_attacker = mc::world::DamageSource{};
  }
  drain_mob_damage(st);
  // The explosion hits the tick thread queued for this player, on the same
  // clock: a blast that caught them this tick lands here, before their own
  // survival tick below.
  drain_explosion_damage(st);
  // The splash potions that broke near this player, on the same clock and
  // through the same sink as everything else.
  drain_potion_effects(st);
  if (st.death_announced) {
    // A dead player is a corpse: nothing ticks but the clock.
    maybe_send_health(st);
    return;
  }
  // AbstractContainerMenu.stillValid, re-evaluated on every player tick
  // (ServerPlayer.doTick line 700, and the same test in tick at line 644): the
  // block the menu belongs to must still be there and the player within block
  // interaction range plus the menus' own 4.0 buffer — 8.5 blocks — or vanilla
  // closes the screen and hands the cursor back. `handle_window_click` checks
  // the window id and its state id instead, which says nothing about *where* the
  // player is: without this a client could stand in the void and keep clicking a
  // chest it left a hundred blocks ago. The player menu (window 0) belongs to no
  // block and is never closed this way.
  if (st.block_menu() && st.settings->world) {
    const std::string want =
        st.open.container ? st.open.container->block : std::string(menu_block_name(st.menu_kind));
    const bool there =
        want.empty() ||
        world_block_at(*st.settings, st.open.x, st.open.y, st.open.z).name == want;
    if (!there || !block_in_reach(st, st.open.x, st.open.y, st.open.z,
                                  mc::world::kContainerValidityBuffer)) {
      log::debug(st.name, " window ", st.open.id, " closed: the block at (", st.open.x, ", ",
                 st.open.y, ", ", st.open.z, ") is ", there ? "out of reach" : "gone");
      close_open_window(st, true);
    }
  }
  const mc::world::SurvivalContext ctx = survival_context(st);
  if (mc::world::tick_air(st.survival, ctx, 0.0))
    damage_player(st, source_of_type("drown"), 2.0f, kEntityEventDrownParticles);
  // Entity.baseTick's fire block, then `applyEffectsFromBlocks`'s pass over the
  // block the player is standing in — vanilla's order, and the reason a player
  // standing in fire takes `in_fire` from the first tick but does not *catch*
  // until the countdown has climbed its 20 ticks of immunity. Both damages go
  // through the one sink every other source uses.
  if (st.settings->world) {
    double px = 0.0, py = 0.0, pz = 0.0;
    player_position(st, &px, &py, &pz);
    if (st.survival.burning.tick(/*fire_immune=*/false))
      damage_player(st, source_of_type("on_fire"), 1.0f);
    float fire_damage = 0.0f;
    bool ignited = false;
    if (mc::world::fire_entity_inside(
            fire_world_for(*st.settings->world), px - kPlayerHalfWidth, py,
            pz - kPlayerHalfWidth, px + kPlayerHalfWidth, py + kPlayerHeight,
            pz + kPlayerHalfWidth, &fire_damage)) {
      // `nextInt(1, 3)`: one or two ticks added, which a player sees as the
      // countdown jumping rather than climbing.
      ignited = mc::world::fire_ignite(
          st.survival.burning, /*fire_immune=*/false, /*is_player=*/true,
          mc::world::kFireMinTicksToAdd +
              static_cast<int>(consume_unit() *
                               static_cast<double>(mc::world::kFireMaxTicksToAdd -
                                                   mc::world::kFireMinTicksToAdd)));
      damage_player(st, source_of_type("in_fire"), fire_damage);
    }
    // `Entity.isInRain`: the feet cell or the cell the head reaches, so a player
    // under a roof stays alight through the storm above it. Rain puts the fire
    // out here — the one way it ends that the player cannot end themselves —
    // before the countdown's tail runs.
    const int rain_x = static_cast<int>(std::floor(px));
    const int rain_z = static_cast<int>(std::floor(pz));
    const bool in_rain =
        weather_is_raining_at(st.settings->world, rain_x, static_cast<int>(std::floor(py)),
                              rain_z) ||
        weather_is_raining_at(st.settings->world, rain_x,
                              static_cast<int>(std::floor(py + kPlayerHeight)), rain_z);
    st.survival.burning.reset_if_not_burning(ignited, in_rain);
    // The flames the client draws: one packet per change, like vanilla's
    // SynchedEntityData, on the player's own stream.
    const bool on_fire = st.survival.burning.on_fire();
    if (on_fire != st.fire_flag_sent) {
      st.fire_flag_sent = on_fire;
      const int32_t eid = current_entity_id(st);
      if (eid >= 0) {
        write(*st.io, st.threshold, mc::server::make_shared_flags(eid, on_fire));
        // ...and the registry's copy, which is what a water bottle thrown by
        // someone else reads on the tick thread.
        std::lock_guard<std::mutex> lock(g_players_mutex);
        for (Player& p : g_players)
          if (p.entity_id == eid)
            p.on_fire = on_fire;
      }
    }
  }
  // LivingEntity.tick's `tickEffects()`, which runs after baseTick's air block
  // and before ServerPlayer.doTick's FoodData.tick. Each instance decides for
  // itself whether this is its tick; what it asks for then goes through the same
  // sinks as every other source of healing and damage.
  {
    const mc::world::EffectTickContext effect_ctx{st.survival.health, ctx.max_health,
                                                 st.survival.absorption};
    mc::world::EffectOutcome outcome;
    st.survival.effects.tick(static_cast<int>(st.tick_count), effect_ctx, outcome);
    apply_effect_outcome(st, outcome);
    // An effect that vanished this tick takes its attributes with it, and
    // LivingEntity.onAttributeUpdated clamps what the attribute bounds: health
    // to the dropped MAX_HEALTH, absorption to the dropped MAX_ABSORPTION.
    if (!outcome.added.empty() || !outcome.removed.empty()) {
      const mc::world::SurvivalContext after = survival_context(st);
      if (st.survival.health > after.max_health)
        st.survival.health = after.max_health;
      st.survival.absorption = std::min(st.survival.absorption, after.max_absorption);
    }
  }
  if (mc::world::tick_food(st.survival, ctx).starve_due)
    damage_player(st, source_of_type("starve"), 1.0f);
  maybe_send_health(st);
}

// The clock: any recognized serverbound packet advances the survival tick by
// however many whole 50 ms game ticks have elapsed, capped so a long stall (a
// debugger, a suspended laptop) does not dump ten seconds of starvation at once.
void tick_survival_on_packet(PlayState& st) {
  // `PLUSMC_SURVIVAL_CLOCK=packet` (session.h) counts packets instead of wall
  // time: one tick per packet, no catch-up. A vanilla client already sends one
  // packet per game tick, so this is the same 20 Hz without the wall clock's
  // dependence on how long the session happens to have been idle — which is
  // what a test measuring an effect's duration or an item cooldown needs.
  if (st.settings->survival_clock_packet) {
    step_survival(st);
    // An item use advances on the same clock (LivingEntity.updateUsingItem).
    if (st.use_ticks_left > 0 && --st.use_ticks_left == 0)
      complete_item_use(st);
    return;
  }
  const int64_t now = monotonic_ms();
  if (st.survival_tick_ms == 0) {
    st.survival_tick_ms = now;
    return;
  }
  st.survival_remainder_ms += now - st.survival_tick_ms;
  st.survival_tick_ms = now;
  constexpr int64_t kTickMs = 50;
  constexpr int64_t kMaxCatchUpTicks = 20; // one second
  int64_t ticks = st.survival_remainder_ms / kTickMs;
  if (ticks <= 0)
    return;
  st.survival_remainder_ms -= ticks * kTickMs;
  if (ticks > kMaxCatchUpTicks)
    ticks = kMaxCatchUpTicks;
  for (int64_t i = 0; i < ticks; ++i) {
    step_survival(st);
    // An item use advances on the same clock (LivingEntity.updateUsingItem).
    if (st.use_ticks_left > 0 && --st.use_ticks_left == 0)
      complete_item_use(st);
  }
}

// Movement bookkeeping shared by the three move packets: the fall distance and
// landing damage (Entity.checkFallDamage) and the sprint exhaustion of
// ServerPlayer.checkMovementStatistics. Walking costs nothing in vanilla, and
// sprinting costs 0.1 exhaustion a metre; the airborne and swimming branches
// are skipped because there is no fluid or climbable model.
void apply_movement_effects(PlayState& st, double x, double y, double z, bool on_ground) {
  // The on-ground flag is Player.onGround: the critical-hit test reads it.
  st.on_ground = on_ground;
  if (!st.have_last_pos) {
    st.last_x = x;
    st.last_y = y;
    st.last_z = z;
    st.have_last_pos = true;
    return;
  }
  const double dy = y - st.last_y;
  const double dx = x - st.last_x;
  const double dz = z - st.last_z;
  st.last_x = x;
  st.last_y = y;
  st.last_z = z;
  // A packet that moved the player a long way is a teleport, not a fall
  // (vanilla answers it with its own "moved too quickly" teleport): charging
  // fall damage for it would punish a lag spike.
  const double travelled = std::sqrt(dx * dx + dy * dy + dz * dz);
  if (travelled > 64.0) {
    st.survival.fall_distance = 0.0;
    return;
  }
  apply_fall_damage(st, dy, on_ground);
  if (dy > 0.0)
    st.survival.fall_distance = 0.0; // Entity.resetFallDistance on moving upwards
  if (on_ground && st.sprinting) {
    const double horizontal = std::sqrt(dx * dx + dz * dz);
    if (horizontal > 0.0)
      mc::world::add_exhaustion(st.survival, static_cast<float>(0.1 * horizontal));
  }
}

// The mob names /summon accepts, for its usage and "unknown entity" messages.
const char* mob_names_hint();

// `/effect` and `/enchant` print an element's name in their feedback. Vanilla
// sends the translatable `effect.minecraft.<name>` / `enchantment.minecraft
// .<name>` component and lets the client localise it; the feedback channel here
// is plain text, so the honest equivalent is the identifier, prettified.
std::string prettify_identifier(std::string name) {
  const size_t colon = name.find(':');
  if (colon != std::string::npos)
    name = name.substr(colon + 1);
  for (char& c : name)
    if (c == '_')
      c = ' ';
  if (!name.empty())
    name[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
  return name;
}

std::string effect_display_name(const mc::world::GeneratedMobEffect& effect) {
  return prettify_identifier(effect.name);
}

// Enchantment.getFullname: the description, plus the level when it is not the
// only level the enchantment has ("Sharpness V", but a bare "Mending").
std::string enchantment_display_name(const mc::world::GeneratedEnchantment& enchantment,
                                     int level) {
  std::string name = prettify_identifier(enchantment.name);
  if (level != 1 || enchantment.max_level != 1)
    name += " " + std::to_string(level);
  return name;
}

// Whether `target` names another player that is actually connected, so the
// "not yet supported" and "not found" messages stay distinct. Every command
// that is self-only repeats this shape.
bool other_player_connected(const std::string& target) {
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& pl : g_players)
    if (mc::server::cmd::name_equals_ci(pl.name, target))
      return true;
  return false;
}

// Parses a base-10 integer token, rejecting trailing junk and overflow.
bool parse_int_tok(const std::string& s, int* out) {
  if (s.empty())
    return false;
  errno = 0;
  char* end = nullptr;
  const long v = std::strtol(s.c_str(), &end, 10);
  if (end == s.c_str() || *end != '\0' || errno == ERANGE)
    return false;
  if (v < INT32_MIN || v > INT32_MAX)
    return false;
  *out = static_cast<int>(v);
  return true;
}

// `/setblock`'s `<block>[key=value,...]` token, resolved the way vanilla's
// `BlockStateParser` resolves it: from the block's *default* state, so every
// property the caller does not name keeps its default. That distinction is the
// point of the command — `/setblock <pos> oak_leaves` writes the state world
// generation writes (`persistent=false, distance=7`, which decays), while the
// leaf a player *places* is persistent and never does.
//
// A property the block does not carry is an error rather than a no-op: vanilla
// fails the parse, and silently ignoring it would let a typo produce a state the
// caller did not ask for and cannot see.
bool parse_block_state_token(const std::string& token, mc::world::BlockStateKey* out,
                             int32_t* out_id) {
  const size_t bracket = token.find('[');
  std::string name = bracket == std::string::npos ? token : token.substr(0, bracket);
  std::string props;
  if (bracket != std::string::npos) {
    if (token.size() < bracket + 2 || token.back() != ']')
      return false;
    props = token.substr(bracket + 1, token.size() - bracket - 2);
  }
  if (name.find(':') == std::string::npos)
    name = "minecraft:" + name;
  const std::optional<mc::world::DefaultBlockState> def = mc::world::default_block_state(name);
  if (!def)
    return false;
  mc::world::BlockStateKey key = def->key;
  size_t pos = 0;
  while (pos < props.size()) {
    const size_t comma = props.find(',', pos);
    const std::string pair =
        props.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
    const size_t eq = pair.find('=');
    if (eq == std::string::npos)
      return false;
    const std::string prop = pair.substr(0, eq);
    std::string value = mc::server::cmd::lower_ascii(pair.substr(eq + 1));
    const std::optional<int> is_int = mc::world::state_prop_int(key.properties, prop);
    const std::optional<bool> is_bool = mc::world::state_prop_bool(key.properties, prop);
    if (!is_int && !is_bool)
      return false;
    if (is_bool) {
      if (value != "true" && value != "false")
        return false;
    } else {
      if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
        return false;
    }
    key = mc::world::state_with_prop_value(key, prop, value);
    if (comma == std::string::npos)
      break;
    pos = comma + 1;
  }
  const std::optional<int32_t> id = mc::world::full_block_states().lookup(key);
  if (!id)
    return false;
  *out = key;
  *out_id = *id;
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
    // The item argument, including the one component this server can build:
    // `potion[potion_contents={potion:"minecraft:healing"}]`. The registry name
    // the feedback below prints is the resolved item's, so a component argument
    // reports the item it names rather than the whole bracket expression.
    int32_t iid = -1;
    std::optional<mc::world::StackPotionContents> contents;
    std::string argument_error;
    if (!mc::world::parse_item_with_potion(toks[2], &iid, &contents, &argument_error)) {
      send_feedback(st, argument_error);
      return true;
    }
    const std::string norm(mc::world::ItemRegistry::instance().name_of(iid));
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
    // The component the argument named, if any. A potion with no contents is
    // what a plain bottle is, which is why an absent component is not an error.
    if (contents)
      stack.potion_contents = std::move(contents);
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
  if (cmd == "xp" || cmd == "experience") {
    // ExperienceCommand: /xp <add|set> <target> <amount> [points|levels] and
    // /xp query <target> <points|levels> — the unit defaults to points, and
    // `/xp set ... points` is refused above the current level's bar (vanilla's
    // `cannot set experience points above the limit of N`).
    //
    // Targeting is self-only for now (`@s`/`@p`, or your own name): the bar is
    // part of the session's own state, not of the player registry, so another
    // player's is out of reach — the boundary /gamemode has today too.
    if (toks.size() < 3) {
      send_feedback(
          st, "Usage: /xp <add|set> <target> <amount> [points|levels], /xp query <target> "
              "<points|levels>");
      return true;
    }
    std::string sub = toks[1];
    for (char& c : sub)
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    auto lower = [](std::string s) {
      for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      return s;
    };
    auto parse_int = [](const std::string& s, int* out) -> bool {
      if (s.empty())
        return false;
      errno = 0;
      char* end = nullptr;
      const long v = std::strtol(s.c_str(), &end, 10);
      if (end == s.c_str() || *end != '\0' || errno == ERANGE)
        return false;
      if (v < INT32_MIN || v > INT32_MAX)
        return false;
      *out = static_cast<int>(v);
      return true;
    };
    const std::string target = toks[2];
    const std::string lower_target = lower(target);
    const bool self = lower_target == "@s" || lower_target == "@p" || lower_target == lower(st.name);
    if (!self) {
      bool found = false;
      {
        std::lock_guard<std::mutex> lock(g_players_mutex);
        for (const auto& pl : g_players)
          if (lower(pl.name) == lower_target) {
            found = true;
            break;
          }
      }
      send_feedback(st, found ? "Changing another player's experience is not yet supported"
                              : "Player '" + target + "' not found");
      return true;
    }
    if (sub == "add" || sub == "set") {
      if (toks.size() < 4) {
        send_feedback(st, "Usage: /xp " + sub + " <target> <amount> [points|levels]");
        return true;
      }
      int amount = 0;
      if (!parse_int(toks[3], &amount)) {
        send_feedback(st, "Invalid amount '" + toks[3] + "' (an integer)");
        return true;
      }
      const std::string unit = toks.size() >= 5 ? lower(toks[4]) : "points";
      if (unit != "points" && unit != "levels") {
        send_feedback(st, "Unknown unit '" + toks[4] + "' (points|levels)");
        return true;
      }
      const bool levels = unit == "levels";
      if (sub == "add") {
        if (levels)
          give_experience_levels(st, amount);
        else
          give_experience_points(st, amount);
        send_feedback(st, "Gave " + std::to_string(amount) + (levels ? " experience levels to "
                                                                         : " experience points to ") +
                              st.name);
      } else {
        if (levels) {
          set_experience_levels(st, amount);
        } else if (amount >= xp_needed_for_next_level(experience_level(st))) {
          // `set points` is a fraction of the *current* level's bar, so an
          // amount that would fill it is rejected rather than rounded up.
          send_feedback(st, "Cannot set experience points above the limit of " +
                                std::to_string(xp_needed_for_next_level(experience_level(st))));
          return true;
        } else {
          set_experience_points(st, amount);
        }
        send_feedback(st, levels ? "Set " + st.name + "'s experience level to " +
                                       std::to_string(amount)
                                 : "Set " + st.name + "'s experience points to " +
                                       std::to_string(amount));
      }
      log::info(st.name, " xp ", sub, " ", amount, levels ? " levels" : " points");
      return true;
    }
    if (sub == "query") {
      if (toks.size() < 4) {
        send_feedback(st, "Usage: /xp query <target> <points|levels>");
        return true;
      }
      const std::string unit = lower(toks[3]);
      if (unit == "levels")
        send_feedback(st, st.name + " has " + std::to_string(experience_level(st)) + " experience levels");
      else if (unit == "points")
        send_feedback(st, st.name + " has " + std::to_string(experience_points(st)) +
                              " experience points");
      else
        send_feedback(st, "Unknown unit '" + toks[3] + "' (points|levels)");
      return true;
    }
    send_feedback(st, "Unknown /xp subcommand '" + toks[1] + "'");
    return true;
  }
  if (cmd == "weather") {
    // WeatherCommand: `/weather <clear|rain|thunder> [duration]`. The duration
    // is in game ticks (vanilla's TimeArgument; a plain integer is ticks, and
    // the `d`/`s` suffixes parse_time_value knows are its other units). With no
    // duration the mode's own distribution samples one — a clear spell from
    // RAIN_DELAY, rain from RAIN_DURATION, thunder from THUNDER_DURATION, which
    // is vanilla's own choice of default per mode.
    if (toks.size() < 2) {
      send_feedback(st, "Usage: /weather <clear|rain|thunder> [duration]");
      return true;
    }
    std::string mode = toks[1];
    for (char& c : mode)
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    int duration = 0;
    bool have_duration = false;
    if (toks.size() >= 3) {
      const auto v = mc::server::cmd::parse_time_value(toks[2]);
      if (!v || *v <= 0) {
        send_feedback(st, "Invalid duration '" + toks[2] + "'");
        return true;
      }
      duration = static_cast<int>(std::min<int64_t>(*v, INT32_MAX));
      have_duration = true;
    }
    // `setClear` / `setRain` / `setThunder`: (clearTime, weatherTime, raining,
    // thundering). Thunder also rains, in vanilla and here.
    if (mode == "clear") {
      const int ticks = have_duration
                            ? duration
                            : weather_sample_default(mc::world::kRainDelayMin,
                                                     mc::world::kRainDelayMax);
      set_weather_parameters(ticks, 0, /*raining=*/false, /*thundering=*/false);
      send_feedback(st, "Set the weather to clear");
      log::info(st.name, " weather -> clear for ", ticks, " ticks");
      return true;
    }
    if (mode == "rain") {
      const int ticks = have_duration
                            ? duration
                            : weather_sample_default(mc::world::kRainDurationMin,
                                                     mc::world::kRainDurationMax);
      set_weather_parameters(0, ticks, /*raining=*/true, /*thundering=*/false);
      send_feedback(st, "Set the weather to rain");
      log::info(st.name, " weather -> rain for ", ticks, " ticks");
      return true;
    }
    if (mode == "thunder") {
      const int ticks = have_duration
                            ? duration
                            : weather_sample_default(mc::world::kThunderDurationMin,
                                                     mc::world::kThunderDurationMax);
      set_weather_parameters(0, ticks, /*raining=*/true, /*thundering=*/true);
      send_feedback(st, "Set the weather to thunder");
      log::info(st.name, " weather -> thunder for ", ticks, " ticks");
      return true;
    }
    send_feedback(st, "Unknown weather '" + toks[1] + "'");
    return true;
  }
  if (cmd == "kill") {
    // KillCommand: `/kill [targets]`. `LivingEntity.kill` is
    // `hurtServer(damageSources().genericKill(), Float.MAX_VALUE)`, which is why
    // the damage type matters: generic_kill bypasses armour, invulnerability
    // and resistance, so `/kill` takes a creative player down where `/damage`
    // cannot.
    //
    // Targeting is self-only, like /gamemode and /xp (the survival state is the
    // session's, not the registry's).
    if (toks.size() >= 2 && !mc::server::cmd::target_is_self(toks[1], st.name)) {
      bool found = false;
      {
        std::lock_guard<std::mutex> lock(g_players_mutex);
        for (const auto& pl : g_players)
          if (mc::server::cmd::name_equals_ci(pl.name, toks[1])) {
            found = true;
            break;
          }
      }
      send_feedback(st, found ? "Killing other players is not yet supported"
                              : "Player '" + toks[1] + "' not found");
      return true;
    }
    if (st.death_announced) {
      send_feedback(st, "You are already dead");
      return true;
    }
    // Float.MAX_VALUE is the raw amount; the pipeline's own clamps keep it from
    // doing anything strange (a NaN/Inf amount becomes Float.MAX_VALUE there).
    damage_player(st, source_of_type("generic_kill"), 3.4028235e38f);
    send_feedback(st, "Killed " + st.name);
    return true;
  }
  if (cmd == "damage") {
    // DamageCommand: /damage <target> <amount> [<damageType>], with the
    // `at <location>` and `by <entity>` clauses not modelled (there is no
    // position or attacker model for damage yet). The type argument accepts the
    // same forms as the registry names elsewhere: "fall", "minecraft:fall",
    // "minecraft:fall " — see normalize_element_name.
    //
    // Success and failure are exactly vanilla's: the command reports the amount
    // when the hit lands and `commands.damage.invulnerable` when it does not
    // (a creative player, or a damage type the target is immune to).
    if (toks.size() < 3) {
      send_feedback(st, "Usage: /damage <target> <amount> [damageType]");
      return true;
    }
    if (!mc::server::cmd::target_is_self(toks[1], st.name)) {
      bool found = false;
      {
        std::lock_guard<std::mutex> lock(g_players_mutex);
        for (const auto& pl : g_players)
          if (mc::server::cmd::name_equals_ci(pl.name, toks[1])) {
            found = true;
            break;
          }
      }
      send_feedback(st, found ? "Damaging other players is not yet supported"
                              : "Player '" + toks[1] + "' not found");
      return true;
    }
    float amount = 0.0f;
    {
      errno = 0;
      char* end = nullptr;
      const float v = std::strtof(toks[2].c_str(), &end);
      if (end == toks[2].c_str() || *end != '\0' || errno == ERANGE || !(v >= 0.0f)) {
        send_feedback(st, "Invalid amount '" + toks[2] + "' (a non-negative number)");
        return true;
      }
      amount = v;
    }
    // No type given means `damageSources().generic()`.
    const mc::world::GeneratedDamageType* type =
        toks.size() >= 4 ? mc::world::damage_type_by_name(toks[3])
                         : mc::world::damage_type_by_name("generic");
    if (!type) {
      send_feedback(st, "Unknown damage type '" + toks[3] + "'");
      return true;
    }
    mc::world::DamageSource source = source_of_type(type->name);
    const float before = st.survival.health;
    damage_player(st, source, amount);
    if (st.survival.health == before && !st.death_announced) {
      // Vanilla throws `commands.damage.invulnerable` when hurtServer refuses.
      send_feedback(st, "Could not damage " + st.name + " (invulnerable?)");
      return true;
    }
    send_feedback(st, "Applied " + toks[2] + " damage to " + st.name);
    log::info(st.name, " damage ", toks[2], " ", type->name);
    return true;
  }
  if (cmd == "effect") {
    // EffectCommands: `/effect clear [targets] [effect]` and
    // `/effect give <targets> <effect> [seconds|infinite] [amplifier]
    // [hideParticles]`. Targeting is self-only for the same reason /xp and
    // /kill are — the effect set is the session's own state.
    //
    // Two refusals are vanilla's own and both are worth having:
    //   * `give` fails when `LivingEntity.addEffect` reports that nothing
    //     changed, which is what makes a *weaker or shorter* repeat a no-op
    //     rather than a downgrade (MobEffectInstance.update only ever
    //     strengthens an instance);
    //   * `clear` fails when there was nothing to remove.
    if (toks.size() < 2) {
      send_feedback(st, "Usage: /effect <clear|give> ...");
      return true;
    }
    const std::string sub = mc::server::cmd::lower_ascii(toks[1]);
    // `clear [targets] [effect]`: the target may be omitted (vanilla's
    // `clearEffects` runs on the source entity).
    auto take_self_target = [&](size_t index) -> bool {
      if (toks.size() <= index)
        return true;
      if (mc::server::cmd::target_is_self(toks[index], st.name))
        return true;
      send_feedback(st, other_player_connected(toks[index])
                            ? "Changing another player's effects is not yet supported"
                            : "Player '" + toks[index] + "' not found");
      return false;
    };
    if (sub == "clear") {
      if (toks.size() >= 3 && !take_self_target(2))
        return true;
      // `/effect clear <targets> <effect>` names one; `/effect clear [targets]`
      // takes them all. (A bare third token is parsed as *targets*, exactly as
      // brigadier's EntityArgument would — `/effect clear speed` is a player
      // lookup, not an effect name.)
      if (toks.size() >= 4) {
        const mc::world::GeneratedMobEffect* effect =
            mc::world::mob_effect_by_name(toks[3]);
        if (!effect) {
          send_feedback(st, "Unknown effect '" + toks[3] + "'");
          return true;
        }
        const int32_t id = mc::world::mob_effect_id_of(*effect);
        if (!st.survival.effects.remove(id)) {
          send_feedback(st, st.name + " does not have " + effect_display_name(*effect));
          return true;
        }
        send_effect_removed(st, id);
        send_player_attributes(st);
        send_feedback(st, "Removed " + effect_display_name(*effect) + " from " + st.name);
        return true;
      }
      if (st.survival.effects.empty()) {
        send_feedback(st, "There are no effects to remove from " + st.name);
        return true;
      }
      send_all_effects_removed(st);
      st.survival.effects.remove_all();
      send_player_attributes(st);
      send_feedback(st, "Removed every effect from " + st.name);
      return true;
    }
    if (sub != "give") {
      send_feedback(st, "Unknown /effect subcommand '" + toks[1] + "' (clear|give)");
      return true;
    }
    if (toks.size() < 4) {
      send_feedback(st, "Usage: /effect give <targets> <effect> [seconds|infinite] [amplifier] "
                        "[hideParticles]");
      return true;
    }
    if (!take_self_target(2))
      return true;
    const mc::world::GeneratedMobEffect* effect = mc::world::mob_effect_by_name(toks[3]);
    if (!effect) {
      send_feedback(st, "Unknown effect '" + toks[3] + "'");
      return true;
    }
    // `seconds` is absent, `infinite`, or 1..1000000. -2 is "absent"; -1 is
    // infinite, which is the one value the grammar cannot spell out.
    int seconds = -2;
    if (toks.size() >= 5) {
      if (mc::server::cmd::lower_ascii(toks[4]) == "infinite") {
        seconds = -1;
      } else if (!parse_int_tok(toks[4], &seconds) || seconds < 1 || seconds > 1000000) {
        send_feedback(st, "Invalid seconds '" + toks[4] + "' (1-1000000 or infinite)");
        return true;
      }
    }
    int amplifier = 0;
    if (toks.size() >= 6) {
      if (!parse_int_tok(toks[5], &amplifier) || amplifier < 0 ||
          amplifier > mc::world::kMaxEffectAmplifier) {
        send_feedback(st, "Invalid amplifier '" + toks[5] + "' (0-" +
                              std::to_string(mc::world::kMaxEffectAmplifier) + ")");
        return true;
      }
    }
    bool visible = true;
    if (toks.size() >= 7) {
      const std::string flag = mc::server::cmd::lower_ascii(toks[6]);
      if (flag != "true" && flag != "false") {
        send_feedback(st, "Invalid hideParticles '" + toks[6] + "' (true|false)");
        return true;
      }
      visible = flag != "true";
    }
    // EffectCommands.giveEffect's duration ladder. Note the instantaneous
    // branch: a *positive* seconds is taken as ticks rather than x20 because an
    // instantaneous effect fires once, and 1 is the duration vanilla gives it
    // when no seconds are named at all.
    int duration = 0;
    if (seconds == -2)
      duration = effect->instantaneous ? 1 : 600;
    else if (seconds == -1)
      duration = mc::world::kInfiniteEffectDuration;
    else
      duration = effect->instantaneous ? seconds : seconds * 20;

    mc::world::MobEffectInstance instance;
    instance.effect = mc::world::mob_effect_id_of(*effect);
    instance.duration = duration;
    instance.amplifier = amplifier;
    instance.ambient = false;
    instance.visible = visible;
    instance.show_icon = visible;
    if (!add_player_effect(st, instance)) {
      send_feedback(st, "Unable to apply effect to " + st.name);
      return true;
    }
    log::info(st.name, " effect ", effect->name, " ", duration, "t amp ", amplifier);
    send_feedback(st, "Applied " + effect_display_name(*effect) + " to " + st.name + " for " +
                          std::to_string(duration / 20) + " seconds");
    return true;
  }
  if (cmd == "enchant") {
    // EnchantCommand: `/enchant <targets> <enchantment> [level]`, self-only.
    // The three refusals are vanilla's, in vanilla's order: a level above the
    // enchantment's own max_level, an item the enchantment does not list in its
    // supported_items, and an item already carrying an incompatible
    // enchantment. A level of 0 is legal and *removes* the enchantment —
    // `ItemEnchantments.Mutable.set` is a set, not an add.
    //
    // Note the compatibility rule's sharp edge, straight from
    // Enchantment.areCompatible: an item that already has the enchantment
    // counts as incompatible with itself, so re-running `/enchant` with a
    // *higher* level is refused (`commands.enchant.failed.incompatible`).
    if (toks.size() < 3) {
      send_feedback(st, "Usage: /enchant <targets> <enchantment> [level]");
      return true;
    }
    if (!mc::server::cmd::target_is_self(toks[1], st.name)) {
      send_feedback(st, other_player_connected(toks[1])
                            ? "Enchanting another player's item is not yet supported"
                            : "Player '" + toks[1] + "' not found");
      return true;
    }
    const mc::world::GeneratedEnchantment* enchantment =
        mc::world::enchantment_by_name(toks[2]);
    if (!enchantment) {
      send_feedback(st, "Unknown enchantment '" + toks[2] + "'");
      return true;
    }
    int level = 1;
    if (toks.size() >= 4 && (!parse_int_tok(toks[3], &level) || level < 0)) {
      send_feedback(st, "Invalid level '" + toks[3] + "' (0 or more)");
      return true;
    }
    if (level > enchantment->max_level) {
      send_feedback(st, std::to_string(level) + " is higher than the maximum level of " +
                            std::to_string(enchantment->max_level) +
                            " supported by that enchantment");
      return true;
    }
    const int inv_slot = st.held_slot;
    const mc::world::ItemStack& held = st.inventory.get(inv_slot);
    if (held.empty()) {
      send_feedback(st, st.name + " is not holding any item");
      return true;
    }
    const std::string item_name = item_name_of(held);
    if (!mc::world::enchantment_supports_item(*enchantment, held.item) ||
        !mc::world::enchantment_compatible_with(held, *enchantment)) {
      send_feedback(st, "[" + item_name + "] cannot support that enchantment");
      return true;
    }
    mc::world::ItemStack enchanted = held;
    enchanted.set_enchantment(mc::world::enchantment_id_of(*enchantment), level);
    st.inventory.set(inv_slot, enchanted);
    // The `minecraft:enchantments` component is what the client draws the glint
    // from, so the slot has to be re-sent — a changed server-side stack that no
    // packet mentions is an enchantment the player never sees. Window 0 is the
    // right address even with a container open: the client maps container id 0
    // to its own InventoryMenu whatever screen is up (the same reason
    // handleSetCreativeModeSlot writes through it).
    sync_player_slot(st, inv_slot);
    log::info(st.name, " enchant ", enchantment->name, " ", level);
    send_feedback(st, "Applied enchantment " + enchantment_display_name(*enchantment, level) +
                          " to " + st.name + "'s item");
    return true;
  }
  if (cmd == "setblock") {
    // SetBlockCommand: `/setblock <x> <y> <z> <block>[properties]
    // [replace|destroy|keep]`. The coordinates may be `~`/`~N` relative to the
    // player, like vanilla's; the mode is `replace` unless named.
    //
    // This is the command that makes the randomly ticking blocks reachable
    // without a world generator: `/setblock <pos> oak_leaves` writes the state
    // world generation writes, non-persistent and at distance 7, which is the
    // state that *decays* (world/leaves.h).
    if (toks.size() < 5) {
      send_feedback(st, "Usage: /setblock <x> <y> <z> <block>[properties]"
                        " [replace|destroy|keep]");
      return true;
    }
    if (!st.settings->world) {
      send_feedback(st, "No world loaded");
      return true;
    }
    double sx = 0.0, sy = 0.0, sz = 0.0;
    player_position(st, &sx, &sy, &sz);
    const std::optional<double> tx = mc::server::cmd::parse_coord(toks[1], sx);
    const std::optional<double> ty = mc::server::cmd::parse_coord(toks[2], sy);
    const std::optional<double> tz = mc::server::cmd::parse_coord(toks[3], sz);
    if (!tx || !ty || !tz) {
      send_feedback(st, "Invalid position");
      return true;
    }
    const int bx = static_cast<int>(std::floor(*tx));
    const int by = static_cast<int>(std::floor(*ty));
    const int bz = static_cast<int>(std::floor(*tz));
    if (!is_y_in_world(by, *st.settings) || bx < -30000000 || bx > 30000000 || bz < -30000000 ||
        bz > 30000000) {
      send_feedback(st, "That position is outside the world");
      return true;
    }
    std::string mode = "replace";
    if (toks.size() >= 6) {
      mode = mc::server::cmd::lower_ascii(toks[5]);
      if (mode != "replace" && mode != "destroy" && mode != "keep") {
        send_feedback(st, "Unknown mode '" + toks[5] + "' (replace, destroy or keep)");
        return true;
      }
    }
    mc::world::BlockStateKey key;
    int32_t state_id = -1;
    if (!parse_block_state_token(toks[4], &key, &state_id)) {
      send_feedback(st, "Unknown block or property: '" + toks[4] + "'");
      return true;
    }
    const mc::world::BlockStateKey previous = world_block_at(*st.settings, bx, by, bz);
    // `keep` only writes into air (SetBlockCommand's KEEP mode), and answers
    // with the failure vanilla reports.
    if (mode == "keep" && previous.name != "minecraft:air") {
      send_feedback(st, "Could not set the block: it is not air");
      return true;
    }
    st.settings->world->set_block_state(tick_chunk_of(bx), tick_chunk_of(bz), tick_local_of(bx),
                                        by, tick_local_of(bz), key);
    broadcast_block_update(bx, by, bz, state_id);
    // The neighbour half of `Level.setBlock(..., 3)`: with no general
    // neighbour-update pass, a leaf next to the change learns about it here and
    // schedules its own distance update (world/leaves.h). A fire written this
    // way also starts its own scheduled clock (`FireBlock.onPlace`).
    mc::world::leaves_notify_neighbours_of_change(random_tick_level_for(st.settings->world), bx,
                                                 by, bz, key);
    if (key.name == mc::world::kFireBlock)
      schedule_new_fire(bx, by, bz);
    if (mode == "destroy" && previous.name != "minecraft:air") {
      for (const mc::world::BlockDrop& drop : mc::world::resolve_block_drops(previous, "")) {
        if (drop.count > 0)
          spawn_item_drop(bx, by, bz, drop);
      }
    }
    send_feedback(st, "Changed the block at " + std::to_string(bx) + ", " + std::to_string(by) +
                          ", " + std::to_string(bz) + " to " + key.name);
    log::info(st.name, " setblock ", key.name, "[", key.properties, "] at (", bx, ",", by, ",",
              bz, ")");
    return true;
  }
  if (cmd == "summon") {
    // /summon <entity> [count] — the six mobs world/mob_table.h carries. Vanilla's
    // command also takes a position and an NBT compound; this server has neither
    // a spawn-position parser nor an entity-tag model, so `count` mobs land in a
    // small ring around the summoner (which is also what makes the command
    // testable from a wire test without knowing where the player stands).
    if (toks.size() < 2) {
      send_feedback(st, "Usage: /summon <" + std::string(mob_names_hint()) + "> [count]");
      return true;
    }
    const mc::world::GeneratedMob* type = mc::world::mob_by_name(toks[1]);
    if (type == nullptr) {
      send_feedback(st, "Unknown entity '" + toks[1] + "' (known: " + mob_names_hint() + ")");
      return true;
    }
    int count = 1;
    if (toks.size() >= 3) {
      errno = 0;
      char* end = nullptr;
      const long v = std::strtol(toks[2].c_str(), &end, 10);
      if (end == toks[2].c_str() || *end != '\0' || errno == ERANGE || v < 1 || v > 16) {
        send_feedback(st, "Invalid count '" + toks[2] + "' (1-16)");
        return true;
      }
      count = static_cast<int>(v);
    }
    double px = 0.0, py = 0.0, pz = 0.0;
    player_position(st, &px, &py, &pz);
    const float yaw = player_yaw(st);
    for (int i = 0; i < count; ++i) {
      // A ring 2 blocks out, so a pack does not spawn inside one another.
      const double angle = 2.0 * 3.14159265358979323846 * static_cast<double>(i) /
                           static_cast<double>(count);
      spawn_mob(*type, px + std::cos(angle) * 2.0, py, pz + std::sin(angle) * 2.0, yaw);
    }
    send_feedback(st, "Summoned " + std::to_string(count) + " " + type->name);
    return true;
  }
  if (cmd == "mobs") {
    // /mobs          — what is alive and how much of it
    // /mobs kill     — despawn everything (vanilla's /kill @e[type=...] shaped
    //                  for a server with no entity selector parsers)
    bool kill = false;
    if (toks.size() >= 2) {
      const std::string sub = mc::server::cmd::lower_ascii(toks[1]);
      if (sub != "kill") {
        send_feedback(st, "Usage: /mobs [kill]");
        return true;
      }
      kill = true;
    }
    std::vector<std::pair<std::string, int>> tally;
    std::vector<int32_t> removed;
    {
      std::lock_guard<std::mutex> lock(g_mobs_mutex);
      for (const mc::world::Mob& mob : g_mobs) {
        if (!mob.type)
          continue;
        bool seen = false;
        for (auto& entry : tally)
          if (entry.first == mob.type->name) {
            ++entry.second;
            seen = true;
            break;
          }
        if (!seen)
          tally.emplace_back(mob.type->name, 1);
        if (kill)
          removed.push_back(mob.entity_id);
      }
      if (kill) {
        const size_t total = g_mobs.size();
        g_mobs.clear();
        tally.clear();
        // Every client keeps its own copy of the entities it was told about, so
        // emptying the registry without a remove_entities would leave the mobs
        // standing in the world (and hittable on the client) until it rejoined.
        if (!removed.empty()) {
          const std::vector<uint8_t> despawn = make_remove_entity_ids(removed);
          std::lock_guard<std::mutex> players_lock(g_players_mutex);
          for (const auto& p : g_players)
            write(*p.io, p.threshold, despawn);
        }
        send_feedback(st, "Removed " + std::to_string(total) + " entities");
        log::info(st.name, " /mobs kill removed ", total);
        return true;
      }
    }
    if (tally.empty()) {
      send_feedback(st, "No mobs are loaded");
      return true;
    }
    std::string text = "Mobs: ";
    for (const auto& entry : tally)
      text += entry.first + " x" + std::to_string(entry.second) + " ";
    send_feedback(st, text);
    return true;
  }
  send_feedback(st, "Unknown command '/" + cmd + "'");
  return true;
}

// The mob names /summon accepts, for the usage and "unknown entity" messages.
const char* mob_names_hint() {
  static const std::string names = [] {
    std::string out;
    for (int i = 0; i < mc::world::kMobTypeCount; ++i) {
      if (!out.empty())
        out += ", ";
      out += mc::world::kMobs[i].name;
    }
    return out;
  }();
  return names.c_str();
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
  // Fall damage and the sprint exhaustion (ServerGamePacketListenerImpl
  // .handleMovePlayer: doCheckFallDamage then checkMovementStatistics).
  apply_movement_effects(st, x, y, z, ground != 0);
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
  apply_movement_effects(st, x, y, z, ground != 0);
  // Crossed into a new chunk? Stream the newly-in-range world chunks.
  stream_chunks(st, static_cast<int>(std::floor(x / 16.0)), static_cast<int>(std::floor(z / 16.0)));
}

// Move Player Rotation: yaw/pitch + on-ground (position unchanged). The
// position does not move, so neither the fall distance nor the exhaustion
// changes — but the on-ground flag can, which is how a client that stops
// moving reports the landing. Vanilla runs doCheckFallDamage for this packet
// too (with a zero delta), so a landing is credited here.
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
  if (ground != 0)
    apply_fall_damage(st, 0.0, true);
}

// ServerboundClientCommand (0x0c): [varint action]. `Action.PERFORM_RESPAWN` is
// 0 — it is sent when the player clicks the respawn button on the death screen.
// Vanilla refuses it for a living player (`if (this.player.getHealth() > 0.0f)
// return`), which respawn_player mirrors.
void handle_client_command(PlayState& st, mc::net::Reader& r) {
  uint32_t action = 0;
  if (!r.varint(&action))
    return;
  if (action == 0)
    respawn_player(st);
}

// ServerboundPlayerCommand (0x2a): [varint entity id][varint action][varint
// data]. PlayerCommandPacket.Action: STOP_SLEEPING 0, START_SPRINTING 1,
// STOP_SPRINTING 2, ... — only the sprint pair matters here, and it is sprint
// state that decides whether moving costs exhaustion.
void handle_player_command(PlayState& st, mc::net::Reader& r) {
  uint32_t eid = 0, action = 0, data = 0;
  if (!r.varint(&eid) || !r.varint(&action) || !r.varint(&data))
    return;
  const int32_t me = current_entity_id(st);
  if (me >= 0 && static_cast<int32_t>(eid) != me)
    return; // a client naming another entity: ignore rather than guess
  if (action == 1)
    st.sprinting = true;
  else if (action == 2)
    st.sprinting = false;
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
    // Combat (Phase 3 milestone I): the left-click on a living entity.
    {"attack", handle_attack}, // 0x01 ServerboundAttackPacket
    // Creative inventory.
    {"set_creative_slot", handle_set_creative_slot},
    {"held_item_slot", handle_set_carried_item}, // ServerboundSetCarriedItem (0x35)
    // Window protocol: menu clicks and close (Phase 3 milestones B and C).
    {"window_click", handle_window_click},
    {"close_window", handle_container_close},
    // The stonecutter's recipe list: its screen is the only menu button this
    // server's menus have (Phase 3 milestone D).
    {"container_button_click", handle_container_button_click},
    // Sneak tracking (player_input) decides open-a-container vs place-against-it.
    {"player_input", handle_player_input},
    // Survival (Phase 3 milestone F): the respawn click, the use key (eating)
    // and the sprint toggle.
    {"client_command", handle_client_command}, // 0x0c, action 0 = respawn
    {"use_item", handle_use_item},             // 0x43
    {"player_command", handle_player_command}, // 0x2a
    // Recipe book (Phase 3 milestone D2): the book's own two settings packets
    // and the click that fills a crafting grid from a recipe.
    {"craft_recipe_request", handle_place_recipe}, // Place Recipe (0x27)
    {"recipe_book", handle_recipe_book_change_settings},   // 0x2e
    {"displayed_recipe", handle_recipe_book_seen_recipe},  // 0x2f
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

  // Recipe book, in the order PlayerList.placeNewPlayer sends it:
  // ClientboundUpdateRecipesPacket (the item property sets + the stonecutter's
  // selectable list), then ServerRecipeBook.sendInitialRecipeBook — the
  // settings, then every entry with `replace` set.
  //
  // Vanilla pushes only the player's *known* recipes and learns them from
  // advancements, which this server does not have yet; sending every recipe is
  // the equivalent of the `/recipe give @s *` that fills a book by hand, and is
  // why a fresh player has a usable book (docs/PHASE3.md).
  {
    mc::net::Writer p;
    p.varint(kPlayUpdateRecipesId);
    mc::world::write_update_recipes(p);
    if (!write(io, threshold, std::move(p).take()))
      return false;
  }
  {
    mc::net::Writer p;
    p.varint(kPlayRecipeBookSettingsId);
    mc::world::write_recipe_book_settings(p, false, false);
    if (!write(io, threshold, std::move(p).take()))
      return false;
  }
  {
    mc::net::Writer p;
    p.varint(kPlayRecipeBookAddId);
    mc::world::write_recipe_book_add(p, {}, 0, true);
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
  me.view_distance = settings.view_distance;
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

  // `PlayerList.sendLevelInfo`'s rain block, which sits between the default
  // spawn position and the chunk-load-start event below: a player who joins into
  // a storm is told the level before the first chunk arrives, so the sky renders
  // wet from the first frame. Vanilla sends nothing when the sky is clear (a
  // client's default), and neither do we.
  {
    const mc::world::Weather weather = weather_snapshot();
    if (weather.is_raining()) {
      if (!write(io, threshold,
                 make_game_event_packet(kGameEventStartRaining, 0.0f)) ||
          !write(io, threshold, make_game_event_packet(
                                    kGameEventRainLevelChange, weather.rain_level_at(1.0f))) ||
          !write(io, threshold, make_game_event_packet(kGameEventThunderLevelChange,
                                                       weather.thunder_level_at(1.0f))))
        return false;
    }
  }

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

  // ---- Survival (Phase 3 milestone F) ----
  // Change Difficulty (0x0a): the client's own difficulty, which it draws in
  // the debug screen and uses for its own warning text. Vanilla sends it from
  // PlayerList.sendLevelInfo, right after the level info.
  write(io, threshold, make_change_difficulty(settings.difficulty, false));
  // The attribute set (max health, movement speed, the armour modifiers) and
  // the first set_health. Attribute updates are what give the client a health
  // bar of the right size; set_health is what fills it.
  send_player_attributes(st);
  maybe_send_health(st);
  // Tell everyone else what this player is wearing (ServerEntity.sendPairingData
  // sends Set Equipment next to the spawn packet).
  broadcast_equipment(st);
  // The orbs already lying in the world, paired with this new viewer
  // (ServerEntity.sendPairingData). A client that joins after a payout has no
  // way to learn about them otherwise.
  send_live_orbs(st);
  send_live_mobs(st);
  send_live_potions(st);
  send_live_tnt(st);
  st.survival_tick_ms = monotonic_ms();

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
    // The session's survival clock: any recognized packet advances it by the
    // wall time since the last one (a vanilla client sends one every game
    // tick, so this is the 20 Hz player tick — see the survival section).
    tick_survival_on_packet(st);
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

// ---------------------------------------------------------------------------
// The world tick: the furnace family (Phase 3 milestone E)
// ---------------------------------------------------------------------------
//
// Vanilla ticks every loaded chunk's block entities 20 times a second
// (`ServerLevel.tickChunk` -> `Level.tickBlockEntities`), and a burning furnace
// smelts whether or not anyone is watching. This server has no chunk tick loop;
// what it has is the set of containers that have been opened, and that set is
// exactly the furnaces a player can observe — a furnace nobody has opened has
// no live state to advance yet. So the tick walks the world's live containers
// (`WorldInterface::live_containers`) instead of the chunks: same visible
// behaviour, a fraction of the work.
//
// Everything inside is vanilla: `tick_furnace` is
// AbstractFurnaceBlockEntity.serverTick, the `lit` block property is rewritten
// through the world and broadcast (setLit), and the slots and the four counters
// reach the players looking at the furnace through the container synchronizer's
// two packets (ContainerSynchronizer.sendSlotChange / sendDataChange).

namespace {

// `tick_chunk_of` / `tick_local_of` (the chunk / in-chunk split every block
// read here uses) are defined with the experience-orb section above.

// AbstractFurnaceBlockEntity.setLit: rewrite the `lit` property of the block at
// `pos` and tell every player about it.
//
// A block that was replaced while the furnace was burning is left alone rather
// than turned into an invalid state: `with_property` adds the key when it is
// missing, so a lookup for the patched state fails and nothing is written —
// vanilla's `state.hasProperty(LIT)` check by another route.
void set_block_property(mc::world::WorldInterface& world, const mc::world::BlockPosKey& pos,
                        const std::vector<std::pair<std::string, std::string>>& properties) {
  mc::world::BlockStateKey next =
      world.get_block_state(tick_chunk_of(pos.x), tick_chunk_of(pos.z), tick_local_of(pos.x),
                            pos.y, tick_local_of(pos.z));
  const std::string before = next.properties;
  for (const auto& property : properties)
    next.properties = mc::world::with_property(next.properties, property.first, property.second);
  if (next.properties == before)
    return; // already in that state (or the block has no such property)
  const auto id = mc::world::full_block_states().lookup(next);
  if (!id)
    return; // not that block any more: it was broken or replaced
  world.set_block_state(tick_chunk_of(pos.x), tick_chunk_of(pos.z), tick_local_of(pos.x), pos.y,
                        tick_local_of(pos.z), next);
  broadcast_block_update(pos.x, pos.y, pos.z, *id);
}

void set_furnace_lit(mc::world::WorldInterface& world, const mc::world::BlockPosKey& pos,
                     bool lit) {
  set_block_property(world, pos, {{"lit", lit ? "true" : "false"}});
}

// level_event to every player, for a block animation the world tick produces
// (the brewing stand's brew sound). The payload is built once and reused.
void broadcast_level_event(int event, int x, int y, int z, int data) {
  const std::vector<uint8_t> payload = mc::server::make_level_event(event, x, y, z, data);
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& p : g_players)
    write(*p.io, p.threshold, payload);
}

// BrewingStandBlockEntity.serverTick's tail: the `has_bottle_0..2` properties,
// which are what the client draws the stand's three bottle models from. All
// three are written together because they are one visual state, and a stand
// whose block was replaced is left alone (the lookup fails and nothing is
// written).
void set_brewing_bottles(mc::world::WorldInterface& world, const mc::world::BlockPosKey& pos,
                         const bool bottles[3]) {
  set_block_property(world, pos,
                     {{"has_bottle_0", bottles[0] ? "true" : "false"},
                      {"has_bottle_1", bottles[1] ? "true" : "false"},
                      {"has_bottle_2", bottles[2] ? "true" : "false"}});
}

// container_set_slot (0x14) addressed to one session's window, with the
// revision the tick just advanced. Written here rather than through
// `send_slot_update` because the tick is not inside a session: the window id
// and the state id come from the registry's copy of them.
bool send_viewer_slot(const Player& p, const mc::world::BlockContainer& c, int slot) {
  mc::net::Writer w;
  w.varint(kPlayContainerSetSlotId);
  w.varint(static_cast<uint32_t>(p.open_window));
  w.varint(static_cast<uint32_t>(p.container_state_id->load(std::memory_order_relaxed)));
  w.u16(static_cast<uint16_t>(static_cast<int16_t>(slot)));
  mc::world::write_item_stack(w, c.inventory.get(slot));
  return write(*p.io, p.threshold, std::move(w).take());
}

// container_set_data (0x13): [varint container id][i16 data slot][i16 value] —
// the two shorts are the same oddity as in `send_container_data`.
bool send_viewer_data(const Player& p, int data_slot, int value) {
  mc::net::Writer w;
  w.varint(kPlayContainerSetDataId);
  w.varint(static_cast<uint32_t>(p.open_window));
  w.u16(static_cast<uint16_t>(static_cast<int16_t>(data_slot)));
  w.u16(static_cast<uint16_t>(static_cast<int16_t>(value)));
  return write(*p.io, p.threshold, std::move(w).take());
}

// Pushes what one tick moved to every player looking at this container:
// AbstractContainerMenu.broadcastChanges, on the server's tick thread.
//
// The revision is advanced once for the batch and every packet carries the new
// value, so the client's copy is current and its next click is not rejected as
// stale. (Vanilla advances it once per packet; the client only stores the last
// one it saw, so sending the same value for three slots is equivalent — and it
// keeps this thread's increments fewer, which matters because a click on a
// *session* thread may bump the same counter concurrently.)
void sync_timed_container(const std::shared_ptr<mc::world::BlockContainer>& c,
                          bool items_changed, bool data_changed) {
  std::lock_guard<std::mutex> lock(g_players_mutex);
  for (const auto& p : g_players) {
    const auto open = p.open_container.lock();
    if (!open || open.get() != c.get() || !p.container_state_id)
      continue;
    if (items_changed) {
      p.container_state_id->fetch_add(1, std::memory_order_relaxed);
      for (int slot = 0; slot < c->total_slots(); ++slot)
        if (!send_viewer_slot(p, *c, slot))
          break; // transport gone: the session removes itself on its own thread
    }
    if (data_changed) {
      if (c->is_cooking()) {
        const mc::world::FurnaceState& f = c->furnace;
        send_viewer_data(p, mc::world::kFurnaceDataLitRemaining, f.lit_time_remaining);
        send_viewer_data(p, mc::world::kFurnaceDataLitTotal, f.lit_total_time);
        send_viewer_data(p, mc::world::kFurnaceDataCookingSpent, f.cooking_timer);
        send_viewer_data(p, mc::world::kFurnaceDataCookingTotal, f.cooking_total_time);
      } else if (c->is_brewing()) {
        const mc::world::BrewingState& b = c->brewing;
        send_viewer_data(p, mc::world::kBrewingDataBrewTime, b.brew_time);
        send_viewer_data(p, mc::world::kBrewingDataFuel, b.fuel);
      }
    }
  }
}

// One brewing stand's slice of the world tick, the way the loop below does a
// furnace's: advance up to `delta_ticks` and stop as soon as nothing moves, so
// an idle stand costs one tick per batch rather than `delta_ticks`.
//
// The brew sound is `broadcast_level_event` (BrewingStandBlockEntity.doBrew's
// `level.levelEvent(1035, pos, 0)`), and the two block states it can rewrite —
// `has_bottle_0..2` — go through `set_brewing_bottles`. A remainder that had
// nowhere to go in the ingredient slot becomes a real item entity, because by
// the time the tick runs the slot holds something else (a dragon's breath that
// was not the last one in its stack).
void tick_one_brewing_stand(mc::world::WorldInterface& world,
                            const std::shared_ptr<mc::world::BlockContainer>& c,
                            int64_t delta_ticks) {
  mc::world::Inventory& slots = c->inventory;
  mc::world::ItemStack last[mc::world::kBrewingSlotCount];
  for (int s = 0; s < mc::world::kBrewingSlotCount; ++s)
    last[s] = slots.get(s);
  const mc::world::BlockPosKey* pos = c->parts.empty() ? nullptr : &c->parts[0];
  bool items = false, data = false;
  for (int64_t i = 0; i < delta_ticks; ++i) {
    const mc::world::BrewingTickResult r = mc::world::tick_brewing(c->brewing, slots);
    // tick_brewing reports the counters and the block-state flips; the five
    // slots are compared here, because only the caller knows what they were.
    bool moved = false;
    for (int s = 0; s < mc::world::kBrewingSlotCount && !moved; ++s)
      moved = !(slots.get(s).same_item(last[s]) && slots.get(s).count == last[s].count);
    if (!r.changed && !moved)
      break; // idle and no bottles changed: nothing to do for the rest of the batch
    data = data || r.data_changed;
    items = items || moved;
    for (int s = 0; s < mc::world::kBrewingSlotCount; ++s)
      last[s] = slots.get(s);
    if (pos == nullptr)
      continue;
    if (r.bottle_bits_changed)
      set_brewing_bottles(world, *pos, r.bottles);
    if (r.brewed)
      broadcast_level_event(mc::protocol::kLevelEventBrewingStandBrew, pos->x, pos->y, pos->z, 0);
    if (!r.drop_remainder.empty()) {
      mc::world::BlockDrop drop;
      drop.item = std::string(mc::world::ItemRegistry::instance().name_of(r.drop_remainder.item));
      drop.count = r.drop_remainder.count;
      spawn_item_drop(pos->x, pos->y, pos->z, drop);
    }
  }
  if (!items && !data)
    return;
  if (pos != nullptr)
    world.mark_container_dirty(pos->x, pos->y, pos->z);
  sync_timed_container(c, items, data);
}

// The recorder, under the same lock every other reader of the world uses.
std::shared_ptr<mc::world::LightWorld> light_world() {
  std::lock_guard<std::mutex> lock(g_server_world_mutex);
  return g_light_world;
}

} // namespace

// Registers the world the tick loop advances (main.cpp owns the world; this is
// the same pointer every session gets in its SessionSettings).
void set_server_world(std::shared_ptr<mc::world::WorldInterface> world) {
  // The recorder is the same object when main.cpp wrapped the world, and null
  // when it did not: the cast is how the light pass finds it, and it is done
  // once here rather than per tick.
  auto light = std::dynamic_pointer_cast<mc::world::LightWorld>(world);
  std::lock_guard<std::mutex> lock(g_server_world_mutex);
  g_light_world = std::move(light);
  g_server_world = std::move(world);
}

// The `randomTickSpeed` gamerule (vanilla's 3): how many precipitation samples
// a chunk draws per tick. main.cpp sets it from PLUSMC_RANDOM_TICK_SPEED, and 0
// turns the precipitation sample off entirely.
void set_random_tick_speed(int speed) {
  g_random_tick_speed.store(speed < 0 ? 0 : speed, std::memory_order_relaxed);
}

// The natural-spawning switch (`SPAWN_MOBS` in vanilla). main.cpp sets it from
// PLUSMC_MOB_SPAWNING; off means no pass at all.
void set_natural_spawning(bool enabled) {
  g_natural_spawning.store(enabled, std::memory_order_relaxed);
}

// `LevelData.RespawnData`: the world spawn point the spawn pass keeps clear.
// main.cpp publishes the world's own spawn (from level.dat) once, before any
// session exists.
void set_server_spawn(double x, double y, double z) {
  g_server_spawn_x.store(x, std::memory_order_relaxed);
  g_server_spawn_y.store(y, std::memory_order_relaxed);
  g_server_spawn_z.store(z, std::memory_order_relaxed);
}

void tick_world(int64_t delta_ticks) {
  if (delta_ticks <= 0)
    return;
  std::shared_ptr<mc::world::WorldInterface> world;
  {
    std::lock_guard<std::mutex> lock(g_server_world_mutex);
    world = g_server_world;
  }
  // Experience orbs first, and *before* the world check: an orb is an entity,
  // not a container, and the void world has nothing to land on but still has to
  // let them fall, merge and expire. Passed as a shared_ptr so the tick holds
  // the world alive while it probes blocks.
  tick_experience_orbs(delta_ticks, world);
  // Mobs next, for the same reason: they are entities, not containers, so they
  // tick (and fall) in the void world too.
  tick_mobs_world(delta_ticks, world);
  // Then the natural spawn pass: `ServerChunkCache.tickChunks` runs it after the
  // world's own ticks, and the state it builds is measured against the mobs this
  // tick just finished moving. Once per call, not once per catch-up tick — see
  // the note on the pass itself.
  tick_natural_spawning(world);
  // Then the thrown potions and their clouds — last of the entities, because a
  // potion's harm can kill a mob and a death is resolved by the *next* batch's
  // tick_mobs, which is exactly how a sword kill's is deferred. Ordering them
  // before the block ticks also means a water bottle thrown this tick douses a
  // fire before the fire gets to spread from the cell it was doused out of.
  tick_potions_world(delta_ticks, world);
  // The primed TNT, after the potions for the same reason the potions follow
  // the mobs: a blast's harm to a mob is resolved by the next batch's tick_mobs.
  // A blast's *block* destruction precedes the block ticks below, and a blast
  // that primes a chained TNT is primed by the end of this call.
  tick_primed_tnt_world(delta_ticks, world);
  // The weather before the block ticks: a fire that this tick's rain puts out is
  // doused *before* its own tick could have spread it out of the cell.
  tick_weather(delta_ticks, world);
  // Then the scheduled block ticks (fire's own clock, and a leaf's distance
  // update). It guards its own null world, so it runs before the `if (!world)`
  // below.
  tick_block_ticks(delta_ticks, world);
  // Fluids are LevelTicks entries too, but carry their fluid type separately
  // from the block tick queue. They run before random ticks so crops and leaves
  // observe the same world state as a vanilla ServerLevel tick.
  tick_fluid_ticks(delta_ticks, world);
  // And the random-tick pass last: `LevelTicks.tick` precedes
  // `ServerChunkCache.tickChunks` in vanilla's own tick, and a crop or leaf that
  // a scheduled tick just changed is sampled against that change.
  tick_random_ticks(delta_ticks, world);
  // The light pass closes the tick: every block this tick wrote — a placement
  // from a session thread, a fire spreading, a leaf decaying, a blast — is in
  // the recorder's set by now, and draining it here means one relight per chunk
  // rather than one per write. Reading light is what the pass *before* this one
  // does (the crop gate), so a crop grows against the light as of the previous
  // tick's light pass; vanilla's own light updates are queued the same way.
  tick_light(delta_ticks, light_world());
  if (!world)
    return;
  for (const auto& c : world->live_containers()) {
    if (!c || !c->is_timed())
      continue;
    if (c->is_brewing()) {
      tick_one_brewing_stand(*world, c, delta_ticks);
      continue;
    }
    const mc::world::RecipeKind kind = mc::world::cooking_kind_for_block(c->block);
    if (kind == mc::world::RecipeKind::Special)
      continue;
    mc::world::Inventory& slots = c->inventory;
    mc::world::ItemStack last[3] = {slots.get(0), slots.get(1), slots.get(2)};
    bool items = false, data = false;
    for (int64_t i = 0; i < delta_ticks; ++i) {
      const mc::world::FurnaceTickResult r = mc::world::tick_furnace(kind, c->furnace, slots);
      // tick_furnace reports the counters and the lit flip; the three slots are
      // compared here, because only the caller knows what the slots were.
      bool moved = false;
      for (int s = 0; s < 3 && !moved; ++s)
        moved = !(slots.get(s).same_item(last[s]) && slots.get(s).count == last[s].count);
      if (!r.changed && !moved)
        break; // cold and idle: nothing to do for the rest of the batch
      data = data || r.data_changed;
      items = items || moved;
      for (int s = 0; s < 3; ++s)
        last[s] = slots.get(s);
      if (r.lit_changed && !c->parts.empty())
        set_furnace_lit(*world, c->parts[0], r.lit);
    }
    if (!items && !data)
      continue;
    if (!c->parts.empty())
      world->mark_container_dirty(c->parts[0].x, c->parts[0].y, c->parts[0].z);
    sync_timed_container(c, items, data);
  }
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
