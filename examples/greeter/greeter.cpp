// The plugin API's example: a chat filter, one command and a heartbeat.
//
// It is small on purpose — it is the template a plugin author copies. It uses
// only `pluginapi/plugin.h`, links nothing from the engine, and is built as a
// shared module (CMakeLists.txt's `plusmc-plugin-greeter`). `tests/plugin_test.py`
// drives it over the real wire protocol.
#include "pluginapi/plugin.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

struct Greeter {
  const pmc_host_api* api = nullptr;
  uint64_t heartbeat = 0;
};

void log_line(const Greeter& greeter, int level, const std::string& text) {
  if (greeter.api != nullptr && greeter.api->log != nullptr)
    greeter.api->log(greeter.api->host, level, text.c_str());
}

// PMC_EVENT_PLAYER_CHAT: answer the sender privately and cancel the broadcast.
// Cancelling is the strong form of a chat plugin; a filter that only watches
// would leave `event->cancel` alone.
void on_chat(void* data, pmc_event* event) {
  auto& greeter = *static_cast<Greeter*>(data);
  const char* player = event->player != nullptr ? event->player : "?";
  const char* message = event->message != nullptr ? event->message : "";
  log_line(greeter, PMC_LOG_INFO, std::string("saw chat from ") + player + ": " + message);
  if (event->reply != nullptr && greeter.api->reply != nullptr) {
    const std::string reply = std::string("(greeter) ") + player + " said: " + message;
    greeter.api->reply(greeter.api->host, event->reply, reply.c_str());
  }
  event->cancel = 1;
}

// /greet [name] — registered by bare name; the server only offers plugins a
// line no built-in command accepted, so a built-in is never shadowed.
void on_greet_command(void* data, pmc_command* command) {
  auto& greeter = *static_cast<Greeter*>(data);
  const std::string who =
      command->argc > 1 ? command->argv[1] : (command->player != nullptr ? command->player : "?");
  const std::string reply = "Hello, " + who + "! (from the greeter example plugin)";
  if (command->reply != nullptr && greeter.api->reply != nullptr)
    greeter.api->reply(greeter.api->host, command->reply, reply.c_str());
}

// /whereami [player] — the read-accessor example: a player snapshot and two
// world queries, all copied answers rather than live handles. `/whereami`
// reports the sender; naming someone else reports them, which is also how the
// "unknown player" path is reachable.
void on_whereami_command(void* data, pmc_command* command) {
  auto& greeter = *static_cast<Greeter*>(data);
  const char* target = command->argc > 1
                           ? command->argv[1]
                           : (command->player != nullptr ? command->player : "");
  if (greeter.api->player_get == nullptr || greeter.api->world_block == nullptr ||
      greeter.api->world_biome == nullptr) {
    if (command->reply != nullptr)
      greeter.api->reply(greeter.api->host, command->reply,
                         "(whereami) this host has no accessors");
    return;
  }
  pmc_player player{};
  player.struct_size = sizeof(pmc_player);
  if (greeter.api->player_get(greeter.api->host, target, &player) != 0) {
    const std::string reply = std::string("(whereami) no player named '") + target + "'";
    if (command->reply != nullptr)
      greeter.api->reply(greeter.api->host, command->reply, reply.c_str());
    return;
  }
  // The blocks at and under the feet, and the biome there. A host without a
  // world answers -1 and the line says so rather than inventing a position's
  // content. "Standing on" is one cell down because a player's feet are the
  // air above the ground they stand on.
  char feet[128] = "<unknown>";
  char below[128] = "<unknown>";
  char biome[128] = "<unknown>";
  // `floor`, not a truncating cast: a negative coordinate has to name the cell
  // it is in, exactly as the world does (x = -12.0 is in cell -12, not -11).
  const int bx = static_cast<int>(std::floor(player.x));
  const int by = static_cast<int>(std::floor(player.y));
  const int bz = static_cast<int>(std::floor(player.z));
  if (greeter.api->world_block(greeter.api->host, bx, by, bz, feet, sizeof(feet)) != 0)
    std::snprintf(feet, sizeof(feet), "<none>");
  if (greeter.api->world_block(greeter.api->host, bx, by - 1, bz, below, sizeof(below)) != 0)
    std::snprintf(below, sizeof(below), "<none>");
  if (greeter.api->world_biome(greeter.api->host, bx, by, bz, biome, sizeof(biome)) != 0)
    std::snprintf(biome, sizeof(biome), "<none>");
  static const char* kGamemodes[] = {"survival", "creative", "adventure", "spectator"};
  const char* gamemode = player.gamemode >= 0 && player.gamemode <= 3 ? kGamemodes[player.gamemode]
                                                                     : "unknown";
  char line[512];
  std::snprintf(line, sizeof(line),
                "(whereami) %s at %.2f, %.2f, %.2f (gamemode %s, health %.1f), biome %s, "
                "feet in %s, standing on %s",
                player.name, player.x, player.y, player.z, gamemode,
                static_cast<double>(player.health), biome, feet, below);
  if (command->reply != nullptr)
    greeter.api->reply(greeter.api->host, command->reply, line);
}

void on_heartbeat(void* data) {
  auto& greeter = *static_cast<Greeter*>(data);
  const std::string text =
      "heartbeat at tick " + std::to_string(greeter.api->tick_count(greeter.api->host));
  log_line(greeter, PMC_LOG_INFO, text);
}

void on_server_start(void* data, pmc_event* event) {
  (void)event;
  auto& greeter = *static_cast<Greeter*>(data);
  log_line(greeter, PMC_LOG_INFO,
           std::string("server started on ") + greeter.api->server_version(greeter.api->host));
}

int plugin_load(const pmc_host_api* api, void** plugin_data) {
  auto greeter = new Greeter();
  greeter->api = api;
  if (api->on(api->host, PMC_EVENT_PLAYER_CHAT, &on_chat, greeter) != 0 ||
      api->on(api->host, PMC_EVENT_SERVER_START, &on_server_start, greeter) != 0 ||
      api->command(api->host, "greet", "/greet [name]", &on_greet_command, greeter) != 0 ||
      api->command(api->host, "whereami", "/whereami [player]", &on_whereami_command,
                   greeter) != 0) {
    delete greeter;
    return 1;
  }
  // Every 20 server ticks (about a second). The id is kept so on_disable
  // could cancel it, and unloading drops it anyway.
  greeter->heartbeat = api->schedule(api->host, 20, 20, &on_heartbeat, greeter);
  *plugin_data = greeter;
  return 0;
}

void plugin_enable(void* data) {
  log_line(*static_cast<Greeter*>(data), PMC_LOG_INFO, "enabled");
}

void plugin_disable(void* data) {
  log_line(*static_cast<Greeter*>(data), PMC_LOG_INFO, "disabled");
}

void plugin_unload(void* data) {
  delete static_cast<Greeter*>(data);
}

const pmc_plugin kPlugin = {
    sizeof(pmc_plugin),
    PMC_PLUGIN_ABI_VERSION,
    "greeter",
    "1.0.0",
    "+MC",
    "Example plugin: filters chat, answers /greet and /whereami, logs a heartbeat.",
    &plugin_load,
    &plugin_enable,
    &plugin_disable,
    &plugin_unload,
};

} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void) {
  return &kPlugin;
}
