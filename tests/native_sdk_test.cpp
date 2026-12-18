#include "pluginapi/plugin.hpp"
#include <iostream>

namespace {
void check(bool condition, const char* message) {
  if (!condition)
    throw std::runtime_error(message);
}
struct fake_host {
  int logs = 0, replies = 0;
  pmc_command_fn command = nullptr;
  void* command_data = nullptr;
  pmc_event_fn event = nullptr;
  void* event_data = nullptr;
  pmc_task_fn task = nullptr;
  void* task_data = nullptr;
};
pmc_host_api table(fake_host& state) {
  pmc_host_api api{};
  api.struct_size = sizeof(api);
  api.abi_version = PMC_PLUGIN_ABI_VERSION;
  api.host = &state;
  api.log = [](void* p, int, const char*) { ++static_cast<fake_host*>(p)->logs; };
  api.reply = [](void* p, pmc_reply*, const char*) { ++static_cast<fake_host*>(p)->replies; };
  api.command = [](void* p, const char*, const char*, pmc_command_fn fn, void* data) {
    auto& h = *static_cast<fake_host*>(p);
    h.command = fn;
    h.command_data = data;
    return 0;
  };
  api.on = [](void* p, uint32_t, pmc_event_fn fn, void* data) {
    auto& h = *static_cast<fake_host*>(p);
    h.event = fn;
    h.event_data = data;
    return 0;
  };
  api.schedule = [](void* p, uint32_t, uint32_t, pmc_task_fn fn, void* data) -> uint64_t {
    auto& h = *static_cast<fake_host*>(p);
    h.task = fn;
    h.task_data = data;
    return 5;
  };
  api.player_get = [](void*, const char*, pmc_player* out) {
    out->x = 42;
    out->struct_size = offsetof(pmc_player, vx);
    return 0;
  };
  return api;
}
struct broken_enable {
  plusmc::context& host;
  explicit broken_enable(plusmc::context& h) : host(h) {}
  int load() {
    return host.command("broken", "", [](plusmc::command& c) { c.reply("unexpected"); });
  }
  void enable() {
    throw std::runtime_error("enable");
  }
};
struct refused_load {
  plusmc::context& host;
  explicit refused_load(plusmc::context& h) : host(h) {}
  int load() {
    host.schedule(1, 0, [] { throw std::runtime_error("must be deactivated"); });
    return -1;
  }
};
struct constructor_registration {
  explicit constructor_registration(plusmc::context& h) {
    h.schedule(1, 0, [] {});
  }
};
} // namespace
int main() {
  try {
    fake_host state;
    auto api = table(state);
    api.struct_size =
        offsetof(pmc_host_api, command_suggestions) + sizeof(api.command_suggestions) - 1;
    api.command_suggestions =
        +[](void*, const char*, pmc_command_suggestions_fn, void*) { return 0; };
    plusmc::context host(&api);
    check(!host.raw().command_suggestions, "partial function pointer was copied");
    bool unavailable = false;
    try {
      host.config_int("missing");
    } catch (const plusmc::unavailable&) {
      unavailable = true;
    }
    check(unavailable, "missing feature did not throw");
    auto player = host.player("tester");
    check(player && player->get().x == 42 && !PLUSMC_HAS(player->get(), pmc_player, vx),
          "snapshot prefix was lost");
    std::optional<plusmc::event_snapshot> retained;
    host.on(PMC_EVENT_PLAYER_CHAT, [&](plusmc::event& e) {
      retained = e.value;
      e.cancel();
      throw 7;
    });
    char message[] = "hello", damage[] = "minecraft:generic";
    pmc_event event{};
    event.struct_size = sizeof(event);
    event.message = message;
    event.cancelable = 1;
    event.damage_type = damage;
    event.damage_amount = 3.5f;
    event.damage_attacker_entity_id = 42;
    state.event(state.event_data, &event);
    message[0] = 'X';
    damage[0] = 'X';
    check(retained && retained->message == "hello" && event.cancel == 1,
          "event copy/cancel failed");
    check(retained->damage_type == "minecraft:generic" && retained->damage_amount == 3.5f &&
              retained->damage_attacker_entity_id == 42,
          "damage event payload was not retained");
    host.command("throws", "", [](plusmc::command&) { throw 8; });
    pmc_command command{};
    command.struct_size = sizeof(command);
    state.command(state.command_data, &command);
    host.schedule(1, 0, [] { throw 9; });
    state.task(state.task_data);
    check(state.logs == 3, "C trampoline failed to contain and log callback exceptions");
    int macro_events = 0, macro_ticks = 0;
    check(ON_EVENT(host, PMC_EVENT_PLAYER_CHAT,
                   {
                     ++macro_events;
                     event.cancel();
                   }) == 0,
          "ON_EVENT registration failed");
    pmc_event macro_event{};
    macro_event.struct_size = sizeof(macro_event);
    macro_event.type = PMC_EVENT_PLAYER_CHAT;
    macro_event.cancelable = 1;
    state.event(state.event_data, &macro_event);
    check(macro_events == 1 && macro_event.cancel == 1, "ON_EVENT macro did not dispatch");
    check(ON_TICK(host, { ++macro_ticks; }) == 0, "ON_TICK registration failed");
    pmc_event tick_event{};
    tick_event.struct_size = sizeof(tick_event);
    tick_event.type = PMC_EVENT_TICK;
    state.event(state.event_data, &tick_event);
    check(macro_ticks == 1, "ON_TICK macro did not dispatch");
    void* data = nullptr;
    auto full = table(state);
    full.config_json = [](void*, const char*) { return "{\"enabled\":true}"; };
    full.config_set_json = [](void*, const char*, const char*) -> int { return PMC_CONFIG_OK; };
    full.command_tree = [](void*, const pmc_command_tree* tree) {
      return tree->callback && tree->plugin_data ? 0 : -1;
    };
    full.inventory_stack_status = [](void*, uint64_t, int) -> int { return PMC_STACK_APPLIED; };
    plusmc::context expanded(&full);
    check(expanded.config_json("").value() == "{\"enabled\":true}" &&
              expanded.set_config_json("/enabled", "false") == PMC_CONFIG_OK,
          "JSON wrapper unavailable");
    pmc_command_tree tree{};
    check(expanded.command_tree(tree, [](plusmc::command&) {}) == 0,
          "command tree callback missing");
    check(expanded.raw().inventory_stack_status == full.inventory_stack_status,
          "new inventory field missing");
    check(plusmc::entry<broken_enable>::load(&full, &data) == 0 && data, "entry load failed");
    plusmc::entry<broken_enable>::enable(data);
    state.command(state.command_data, &command);
    check(state.replies == 0 && state.logs == 4, "enable exception did not deactivate callbacks");
    plusmc::entry<broken_enable>::disable(data);
    plusmc::entry<broken_enable>::unload(data);
    data = nullptr;
    check(plusmc::entry<refused_load>::load(&full, &data) != 0 && !data, "refused load accepted");
    state.task(state.task_data); // retained through host drain, inactive
    check(state.logs == 4, "failed-load callback was active or dangling");
    check(plusmc::entry<constructor_registration>::load(&full, &data) != 0 && !data,
          "constructor registered callback");
    std::cout << "PASS native SDK ownership, snapshots, feature bounds, exception boundaries\n";
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
