// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin.h"

#include <filesystem>
#include <fstream>
#include <string>

namespace {
struct State {
  const pmc_host_api* api = nullptr;
  std::filesystem::path data;
};

void on_chat(void* opaque, pmc_event*) {
  auto& state = *static_cast<State*>(opaque);
  std::ofstream(state.data / "healthy-chat-ran", std::ios::binary | std::ios::trunc) << "ok";
}

void on_command(void* opaque, pmc_command* command) {
  auto& state = *static_cast<State*>(opaque);
  state.api->reply(state.api->host, command->reply, "healthy command ran");
}

int on_load(const pmc_host_api* api, void** plugin_data) {
  const char* data = api->data_dir(api->host);
  if (data == nullptr)
    return 1;
  auto* state = new State{api, data};
  if (api->on(api->host, PMC_EVENT_PLAYER_CHAT, &on_chat, state) != 0 ||
      api->command(api->host, "healthy-command", "/healthy-command", &on_command, state) != 0) {
    delete state;
    return 2;
  }
  *plugin_data = state;
  return 0;
}

void on_enable(void* opaque) {
  auto& state = *static_cast<State*>(opaque);
  std::ofstream(state.data / "healthy-enabled", std::ios::binary | std::ios::trunc) << "ok";
}

void on_unload(void* opaque) {
  delete static_cast<State*>(opaque);
}

const pmc_plugin descriptor = {sizeof(pmc_plugin),
                               PMC_PLUGIN_ABI_VERSION,
                               "healthy-control",
                               "1.0.0",
                               "tests",
                               "Unrelated plugin that must continue after a failed enable",
                               &on_load,
                               &on_enable,
                               nullptr,
                               &on_unload};
} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void) {
  return &descriptor;
}
