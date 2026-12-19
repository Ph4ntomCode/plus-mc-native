// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin.h"

#include <cstring>
#include <string>

namespace {

struct State {
  const pmc_host_api* api = nullptr;
  int denied_default_runs = 0;
  int allowed_default_runs = 0;
  int operator_default_runs = 0;
};

void report(State& state, int* count, pmc_command* command, const char* label) {
  ++*count;
  if (state.api->reply != nullptr && command->reply != nullptr)
    state.api->reply(state.api->host, command->reply, label);
}

void denied_default(void* data, pmc_command* command) {
  auto& state = *static_cast<State*>(data);
  report(state, &state.denied_default_runs, command, "permission-deny ran");
}

void allowed_default(void* data, pmc_command* command) {
  auto& state = *static_cast<State*>(data);
  report(state, &state.allowed_default_runs, command, "permission-allow ran");
}

void operator_default(void* data, pmc_command* command) {
  auto& state = *static_cast<State*>(data);
  report(state, &state.operator_default_runs, command, "permission-operator ran");
}

int secret_suggestions(void*, const pmc_command_suggestion_request*,
                       pmc_command_suggestion_list* suggestions) {
  constexpr char value[] = "vault";
  std::memcpy(suggestions->values, value, sizeof(value));
  suggestions->count = 1;
  return PMC_COMMAND_SUGGESTIONS_HANDLED;
}

void query_permission(void* data, pmc_command* command) {
  auto& state = *static_cast<State*>(data);
  if ((command->argc != 2 && command->argc != 3) || command->argv == nullptr ||
      command->argv[1] == nullptr || (command->argc == 3 && command->argv[2] == nullptr)) {
    if (state.api->reply != nullptr && command->reply != nullptr)
      state.api->reply(state.api->host, command->reply, "usage: /permquery <permission> [player]");
    return;
  }
  const int decision = state.api->player_has_permission(
      state.api->host, command->argc == 3 ? command->argv[2] : command->player, command->argv[1]);
  const std::string response =
      "permission-query " + std::string(command->argv[1]) + "=" + std::to_string(decision);
  if (state.api->reply != nullptr && command->reply != nullptr)
    state.api->reply(state.api->host, command->reply, response.c_str());
}

void null_host_task(void*) {}

void null_host_event(void*, pmc_event*) {}

bool null_host_callbacks_fail_closed(const pmc_host_api* api) {
  if (api->on == nullptr || api->permission_register == nullptr || api->command == nullptr ||
      api->command_level == nullptr || api->command_permission == nullptr ||
      api->command_suggestions == nullptr || api->player_has_permission == nullptr ||
      api->schedule == nullptr || api->schedule_async == nullptr || api->cancel == nullptr ||
      api->world_time == nullptr || api->world_set_time == nullptr ||
      api->world_weather == nullptr || api->world_set_weather == nullptr ||
      api->tick_count == nullptr)
    return false;

  return api->on(nullptr, PMC_EVENT_TICK, &null_host_event, nullptr) == -1 &&
         api->permission_register(nullptr, "test.null", PMC_PERMISSION_DEFAULT_DENY) == -1 &&
         api->player_has_permission(nullptr, "Guest", "test.deny") == -1 &&
         api->command(nullptr, "nulltest", "", &allowed_default, nullptr) == -1 &&
         api->command_level(nullptr, "nulltest", "", 0, &allowed_default, nullptr) == -1 &&
         api->command_permission(nullptr, "nulltest", "", "test.null", &allowed_default, nullptr) ==
             -1 &&
         api->command_suggestions(nullptr, "nulltest", &secret_suggestions, nullptr) == -1 &&
         api->schedule(nullptr, 1, 0, &null_host_task, nullptr) == 0 &&
         api->schedule_async(nullptr, &null_host_task, nullptr) == 0 &&
         api->cancel(nullptr, 1) == -1 && api->world_time(nullptr) == PMC_WORLD_NO_WORLD &&
         api->world_set_time(nullptr, 1) == PMC_WORLD_NO_WORLD &&
         api->world_weather(nullptr) == PMC_WORLD_NO_WORLD &&
         api->world_set_weather(nullptr, PMC_WEATHER_CLEAR, 0) == PMC_WORLD_NO_WORLD &&
         api->tick_count(nullptr) == 0;
}

int on_load(const pmc_host_api* api, void** plugin_data) {
  if (!null_host_callbacks_fail_closed(api))
    return 1;
  auto* state = new State{api};
  if (api->permission_register == nullptr || api->player_has_permission == nullptr ||
      api->command_permission == nullptr || api->command_suggestions == nullptr ||
      api->permission_register(api->host, "test.deny", PMC_PERMISSION_DEFAULT_DENY) != 0 ||
      api->permission_register(api->host, "test.allow", PMC_PERMISSION_DEFAULT_ALLOW) != 0 ||
      api->permission_register(api->host, "test.operator", PMC_PERMISSION_DEFAULT_OPERATOR) != 0 ||
      api->permission_register(api->host, "Invalid.Node", PMC_PERMISSION_DEFAULT_ALLOW) == 0 ||
      api->permission_register(api->host, "test.bad-default", 99) == 0 ||
      api->command_permission(api->host, "permdeny", "/permdeny", "test.deny", &denied_default,
                              state) != 0 ||
      api->command_permission(api->host, "permallow", "/permallow", "test.allow", &allowed_default,
                              state) != 0 ||
      api->command_permission(api->host, "permop", "/permop", "test.operator", &operator_default,
                              state) != 0 ||
      api->command_permission(api->host, "permsecret", "/permsecret <value>", "test.deny",
                              &allowed_default, state) != 0 ||
      api->command_suggestions(api->host, "permsecret", &secret_suggestions, state) != 0 ||
      api->command_level(api->host, "opsecret", "/opsecret <value>", 2, &allowed_default, state) !=
          0 ||
      api->command_suggestions(api->host, "opsecret", &secret_suggestions, state) != 0 ||
      api->command(api->host, "permquery", "/permquery <permission>", &query_permission, state) !=
          0 ||
      api->command_permission(api->host, "permunknown", "/permunknown", "test.unknown",
                              &allowed_default, state) == 0) {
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
                               "permission-fixture",
                               "1.0.0",
                               "tests",
                               "Permission provider test fixture",
                               &on_load,
                               nullptr,
                               nullptr,
                               &on_unload};

} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void) {
  return &descriptor;
}
