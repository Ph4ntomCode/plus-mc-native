#include "pluginapi/plugin.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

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

std::string read_file(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void own_tick_task(void*) {
  write_file(data_path() / "own-tick-ran.txt", "ran");
}
void own_async_task(void*) {
  write_file(data_path() / "own-async-ran.txt", "ran");
}

int on_load(const pmc_host_api* api, void**) {
  g_api = api;
  return 0;
}

void on_enable(void*) {
  const auto foreign_tick = read_file(plugin_root() / "owner-a-task-id.txt");
  const int foreign_tick_result =
      foreign_tick.empty() ? -99 : g_api->cancel(g_api->host, std::stoull(foreign_tick));
  const uint64_t own_tick_id = g_api->schedule(g_api->host, 200, 0, &own_tick_task, nullptr);
  const int own_tick_result = own_tick_id == 0 ? -99 : g_api->cancel(g_api->host, own_tick_id);

  const auto foreign_async = read_file(plugin_root() / "owner-a-async-task-id.txt");
  const int foreign_async_result =
      foreign_async.empty() ? -99 : g_api->cancel(g_api->host, std::stoull(foreign_async));
  const uint64_t own_async_id = g_api->schedule_async(g_api->host, &own_async_task, nullptr);
  const int own_async_result = own_async_id == 0 ? -99 : g_api->cancel(g_api->host, own_async_id);

  write_file(data_path() / "foreign-tick-cancel-result.txt", std::to_string(foreign_tick_result));
  write_file(data_path() / "own-tick-cancel-result.txt", std::to_string(own_tick_result));
  write_file(data_path() / "foreign-async-cancel-result.txt", std::to_string(foreign_async_result));
  write_file(data_path() / "own-async-cancel-result.txt", std::to_string(own_async_result));
  write_file(data_path() / "release-async.txt", "release");
}

void on_unload(void*) {
  g_api = nullptr;
}

const pmc_plugin plugin = {sizeof(pmc_plugin),
                           PMC_PLUGIN_ABI_VERSION,
                           "owner-b",
                           "1.0.0",
                           "tests",
                           "scheduler ownership B",
                           &on_load,
                           &on_enable,
                           nullptr,
                           &on_unload};
} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void) {
  return &plugin;
}
