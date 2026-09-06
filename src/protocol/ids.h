// SPDX-License-Identifier: GPL-3.0-or-later
//
// Packet IDs for protocol 776 (Minecraft 26.2), the canonical version.
//
// Derived from the minecraft.wiki "Java Edition protocol/Packets" tables for 776
// (table position == packet id) and cross-validated against a byte-level capture
// of a real vanilla 26.2 join (login/config order + play packet ids observed on
// the wire). IDs move between versions — when the engine tracks multiple
// protocol versions these constants become data (see docs/VERSION-MATRIX.md and
// the T0 codec architecture in docs/PLAN.md §6.1).
#pragma once

namespace mc::protocol {

// Connection states (wire semantics).
enum class State : int {
  Handshake = 0,
  Status = 1,
  Login = 2,
  Configuration = 3,
  Play = 4,
};

// --- Handshaking (serverbound) ---
constexpr int kHandshakeId = 0x00;

// --- Status ---
constexpr int kStatusRequestId = 0x00;  // serverbound
constexpr int kStatusPingId = 0x01;     // serverbound
constexpr int kStatusResponseId = 0x00; // clientbound
constexpr int kStatusPongId = 0x01;     // clientbound

// --- Login (serverbound) ---
constexpr int kLoginStartId = 0x00;
constexpr int kLoginAcknowledgedId = 0x03;

// --- Login (clientbound) ---
constexpr int kLoginDisconnectId = 0x00;
constexpr int kLoginSuccessId = 0x02;
constexpr int kLoginSetCompressionId = 0x03;

// --- Configuration (serverbound) ---
constexpr int kConfigClientInformationId = 0x00;
constexpr int kConfigKeepAliveId = 0x04;
constexpr int kConfigKnownPacksId = 0x07; // "select_known_packs" (client -> server)
constexpr int kConfigAckFinishId = 0x03;  // Acknowledge Finish Configuration

// --- Configuration (clientbound) ---
constexpr int kConfigPluginMessageId = 0x01; // custom_payload
constexpr int kConfigFinishId = 0x03;        // Finish Configuration
constexpr int kConfigRegistryDataId = 0x07;
constexpr int kConfigFeatureFlagsId = 0x0c;
constexpr int kConfigTagsId = 0x0d;         // Update Tags
constexpr int kConfigKnownPacksCbId = 0x0e; // "select_known_packs" (server -> client)

// --- Play (serverbound) ---
constexpr int kPlayChatMessageId = 0x09;       // chat (unsigned path)
constexpr int kPlayKeepAliveId = 0x1c;         // keep_alive
constexpr int kPlayMovePosId = 0x1e;           // move_player_pos
constexpr int kPlayMovePosRotId = 0x1f;        // move_player_pos_rot
constexpr int kPlayMoveRotId = 0x20;           // move_player_rot
constexpr int kPlayMoveStatusOnlyId = 0x21;    // move_player_status_only
constexpr int kPlayPingRequestId = 0x26;       // ping_request
constexpr int kPlayClientTickEndId = 0x0d;     // client_tick_end
constexpr int kPlayPlayerLoadedId = 0x2c;      // player_loaded
constexpr int kPlayClientInfoId = 0x0e;        // client_information
constexpr int kPlayAcceptTeleportId = 0x00;    // accept_teleportation
constexpr int kPlayChatSessionUpdateId = 0x0a; // chat_session_update

// --- Play (clientbound) ---
constexpr int kPlayBundleDelimiterId = 0x00;
constexpr int kPlayChunkBatchStartId = 0x0c;
constexpr int kPlayChunkBatchFinishedId = 0x0b;
constexpr int kPlayGameEventId = 0x26;
constexpr int kPlayJoinGameId = 0x31; // "login" (play)
constexpr int kPlayKeepAliveCbId = 0x2c;
constexpr int kPlayChunkDataId = 0x2d; // level_chunk_with_light
constexpr int kPlayPlayerAbilitiesId = 0x40;
constexpr int kPlayPlayerChatId = 0x41; // player_chat (signed chat display)
constexpr int kPlayPlayerInfoUpdateId = 0x46;
constexpr int kPlayPlayerPositionId = 0x48; // synchronize player position
constexpr int kPlaySystemChatId = 0x79;
constexpr int kPlaySetDefaultSpawnId = 0x61; // set_default_spawn_position
constexpr int kPlaySetCenterChunkId = 0x5e;  // set_chunk_cache_center
constexpr int kPlaySetHeldSlotId = 0x69;
constexpr int kPlaySetTimeId = 0x71;    // set_time
constexpr int kPlayUpdateTagsId = 0x86; // update_tags (play)
constexpr int kPlayDisconnectId = 0x20; // disconnect (play)
constexpr int kPlayPingCbId = 0x3d;     // ping
constexpr int kPlayPongCbId = 0x3e;     // pong_response

} // namespace mc::protocol
