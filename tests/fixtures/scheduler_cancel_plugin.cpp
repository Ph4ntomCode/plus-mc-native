// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin.h"

#include <cstdint>
#include <filesystem>
#include <fstream>

namespace {
const pmc_host_api* g_api = nullptr;
uint64_t same_tick_once = 0;
uint64_t same_tick_repeat = 0;
uint64_t self_repeat = 0;

void write_marker(const char* name, const char* value) {
  if (g_api == nullptr || g_api->data_dir == nullptr)
    return;
  const char* directory = g_api->data_dir(g_api->host);
  if (directory == nullptr)
    return;
  std::ofstream marker(std::filesystem::path(directory) / name, std::ios::binary | std::ios::trunc);
  marker << value;
}

void scheduled_task(void*) {
  write_marker("ran.txt", "ran");
}

void same_tick_task(void*) {
  write_marker("same-tick-ran.txt", "ran");
}

void cancel_same_tick(void*) {
  const int once = g_api->cancel(g_api->host, same_tick_once);
  const int repeat = g_api->cancel(g_api->host, same_tick_repeat);
  write_marker("same-tick-cancel.txt", once == 0 && repeat == 0 ? "0" : "cancel-failed");
}

void self_cancel(void*) {
  static int runs = 0;
  ++runs;
  write_marker("self-runs.txt", runs == 1 ? "1" : "multiple");
  write_marker("self-cancel.txt", g_api->cancel(g_api->host, self_repeat) == 0 ? "0" : "failed");
}

void control_task(void*) {
  static int runs = 0;
  ++runs;
  write_marker("control-runs.txt", runs == 1 ? "1" : "multiple");
}

int on_load(const pmc_host_api* api, void**) {
  g_api = api;
  return 0;
}

void on_enable(void*) {
  if (g_api == nullptr || g_api->schedule == nullptr || g_api->cancel == nullptr) {
    write_marker("cancel-result.txt", "missing-api");
    return;
  }
  const uint64_t task = g_api->schedule(g_api->host, 1, 0, &scheduled_task, nullptr);
  if (task == 0) {
    write_marker("cancel-result.txt", "schedule-failed");
    return;
  }
  const int result = g_api->cancel(g_api->host, task);
  write_marker("cancel-result.txt", result == 0 ? "0" : "cancel-failed");
  // The canceling callback runs before both victims in the same scheduler
  // batch. Cancellation must still suppress callbacks copied into that batch.
  g_api->schedule(g_api->host, 1, 0, &cancel_same_tick, nullptr);
  same_tick_once = g_api->schedule(g_api->host, 1, 0, &same_tick_task, nullptr);
  same_tick_repeat = g_api->schedule(g_api->host, 1, 1, &same_tick_task, nullptr);
  self_repeat = g_api->schedule(g_api->host, 1, 1, &self_cancel, nullptr);
  g_api->schedule(g_api->host, 1, 0, &control_task, nullptr);
}

const pmc_plugin descriptor = {sizeof(pmc_plugin),
                               PMC_PLUGIN_ABI_VERSION,
                               "scheduler-cancel",
                               "1.0.0",
                               "tests",
                               "Normal scheduled task cancellation fixture",
                               &on_load,
                               &on_enable,
                               nullptr,
                               nullptr};
} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void) {
  return &descriptor;
}
