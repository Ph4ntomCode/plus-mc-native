// SPDX-License-Identifier: GPL-3.0-or-later
//
// Per-connection session (Phase 1 play slice, protocol 776 / 26.2). Entry
// point for every accepted connection: reads the handshake and routes to the
// status exchange, then the login -> configuration -> play flow. Login runs
// online by default (premium-only; pass --offline-mode for local/LAN testing)
// or through the RSA encryption handshake and Yggdrasil verification; play is
// a minimal loop
// (join game into a void world with a spawn chunk batch, keep-alives, movement
// accepted, chat echoed between connected players).
//
// Interim by design (see docs/PHASE1.md): single canonical version,
// thread-per-connection, writes serialized through one global lock.
#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "net/tcp_server.h"
#include "server/client_config.h"
#include "server/hosting.h"
#include "world/anvil.h"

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
  // Difficulty (net.minecraft.world.Difficulty ordinal): 0 peaceful, 1 easy,
  // 2 normal, 3 hard. It gates starvation damage and the peaceful "food never
  // drains" rule (FoodData.tick), and is sent to the client at join so its own
  // notion of the difficulty matches (ClientboundChangeDifficultyPacket).
  // Vanilla's server.properties defaults to easy; this server defaults to
  // normal, which is what the vanilla client itself assumes with no packet.
  uint8_t difficulty = 2;
  // Join Game's "is flat" bit: true for the void world and superflat worlds,
  // false for regular overworlds (set via --no-flat-world when serving one).
  bool flat_world = true;
  // Online (premium) mode: RSA encryption handshake + Yggdrasil verification
  // during login. On by default (premium-only) — pass --offline-mode to
  // disable (e.g. for local testing or LAN without auth).
  bool online_mode = true;
  // Server-initiated Login Plugin Request channels (modded handshakes / proxy
  // protocols): one request per channel is sent during login before Set
  // Compression and its response awaited. Empty = no exchange (vanilla-like).
  std::vector<std::string> login_plugin_channels;
  double spawn_x = 8.0;
  double spawn_y = 100.0;
  double spawn_z = 8.0;
  // Play-state keep-alive cadence and unacked-keep-alive timeout, in ms
  // (vanilla-like: 10000 / 15000). Both are env-tunable for tests
  // (PLUSMC_KEEPALIVE_MS / PLUSMC_KEEPALIVE_TIMEOUT_MS).
  int keep_alive_ms = 10000;
  int keep_alive_timeout_ms = 15000;
  // How the session's survival clock counts. A real client sends one packet per
  // game tick, so "any recognized serverbound packet advances the clock by the
  // wall time since the last one" is the 20 Hz player tick — but it also turns a
  // test's *idle* seconds into game ticks, which makes anything measured in
  // ticks (an effect's duration, an item cooldown) a function of how loaded the
  // machine is. PLUSMC_SURVIVAL_CLOCK=packet counts packets instead: exactly one
  // tick each and no catch-up, so idle wall time contributes nothing and a test
  // that sends N ticks gets N ticks. Every test that reaches the play state sets
  // it (status_ping and login_plugin never leave the login states and so have no
  // survival clock to pin); a real session keeps the wall clock.
  bool survival_clock_packet = false;
  // Chunk delivery budget: chunks written per vanilla tick (50 ms) before the
  // send loop pauses. Vanilla's server sends `desiredChunksPerTick` chunks and
  // then waits for the client's ServerboundChunkBatchReceivedPacket (the
  // client's ChunkBatchSizeCalculator, which starts at 3.5 and adapts to how
  // long it actually takes to parse/light/mesh a chunk, clamped to 3x growth).
  // Handing a client an entire view distance in one tick makes it parse, light
  // and mesh thousands of sections back to back — it sits on "Loading terrain"
  // far longer and stutters afterwards. We pace by a fixed budget rather than
  // the reported rate (see docs/PHASE3.md); env-tunable for tests
  // (PLUSMC_CHUNKS_PER_TICK).
  int chunks_per_tick = 9;
  ClientConfigData client_config; // registry listings + tags for our version
  // Hosting-panel files (Phase 2 milestone F).
  // White-list gate: when enabled, only names (or uuids) listed in
  // whitelist.json may join. Vanilla sets `white-list` in
  // server.properties; `enforce-whitelist` kicks online players that are
  // removed from the list, which we do not model yet.
  bool whitelist_enabled = false;
  std::vector<PlayerListEntry> whitelist;
  // Operator list (ops.json). When require_op_for_commands is set, the
  // gameplay commands from milestone D are restricted to operators; an empty
  // ops.json leaves it false so a fresh world stays administrable.
  bool require_op_for_commands = false;
  std::vector<PlayerListEntry> ops;
  int op_permission_level = 4;
  // Phase-2 milestone A: when set, the spawn chunk batch streams real chunks
  // from this Anvil world (chunks missing on disk fall back to the void
  // emitter). Null = the Phase-1 void world. Shared across connections.
  std::shared_ptr<mc::world::WorldInterface> world;
  // Advertised worldgen/biome registry order (from client_config); the chunk
  // encoder resolves biome names to these wire ids.
  std::vector<std::string> biome_registry;
};

