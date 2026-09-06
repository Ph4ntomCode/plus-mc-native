// SPDX-License-Identifier: GPL-3.0-or-later
//
// Per-connection session (Phase 1 play slice, protocol 776 / 26.2, offline
// mode). Entry point for every accepted connection: reads the handshake and
// routes to the status exchange, the offline login -> configuration flow, and
// then a minimal play loop (join game into a void world, movement accepted,
// chat echoed between connected players).
//
// Interim by design (see docs/PHASE1.md): single canonical version, no
// encryption/online auth yet, thread-per-connection, writes serialized through
// one global lock, no keep-alives or chunk streaming yet.
#pragma once

#include <cstdint>
#include <string>

#include "net/tcp_server.h"
#include "server/client_config.h"

namespace mc::server {

struct SessionSettings {
  std::string version_name;
  int protocol = 776;
  std::string motd;
  int max_players = 20;
  int compression_threshold = 256; // -1 disables (vanilla default is 256)
  int view_distance = 8;
  int simulation_distance = 8;
  int gamemode = 0; // 0 survival, 1 creative
  double spawn_x = 8.0;
  double spawn_y = 100.0;
  double spawn_z = 8.0;
  ClientConfigData client_config; // registry listings + tags for our version
};

// Runs one connection to completion (returns on disconnect / protocol error).
void serve_connection(mc::net::Connection& conn, const SessionSettings& settings);

} // namespace mc::server
