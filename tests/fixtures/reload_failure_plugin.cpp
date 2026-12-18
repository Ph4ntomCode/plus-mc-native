// Replacement candidates used by the live reload rollback test. Each CMake
// variant fails at a different stage after reload preflight has succeeded.
#include "pluginapi/plugin.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>

#ifndef PMC_RELOAD_FAILURE_STAGE
#error "PMC_RELOAD_FAILURE_STAGE must select a candidate failure stage"
#endif

namespace {
constexpr int kFailOnLoad = 1;
constexpr int kFailOnEnable = 2;
const pmc_host_api* host = nullptr;
void marker(const char* name) {
  std::ofstream(std::filesystem::path(host->data_dir(host->host)) / name) << "executed\n";
}
void on_tick(void*, pmc_event*) {
  marker("candidate-event-ran");
}
void on_task(void*) {
  marker("candidate-task-ran");
}
void on_async(void*) {
  marker("candidate-async-ran");
}
void on_probe(void*, pmc_command* command) {
  marker("candidate-command-ran");
  host->reply(host->host, command->reply, "replacement code active");
}
int on_suggestions(void*, const pmc_command_suggestion_request*,
                   pmc_command_suggestion_list* suggestions) {
  marker("candidate-suggestion-ran");
  std::snprintf(suggestions->values, PMC_COMMAND_SUGGESTION_MAX_BYTES, "dyn_candidate");
  suggestions->count = 1;
  return PMC_COMMAND_SUGGESTIONS_HANDLED;
}

int on_load(const pmc_host_api* api, void** data) {
  host = api;
  if (api->on(api->host, PMC_EVENT_TICK, &on_tick, nullptr) != 0 ||
      api->command(api->host, "reloadcandidate", "/reloadcandidate", &on_probe, nullptr) != 0 ||
      api->command(api->host, "greet", "/greet [name]", &on_probe, nullptr) != 0 ||
      api->command(api->host, "setweather", "/setweather", &on_probe, nullptr) != 0 ||
      api->command_suggestions(api->host, "setweather", &on_suggestions, nullptr) != 0)
    return 2;
  // The candidate reads a fresh private config snapshot. Refusing it must not
  // replace the predecessor's in-memory values or modify its shared data files.
  const char* greeting = api->config_string(api->host, "greeting");
  std::ofstream(std::filesystem::path(api->data_dir(api->host)) / "candidate-config-observed")
      << (greeting != nullptr ? greeting : "<missing>");
  api->schedule(api->host, 1, 0, &on_task, nullptr);
  api->schedule_async(api->host, &on_async, nullptr);
  *data = nullptr;
  return PMC_RELOAD_FAILURE_STAGE == kFailOnLoad ? 1 : 0;
}

void on_enable(void*) {
  const auto directory = std::filesystem::path(host->data_dir(host->host));
  if (std::filesystem::exists(directory / "gate-enable")) {
    marker("candidate-enable-entered");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!std::filesystem::exists(directory / "release-enable")) {
      if (std::chrono::steady_clock::now() >= deadline)
        throw std::runtime_error("reload enable gate timed out");
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
  if (PMC_RELOAD_FAILURE_STAGE == kFailOnEnable &&
      !std::filesystem::exists(directory / "allow-enable"))
    throw std::runtime_error("intentional reload candidate enable failure");
}

#if PMC_RELOAD_FAILURE_STAGE == 3
constexpr const char* kName = "not-greeter";
#else
constexpr const char* kName = "greeter";
#endif

const pmc_plugin kPlugin = {sizeof(pmc_plugin),
                            PMC_PLUGIN_ABI_VERSION,
                            kName,
                            "candidate",
                            "tests",
                            "Deliberately failing native reload replacement.",
                            &on_load,
                            &on_enable,
                            nullptr,
                            nullptr};
} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void) {
  return &kPlugin;
}
