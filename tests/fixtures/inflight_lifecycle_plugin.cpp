// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin.h"

#include <filesystem>
#include <fstream>
#include <string>

namespace {

std::filesystem::path lifecycle_log;

void append(const char* value) {
  std::ofstream out(lifecycle_log, std::ios::binary | std::ios::app);
  out << value << '\n';
}

struct ModuleCloseMarker {
  ~ModuleCloseMarker() {
    append("module-close");
  }
};
ModuleCloseMarker module_close_marker;

struct State {
  const pmc_host_api* api = nullptr;
};

void on_tick(void* opaque, pmc_event*) {
  auto& state = *static_cast<State*>(opaque);
  append("callback-enter");
  state.api->world_set_block(state.api->host, 1, 2, 3, "minecraft:stone");
  append("callback-return");
}

void on_probe(void* opaque, pmc_command*) {
  auto& state = *static_cast<State*>(opaque);
  state.api->world_set_block(state.api->host, 7, 0, 0, "minecraft:stone");
}

int on_load(const pmc_host_api* api, void** plugin_data) {
  if (api == nullptr || api->data_dir == nullptr)
    return 1;
  const char* data = api->data_dir(api->host);
  if (data == nullptr)
    return 1;
  lifecycle_log = std::filesystem::path(data) / "lifecycle.log";
  std::filesystem::create_directories(lifecycle_log.parent_path());
  append("load");
  auto* state = new State{api};
  if (api->on(api->host, PMC_EVENT_TICK, &on_tick, state) != 0 ||
      api->command(api->host, "inflight-probe", "/inflight-probe", &on_probe, state) != 0) {
    delete state;
    return 1;
  }
  *plugin_data = state;
  return 0;
}

void on_disable(void*) {
  append("disable");
}
void on_unload(void* opaque) {
  append("unload");
  delete static_cast<State*>(opaque);
}

const pmc_plugin descriptor = {sizeof(pmc_plugin),
                               PMC_PLUGIN_ABI_VERSION,
                               "inflight-lifecycle",
                               "1.0.0",
                               "tests",
                               "In-flight callback teardown barrier",
                               &on_load,
                               nullptr,
                               &on_disable,
                               &on_unload};

} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void) {
  return &descriptor;
}
