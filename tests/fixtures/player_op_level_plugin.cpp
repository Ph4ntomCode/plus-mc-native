// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin.h"

#include <string>

namespace {

struct State {
  const pmc_host_api* api = nullptr;
};

void lookup_player_level(void* data, pmc_command* command) {
  auto& state = *static_cast<State*>(data);
  if (command->argc != 2 || command->argv == nullptr || command->argv[1] == nullptr) {
    if (state.api->reply != nullptr && command->reply != nullptr)
      state.api->reply(state.api->host, command->reply, "usage: /oplookup <player>");
    return;
  }
  const int level = state.api->player_op_level(state.api->host, command->argv[1]);
  const std::string response =
      "player-op-level " + std::string(command->argv[1]) + "=" + std::to_string(level);
  if (state.api->reply != nullptr && command->reply != nullptr)
    state.api->reply(state.api->host, command->reply, response.c_str());
}

int on_load(const pmc_host_api* api, void** plugin_data) {
  if (api == nullptr || plugin_data == nullptr || api->player_op_level == nullptr ||
      api->command_level == nullptr)
    return 1;
  auto* state = new State{api};
  if (api->command_level(api->host, "oplookup", "/oplookup <player>", 0, &lookup_player_level,
                         state) != 0) {
    delete state;
    return 1;
  }
  *plugin_data = state;
  return 0;
}

void on_unload(void* data) {
  delete static_cast<State*>(data);
}

const pmc_plugin descriptor = {sizeof(pmc_plugin),
                               PMC_PLUGIN_ABI_VERSION,
                               "player-op-level-fixture",
                               "1.0.0",
                               "tests",
                               "Live acceptance fixture for the native operator-level query API",
                               &on_load,
                               nullptr,
                               nullptr,
                               &on_unload};

} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void) {
  return &descriptor;
}
