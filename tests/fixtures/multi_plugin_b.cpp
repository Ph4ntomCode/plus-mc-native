// Second member of the two-plugin live-server acceptance fixture.
#include "pluginapi/plugin.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <string>

namespace {

struct State {
  const pmc_host_api* api;
};

bool dependency_is_enabled() {
  const char* marker = std::getenv("PLUSMC_NATIVE_MULTI_ENABLE_MARKER");
  if (marker == nullptr)
    return false;
  std::ifstream input(marker, std::ios::binary);
  std::string line;
  return std::getline(input, line) && line == "multi-a is enabled";
}

void on_chat(void* opaque, pmc_event* event) {
  auto* state = static_cast<State*>(opaque);
  if (event == nullptr || event->type != PMC_EVENT_PLAYER_CHAT || event->message == nullptr)
    return;
  char line[256];
  std::snprintf(line, sizeof(line), "multi-b saw chat: %s", event->message);
  state->api->log(state->api->host, PMC_LOG_INFO, line);
  state->api->reply(state->api->host, event->reply, "multi-b event dispatched");
}

void on_command(void* opaque, pmc_command* command) {
  auto* state = static_cast<State*>(opaque);
  if (command != nullptr)
    state->api->reply(state->api->host, command->reply, "multi-b command dispatched");
}

int on_load(const pmc_host_api* api, void** plugin_data) {
  auto* state = new State{api};
  if (api->on(api->host, PMC_EVENT_PLAYER_CHAT, &on_chat, state) != 0 ||
      api->command(api->host, "multi-b", "/multi-b", &on_command, state) != 0) {
    delete state;
    return 1;
  }
  *plugin_data = state;
  api->log(api->host, PMC_LOG_INFO, "multi-b on_load");
  return 0;
}

void on_enable(void* opaque) {
  auto* state = static_cast<State*>(opaque);
  if (!dependency_is_enabled())
    throw std::runtime_error("multi-b enabled before its dependency multi-a");
  state->api->log(state->api->host, PMC_LOG_INFO, "multi-b confirmed dependency already enabled");
  state->api->log(state->api->host, PMC_LOG_INFO, "multi-b on_enable");
}

void on_disable(void* opaque) {
  auto* state = static_cast<State*>(opaque);
  if (!dependency_is_enabled())
    throw std::runtime_error("multi-a disabled before its dependent multi-b");
  state->api->log(state->api->host, PMC_LOG_INFO,
                  "multi-b confirmed dependency still enabled during disable");
  state->api->log(state->api->host, PMC_LOG_INFO, "multi-b on_disable");
}

void on_unload(void* opaque) {
  auto* state = static_cast<State*>(opaque);
  state->api->log(state->api->host, PMC_LOG_INFO, "multi-b on_unload");
  delete state;
}

const pmc_plugin plugin = {sizeof(pmc_plugin),
                           PMC_PLUGIN_ABI_VERSION,
                           "multi-b",
                           "1.0.0",
                           "+MC",
                           "Second two-plugin live-server acceptance fixture",
                           &on_load,
                           &on_enable,
                           &on_disable,
                           &on_unload};

} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void) {
  return &plugin;
}