// Runs one connection to completion (returns on disconnect / protocol error).
void serve_connection(mc::net::Connection& conn, const SessionSettings& settings);

// Number of players currently in play (registry size; thread-safe).
int online_player_count();

// Advances the overworld world clock by `delta_ticks` and broadcasts the new
// time (SetTime 0x71) to every player in play. Called by the server tick loop
// in main.cpp (vanilla: every tick, broadcast every 20).
void advance_world_time(int64_t delta_ticks);

// Current overworld time in ticks (day 0 starts at tick 0 = dawn).
int64_t world_time_ticks();

// Registers the world the server tick loop advances. main.cpp owns the world
// (it is what opened level.dat and streams the chunks), so it hands the same
// shared_ptr to every session *and* registers it here: the furnace tick is a
// server-wide job, not a per-session one. Passing nullptr unregisters.
void set_server_world(std::shared_ptr<mc::world::WorldInterface> world);

// The `randomTickSpeed` gamerule (vanilla's default 3), which is how many
// precipitation samples `ServerLevel.tickChunk` draws per chunk per tick.
// main.cpp sets it from PLUSMC_RANDOM_TICK_SPEED, so a test can make the sample
// dense enough to observe without waiting out vanilla's one-in-48 gate.
void set_random_tick_speed(int speed);

// The natural-spawning switch (vanilla's `SPAWN_MOBS` gamerule). main.cpp sets
// it from PLUSMC_MOB_SPAWNING; the pass is on by default, and off means no
// `NaturalSpawner` work at all (no state, no candidate chunks).
void set_natural_spawning(bool enabled);

// `LevelData.RespawnData`: the world spawn point, published by main.cpp from
// the world it opened (level.dat, or the defaults for a world without one). The
// natural spawn pass keeps 24 blocks around it clear, exactly as
// `isRightDistanceToPlayerAndSpawnPoint` does.
void set_server_spawn(double x, double y, double z);

// Runs `delta_ticks` game ticks of world simulation: today the furnace family
// (fuel burn, cook progress, the `lit` property, the experience owed). Called
// by main.cpp's loop, and independent of the day/night cycle (a test that
// freezes the clock still wants a furnace to cook).
void tick_world(int64_t delta_ticks);

// The mob population's save file (`<world_dir>/mobs.dat`, world/mob_save.h):
// where the entity ids of every live mob and the animal state that references
// them (a baby's parent, a breeding pair's partner, the love countdown) survive
// a restart, so a goal that holds a mob id does not die with the process.
//
// `load` must run before the listener starts (it replaces the population), and
// `save` may run from the tick loop's autosave and on shutdown; both are
// thread-safe against the tick thread (the copy happens under the mob lock) and
// return false only on I/O problems. A world with no file yet loads as an empty
// population. Only a disk-backed world has a save file: the void and `--worldgen`
// worlds live for the process.
bool load_mob_population(const std::filesystem::path& world_dir);
bool save_mob_population(const std::filesystem::path& world_dir);

// The advancement store's save file (`<world_dir>/advancements.dat`,
// world/advancement_save.h): every player's advancement progress and known
// recipes, online or not — a registry entry lives only as long as its session,
// so this is what makes the tree survive a reconnect and a restart both. A join
// adopts the player's rows into the fresh entry, a disconnect copies them back
// out, and these two move the whole store to and from disk.
//
// `load` must run before the listener starts (it replaces the store), and `save`
// may run from the tick loop's autosave and on shutdown; both are thread-safe
// against sessions (the copy happens under the player registry lock). A world
// with no file yet loads as an empty store, and only a disk-backed world has a
// save file at all. Returns false only on I/O or structural problems.
bool load_advancement_state(const std::filesystem::path& world_dir);
bool save_advancement_state(const std::filesystem::path& world_dir);

} // namespace mc::server
