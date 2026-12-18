// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin.h"

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

namespace {
struct State {
  const pmc_host_api* api = nullptr;
  std::filesystem::path data;
};

void mark(const State& state, const char* name) {
  std::ofstream(state.data / name, std::ios::binary | std::ios::trunc) << name;
}

void failed_chat(void* opaque, pmc_event*) {
  mark(*static_cast<State*>(opaque), "failed-chat-ran");
}

void failed_command(void* opaque, pmc_command*) {
  mark(*static_cast<State*>(opaque), "failed-command-ran");
}

int on_load(const pmc_host_api* api, void** plugin_data) {
  const char* data = api->data_dir(api->host);
  if (data == nullptr)
    return 1;
  auto* state = new State{api, data};
  if (api->on(api->host, PMC_EVENT_PLAYER_CHAT, &failed_chat, state) != 0 ||
      api->command(api->host, "rollback-load", "/rollback-load", &failed_command, state) != 0) {
    delete state;
    return 2;
  }
  *plugin_data = state;
  return 0;
}

void on_enable(void* opaque) {
  auto& state = *static_cast<State*>(opaque);
  if (state.api->on(state.api->host, PMC_EVENT_PLAYER_CHAT, &failed_chat, &state) != 0 ||
      state.api->command(state.api->host, "rollback-enable", "/rollback-enable", &failed_command,
                         &state) != 0)
    throw std::runtime_error("could not register the enable-time probes");
  throw std::runtime_error("intentional enable failure after registrations");
}

void on_disable(void* opaque) {
  mark(*static_cast<State*>(opaque), "on-disable-ran");
}
void on_unload(void* opaque) {
  auto* state = static_cast<State*>(opaque);
  mark(*state, "on-unload-ran");
  delete state;
}

const pmc_plugin descriptor = {sizeof(pmc_plugin),
                               PMC_PLUGIN_ABI_VERSION,
                               "enable-failure",
                               "1.0.0",
                               "tests",
                               "Registers during load/enable, then throws during enable",
                               &on_load,
                               &on_enable,
                               &on_disable,
                               &on_unload};
} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void) {
  return &descriptor;
}
