// SPDX-License-Identifier: GPL-3.0-or-later
//
// Server List Ping slice (Phase 1): handles one connection through the
// handshake (next_state = status) → status request → ping/pong exchange.
// Packet ids and flow are identical across every supported version era, so
// this is also the conformance baseline for the T0 codec architecture.  Phase 9
// adds one version-dependent field here: a T1 status response advertises the
// client's own protocol instead of canonical 777.
#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "net/stream.h"

namespace mc::server {

struct StatusInfo {
  std::string version_name; // e.g. "26.3"
  int protocol = 0;         // e.g. 777
  std::string motd;         // plain-text description
  int max_players = 20;
  int online_players = 0;
};

// Optional hook that may replace the MOTD for one status response, e.g. with
// the text an unmodified Paper plugin returned from the server-list ping event.
// It runs on the connection thread, so it must be thread-safe. The argument
// carries the negotiated status values (version, protocol, online and max
// players) beside the base MOTD. The hook also owns its own time limit: a slow
// backend must return on its own, because the status exchange waits for it.
// When the hook throws or returns empty, the base MOTD in `StatusInfo::motd` is
// used instead.
using StatusMotdProvider = std::function<std::string(const StatusInfo&)>;

// Runs the status flow to completion on `stream` (returns on disconnect/error).
// Reads the handshake itself; use run_status_exchange when the handshake was
// already consumed by a session dispatcher. An empty provider keeps the base
// MOTD, so callers that have no plugin source pass nothing.
void run_status_session(mc::net::Stream& stream, const StatusInfo& info,
                        const StatusMotdProvider& motd_provider = {});

// Status request/ping exchange after the handshake has been read.
void run_status_exchange(mc::net::Stream& stream, const StatusInfo& info,
                         const StatusMotdProvider& motd_provider = {});

} // namespace mc::server
