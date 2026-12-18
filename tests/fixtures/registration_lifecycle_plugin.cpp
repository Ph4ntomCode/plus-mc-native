// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin.h"

#include <filesystem>
#include <fstream>
#include <string>

namespace {

struct State {
  const pmc_host_api* api = nullptr;
  std::filesystem::path data;
  bool loading = true;
  bool replacement = false;
};

int try_registration(const State& state, const char* phase);

void write_probe(const State& state, const char* phase, int on_result, int command_result,
                 int permission_result, int suggestions_result) {
  std::ofstream out(state.data / (std::string(phase) + ".txt"), std::ios::binary | std::ios::trunc);
  out << "on=" << on_result << " command=" << command_result << " permission=" << permission_result
      << " suggestions=" << suggestions_result << "\n";
}

void on_tick(void* opaque, pmc_event*) {
  auto* state = static_cast<State*>(opaque);
  std::ofstream(state->data / "on-load-listener-ran", std::ios::binary | std::ios::trunc) << "ok";
  try_registration(*state, state->loading ? "nested-on-load" : "runtime-event");
}
void unused_event(void*, pmc_event*) {}
void on_command(void* opaque, pmc_command* command) {
  if (opaque != nullptr && command != nullptr) {
    auto& state = *static_cast<State*>(opaque);
    state.api->reply(state.api->host, command->reply, "registration command ran");
  }
}

void write_permission_probe(const State& state, const char* phase) {
  std::ofstream out(state.data / (std::string(phase) + "-permissions.txt"),
                    std::ios::binary | std::ios::trunc);
  out << "shared="
      << state.api->player_has_permission(state.api->host, "Guest", "registration.on-load")
      << " new="
      << state.api->player_has_permission(state.api->host, "Guest", "registration.replacement")
      << "\n";
}
int on_suggestions(void*, const pmc_command_suggestion_request*, pmc_command_suggestion_list*) {
  return PMC_COMMAND_SUGGESTIONS_FALLBACK;
}

int try_registration(const State& state, const char* phase) {
  const int on = state.api->on(state.api->host, PMC_EVENT_TICK, &unused_event, nullptr);
  const int command = state.api->command(state.api->host, "lifecycle-extra", "/lifecycle-extra",
                                         &on_command, nullptr);
  const int permission = state.api->permission_register(state.api->host, "registration.extra",
                                                        PMC_PERMISSION_DEFAULT_DENY);
  const int suggestions =
      state.api->command_suggestions(state.api->host, "lifecycle-probe", &on_suggestions, nullptr);
  write_probe(state, phase, on, command, permission, suggestions);
  return on == -1 && command == -1 && permission == -1 && suggestions == -1 ? 0 : 1;
}

int on_load(const pmc_host_api* api, void** plugin_data) {
  if (api == nullptr || api->data_dir == nullptr)
    return 1;
  const char* data = api->data_dir(api->host);
  if (data == nullptr)
    return 1;
  auto* state = new State{api, data};
  state->replacement = std::filesystem::exists(state->data / "replacement-marker");
  if (api->on(api->host, PMC_EVENT_TICK, &on_tick, state) != 0 ||
      api->command(api->host, "lifecycle-probe", "/lifecycle-probe", &on_command, state) != 0) {
    delete state;
    return 1;
  }
  *plugin_data = state;
  // The embedding test fires our existing listener synchronously from this
  // writer, making a normal event callback nested inside the on_load stack.
  api->world_set_block(api->host, 0, 64, 0, "minecraft:stone");
  // The outer callback must regain its capability after nested dispatch.
  if (api->permission_register(api->host, "registration.on-load",
                               state->replacement ? PMC_PERMISSION_DEFAULT_DENY
                                                  : PMC_PERMISSION_DEFAULT_ALLOW) != 0 ||
      api->command_permission(api->host, "lifecycle-guarded", "/lifecycle-guarded",
                              "registration.on-load", &on_command, state) != 0 ||
      (state->replacement && api->permission_register(api->host, "registration.replacement",
                                                      PMC_PERMISSION_DEFAULT_ALLOW) != 0) ||
      api->command_suggestions(api->host, "lifecycle-probe", &on_suggestions, nullptr) != 0) {
    delete state;
    *plugin_data = nullptr;
    return 1;
  }
  write_permission_probe(*state, "on-load");
  state->loading = false;
  return 0;
}

void on_enable(void* opaque) {
  auto& state = *static_cast<State*>(opaque);
  write_permission_probe(state, "on-enable");
  if (state.replacement)
    state.api->world_set_block(state.api->host, 1, 64, 0, "minecraft:stone");
  if (try_registration(state, "on-enable") != 0)
    state.api->log(state.api->host, PMC_LOG_ERROR,
                   "registration lifecycle probe unexpectedly accepted registration");
}

void on_disable(void* opaque) {
  auto& state = *static_cast<State*>(opaque);
  if (try_registration(state, "on-disable") != 0)
    state.api->log(state.api->host, PMC_LOG_ERROR,
                   "registration lifecycle probe unexpectedly accepted registration");
}

void on_unload(void* opaque) {
  auto* state = static_cast<State*>(opaque);
  if (try_registration(*state, "on-unload") != 0)
    state->api->log(state->api->host, PMC_LOG_ERROR,
                    "registration lifecycle probe unexpectedly accepted registration");
  delete state;
}

const pmc_plugin descriptor = {sizeof(pmc_plugin),
                               PMC_PLUGIN_ABI_VERSION,
                               "registration-lifecycle",
                               "1.0.0",
                               "tests",
                               "Registration is accepted only during on_load",
                               &on_load,
                               &on_enable,
                               &on_disable,
                               &on_unload};

} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void) {
  return &descriptor;
}
