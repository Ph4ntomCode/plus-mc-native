#include "pluginapi/plugin.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

namespace {
const pmc_host_api* g_api = nullptr;

void write_file(const std::filesystem::path& path, const std::string& value) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << value;
}

std::filesystem::path data_path() {
  const char* dir = g_api == nullptr ? nullptr : g_api->data_dir(g_api->host);
  return dir == nullptr ? std::filesystem::path{} : std::filesystem::path(dir);
}

std::filesystem::path plugin_root() {
  return data_path().parent_path().parent_path();
}

void foreign_tick_task(void*) {
  write_file(data_path() / "foreign-tick-ran.txt", "ran");
}

void blocker(void*) {
  const auto release = plugin_root() / "owner-b" / "data" / "release-async.txt";
  write_file(data_path() / "async-blocker-started.txt", "started");
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!std::filesystem::exists(release) && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  write_file(data_path() / "async-blocker-released.txt",
             std::filesystem::exists(release) ? "released" : "timeout");
}

void foreign_async_task(void*) {
  write_file(data_path() / "foreign-async-ran.txt", "ran");
}

int on_load(const pmc_host_api* api, void**) {
  g_api = api;
  return 0;
}

void on_enable(void*) {
  const uint64_t tick_id = g_api->schedule(g_api->host, 200, 0, &foreign_tick_task, nullptr);
  const uint64_t blocker_id = g_api->schedule_async(g_api->host, &blocker, nullptr);
  const uint64_t async_id = g_api->schedule_async(g_api->host, &foreign_async_task, nullptr);
  write_file(plugin_root() / "owner-a-task-id.txt", std::to_string(tick_id));
  write_file(plugin_root() / "owner-a-async-task-id.txt", std::to_string(async_id));
  write_file(data_path() / "async-setup.txt", blocker_id != 0 && async_id != 0 ? "ok" : "failed");
}

void on_unload(void*) {
  g_api = nullptr;
}

const pmc_plugin plugin = {sizeof(pmc_plugin),
                           PMC_PLUGIN_ABI_VERSION,
                           "owner-a",
                           "1.0.0",
                           "tests",
                           "scheduler ownership A",
                           &on_load,
                           &on_enable,
                           nullptr,
                           &on_unload};
} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void) {
  return &plugin;
}
