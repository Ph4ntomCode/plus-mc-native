// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace {
struct State {
  const pmc_host_api* api;
  std::filesystem::path file;
};

void on_command(void* opaque, pmc_command* command) {
  auto* state = static_cast<State*>(opaque);
  if (state == nullptr || command == nullptr || command->argc < 2 || command->argv == nullptr ||
      command->argv[1] == nullptr) {
    return;
  }
  const std::string operation = command->argv[1];
  if (operation == "write" && command->argc == 3 && command->argv[2] != nullptr) {
    const std::string value = command->argv[2];
    std::ofstream output(state->file, std::ios::binary | std::ios::trunc);
    output.write(value.data(), static_cast<std::streamsize>(value.size()));
    state->api->reply(state->api->host, command->reply,
                      output ? "persist: write ok" : "persist: write failed");
    return;
  }
  if (operation == "read" && command->argc == 2) {
    std::ifstream input(state->file, std::ios::binary);
    if (!input) {
      state->api->reply(state->api->host, command->reply, "persist: read missing");
      return;
    }
    const std::string value{std::istreambuf_iterator<char>(input),
                            std::istreambuf_iterator<char>()};
    const std::string response = "persist: value=" + value;
    state->api->reply(state->api->host, command->reply, response.c_str());
    return;
  }
  state->api->reply(state->api->host, command->reply, "persist: usage /persist <write value|read>");
}

int on_load(const pmc_host_api* api, void** plugin_data) {
  if (api == nullptr || plugin_data == nullptr || api->data_dir == nullptr ||
      api->command == nullptr) {
    return 1;
  }
  const char* directory = api->data_dir(api->host);
  if (directory == nullptr)
    return 1;
  auto* state = new State{api, std::filesystem::path(directory) / "state.bin"};
  if (api->command(api->host, "persist", "/persist <write value|read>", &on_command, state) != 0) {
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
                           "data-persistence",
                           "1.0.0",
                           "+MC tests",
                           "Private plugin data persistence fixture",
                           &on_load,
                           nullptr,
                           nullptr,
                           &on_unload};
} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void) {
  return &plugin;
}
