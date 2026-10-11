// SPDX-License-Identifier: GPL-3.0-or-later
//
// +MC server entry point. Phase 1 slice: server list ping (status) on the
// canonical version. The advertised version/protocol come from the vanilla
// data extracted by tools/vanilla-data (data-driven, docs/PLAN.md §7) with a
// CLI override for environments without extracted data.
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "core/json_util.h"
#include "core/log.h"
#include "net/tcp_server.h"
#include "server/client_config.h"
#include "server/session.h"
#include "world/anvil.h"
#include "world/memory_world.h"
#include "world/world_light.h"
#include "world/worldgen_chunk.h"

namespace fs = std::filesystem;

namespace log = mc::log; // logging lives in mc::log; alias it in the global namespace

namespace {

using mc::core::json_int_field;
using mc::core::json_string_field;

struct Config {
  std::string host = "0.0.0.0";
  uint16_t port = 25565;
  std::string motd = "A +MC server";
  int max_players = 20;
  // Version advertisement; resolved from vanilla data unless overridden.
  std::string version_name;
  int protocol = -1;
  fs::path data_root = "data/vanilla";
  // Join/game tuning (defaults match vanilla-ish settings).
  int compression_threshold = 256;
  int view_distance = 8;
  int simulation_distance = 8;
  int gamemode = 0;
  bool online_mode = true;
  // Login Plugin Request channels (repeatable): a server-initiated plugin
  // handshake before Set Compression (modded/proxy compatibility); see
  // SessionSettings::login_plugin_channels.
  std::vector<std::string> login_plugin_channels;
  // Phase-2 milestone A: serve an existing Anvil world instead of the
  // Phase-1 void world. Empty = void world (default).
  fs::path world_dir;
  // Join Game "is flat"; true matches the void/superflat worlds, false a
  // regular overworld (--no-flat-world when serving one).
  bool flat_world = true;
  // --worldgen: build the overworld from this seed with the in-tree noise
  // generator instead of serving a world directory or the void column.
  std::optional<int64_t> worldgen_seed;
  // Hosting-panel files (Phase-2 milestone F) live in this directory:
  // server.properties / eula.txt / whitelist.json / ops.json. Defaults to the
  // working directory (where a host launches the server), overridable with
  // --config-dir.
  fs::path config_dir = ".";
  bool accept_eula = false;
  // Seeded from server.properties, enforced during join/commands.
  bool whitelist_enabled = false;
  int op_permission_level = 4;
};

void print_usage() {
  std::printf("+MC server (Phase 1: status/ping slice)\n"
              "\n"
              "Usage: plusmc [options]\n"
              "  --host <ip>          Bind address, dotted IPv4 (default 0.0.0.0)\n"
              "  --port <n>           TCP port; 0 picks a free port (default 25565)\n"
              "  --motd <text>        Status description (default \"A +MC server\")\n"
              "  --max-players <n>    Advertised player cap (default 20)\n"
              "  --data <dir>         Root holding data/vanilla/<version>/ extracts from\n"
              "                       tools/vanilla-data; newest version.json wins\n"
              "                       (default data/vanilla)\n"
              "  --protocol <n>       Override advertised protocol version\n"
              "  --version-name <s>   Override advertised version name\n"
              "  --online-mode       Require authentication through Mojang's session\n"
              "                       server (encryption + Yggdrasil; default on)\n"
              "  --offline-mode      Disable authentication (offline/cracked mode;\n"
              "                       no session-server check, offline UUIDs)\n"
              "  --login-plugin-request <channel>\n"
              "                       Server-initiated Login Plugin Request (repeatable;\n"
              "                       modded/proxy handshakes). Default: none\n"
              "  --world <dir>       Serve the existing Anvil world at <dir> (26.2 layout:\n"
              "                       dimensions/minecraft/overworld/region). Spawn chunks\n"
              "                       stream from disk; chunks missing from disk fall back\n"
              "                       to the void emitter. Default: the void world\n"
              "  --worldgen <seed>   Generate the overworld from <seed> (a 64-bit integer)\n"
              "                       with the built-in noise world generator; the spawn\n"
              "                       point is searched from the terrain. Mutually\n"
              "                       exclusive with --world\n"
              "  --gamemode <n>      Default gamemode: 0=Survival 1=Creative 2=Adventure\n"
              "                       3=Spectator (default 0)\n"
              "  --view-distance <n> Chunk radius streamed around a player (1..32, default 8)\n"
              "  --no-flat-world     Join Game reports a regular overworld (not flat); use\n"
              "                       when --world serves a normal overworld\n"
              "  --config-dir <dir>  Directory holding server.properties / eula.txt /\n"
              "                       whitelist.json / ops.json (default: cwd). CLI flags\n"
              "                       override server.properties values\n"
              "  --accept-eula       Start even without eula=true in eula.txt (the EULA\n"
              "                       gate applies when a hosting config is present)\n"
              "  --debug             Verbose protocol logging\n"
              "  -h, --help           Show this help\n");
}

// Maps a server.properties gamemode token (survival/creative/adventure/
// spectator, case-insensitive) to its numeric id, or -1 when unknown.
int gamemode_from_property(const std::string& raw) {
  std::string v;
  v.reserve(raw.size());
  for (char c : raw)
    v.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  if (v == "survival" || v == "0")
    return 0;
  if (v == "creative" || v == "1")
    return 1;
  if (v == "adventure" || v == "2")
    return 2;
  if (v == "spectator" || v == "3")
    return 3;
  return -1;
}

// Seeds Config from server.properties so CLI flags can override it (the same
// precedence a host expects: edit the file, or pass a flag for one run).
// `properties_present` reports whether the file existed (the EULA gate keys
// off it).
Config load_config_defaults(const fs::path& dir, bool* properties_present) {
  Config cfg;
  cfg.config_dir = dir;
  mc::server::ServerProperties props = mc::server::ServerProperties::load(dir);
  *properties_present = props.present();
  if (!props.present())
    return cfg;

  if (auto v = props.get_int("server-port", cfg.port)) {
    if (v >= 1 && v <= 65535)
      cfg.port = static_cast<uint16_t>(v);
  }
  if (auto v = props.get("motd"))
    cfg.motd = *v;
  if (auto v = props.get_int("max-players", cfg.max_players)) {
    if (v >= 0 && v <= 1000000)
      cfg.max_players = v;
  }
  cfg.online_mode = props.get_bool("online-mode", cfg.online_mode);
  cfg.whitelist_enabled = props.get_bool("white-list", false);
  if (auto v = props.get_int("op-permission-level", cfg.op_permission_level)) {
    if (v >= 1 && v <= 4)
      cfg.op_permission_level = v;
  }
  if (auto v = props.get("gamemode")) {
    const int gm = gamemode_from_property(*v);
    if (gm >= 0)
      cfg.gamemode = gm;
  }
  if (auto v = props.get_int("view-distance", cfg.view_distance)) {
    if (v >= 1 && v <= 32) {
      cfg.view_distance = v;
      cfg.simulation_distance = v;
    }
  }
  if (auto v = props.get_int("network-compression-threshold", cfg.compression_threshold)) {
    if (v >= -1 && v <= 1 << 20)
      cfg.compression_threshold = v;
  }
  // level-name points at the world dir under the server root (vanilla default
  // "world"). Adopt it even when the directory does not exist yet: a hosting
  // config always names a world, and AnvilWorld::open_world bootstraps the
  // 26.2 layout (vanilla generates the level too). A `--world` flag still wins,
  // and without a server.properties there is no level-name at all, so a bare
  // dev run keeps the in-memory world.
  {
    std::string level_name = "world";
    if (auto v = props.get("level-name"); v && !v->empty())
      level_name = *v;
    cfg.world_dir = dir / level_name;
  }
  return cfg;
}

// JSON helpers live in core/json_util.h (shared with client_config.cpp).

// Picks the extract with the highest data version under data_root and fills
// in version_name/protocol. Returns true when vanilla data was found.
bool resolve_version_from_data(const fs::path& root, Config* cfg) {
  std::error_code ec;
  int64_t best_dv = -1;
  for (const auto& entry : fs::directory_iterator(root, ec)) {
    if (ec || !entry.is_directory()) {
      ec.clear();
      continue;
    }
    fs::path vj = entry.path() / "version.json";
    if (!fs::exists(vj))
      continue;
    std::ifstream in(vj);
    if (!in)
      continue;
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto dv = json_int_field(text, "world_version");
    auto proto = json_int_field(text, "protocol_version");
    auto name = json_string_field(text, "id");
    if (!dv || !proto || !name)
      continue;
    if (*dv > best_dv) {
      best_dv = *dv;
      cfg->version_name = *name;
      cfg->protocol = static_cast<int>(*proto);
    }
  }
  if (best_dv < 0)
    return false;
  log::info("advertising ", cfg->version_name, " (protocol ", cfg->protocol, ", data version ",
            best_dv, ") from ", (root / cfg->version_name).string());
  return true;
}

// Strict integer parsing: the whole string must be a valid decimal number in
// [lo, hi]. (strtol's end pointer is never nullptr on input, so checking it
// alone silently accepts garbage like "abc" as 0 — this helper closes that.)
std::optional<long> parse_clamped_int(const std::string& s, long lo, long hi) {
  char* end = nullptr;
  errno = 0;
  long v = std::strtol(s.c_str(), &end, 10);
  if (errno == ERANGE || end == s.c_str() || *end != '\0' || v < lo || v > hi)
    return std::nullopt;
  return v;
}

std::optional<uint16_t> parse_port(const std::string& s) {
  auto v = parse_clamped_int(s, 0, 65535);
  if (!v)
    return std::nullopt;
  return static_cast<uint16_t>(*v);
}

// A world seed is the full signed 64-bit range (the seed stack hashes it), so
// this is `strtoll` rather than `parse_clamped_int`.
std::optional<int64_t> parse_seed(const std::string& s) {
  if (s.empty())
    return std::nullopt;
  errno = 0;
  char* end = nullptr;
  const long long v = std::strtoll(s.c_str(), &end, 10);
  if (errno == ERANGE || end == s.c_str() || *end != '\0')
    return std::nullopt;
  return static_cast<int64_t>(v);
}

Config parse_args(int argc, char** argv, Config cfg) {
  std::vector<std::string> args(argv + 1, argv + argc);
  bool world_flag = false;
  bool worldgen_flag = false;
  for (size_t i = 0; i < args.size(); ++i) {
    const std::string& a = args[i];
    auto next = [&](const char* what) -> std::string {
      if (i + 1 >= args.size()) {
        log::error(what, " requires a value");
        std::exit(2);
      }
      return args[++i];
    };
    if (a == "--host") {
      cfg.host = next("--host");
    } else if (a == "--port") {
      auto p = parse_port(next("--port"));
      if (!p) {
        log::error("invalid --port");
        std::exit(2);
      }
      cfg.port = *p;
    } else if (a == "--motd") {
      cfg.motd = next("--motd");
    } else if (a == "--max-players") {
      auto v = parse_clamped_int(next("--max-players"), 0, 1000000);
      if (!v) {
        log::error("invalid --max-players (expected 0..1000000)");
        std::exit(2);
      }
      cfg.max_players = static_cast<int>(*v);
    } else if (a == "--data") {
      cfg.data_root = next("--data");
    } else if (a == "--protocol") {
      auto v = parse_clamped_int(next("--protocol"), 0, 2147483647);
      if (!v) {
        log::error("invalid --protocol (expected 0..2147483647)");
        std::exit(2);
      }
      cfg.protocol = static_cast<int>(*v);
    } else if (a == "--version-name") {
      cfg.version_name = next("--version-name");
    } else if (a == "--online-mode") {
      cfg.online_mode = true;
    } else if (a == "--offline-mode") {
      cfg.online_mode = false;
    } else if (a == "--world") {
      cfg.world_dir = next("--world");
      world_flag = true;
    } else if (a == "--worldgen") {
      auto v = parse_seed(next("--worldgen"));
      if (!v) {
        log::error("invalid --worldgen seed (expected a 64-bit integer)");
        std::exit(2);
      }
      cfg.worldgen_seed = *v;
      worldgen_flag = true;
    } else if (a == "--view-distance") {
      auto v = parse_clamped_int(next("--view-distance"), 1, 32);
      if (!v) {
        log::error("invalid --view-distance (expected 1..32)");
        std::exit(2);
      }
      cfg.view_distance = static_cast<int>(*v);
      cfg.simulation_distance = static_cast<int>(*v);
    } else if (a == "--gamemode") {
      auto v = parse_clamped_int(next("--gamemode"), 0, 3);
      if (!v) {
        log::error("invalid --gamemode (expected 0=Survival 1=Creative 2=Adventure 3=Spectator)");
        std::exit(2);
      }
      cfg.gamemode = static_cast<int>(*v);
    } else if (a == "--no-flat-world") {
      cfg.flat_world = false;
    } else if (a == "--config-dir") {
      cfg.config_dir = next("--config-dir");
    } else if (a == "--accept-eula") {
      cfg.accept_eula = true;
    } else if (a == "--login-plugin-request") {
      cfg.login_plugin_channels.push_back(next("--login-plugin-request"));
    } else if (a == "--debug") {
      mc::log::set_level(mc::log::Level::Debug);
    } else if (a == "-h" || a == "--help") {
      print_usage();
      std::exit(0);
    } else {
      log::error("unknown argument '", a, "' (see --help)");
      std::exit(2);
    }
  }
  if (world_flag && worldgen_flag) {
    log::error("--world and --worldgen are mutually exclusive: --world serves an existing "
               "world directory, --worldgen builds one from a seed");
    std::exit(2);
  }
  return cfg;
}

// The spawn of a generated world, standing in for vanilla's `setInitialSpawn`
// search: walk chunks in rings around the origin and take the first column
// whose motion-blocking surface is dry land — above the noise stage's sea
// level, with a block that is not a fluid under it. Seed 42's origin chunk is
// open ocean, so the default column is not good enough. Each chunk the search
// reaches is materialised (the player streams it anyway) and read from its own
// live column; nullopt when the whole searched square is water, which leaves
// the caller's default spawn in place.
std::optional<std::tuple<int, int, int>> generated_world_spawn(mc::world::MemoryWorld& world) {
  for (int radius = 0; radius <= 6; ++radius) {
    for (int cx = -radius; cx <= radius; ++cx) {
      for (int cz = -radius; cz <= radius; ++cz) {
        if (std::max(std::abs(cx), std::abs(cz)) != radius)
          continue; // the ring only; inner chunks were scanned
        const auto borrowed = world.modify_chunk(cx, cz);
        if (!borrowed)
          continue;
        mc::world::Chunk& chunk = borrowed->get();
        for (int lz = 0; lz < 16; ++lz) {
          for (int lx = 0; lx < 16; ++lx) {
            const int height = mc::world::chunk_motion_blocking_height(chunk, lx, lz);
            if (height <= mc::world::kWgSeaLevel)
              continue;
            const mc::world::BlockStateKey top = chunk.block_state_at(lx, height - 1, lz);
            if (top.name == "minecraft:water" || top.name == "minecraft:lava")
              continue;
            return std::make_tuple(cx * 16 + lx, height, cz * 16 + lz);
          }
        }
      }
    }
  }
  return std::nullopt;
}

} // namespace

