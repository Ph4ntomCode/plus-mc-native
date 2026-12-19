// Focused live-server observer for PMC_EVENT_TICK and PMC_EVENT_ITEM_USE.
#include "pluginapi/plugin.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace {

struct State {
  const pmc_host_api* api = nullptr;
  std::atomic<bool> saw_tick{false};
  int32_t target_x = 0;
  int32_t target_y = 0;
  int32_t target_z = 0;
};

void on_tick(void* opaque, pmc_event* event) {
  auto* state = static_cast<State*>(opaque);
  if (event == nullptr || event->type != PMC_EVENT_TICK ||
      state->saw_tick.exchange(true))
    return;
  state->api->log(state->api->host, PMC_LOG_INFO, "item-use-probe tick callback");
}

void on_item_use(void* opaque, pmc_event* event) {
  auto* state = static_cast<State*>(opaque);
  if (event == nullptr || event->type != PMC_EVENT_ITEM_USE)
    return;
  char line[256];
  std::snprintf(line, sizeof(line),
                "item-use-probe event player=%s item=%s cancelable=%d block=%s",
                event->player != nullptr ? event->player : "<null>",
                event->item != nullptr ? event->item : "<null>", event->cancelable,
                event->block != nullptr ? event->block : "<null>");
  state->api->log(state->api->host, PMC_LOG_INFO, line);
}

void on_item_use_on(void* opaque, pmc_event* event) {
  auto* state = static_cast<State*>(opaque);
  if (event == nullptr || event->type != PMC_EVENT_ITEM_USE_ON)
    return;
  char line[512];
  std::snprintf(line, sizeof(line),
                "item-use-probe use-on type=%u player=%s cancelable=%d cancel=%d "
                "item=%s block=%s previous=%s at=%d,%d,%d face=%d block_id=%d",
                event->type, event->player != nullptr ? event->player : "<null>",
                event->cancelable, event->cancel,
                event->item != nullptr ? event->item : "<null>",
                event->block != nullptr ? event->block : "<null>",
                event->previous != nullptr ? event->previous : "<null>", event->block_x,
                event->block_y, event->block_z, event->face, event->block_id);
  state->api->log(state->api->host, PMC_LOG_INFO, line);
  event->cancel = 1;
  if (event->reply != nullptr) {
    state->api->reply(state->api->host, event->reply,
                      "(item-use-probe) item use on cancelled");
  }
}

void on_arm(void* opaque, pmc_command* command) {
  auto* state = static_cast<State*>(opaque);
  const char* player = command != nullptr && command->player != nullptr ? command->player : "";
  const int result = state->api->inventory_set(state->api->host, player, 0,
                                                "minecraft:snowball", 1);
  char line[160];
  std::snprintf(line, sizeof(line), "(item-use-probe) arm rc=%d", result);
  if (command != nullptr && command->reply != nullptr)
    state->api->reply(state->api->host, command->reply, line);
}

void on_status(void* opaque, pmc_command* command) {
  auto* state = static_cast<State*>(opaque);
  const char* player = command != nullptr && command->player != nullptr ? command->player : "";
  pmc_item item{};
  item.struct_size = sizeof(item);
  const int result = state->api->inventory_get(state->api->host, player, 0, &item);
  char line[192];
  std::snprintf(line, sizeof(line), "(item-use-probe) slot rc=%d item=%s count=%d", result,
                item.name, item.count);
  if (command != nullptr && command->reply != nullptr)
    state->api->reply(state->api->host, command->reply, line);
}

void on_block_arm(void* opaque, pmc_command* command) {
  auto* state = static_cast<State*>(opaque);
  const char* player = command != nullptr && command->player != nullptr
                           ? command->player
                           : "";
  pmc_player snapshot{};
  snapshot.struct_size = sizeof(snapshot);
  const int player_rc = state->api->player_get(state->api->host, player, &snapshot);
  if (player_rc != 0) {
    if (command != nullptr && command->reply != nullptr)
      state->api->reply(state->api->host, command->reply,
                        "(item-use-probe) block arm player lookup failed");
    return;
  }
  state->target_x = static_cast<int32_t>(std::floor(snapshot.x)) + 1;
  state->target_y = static_cast<int32_t>(std::floor(snapshot.y)) - 1;
  state->target_z = static_cast<int32_t>(std::floor(snapshot.z));
  const int block_rc = state->api->world_set_block(state->api->host, state->target_x,
                                                   state->target_y, state->target_z,
                                                   "minecraft:tnt");
  const int item_rc = state->api->inventory_set(state->api->host, player, 0,
                                                "minecraft:flint_and_steel", 1);
  char line[192];
  std::snprintf(line, sizeof(line),
                "(item-use-probe) block arm player=%d block=%d item=%d at=%d,%d,%d",
                player_rc, block_rc, item_rc, state->target_x, state->target_y,
                state->target_z);
  if (command != nullptr && command->reply != nullptr)
    state->api->reply(state->api->host, command->reply, line);
}

void on_block_status(void* opaque, pmc_command* command) {
  auto* state = static_cast<State*>(opaque);
  const char* player = command != nullptr && command->player != nullptr
                           ? command->player
                           : "";
  pmc_item item{};
  item.struct_size = sizeof(item);
  const int item_rc = state->api->inventory_get(state->api->host, player, 0, &item);
  char block[128]{};
  const int block_rc = state->api->world_block(state->api->host, state->target_x,
                                               state->target_y, state->target_z,
                                               block, sizeof(block));
  char line[256];
  std::snprintf(line, sizeof(line),
                "(item-use-probe) block status block_rc=%d block=%s item_rc=%d item=%s count=%d damage=%d",
                block_rc, block_rc == 0 ? block : "<error>", item_rc, item.name,
                item.count, item.damage);
  if (command != nullptr && command->reply != nullptr)
    state->api->reply(state->api->host, command->reply, line);
}

int on_load(const pmc_host_api* api, void** plugin_data) {
  auto* state = new State{api};
  if (api->on(api->host, PMC_EVENT_TICK, &on_tick, state) != 0 ||
      api->on(api->host, PMC_EVENT_ITEM_USE, &on_item_use, state) != 0 ||
      api->on(api->host, PMC_EVENT_ITEM_USE_ON, &on_item_use_on, state) != 0 ||
      api->command(api->host, "probe-arm", "/probe-arm", &on_arm, state) != 0 ||
      api->command(api->host, "probe-status", "/probe-status", &on_status, state) != 0 ||
      api->command(api->host, "probe-block-arm", "/probe-block-arm", &on_block_arm,
                   state) != 0 ||
      api->command(api->host, "probe-block-status", "/probe-block-status",
                   &on_block_status, state) != 0) {
    delete state;
    return 1;
  }
  *plugin_data = state;
  return 0;
}

void on_unload(void* opaque) { delete static_cast<State*>(opaque); }

const pmc_plugin plugin = {
    sizeof(pmc_plugin), PMC_PLUGIN_ABI_VERSION, "item-use-probe", "1.0.0", "+MC",
    "Live native event test fixture", &on_load, nullptr, nullptr, &on_unload};

} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void) { return &plugin; }
