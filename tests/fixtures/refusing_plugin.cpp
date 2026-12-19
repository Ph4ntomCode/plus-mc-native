// A plugin that registers a tick listener and a command, then refuses to load.
//
// The host must drop both registrations before closing the module: a listener
// left behind would be called on the next tick, after `dlclose`/`FreeLibrary`,
// which is a crash in a server that merely loaded a bad plugin. The loader test
// asserts the process keeps ticking and shuts down cleanly.
#include "pluginapi/plugin.h"

#include <atomic>
#include <thread>

namespace {

const pmc_host_api* g_api = nullptr;
std::atomic<bool> g_async_started{false};

void on_tick(void* /*data*/, pmc_event* /*event*/) {}

void on_refused_command(void* /*data*/, pmc_command* /*command*/) {}

void on_async_probe(void* /*data*/) {}

void on_async_second(void* /*data*/) {
  g_api->log(g_api->host, PMC_LOG_ERROR, "refusing fixture: second async callback ran");
}

void on_async_first(void* /*data*/) {
  g_api->log(g_api->host, PMC_LOG_INFO, "refusing fixture: first async callback started");
  g_async_started.store(true, std::memory_order_release);

  // Keep the worker inside this callback until on_load refuses and the host
  // marks this plugin retiring. Cancel each probe so only the deliberate
  // second callback remains queued to exercise the rejected-CallGuard path.
  for (;;) {
    const uint64_t id = g_api->schedule_async(g_api->host, &on_async_probe, nullptr);
    if (id == 0)
      break;
    (void)g_api->cancel(g_api->host, id);
    std::this_thread::yield();
  }
}

int plugin_load(const pmc_host_api* api, void** plugin_data) {
  // Both registrations are real. A host that forgets to purge a refused plugin
  // leaves callbacks pointing into this module.
  if (api->on(api->host, PMC_EVENT_TICK, &on_tick, nullptr) != 0)
    return 2;
  if (api->command(api->host, "refusedcmd", "/refusedcmd", &on_refused_command, nullptr) != 0)
    return 3;
  g_api = api;
  if (api->schedule_async(api->host, &on_async_first, nullptr) == 0 ||
      api->schedule_async(api->host, &on_async_second, nullptr) == 0)
    return 4;
  // The first callback holds the sole worker until the failure path retires
  // this plugin, leaving the second callback queued for CallGuard to reject.
  while (!g_async_started.load(std::memory_order_acquire))
    std::this_thread::yield();
  *plugin_data = nullptr;
  return 1; // refuse after registering
}

const pmc_plugin kPlugin = {
    sizeof(pmc_plugin),
    PMC_PLUGIN_ABI_VERSION,
    "refusing",
    "1.0.0",
    "+MC",
    "Test fixture: registers then refuses on_load.",
    &plugin_load,
    nullptr,
    nullptr,
    nullptr,
};

} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void) {
  return &kPlugin;
}
