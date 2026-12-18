#include "pluginapi/plugin.h"
#include <filesystem>
#include <fstream>
#include <string>

namespace {
const pmc_host_api* api;
std::filesystem::path data;

#ifndef EVENT_ENVELOPE_MUTATOR
void write(const char* name, const std::string& value) {
  std::ofstream(data / name) << value;
}
#endif

void on_chat(void*, pmc_event* event) {
#ifdef EVENT_ENVELOPE_MUTATOR
  event->cancelable = 0;
  event->type = PMC_EVENT_PLAYER_JOIN;
  event->player = "mutated-player";
  event->message = "mutated-message";
  event->tick = 0;
  event->reply = nullptr;
#else
  const std::string player = event->player != nullptr ? event->player : "<null>";
  const std::string message = event->message != nullptr ? event->message : "<null>";
  write("chat-payload.txt", std::to_string(event->type) + "|" + std::to_string(event->cancelable) +
                                "|" + player + "|" + message + "|" +
                                std::to_string(event->reply != nullptr));
  event->cancel = 1;
#endif
}

void on_join(void*, pmc_event* event) {
#ifdef EVENT_ENVELOPE_MUTATOR
  event->cancelable = 1;
  event->cancel = 1;
  event->player = "mutated-player";
#else
  write("join-payload.txt", std::to_string(event->type) + "|" + std::to_string(event->cancelable) +
                                "|" + std::to_string(event->cancel) + "|" +
                                (event->player != nullptr ? event->player : "<null>"));
#endif
}

int on_load(const pmc_host_api* host, void**) {
  api = host;
  data = api->data_dir(api->host);
  if (api->on(api->host, PMC_EVENT_PLAYER_CHAT, &on_chat, nullptr) != 0)
    return 1;
  return api->on(api->host, PMC_EVENT_PLAYER_JOIN, &on_join, nullptr);
}

#ifdef EVENT_ENVELOPE_MUTATOR
constexpr const char* plugin_name = "event-envelope-a-mutator";
#else
constexpr const char* plugin_name = "event-envelope-b-observer";
#endif
const pmc_plugin plugin{sizeof(pmc_plugin),
                        PMC_PLUGIN_ABI_VERSION,
                        plugin_name,
                        "1.0.0",
                        "tests",
                        "Event envelope mutation regression",
                        &on_load,
                        nullptr,
                        nullptr,
                        nullptr};
} // namespace

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry() {
  return &plugin;
}