// Ctrl-C / SIGTERM request a clean stop; the main loop watches this flag.
volatile std::sig_atomic_t g_stop_requested = 0;

void handle_signal(int) {
  g_stop_requested = 1;
}

void install_signal_handlers() {
  struct sigaction sa{};
  sa.sa_handler = &handle_signal;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);
}

int main(int argc, char** argv) {
  // Pre-scan for --config-dir: server.properties seeds the defaults, so it has
  // to be read before the CLI is parsed (CLI flags then override it).
  fs::path config_dir = ".";
  const std::vector<std::string> raw_args(argv + 1, argv + argc);
  for (size_t i = 0; i + 1 < raw_args.size(); ++i)
    if (raw_args[i] == "--config-dir")
      config_dir = raw_args[i + 1];

  bool properties_present = false;
  Config cfg = load_config_defaults(config_dir, &properties_present);
  cfg = parse_args(argc, argv, cfg);
  install_signal_handlers();

  // Hosting-panel EULA gate. Vanilla refuses to start until eula.txt says
  // `eula=true`; the gate is live whenever a hosting config is present (a
  // server.properties or an eula.txt), so a bare CLI/dev run is unaffected.
  // --accept-eula bypasses it for automated hosts.
  if (!cfg.accept_eula && (properties_present || fs::exists(cfg.config_dir / "eula.txt"))) {
    const mc::server::EulaState eula = mc::server::read_eula(cfg.config_dir);
    if (eula != mc::server::EulaState::Accepted) {
      if (eula == mc::server::EulaState::Missing)
        mc::server::write_eula_template(cfg.config_dir);
      log::error("You must agree to the Minecraft EULA to run this server: set eula=true in ",
                 (cfg.config_dir / "eula.txt").string(),
                 " (or pass --accept-eula). See https://aka.ms/MinecraftEULA");
      return 1;
    }
  }

  // Resolve version advertisement: explicit flags win, else vanilla data.
  if (cfg.protocol < 0 || cfg.version_name.empty()) {
    Config discovered = cfg;
    if (resolve_version_from_data(cfg.data_root, &discovered)) {
      if (cfg.protocol < 0)
        cfg.protocol = discovered.protocol;
      if (cfg.version_name.empty())
        cfg.version_name = discovered.version_name;
    }
  }
  if (cfg.protocol < 0) {
    cfg.protocol = 776; // 26.2; placeholder until data is bundled (docs/PLAN.md §14.3)
    log::warn("no vanilla data under ", cfg.data_root.string(),
              " and no --protocol given — advertising fallback protocol ", cfg.protocol,
              " (run tools/vanilla-data first)");
  }
  if (cfg.version_name.empty())
    cfg.version_name = "unknown";

  mc::server::SessionSettings settings;
  settings.version_name = cfg.version_name;
  settings.protocol = cfg.protocol;
  settings.motd = cfg.motd;
  settings.max_players = cfg.max_players;
  settings.compression_threshold = cfg.compression_threshold;
  settings.view_distance = cfg.view_distance;
  settings.simulation_distance = cfg.simulation_distance;
  settings.gamemode = cfg.gamemode;
  settings.flat_world = cfg.flat_world;
  settings.online_mode = cfg.online_mode;
  settings.login_plugin_channels = cfg.login_plugin_channels;
  if (settings.online_mode)
    log::info("online mode: enabled (authenticating through the Mojang session server)");
  // Keep-alive timing is env-tunable so tests can exercise the cadence and
  // timeout paths without waiting the vanilla 10s/15s.
  if (const char* ka = std::getenv("PLUSMC_KEEPALIVE_MS"))
    if (auto v = parse_clamped_int(ka, 100, 60000))
      settings.keep_alive_ms = static_cast<int>(*v);
  if (const char* kt = std::getenv("PLUSMC_KEEPALIVE_TIMEOUT_MS"))
    if (auto v = parse_clamped_int(kt, 500, 300000))
      settings.keep_alive_timeout_ms = static_cast<int>(*v);
  // PLUSMC_SURVIVAL_CLOCK=packet makes the survival clock count packets rather
  // than wall time (one tick each, no catch-up), so a test that measures tick
  // durations is not at the mercy of its own idle seconds. See session.h.
  if (const char* sc = std::getenv("PLUSMC_SURVIVAL_CLOCK"))
    settings.survival_clock_packet = std::string(sc) == "packet";
  // Chunk-send budget (chunks per 50 ms tick). Tests raise this to keep the
  // suite fast; 0 or a missing value keeps the default.
  if (const char* ct = std::getenv("PLUSMC_CHUNKS_PER_TICK"))
    if (auto v = parse_clamped_int(ct, 1, 1000))
      settings.chunks_per_tick = static_cast<int>(*v);
  // Hosting-panel gates: whitelist + ops. A missing/empty ops.json leaves
  // every player administrable (the fresh-world bootstrap); once ops exist,
  // the gameplay commands become operator-only.
  settings.whitelist_enabled = cfg.whitelist_enabled;
  settings.whitelist = mc::server::load_player_list(cfg.config_dir / "whitelist.json");
  settings.ops = mc::server::load_player_list(cfg.config_dir / "ops.json");
  settings.require_op_for_commands = !settings.ops.empty();
  settings.op_permission_level = cfg.op_permission_level;
  if (settings.whitelist_enabled)
    log::info("whitelist: enabled (", settings.whitelist.size(), " entries)");
  if (settings.require_op_for_commands)
    log::info("ops: ", settings.ops.size(), " operators (gameplay commands are op-only)");

  settings.client_config = mc::server::load_client_config(cfg.data_root.string());
  if (!settings.client_config.ok())
    log::warn("no client config assets found under ", cfg.data_root.string(),
              "/clientconfig — clients will not be able to join (see docs/PHASE1.md)");

  // The directory this world's save files live in: the mob population (Phase 4:
  // entity ids that survive a restart, world/mob_save.h) and the advancement
  // store (advancement progress and known recipes, world/advancement_save.h).
  // Only a disk-backed `--world` has one; the void and `--worldgen` worlds live
  // for the process and keep no save.
  fs::path save_dir;

  // Phase-4 milestone K's integration: --worldgen serves the built-in overworld
  // noise stage. It goes through the same in-memory store as the void world
  // (`MemoryWorld` with a generator: mutations live for the process), and its
  // spawn has no level.dat to come from, so the search above derives one from
  // the terrain itself.
  if (cfg.worldgen_seed) {
    auto world = std::make_shared<mc::world::MemoryWorld>(
        mc::world::kOverworldMinSectionY, mc::world::kOverworldSectionCount,
        std::make_shared<mc::world::WgOverworldGenerator>(*cfg.worldgen_seed));
    if (auto spawn = generated_world_spawn(*world)) {
      settings.spawn_x = std::get<0>(*spawn);
      settings.spawn_y = std::get<1>(*spawn);
      settings.spawn_z = std::get<2>(*spawn);
    }
    settings.flat_world = false;
    settings.world = std::move(world);
    log::info("worldgen: seed ", *cfg.worldgen_seed, "; spawn ", settings.spawn_x, ",",
              settings.spawn_y, ",", settings.spawn_z);
  } else if (!cfg.world_dir.empty()) {
    // Phase-2 milestone A: serve an existing Anvil world. The overworld region
    // folder resolves per the 26.2 world layout; the spawn point comes from
    // level.dat when present (else the defaults below, which sit inside chunk
    // (0,0) so a fresh/trimmed world still shows terrain).
    auto anvil = mc::world::AnvilWorld::open_world(cfg.world_dir, mc::world::kOverworldMinSectionY,
                                                   mc::world::kOverworldSectionCount);
    if (!anvil) {
      log::error("world directory ", cfg.world_dir.string(),
                 " is not readable (or cannot be created)");
      return 1;
    }
    settings.world = anvil;
    save_dir = anvil->world_root();
    log::info("serving world ", cfg.world_dir.string(), " (regions under ",
              anvil->region_dir().string(), ")");
    if (auto spawn = anvil->world_spawn()) {
      settings.spawn_x = std::get<0>(*spawn);
      settings.spawn_y = std::get<1>(*spawn);
      settings.spawn_z = std::get<2>(*spawn);
      log::info("world spawn: ", settings.spawn_x, ", ", settings.spawn_y, ", ", settings.spawn_z);
    } else {
      log::warn("--world: no level.dat spawn found; using ", settings.spawn_x, ",",
                settings.spawn_y, ",", settings.spawn_z);
    }
  } else {
    // No --world/--worldgen: create an in-memory mutable world so block
    // place/break work in the flat/void mode.
    settings.world = std::make_shared<mc::world::MemoryWorld>();
  }
  // Phase 4 milestone B: wrap the world in the light recorder. Every block write
  // the server makes goes through the world interface, so wrapping it here — once,
  // around either world — is what lets the light pass see *every* write (a
  // placement, a break, a fire spreading, a leaf decaying, a blast) without each
  // of those call sites having to remember to say so. See world/world_light.h for
  // what a write marks and world/light.h for the engine it feeds.
  settings.world = std::make_shared<mc::world::LightWorld>(settings.world);
  // Advertised worldgen/biome order feeds the chunk encoder's biome lookups.
  // The registry id string depends on the clientconfig filename naming, so
  // select by content (the only listing that contains biome names).
  for (const auto& [rid, entries] : settings.client_config.registries) {
    bool has_plains = false, has_void = false;
    for (const auto& e : entries) {
      if (e == "minecraft:plains")
        has_plains = true;
      if (e == "minecraft:the_void")
        has_void = true;
    }
    if (has_plains && has_void) {
      settings.biome_registry = entries;
      break;
    }
  }

  mc::net::TcpServer server;
  mc::net::TcpServer::Options opts;
  opts.host = cfg.host;
  opts.port = cfg.port;
  opts.handler = [settings](mc::net::Connection& conn) {
    mc::server::serve_connection(conn, settings);
  };

  // Autosave every 60s (600 ticks vanilla) — env-tunable for tests.
  int autosave_s = 60;
  if (const char* as = std::getenv("PLUSMC_AUTOSAVE_SECS"))
    if (auto v = parse_clamped_int(as, 0, 3600))
      autosave_s = static_cast<int>(*v);
  // Day/night cycle: advance the overworld clock at 20 TPS and sync clients
  // once a second. PLUSMC_DAY_CYCLE=0 freezes it (deterministic tests).
  bool day_cycle = true;
  if (const char* dc = std::getenv("PLUSMC_DAY_CYCLE"))
    day_cycle = std::string(dc) != "0" && !std::string(dc).empty();
  // Furnace/blast-furnace/smoker cook time is real: a 200-tick smelt takes ten
  // seconds at 20 TPS. PLUSMC_TICK_SCALE multiplies the ticks the loop advances
  // per real tick, so a test can watch a furnace finish quickly without a
  // second implementation of the tick (the same kind of test knob as
  // PLUSMC_CHUNKS_PER_TICK). It scales the clock too, so a scaled run is
  // self-consistent.
  int64_t tick_scale = 1;
  if (const char* ts = std::getenv("PLUSMC_TICK_SCALE"))
    if (auto v = parse_clamped_int(ts, 1, 1000))
      tick_scale = *v;
  // The `randomTickSpeed` gamerule (vanilla's default 3), which is how many
  // precipitation samples a chunk draws per tick. Vanilla's one-in-48 gate per
  // draw means a cauldron takes about an hour of in-game rain to fill, so this
  // is the knob a test uses to watch the weather actually do something — the
  // same kind of knob as PLUSMC_TICK_SCALE, without a second implementation of
  // the tick.
  if (const char* rts = std::getenv("PLUSMC_RANDOM_TICK_SPEED"))
    if (auto v = parse_clamped_int(rts, 0, 4096))
      mc::server::set_random_tick_speed(*v);
  // Natural spawning (`NaturalSpawner`, Phase 4 milestone C) is on by default —
  // the same floor vanilla's `SPAWN_MOBS` gamerule defaults to — and
  // PLUSMC_MOB_SPAWNING=0 turns the pass off entirely. A test that wants to
  // observe a spawn pass without the rest of the world's mob traffic turns it
  // off elsewhere; a test that measures a spawn pass turns it on.
  if (const char* ms = std::getenv("PLUSMC_MOB_SPAWNING"))
    mc::server::set_natural_spawning(std::string(ms) != "0" && !std::string(ms).empty());
  // The world spawn point the spawn pass keeps clear (it comes from level.dat
  // when the world has one, else the built-in default).
  mc::server::set_server_spawn(settings.spawn_x, settings.spawn_y, settings.spawn_z);
  mc::server::set_server_world(settings.world);
  // The population load sits between the world registration and the listener:
  // nothing has spawned yet, so the file's mobs and id counter can be adopted
  // whole. A file that cannot be read is not fatal — the world still serves,
  // starting with an empty population (the read already logged why).
  if (!save_dir.empty() && !mc::server::load_mob_population(save_dir))
    log::warn("mobs: could not read the mob population; starting empty");
  // The advancement store is the player-scope twin of that: see session.h.
  if (!save_dir.empty() && !mc::server::load_advancement_state(save_dir))
    log::warn("advancements: could not read the store; starting empty");
  // Only now does the listener start. A connection thread can reach a join's
  // advancement adoption (and its mob population lookups) the instant the
  // socket is accepted, so a listener opened before these loads lets a fast
  // client join against a half-loaded process: `adopt_saved_advancements`
  // finds no row and the rejoining player's restored tree is silently missing
  // for the whole session. Whether it happens is a race, and under load it
  // happens often — the load is a gzip inflate plus an NBT parse, and the
  // client only has to reach its first join packet first. `load_*` documents
  // that it "must run before the listener starts"; this is that order. The
  // spawn point, the world and the tick env above are registered ahead of the
  // listener for the same reason: a session must never be served by a process
  // that has not finished becoming the world it advertises.
  if (!server.start(std::move(opts)))
    return 1;

  log::info("listening on ", cfg.host, ":", server.port());
  auto last_tick = std::chrono::steady_clock::now();
  int64_t tick_remainder_us = 0;
  auto last_save = std::chrono::steady_clock::now();
  while (!g_stop_requested) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const auto now = std::chrono::steady_clock::now();
    const auto elapsed_us =
        std::chrono::duration_cast<std::chrono::microseconds>(now - last_tick).count();
    last_tick = now;
    tick_remainder_us += elapsed_us;
    const int64_t ticks = tick_remainder_us / 50000;
    if (ticks > 0) {
      tick_remainder_us -= ticks * 50000;
      if (day_cycle)
        mc::server::advance_world_time(ticks * tick_scale);
      mc::server::tick_world(ticks * tick_scale);
    }
    if (autosave_s > 0 && settings.world) {
      auto now = std::chrono::steady_clock::now();
      if (std::chrono::duration_cast<std::chrono::seconds>(now - last_save).count() >= autosave_s) {
        last_save = now;
        if (settings.world->save_all())
          log::info("autosave: flushed");
        else
          log::warn("autosave: flush failed (will retry)");
        // The population rides the same cadence as the chunks: an entity id a
        // crash loses is a reference a goal holds, so the two are kept fresh
        // together. Serializing the whole population is not free at scale,
        // which is why it shares the autosave interval and does not run per
        // tick.
        if (!save_dir.empty() && !mc::server::save_mob_population(save_dir))
          log::warn("autosave: mob population save failed");
        // ...and the players' progress rides the same cadence.
        if (!save_dir.empty() && !mc::server::save_advancement_state(save_dir))
          log::warn("autosave: advancement store save failed");
      }
    }
  }

  log::info("shutting down");
  if (settings.world) {
    if (settings.world->save_all())
      log::info("shutdown: world saved");
    else
      log::warn("shutdown: world save failed");
  }
  if (!save_dir.empty()) {
    if (mc::server::save_mob_population(save_dir))
      log::info("shutdown: mob population saved");
    else
      log::warn("shutdown: mob population save failed");
    if (mc::server::save_advancement_state(save_dir))
      log::info("shutdown: advancement store saved");
    else
      log::warn("shutdown: advancement store save failed");
  }
  server.shutdown();
  log::info("bye");
  return 0;
}
