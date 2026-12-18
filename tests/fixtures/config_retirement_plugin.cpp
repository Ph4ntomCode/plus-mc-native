// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin.h"

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

namespace {
constexpr std::size_t kPayloadBytes = 256 * 1024;
struct State {
  const pmc_host_api* api;
  const char* retained;
};

int on_load(const pmc_host_api* api, void** data) {
  const std::string original(kPayloadBytes, 'a');
  const std::string replacement(kPayloadBytes, 'b');
  if (api->config_set_string(api->host, "payload", original.c_str()) != PMC_CONFIG_OK)
    return 1;
  const char* retained = api->config_string(api->host, "payload");
  if (retained == nullptr ||
      api->config_set_string(api->host, "payload", replacement.c_str()) != PMC_CONFIG_OK)
    return 1;
  *data = new State{api, retained};
  return 0;
}

void on_unload(void* data) {
  auto* state = static_cast<State*>(data);
  // The replaced value must survive right through the last lifecycle hook.
  const bool valid = std::string(state->retained) == std::string(kPayloadBytes, 'a');
  const auto marker = std::filesystem::path(state->api->data_dir(state->api->host)) /
                      "borrowed-value-valid-through-unload";
  if (valid) {
    std::ofstream output(marker, std::ios::app);
    output << "valid\n";
  }
  delete state;
  if (!valid)
    throw std::runtime_error("borrowed config value expired before on_unload");
}

const pmc_plugin kPlugin = {sizeof(pmc_plugin),
                            PMC_PLUGIN_ABI_VERSION,
                            "config-retirement",
                            "1.0.0",
                            "PlusMC tests",
                            "Retired config payload lifetime fixture",
                            on_load,
                            nullptr,
                            nullptr,
                            on_unload};
} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void) {
  return &kPlugin;
}
