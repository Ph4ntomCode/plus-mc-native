// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin.h"

#include <filesystem>
#include <fstream>

namespace {
struct State {
  const pmc_host_api* api = nullptr;
};

void write_marker(const State& state, const char* name, const char* value) {
  if (state.api == nullptr || state.api->data_dir == nullptr)
    return;
  const char* directory = state.api->data_dir(state.api->host);
  if (directory == nullptr)
    return;
  std::ofstream marker(std::filesystem::path(directory) / name, std::ios::binary | std::ios::trunc);
  marker << value;
}

void scheduled_task(void* data) {
  auto& state = *static_cast<State*>(data);
  write_marker(state, "ran.txt", "ran");
}

void queue_command(void* data, pmc_command* command) {
  auto& state = *static_cast<State*>(data);
  const uint64_t task = state.api->schedule(state.api->host, 1, 0, &scheduled_task, &state);
  write_marker(state, "schedule-result.txt", task == 0 ? "failed" : "queued");
  if (command != nullptr && command->reply != nullptr)
    state.api->reply(state.api->host, command->reply, task == 0 ? "schedule failed" : "queued");
}

int on_load(const pmc_host_api* api, void** plugin_data) {
  auto* state = new State{api};
  if (api->command(api->host, "queue", "/queue", &queue_command, state) != 0) {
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
                               "scheduler-command",
                               "1.0.0",
                               "tests",
                               "Runtime command scheduler fixture",
                               &on_load,
                               nullptr,
                               nullptr,
                               &on_unload};
} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void) {
  return &descriptor;
}
