#include <plusmc/client.hpp>

#include <string>

class client_event_mod {
  plusmc::client::context& host_;
  std::string player_;

public:
  explicit client_event_mod(plusmc::client::context& host) : host_(host) {}

  int load() {
    if (ON_EVENT(host_, PMC_CLIENT_EVENT_SERVER_JOIN, {
          player_ = event.value.player;
          host_.log("event-mod server_join: " + player_);
        }) != 0)
      return -1;
    if (ON_EVENT(host_, PMC_CLIENT_EVENT_SERVER_LEAVE, {
          host_.log("event-mod server_leave: " + event.value.player);
          player_.clear();
        }) != 0)
      return -1;
    if (ON_TICK(host_, {
          host_.log("event-mod tick " + std::to_string(host_.ticks()) + ": " + player_);
        }) != 0)
      return -1;
    if (ON_EVENT(host_, PMC_CLIENT_EVENT_WORLD_FRAME, {
          host_.log("event-mod frame world: " + event.value.player);
        }) != 0)
      return -1;
    if (ON_EVENT(host_, PMC_CLIENT_EVENT_MENU_FRAME, {
          host_.log("event-mod frame menu: " + event.value.player);
        }) != 0)
      return -1;
    return 0;
  }
};

extern "C" PMC_CLIENT_EXPORT const pmc_client_module* pmc_client_mod_entry(void) {
  static const auto descriptor =
      plusmc::client::entry<client_event_mod>::descriptor("client-event-mod", "1.0.0");
  return &descriptor;
}
