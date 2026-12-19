// SPDX-License-Identifier: GPL-3.0-or-later
// Small native ABI consumer used by native_dispatch_benchmark.  The fixture
// deliberately registers a configurable number of listeners over a chosen
// set of event types so dispatch can be measured without mocking Host::fire.
#include "pluginapi/plugin.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

struct State;
struct OrderedListener {
  State* state = nullptr;
  unsigned index = 0;
};

struct State {
  const pmc_host_api* api = nullptr;
  std::atomic<unsigned long long> callbacks{0};
  bool cancel = false;
  OrderedListener ordered[3];
};

std::vector<unsigned> parse_events() {
  const char* raw = std::getenv("PLUSMC_BENCH_EVENTS");
  std::vector<unsigned> events;
  if (raw == nullptr || *raw == '\0') {
    events.push_back(PMC_EVENT_PLAYER_CHAT);
    return events;
  }
  std::string text(raw);
  std::size_t begin = 0;
  while (begin <= text.size()) {
    const std::size_t end = text.find(',', begin);
    const std::string token = text.substr(begin, end == std::string::npos ? end : end - begin);
    if (!token.empty())
      events.push_back(static_cast<unsigned>(std::strtoul(token.c_str(), nullptr, 10)));
    if (end == std::string::npos)
      break;
    begin = end + 1;
  }
  if (events.empty())
    events.push_back(PMC_EVENT_PLAYER_CHAT);
  return events;
}

unsigned env_unsigned(const char* name, unsigned fallback) {
  const char* raw = std::getenv(name);
  if (raw == nullptr || *raw == '\0')
    return fallback;
  return static_cast<unsigned>(std::strtoul(raw, nullptr, 10));
}

void on_event(void* data, pmc_event* event) {
  auto& state = *static_cast<State*>(data);
  state.callbacks.fetch_add(1, std::memory_order_relaxed);
  if (state.cancel && event != nullptr && event->cancelable != 0)
    event->cancel = 1;
}

void count_command(void* data, pmc_command* command) {
  auto& state = *static_cast<State*>(data);
  if (state.api->reply != nullptr && command != nullptr && command->reply != nullptr) {
    const std::string text = std::to_string(state.callbacks.load(std::memory_order_relaxed));
    state.api->reply(state.api->host, command->reply, text.c_str());
  }
}

// Keep semantic checks separate from the timed callback: their string work
// must not distort dispatch measurements. This event is absent from the
// benchmark's listener distributions.
void ordered_event(void* data, pmc_event* event) {
  auto& listener = *static_cast<OrderedListener*>(data);
  const std::string text = std::to_string(listener.index) + ":" + std::to_string(event->cancel);
  listener.state->api->reply(listener.state->api->host, event->reply, text.c_str());
  if (listener.index == 0)
    event->cancel = 1;
}

int on_load(const pmc_host_api* api, void** plugin_data) {
  auto* state = new State;
  state->api = api;
  state->cancel = env_unsigned("PLUSMC_BENCH_CANCEL", 0) != 0;
  const unsigned listeners = env_unsigned("PLUSMC_BENCH_LISTENERS", 1);
  const std::vector<unsigned> events = parse_events();
  for (unsigned i = 0; i < listeners; ++i) {
    if (api->on(api->host, events[i % events.size()], &on_event, state) != 0) {
      delete state;
      return 1;
    }
  }
  for (unsigned i = 0; i < 3; ++i) {
    state->ordered[i] = {state, i};
    if (api->on(api->host, PMC_EVENT_PLAYER_DEATH, &ordered_event, &state->ordered[i]) != 0) {
      delete state;
      return 1;
    }
  }
  if (api->command(api->host, "bench-count", "/bench-count", &count_command, state) != 0) {
    delete state;
    return 1;
  }
  *plugin_data = state;
  return 0;
}

void on_unload(void* data) {
  delete static_cast<State*>(data);
}

const pmc_plugin descriptor = {sizeof(pmc_plugin),
                               PMC_PLUGIN_ABI_VERSION,
                               "native-dispatch-benchmark",
                               "1.0.0",
                               "tests",
                               "Native event dispatch benchmark fixture",
                               &on_load,
                               nullptr,
                               nullptr,
                               &on_unload};

} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void) {
  return &descriptor;
}
