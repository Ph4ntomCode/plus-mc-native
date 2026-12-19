// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

namespace {

#if defined(PLUSMC_ASYNC_CONTEXT_PLUGIN_A)
constexpr const char* kPluginName = "native-async-a";
#else
constexpr const char* kPluginName = "native-async-b";
#endif

const pmc_host_api* g_api = nullptr;

std::filesystem::path sync_dir() {
  if (g_api == nullptr || g_api->data_dir == nullptr)
    return {};
  const char* data = g_api->data_dir(g_api->host);
  if (data == nullptr)
    return {};
  return std::filesystem::path(data).parent_path().parent_path() / ".async-context";
}

void write_marker(const char* name, const std::string& value = "") {
  const auto directory = sync_dir();
  if (directory.empty())
    return;
  std::ofstream marker(directory / name, std::ios::binary | std::ios::trunc);
  marker << value;
}

#if defined(PLUSMC_ASYNC_CONTEXT_PLUGIN_A)
void second_async_callback(void*) {
  const char* data = g_api->data_dir(g_api->host);
  write_marker("owner.txt", data != nullptr
                                ? std::filesystem::path(data).parent_path().filename().string()
                                : "missing-data-dir");
}

void first_async_callback(void*) {
  const auto entered = sync_dir() / "b-entered";
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!std::filesystem::exists(entered) && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  if (!std::filesystem::exists(entered)) {
    write_marker("error.txt", "B lifecycle callback did not start");
    return;
  }
  if (g_api->schedule_async(g_api->host, second_async_callback, nullptr) == 0)
    write_marker("error.txt", "A async callback could not reschedule work");
}
#endif

int on_load(const pmc_host_api* api, void**) {
  g_api = api;
  return 0;
}

void on_enable(void*) {
#if defined(PLUSMC_ASYNC_CONTEXT_PLUGIN_A)
  if (g_api->schedule_async(g_api->host, first_async_callback, nullptr) == 0)
    write_marker("error.txt", "A could not queue its first async callback");
#else
  write_marker("b-entered");
  const auto owner = sync_dir() / "owner.txt";
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!std::filesystem::exists(owner) && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  if (!std::filesystem::exists(owner))
    write_marker("error.txt", "A async callback did not finish during B lifecycle callback");
#endif
}

void on_disable(void*) {}
void on_unload(void*) {}

const pmc_plugin kPlugin = {sizeof(pmc_plugin),
                            PMC_PLUGIN_ABI_VERSION,
                            kPluginName,
                            "1.0.0",
                            "PlusMC tests",
                            "Async callback ownership regression",
                            on_load,
                            on_enable,
                            on_disable,
                            on_unload};

} // namespace

extern "C" const pmc_plugin* pmc_plugin_entry(void) {
  return &kPlugin;
}
