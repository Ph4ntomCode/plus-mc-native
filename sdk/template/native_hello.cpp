#include <pluginapi/plugin.hpp>

class hello_mod {
  plusmc::context& host_;

public:
  explicit hello_mod(plusmc::context& host) : host_(host) {}
  int load() {
    host_.log("native SDK template loaded");
    if (host_.command("nativehello", "/nativehello", [this](plusmc::command& command) {
          const auto greeting = host_.config_string("greeting").value_or("Hello from a native mod");
          command.reply(greeting);
        }) != 0)
      return -1;
    return host_.on(PMC_EVENT_PLAYER_JOIN, [this](plusmc::event& event) {
      host_.log("native SDK join: " + event.value.player);
    });
  }
  void enable() {
    host_.schedule(1, 0, [this] { host_.log("native SDK scheduled tick"); });
  }
  void disable() {
    host_.log("native SDK template disabled");
  }
};

extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry(void) {
  static const auto descriptor = plusmc::entry<hello_mod>::descriptor(
      "native-hello", "1.0.0", "Your name", "Standalone native C++ SDK example");
  return &descriptor;
}
