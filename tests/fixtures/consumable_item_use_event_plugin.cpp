// Live native-plugin observer for an in-air food use on a real player.
#include "pluginapi/plugin.h"

#include <cstdio>

namespace {

struct State {
  const pmc_host_api* api = nullptr;
};

void on_item_use(void* opaque, pmc_event* event) {
  auto* state = static_cast<State*>(opaque);
  if (event == nullptr || event->type != PMC_EVENT_ITEM_USE)
    return;
  char line[256];
  std::snprintf(line, sizeof(line),
                "consumable-event-probe event player=%s item=%s cancelable=%d block=%s",
                event->player != nullptr ? event->player : "<null>",
                event->item != nullptr ? event->item : "<null>", event->cancelable,
                event->block != nullptr ? event->block : "<null>");
  state->api->log(state->api->host, PMC_LOG_INFO, line);
}

void on_arm(void* opaque, pmc_command* command) {
  auto* state = static_cast<State*>(opaque);
  const char* player = command != nullptr && command->player != nullptr ? command->player : "";
  const int result =
      state->api->inventory_set(state->api->host, player, 0, "minecraft:golden_apple", 1);
  char line[160];
  std::snprintf(line, sizeof(line), "(consumable-event-probe) arm rc=%d", result);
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
  std::snprintf(line, sizeof(line), "(consumable-event-probe) slot rc=%d item=%s count=%d", result,
                item.name, item.count);
  if (command != nullptr && command->reply != nullptr)
    state->api->reply(state->api->host, command->reply, line);
}

int on_load(const pmc_host_api* api, void** plugin_data) {
  auto* state = new State{api};
  if (api->on(api->host, PMC_EVENT_ITEM_USE, &on_item_use, state) != 0 ||
      api->command(api->host, "consumable-probe-arm", "/consumable-probe-arm", &on_arm, state) !=
          0 ||
      api->command(api->host, "consumable-probe-status", "/consumable-probe-status", &on_status,
                   state) != 0) {
    delete state;
    return 1;
  }
  *plugin_data = state;
  return 0;
}

void on_unload(void* opaque) {
  delete static_cast<State*>(opaque);
}

const pmc_plugin plugin = {sizeof(pmc_plugin),
                           PMC_PLUGIN_ABI_VERSION,
                           "consumable-event-probe",
                           "1.0.0",
                           "+MC",
                           "Live native consumable event regression fixture",
                           &on_load,
                           nullptr,
                           nullptr,
                           &on_unload};

} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void) {
  return &plugin;
}
