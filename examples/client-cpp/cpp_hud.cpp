#include <plusmc/client.hpp>

#include <cstdint>
#include <string>

class cpp_hud {
  plusmc::client::context& host_;
  std::uint64_t ticks_ = 0;

public:
  explicit cpp_hud(plusmc::client::context& host) : host_(host) {}

  int load() {
    host_.log("cpp-hud load");
    if (ON_EVENT(host_, PMC_CLIENT_EVENT_WORLD_FRAME, {
          const auto surface = event.surface();
          surface.rect(12, 12, 24, 24, 0xFFFF00FFu);
          surface.rect(24, 44, 8, 8, 0xFF00FF00u);
          surface.text(42, 16, "cpp-hud", 0xFFFFFFFFu);
          host_.log("cpp-hud frame " + std::to_string(event.value.tick));
        }) != 0)
      return -1;
    if (ON_EVENT(host_, PMC_CLIENT_EVENT_SERVER_JOIN,
                 { host_.log("cpp-hud server join: " + event.value.player); }) != 0)
      return -1;
    if (ON_EVENT(host_, PMC_CLIENT_EVENT_SERVER_LEAVE,
                 { host_.log("cpp-hud server leave: " + event.value.player); }) != 0)
      return -1;
    if (ON_TICK(host_, {
          ++ticks_;
          host_.log("cpp-hud tick " + std::to_string(ticks_));
        }) != 0)
      return -1;
    const auto task = host_.schedule(1, 0, [this] { host_.log("cpp-hud task"); });
    if (task == 0)
      return -1;
    return 0;
  }

  void enable() {
    host_.log("cpp-hud enable");
  }
  void disable() {
    host_.log("cpp-hud disable");
  }
};

extern "C" PMC_CLIENT_EXPORT const pmc_client_module* pmc_client_mod_entry(void) {
  static const auto descriptor = plusmc::client::entry<cpp_hud>::descriptor("cpp-hud", "1.0.0");
  return &descriptor;
}
