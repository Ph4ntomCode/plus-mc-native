// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>

namespace {
const pmc_host_api* api;
constexpr std::array<uint32_t, 13> event_types{
    PMC_EVENT_SERVER_START, PMC_EVENT_SERVER_STOP,  PMC_EVENT_TICK,         PMC_EVENT_PLAYER_CHAT,
    PMC_EVENT_PLAYER_JOIN,  PMC_EVENT_PLAYER_LEAVE, PMC_EVENT_BLOCK_PLACE,  PMC_EVENT_BLOCK_BREAK,
    PMC_EVENT_ITEM_USE_ON,  PMC_EVENT_ITEM_USE,     PMC_EVENT_ENTITY_DEATH, PMC_EVENT_PLAYER_DEATH,
    PMC_EVENT_PLAYER_DAMAGE};
std::array<unsigned, 43> received{};
std::string event_error;

void check(bool condition, const char* message) {
  if (!condition)
    throw std::runtime_error(message);
}
bool text(const char* actual, const char* expected) {
  return actual != nullptr && std::strcmp(actual, expected) == 0;
}
bool cancellable(uint32_t type) {
  return type == PMC_EVENT_PLAYER_CHAT || type == PMC_EVENT_BLOCK_PLACE ||
         type == PMC_EVENT_BLOCK_BREAK || type == PMC_EVENT_ITEM_USE_ON ||
         type == PMC_EVENT_PLAYER_DAMAGE;
}
void mutate_event(void*, pmc_event* event) {
  // A broken listener must neither corrupt a later observer nor prevent a
  // requested cancellation from taking effect when its callback throws.
  *event = {};
  event->cancel = 1;
  event->cancelable = 1;
  throw std::runtime_error("intentional event failure");
}
void observe_event(void*, pmc_event* event) {
  try {
    check(event->struct_size == sizeof(pmc_event), "event size");
    check(event->type < received.size(), "event type");
    ++received[event->type];
    check(event->tick == 7 && event->tick == api->tick_count(api->host), "event tick");
    check(event->cancelable == int(cancellable(event->type)), "event cancelability");
    check(event->cancel == 0, "listener cancellation isolation");
    const bool server = event->type <= PMC_EVENT_TICK;
    const bool player = !server && event->type != PMC_EVENT_ENTITY_DEATH;
    check(player ? text(event->player, "ContractPlayer") : event->player == nullptr,
          "event player");
    check(event->type == PMC_EVENT_PLAYER_CHAT ? text(event->message, "contract-message")
                                               : event->message == nullptr,
          "event message");
    const bool block = event->type == PMC_EVENT_BLOCK_PLACE || event->type == PMC_EVENT_BLOCK_BREAK;
    const bool use_on = event->type == PMC_EVENT_ITEM_USE_ON;
    const bool use = use_on || event->type == PMC_EVENT_ITEM_USE;
    if (block || use_on) {
      check(event->block_x == 12 && event->block_y == 64 && event->block_z == -9,
            "event block coordinates");
      check(text(event->block, "minecraft:stone") && event->block_id == 42, "event block state");
    } else {
      check(event->block == nullptr && event->block_x == 0 && event->block_y == 0 &&
                event->block_z == 0,
            "unrelated block fields");
    }
    check(block ? text(event->previous, "minecraft:air") : event->previous == nullptr,
          "event previous state");
    check(use ? text(event->item, "minecraft:snowball") : event->item == nullptr, "event item");
    check(event->face == (use_on ? 5 : 0), "event face");
    const bool death =
        event->type == PMC_EVENT_ENTITY_DEATH || event->type == PMC_EVENT_PLAYER_DEATH;
    if (event->type == PMC_EVENT_PLAYER_DAMAGE) {
      check(event->entity_id == 81 && text(event->entity_type, "minecraft:player") &&
                text(event->damage_type, "minecraft:arrow") && event->damage_amount == 6.5f &&
                event->damage_attacker_entity_id == 79 && event->damage_direct_entity_id == 80,
            "damage event payload");
    } else if (death) {
      check(event->entity_id == 81 &&
                text(event->entity_type, event->type == PMC_EVENT_PLAYER_DEATH ? "minecraft:player"
                                                                               : "minecraft:cow") &&
                event->entity_x == 1.5 && event->entity_y == 65 && event->entity_z == -2.5 &&
                event->killer_entity_id == -1 && event->killer_name == nullptr,
            "death event payload");
    } else {
      check(event->entity_id == 0 && event->entity_type == nullptr && event->entity_x == 0 &&
                event->entity_y == 0 && event->entity_z == 0 && event->killer_name == nullptr,
            "unrelated death fields");
    }
    if (event->type != PMC_EVENT_PLAYER_DAMAGE) {
      check(event->damage_type == nullptr && event->damage_amount == 0 &&
                event->damage_attacker_entity_id == 0 && event->damage_direct_entity_id == 0,
            "unrelated damage fields");
    }
    const bool reply = player && event->type != PMC_EVENT_PLAYER_LEAVE &&
                       event->type != PMC_EVENT_PLAYER_DEATH && event->type != PMC_EVENT_ITEM_USE &&
                       event->type != PMC_EVENT_PLAYER_DAMAGE;
    check((event->reply != nullptr) == reply, "event reply availability");
    if (reply)
      api->reply(api->host, event->reply, "event-reply");
    // Try to cancel every notification as well: only cancellable events may
    // cause the caller to suppress gameplay.
    event->cancel = 1;
  } catch (const std::exception& e) {
    event_error = e.what();
  }
}

void missing() {
  void* h = api->host;
  pmc_player player{};
  player.struct_size = sizeof(player);
  pmc_entity entity{};
  entity.struct_size = sizeof(entity);
  pmc_item item{};
  item.struct_size = sizeof(item);
  char buffer[64]{};
  check(api->player_get(h, "Player", &player) == -1, "no-engine player");
  check(api->world_block(h, 0, 0, 0, buffer, sizeof(buffer)) == -1, "no-engine block");
  check(api->world_biome(h, 0, 0, 0, buffer, sizeof(buffer)) == -1, "no-engine biome");
  check(api->world_set_block(h, 0, 0, 0, "stone") == PMC_BLOCK_NO_WORLD, "no-engine block write");
  check(api->inventory_get(h, "Player", 0, &item) == PMC_INVENTORY_NO_PLAYER,
        "no-engine inventory read");
  check(api->inventory_set(h, "Player", 0, "stone", 1) == PMC_INVENTORY_NO_PLAYER,
        "no-engine inventory write");
  check(api->entity_get(h, 1, &entity) == PMC_ENTITY_UNSUPPORTED, "no-engine entity read");
  check(api->entity_find(h, "Cow", &entity) == PMC_ENTITY_UNSUPPORTED, "no-engine entity find");
  check(api->entity_despawn(h, 1) == PMC_ENTITY_UNSUPPORTED, "no-engine despawn");
  check(api->entity_damage(h, 1, 1) == PMC_ENTITY_UNSUPPORTED, "no-engine damage");
  check(api->entity_teleport(h, 1, 0, 0, 0) == PMC_ENTITY_UNSUPPORTED, "no-engine teleport");
  check(api->world_time(h) == -1 && api->world_weather(h) == -1, "no-engine world state");
  check(api->world_set_time(h, 0) == PMC_WORLD_NO_WORLD, "no-engine time write");
  check(api->world_set_weather(h, PMC_WEATHER_CLEAR, 0) == PMC_WORLD_NO_WORLD,
        "no-engine weather write");
  check(api->player_message(h, "Player", "hi") == PMC_MESSAGE_NO_PLAYER, "no-engine message");
  check(api->broadcast(h, "hi") == 0 && api->player_count(h) == -1, "no-engine broadcast/count");
  check(api->player_set_gamemode(h, "Player", 0) == PMC_PLAYER_UNSUPPORTED, "no-engine gamemode");
  check(api->player_set_health(h, "Player", 1) == PMC_PLAYER_UNSUPPORTED, "no-engine health");
  check(api->player_set_food(h, "Player", 0, 0) == PMC_PLAYER_UNSUPPORTED, "no-engine food");
  check(api->player_op_level(h, "Player") == -1, "no-engine operator");
}

void invalid() {
  void* h = api->host;
  const float nan = std::numeric_limits<float>::quiet_NaN();
  const float inf = std::numeric_limits<float>::infinity();
  for (int mode : {-1, 4, std::numeric_limits<int>::max()})
    check(api->player_set_gamemode(h, "Player", mode) == PMC_PLAYER_INVALID, "invalid gamemode");
  for (float health : {nan, inf, -inf, -1.f, 0.f, 20.01f})
    check(api->player_set_health(h, "Player", health) == PMC_PLAYER_INVALID, "invalid health");
  for (int food : {-1, 21})
    check(api->player_set_food(h, "Player", food, 0) == PMC_PLAYER_INVALID, "invalid food");
  for (float saturation : {nan, inf, -inf, -1.f})
    check(api->player_set_food(h, "Player", 20, saturation) == PMC_PLAYER_INVALID,
          "invalid saturation");
  for (float damage : {nan, inf, -inf, -1.f, 0.f})
    check(api->entity_damage(h, 1, damage) == PMC_ENTITY_INVALID, "invalid damage");
  for (double coordinate : {double(nan), double(inf), double(-inf)}) {
    check(api->entity_teleport(h, 1, coordinate, 0, 0) == PMC_ENTITY_INVALID, "invalid teleport x");
    check(api->entity_teleport(h, 1, 0, coordinate, 0) == PMC_ENTITY_INVALID, "invalid teleport y");
    check(api->entity_teleport(h, 1, 0, 0, coordinate) == PMC_ENTITY_INVALID, "invalid teleport z");
  }
  check(api->world_set_time(h, -1) == PMC_WORLD_INVALID, "negative world time");
  for (int mode : {-1, 3})
    check(api->world_set_weather(h, mode, 0) == PMC_WORLD_INVALID, "invalid weather");
  const std::string too_long(4097, 'x');
  for (const char* line : {static_cast<const char*>(nullptr), "", too_long.c_str()}) {
    check(api->player_message(h, "Player", line) == PMC_MESSAGE_INVALID, "invalid direct message");
    check(api->broadcast(h, line) == PMC_MESSAGE_INVALID, "invalid broadcast");
  }
  pmc_player player{};
  player.struct_size = offsetof(pmc_player, vx) - 1;
  check(api->player_get(h, "Player", &player) == -1, "undersized player");
  pmc_entity entity{};
  entity.struct_size = offsetof(pmc_entity, vx) - 1;
  check(api->entity_get(h, 1, &entity) == PMC_ENTITY_INVALID, "undersized entity");
  check(api->entity_find(h, "Cow", &entity) == PMC_ENTITY_INVALID, "undersized find");
  pmc_item item{};
  item.struct_size = sizeof(item) - 1;
  check(api->inventory_get(h, "Player", 0, &item) == PMC_INVENTORY_OUT_OF_RANGE, "undersized item");
  check(api->player_get(h, nullptr, nullptr) == -1, "null player arguments");
  check(api->entity_get(h, 1, nullptr) == PMC_ENTITY_INVALID, "null entity output");
  check(api->entity_find(h, nullptr, nullptr) == PMC_ENTITY_INVALID, "null entity name");
  check(api->world_block(h, 0, 0, 0, nullptr, 64) == -2, "null block buffer");
  check(api->world_biome(h, 0, 0, 0, nullptr, 64) == -2, "null biome buffer");
  check(api->world_set_block(h, 0, 0, 0, nullptr) == PMC_BLOCK_UNKNOWN_STATE, "null block state");
  check(api->player_set_gamemode(h, nullptr, 0) == PMC_PLAYER_INVALID, "null gamemode target");
  check(api->player_set_health(h, "", 1) == PMC_PLAYER_INVALID, "empty health target");
  check(api->player_set_food(h, nullptr, 0, 0) == PMC_PLAYER_INVALID, "null food target");
  check(api->player_message(h, "", "hi") == PMC_MESSAGE_INVALID, "empty message target");
}

void boundaries() {
  void* h = api->host;
  const std::string limit(4096, 'x');
  check(api->player_message(h, "Player", limit.c_str()) == PMC_MESSAGE_OK,
        "message exact byte limit");
  check(api->broadcast(h, limit.c_str()) == 2 && api->player_count(h) == 2,
        "broadcast exact byte limit");
  for (int mode : {0, 1, 2, 3})
    check(api->player_set_gamemode(h, "Player", mode) == PMC_PLAYER_OK, "valid gamemode");
  for (float health : {std::numeric_limits<float>::min(), 20.f})
    check(api->player_set_health(h, "Player", health) == PMC_PLAYER_OK, "valid health boundary");
  check(api->player_set_food(h, "Player", 0, 0) == PMC_PLAYER_OK &&
            api->player_set_food(h, "Player", 20, 20) == PMC_PLAYER_OK,
        "valid food boundary");
  check(api->world_set_time(h, 0) == PMC_WORLD_OK &&
            api->world_set_time(h, std::numeric_limits<int64_t>::max()) == PMC_WORLD_OK,
        "world time bounds");
  for (int mode : {PMC_WEATHER_CLEAR, PMC_WEATHER_RAIN, PMC_WEATHER_THUNDER})
    check(api->world_set_weather(h, mode, 17) == PMC_WORLD_OK, "all weather modes");
  check(api->world_time(h) == 12345 && api->world_weather(h) == PMC_WEATHER_THUNDER,
        "world readers");
  std::array<char, 32> buffer;
  buffer.fill('!');
  check(api->world_block(h, 12, 64, -9, buffer.data(), 15) == -2 &&
            std::all_of(buffer.begin(), buffer.end(), [](char c) { return c == '!'; }),
        "short block buffer does not overwrite");
  check(api->world_block(h, 12, 64, -9, buffer.data(), 16) == 0 &&
            std::strcmp(buffer.data(), "minecraft:stone") == 0 && buffer[16] == '!',
        "exact block buffer");
  buffer.fill('!');
  check(api->world_biome(h, 12, 64, -9, buffer.data(), 17) == 0 &&
            std::strcmp(buffer.data(), "minecraft:plains") == 0 && buffer[17] == '!',
        "exact biome buffer");
  struct PlayerBuffer {
    pmc_player value;
    std::array<unsigned char, 16> guard;
  } player;
  std::memset(&player, 0xa5, sizeof(player));
  player.value.struct_size = sizeof(player);
  check(api->player_get(h, "Player", &player.value) == 0 &&
            player.value.struct_size == sizeof(pmc_player) && text(player.value.name, "Player") &&
            player.value.entity_id == 77 && player.value.vx == 0.25 &&
            std::all_of(player.guard.begin(), player.guard.end(),
                        [](unsigned char c) { return c == 0xa5; }),
        "newer player consumer is bounded");
  std::memset(&player, 0xa5, sizeof(player));
  player.value.struct_size = offsetof(pmc_player, vx);
  check(api->player_get(h, "Player", &player.value) == 0 &&
            player.value.struct_size == offsetof(pmc_player, vx),
        "old player prefix size");
  const auto* player_bytes = reinterpret_cast<const unsigned char*>(&player);
  check(std::all_of(player_bytes + offsetof(pmc_player, vx), player_bytes + sizeof(player),
                    [](unsigned char c) { return c == 0xa5; }),
        "old player prefix is bounded");
  struct EntityBuffer {
    pmc_entity value;
    std::array<unsigned char, 16> guard;
  } entity;
  std::memset(&entity, 0xa5, sizeof(entity));
  entity.value.struct_size = sizeof(entity);
  check(api->entity_get(h, 81, &entity.value) == PMC_ENTITY_OK &&
            entity.value.struct_size == sizeof(pmc_entity) && entity.value.entity_id == 81 &&
            entity.value.vz == -0.5 &&
            std::all_of(entity.guard.begin(), entity.guard.end(),
                        [](unsigned char c) { return c == 0xa5; }),
        "newer entity consumer is bounded");
  std::memset(&entity, 0xa5, sizeof(entity));
  entity.value.struct_size = offsetof(pmc_entity, vx);
  check(api->entity_find(h, "Cow", &entity.value) == PMC_ENTITY_OK &&
            entity.value.struct_size == offsetof(pmc_entity, vx),
        "old entity prefix size");
  const auto* entity_bytes = reinterpret_cast<const unsigned char*>(&entity);
  check(std::all_of(entity_bytes + offsetof(pmc_entity, vx), entity_bytes + sizeof(entity),
                    [](unsigned char c) { return c == 0xa5; }),
        "old entity prefix is bounded");
}

void throwing() {
  // Providers can fail independently. Every affected public call must return
  // its documented failure class and leave dispatch available afterward.
  void* h = api->host;
  char buffer[64]{};
  pmc_player player{};
  player.struct_size = sizeof(player);
  pmc_entity entity{};
  entity.struct_size = sizeof(entity);
  pmc_item item{};
  item.struct_size = sizeof(item);
  check(api->player_get(h, "Player", &player) == -1, "throwing player lookup");
  check(api->world_block(h, 0, 0, 0, buffer, sizeof(buffer)) == -1 &&
            api->world_biome(h, 0, 0, 0, buffer, sizeof(buffer)) == -1,
        "throwing world lookup");
  check(api->world_set_block(h, 0, 0, 0, "stone") == PMC_BLOCK_WRITE_FAILED,
        "throwing block write");
  check(api->inventory_get(h, "Player", 0, &item) == PMC_INVENTORY_NO_PLAYER &&
            api->inventory_set(h, "Player", 0, "stone", 1) == PMC_INVENTORY_WRITE_FAILED,
        "throwing inventory");
  check(api->entity_get(h, 81, &entity) == PMC_ENTITY_NOT_FOUND &&
            api->entity_find(h, "Cow", &entity) == PMC_ENTITY_NOT_FOUND,
        "throwing entity lookup");
  check(api->entity_despawn(h, 81) == PMC_ENTITY_REFUSED &&
            api->entity_damage(h, 81, 1) == PMC_ENTITY_REFUSED &&
            api->entity_teleport(h, 81, 0, 0, 0) == PMC_ENTITY_REFUSED,
        "throwing entity write");
  check(api->world_time(h) == -1 && api->world_weather(h) == -1 &&
            api->world_set_time(h, 1) == PMC_WORLD_NO_WORLD &&
            api->world_set_weather(h, 0, 0) == PMC_WORLD_NO_WORLD,
        "throwing world state");
  check(api->player_message(h, "Player", "hi") == PMC_MESSAGE_NO_PLAYER &&
            api->broadcast(h, "hi") == 0 && api->player_count(h) == -1,
        "throwing messaging");
  check(api->player_set_gamemode(h, "Player", 0) == PMC_PLAYER_REFUSED &&
            api->player_set_health(h, "Player", 1) == PMC_PLAYER_REFUSED &&
            api->player_set_food(h, "Player", 0, 0) == PMC_PLAYER_REFUSED,
        "throwing player state");
  check(api->player_op_level(h, "Player") == -1, "throwing operator lookup");
}

void command(void*, pmc_command* command) {
  const char* scenario = command->argc > 1 ? command->argv[1] : "";
  try {
    if (std::strcmp(scenario, "missing") == 0)
      missing();
    else if (std::strcmp(scenario, "invalid") == 0)
      invalid();
    else if (std::strcmp(scenario, "boundaries") == 0)
      boundaries();
    else if (std::strcmp(scenario, "throwing") == 0)
      throwing();
    else if (std::strcmp(scenario, "events") == 0) {
      check(event_error.empty(), event_error.c_str());
      for (uint32_t type : event_types)
        check(received[type] == 1, "declared event delivered exactly once");
    } else
      throw std::runtime_error("unknown scenario");
    api->reply(api->host, command->reply, (std::string("PASS ") + scenario).c_str());
  } catch (const std::exception& e) {
    api->reply(api->host, command->reply,
               (std::string("FAIL ") + scenario + ": " + e.what()).c_str());
  }
}
void name_command(void*, pmc_command* command) {
  api->reply(api->host, command->reply, "valid-name");
}
void command_names() {
  check(api->permission_register(api->host, "contract.names", PMC_PERMISSION_DEFAULT_ALLOW) == 0,
        "command-name test permission");
  for (unsigned byte = 1; byte <= 0x7f; ++byte) {
    if (byte > 0x20 && byte != 0x7f)
      continue;
    const std::string name = std::string("bad") + char(byte) + "name";
    check(api->command(api->host, name.c_str(), "", name_command, nullptr) == -1,
          "legacy command rejects whitespace/control name");
    check(api->command_level(api->host, name.c_str(), "", 0, name_command, nullptr) == -1,
          "level command rejects whitespace/control name");
    check(api->command_permission(api->host, name.c_str(), "", "contract.names", name_command,
                                  nullptr) == -1,
          "permission command rejects whitespace/control name");
  }
  check(api->command(api->host, "/Contract.Name", "", name_command, nullptr) == 0,
        "legacy command preserves slash/case normalization");
  check(api->command_level(api->host, "/Contract-Level", "", 0, name_command, nullptr) == 0,
        "level command preserves slash/case normalization");
  check(api->command_permission(api->host, "/Contract:Permission", "", "contract.names",
                                name_command, nullptr) == 0,
        "permission command preserves slash/case normalization");
}
int on_load(const pmc_host_api* host, void**) {
  api = host;
  if (api->struct_size < sizeof(pmc_host_api) || api->abi_version != PMC_PLUGIN_ABI_VERSION)
    return 1;
  check(api->on(api->host, 9999, observe_event, nullptr) == -1, "unknown event rejected");
  check(api->on(api->host, PMC_EVENT_TICK, nullptr, nullptr) == -1, "null listener rejected");
  command_names();
  for (uint32_t type : event_types) {
    if (api->on(api->host, type, mutate_event, nullptr) != 0 ||
        api->on(api->host, type, observe_event, nullptr) != 0)
      return 1;
  }
  return api->command(api->host, "contract", "/contract <scenario>", command, nullptr);
}
const pmc_plugin plugin{sizeof(pmc_plugin),
                        PMC_PLUGIN_ABI_VERSION,
                        "api-contract",
                        "1.0.0",
                        "tests",
                        "Native API failure and event contracts",
                        on_load,
                        nullptr,
                        nullptr,
                        nullptr};
} // namespace
extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry() {
  return &plugin;
}
