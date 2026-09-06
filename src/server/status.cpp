// SPDX-License-Identifier: GPL-3.0-or-later
#include "server/status.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "core/log.h"
#include "net/byte_buffer.h"
#include "protocol/framing.h"

namespace mc::server {

namespace {

// Protocol connection states (server side; values follow the wire handshake).
enum class State : int {
  Handshake = 0,
  Status = 1,
  Login = 2,
  Configuration = 3,
  Play = 4,
};

// Handshake packet id, serverbound (same in every version).
constexpr int kHandshakeId = 0x00;
// Status serverbound ids.
constexpr int kStatusRequestId = 0x00;
constexpr int kStatusPingId = 0x01;
// Status clientbound ids.
constexpr int kStatusResponseId = 0x00;
constexpr int kStatusPongId = 0x01;

// JSON-string escaping: quotes + backslashes, and control characters as \u00XX
// (raw control bytes would make the response invalid JSON). Iterate as unsigned
// char: UTF-8 continuation bytes are negative as plain char and must pass
// through untouched, never be treated as control characters.
std::string json_escape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  static constexpr char kHex[] = "0123456789abcdef";
  for (char ch : s) {
    const unsigned char c = static_cast<unsigned char>(ch); // UTF-8 bytes >= 0x80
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

std::string status_json(const StatusInfo& info) {
  return "{\"version\":{\"name\":\"" + json_escape(info.version_name) +
         "\",\"protocol\":" + std::to_string(info.protocol) +
         "},\"players\":{\"max\":" + std::to_string(info.max_players) +
         ",\"online\":" + std::to_string(info.online_players) +
         ",\"sample\":[]},\"description\":{\"text\":\"" + json_escape(info.motd) +
         "\"},\"enforcesSecureChat\":false,\"previewsChat\":false}";
}

bool read_handshake(mc::net::Connection& conn, State* next_state) {
  auto frame = mc::protocol::read_frame(conn, /*threshold=*/-1);
  if (!frame)
    return false;

  mc::net::Reader r(*frame);
  uint32_t packet_id = 0;
  if (!r.varint(&packet_id) || packet_id != kHandshakeId) {
    log::debug("status: expected handshake (id ", packet_id, ")");
    return false;
  }
  uint32_t protocol = 0;
  std::string address;
  uint16_t port = 0;
  uint32_t next = 0;
  if (!r.varint(&protocol) || !r.string(&address) || !r.u16(&port) || !r.varint(&next)) {
    log::debug("status: malformed handshake");
    return false;
  }
  *next_state = static_cast<State>(next);
  log::debug("status: handshake protocol=", protocol, " address=", address, " port=", port,
             " next=", next);
  return true;
}

} // namespace

void run_status_exchange(mc::net::Connection& conn, const StatusInfo& info) {
  while (true) {
    auto frame = mc::protocol::read_frame(conn, /*threshold=*/-1);
    if (!frame)
      return;

    mc::net::Reader r(*frame);
    uint32_t packet_id = 0;
    if (!r.varint(&packet_id))
      return;

    if (packet_id == kStatusRequestId) {
      // Status response: [0x00][JSON string].
      mc::net::Writer payload;
      payload.varint(kStatusResponseId);
      payload.string(status_json(info));
      if (!mc::protocol::write_frame(conn, -1, std::move(payload).take()))
        return; // peer gone; don't wait on a dead socket
    } else if (packet_id == kStatusPingId) {
      // Pong echoes the 8-byte ping payload.
      int64_t ping = 0;
      if (!r.i64(&ping))
        return;
      mc::net::Writer payload;
      payload.varint(kStatusPongId);
      payload.i64(ping);
      if (!mc::protocol::write_frame(conn, -1, std::move(payload).take()))
        return;
      return; // session done: a vanilla client disconnects after the pong
    } else {
      log::debug("status: unexpected packet id ", packet_id);
      return;
    }
  }
}

void run_status_session(mc::net::Connection& conn, const StatusInfo& info) {
  State state = State::Handshake;
  if (!read_handshake(conn, &state))
    return;
  if (state != State::Status) {
    log::debug("status: session asked for state ", static_cast<int>(state), " — closing");
    return;
  }
  run_status_exchange(conn, info);
}

} // namespace mc::server
