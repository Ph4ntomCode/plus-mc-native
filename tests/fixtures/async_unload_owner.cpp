#include "pluginapi/plugin.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>

namespace {
const pmc_host_api* api;
std::filesystem::path data;
void mark(const char* name, const char* value = "ok") {
  std::ofstream(data / name) << value;
}
bool wait_for(const char* name) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!std::filesystem::exists(data / name) && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  return std::filesystem::exists(data / name);
}
void pending(void*) {
  mark("pending-ran");
}
void active(void*) {
  mark("active-started");
  mark("active-finished", wait_for("active-release") ? "released" : "timeout");
}
int load(const pmc_host_api* host, void**) {
  api = host;
  data = api->data_dir(api->host);
  if (std::filesystem::exists(data / "load-failure")) {
    api->schedule_async(api->host, &pending, nullptr);
    return 1;
  }
  return 0;
}
void enable(void*) {
  const bool active_mode = std::filesystem::exists(data / "active-mode");
  mark("scheduled", api->schedule_async(api->host, active_mode ? &active : &pending, nullptr) != 0
                        ? "accepted"
                        : "rejected");
  if (std::filesystem::exists(data / "enable-failure"))
    throw std::runtime_error("intentional isolation failure");
}
void unload(void*) {
  mark("unloading");
  mark("unloaded", wait_for("unload-release") ? "released" : "timeout");
}
#ifdef ASYNC_UNLOAD_DEPENDENT
constexpr const char* name = "unload-dependent";
#else
constexpr const char* name = "unload-owner";
#endif
const pmc_plugin plugin{sizeof(pmc_plugin),
                        PMC_PLUGIN_ABI_VERSION,
                        name,
                        "1.0.0",
                        "tests",
                        "Owner-scoped async unload regression",
                        &load,
                        &enable,
                        nullptr,
                        &unload};
} // namespace
extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry() {
  return &plugin;
}
