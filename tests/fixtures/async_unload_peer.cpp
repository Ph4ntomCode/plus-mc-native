#include "pluginapi/plugin.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

namespace {
const pmc_host_api* api;
std::filesystem::path data;
void mark(const char* name, const char* value = "ok") {
  std::ofstream(data / name) << value;
}
void queued(void*) {
  mark("queued-ran");
}
void blocker(void*) {
  mark("started");
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!std::filesystem::exists(data / "release") && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  mark("finished", std::filesystem::exists(data / "release") ? "released" : "timeout");
}
void submit(void*, pmc_command*) {
  mark("submitted",
       api->schedule_async(api->host, &queued, nullptr) != 0 ? "accepted" : "rejected");
}
int load(const pmc_host_api* host, void**) {
  api = host;
  data = api->data_dir(api->host);
  return api->command(api->host, "unload-peer-submit", "/unload-peer-submit", &submit, nullptr);
}
void enable(void*) {
  mark("scheduled",
       api->schedule_async(api->host, &blocker, nullptr) != 0 ? "accepted" : "rejected");
}
const pmc_plugin plugin{sizeof(pmc_plugin),
                        PMC_PLUGIN_ABI_VERSION,
                        "unload-peer",
                        "1.0.0",
                        "tests",
                        "Unrelated async unload regression",
                        &load,
                        &enable,
                        nullptr,
                        nullptr};
} // namespace
extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry() {
  return &plugin;
}
