// Real-session cancellation and failure-isolation probe.
#include "pluginapi/plugin.h"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace {
const pmc_host_api* api;
std::atomic<int> policy{1}; // 0 allow, 1 cancel, 2 throw, 3 cancel then throw
void damage(void*, pmc_event* event) {
  const int mode = policy.load();
  event->cancel = mode == 1 || mode == 3;
  event->damage_amount = 9999;
  event->damage_type = "mutated";
  if (mode >= 2)
    throw std::runtime_error("damage listener probe");
}
void observe(void*, pmc_event* e) {
  char line[512];
  std::snprintf(line, sizeof(line),
                "damage-probe event player=%s victim=%d type=%s amount=%.3f attacker=%d direct=%d "
                "cancelable=%d cancel=%d",
                e->player ? e->player : "<null>", e->entity_id,
                e->damage_type ? e->damage_type : "<null>", e->damage_amount,
                e->damage_attacker_entity_id, e->damage_direct_entity_id, e->cancelable, e->cancel);
  api->log(api->host, PMC_LOG_INFO, line);
}
void command(void*, pmc_command* c) {
  char result[256] = "damage-probe bad command";
  const char* arg = c->argc > 1 ? c->argv[1] : "";
  if (!std::strcmp(arg, "allow") || !std::strcmp(arg, "cancel") || !std::strcmp(arg, "throw") ||
      !std::strcmp(arg, "cancel-throw")) {
    policy = !std::strcmp(arg, "allow")    ? 0
             : !std::strcmp(arg, "cancel") ? 1
             : !std::strcmp(arg, "throw")  ? 2
                                           : 3;
    std::snprintf(result, sizeof(result), "damage-probe policy=%d", policy.load());
  } else if (!std::strcmp(arg, "food")) {
    const int rc = api->player_set_food(api->host, c->player, 10, 0);
    std::snprintf(result, sizeof(result), "damage-probe food=%d", rc);
  } else if (!std::strcmp(arg, "armor")) {
    const int rc = api->inventory_set(api->host, c->player, 38, "minecraft:iron_chestplate", 1);
    std::snprintf(result, sizeof(result), "damage-probe armor=%d", rc);
  } else if (!std::strcmp(arg, "hit")) {
    pmc_player p{};
    p.struct_size = sizeof(p);
    const int found = api->player_get(api->host, c->player, &p);
    const int rc = found ? found : api->entity_damage(api->host, p.entity_id, 4);
    std::snprintf(result, sizeof(result), "damage-probe queued=%d", rc);
  } else if (!std::strcmp(arg, "status")) {
    pmc_player p{};
    p.struct_size = sizeof(p);
    const int rc = api->player_get(api->host, c->player, &p);
    pmc_item armor{};
    armor.struct_size = sizeof(armor);
    const int inv = api->inventory_get(api->host, c->player, 38, &armor);
    std::snprintf(result, sizeof(result),
                  "damage-probe rc=%d health=%.3f armor_rc=%d armor_damage=%d", rc, p.health, inv,
                  armor.damage);
  }
  api->reply(api->host, c->reply, result);
}
int load(const pmc_host_api* a, void**) {
  api = a;
  if (api->on(api->host, PMC_EVENT_PLAYER_DAMAGE, damage, nullptr) ||
      api->on(api->host, PMC_EVENT_PLAYER_DAMAGE, observe, nullptr))
    return 1;
  return api->command(api->host, "damage-probe", "damage-probe <policy|hit|status>", command,
                      nullptr);
}
const pmc_plugin descriptor{sizeof(pmc_plugin),
                            PMC_PLUGIN_ABI_VERSION,
                            "damage-probe",
                            "1.0",
                            "tests",
                            "Player damage cancellation",
                            load,
                            nullptr,
                            nullptr,
                            nullptr};
} // namespace
extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry() {
  return &descriptor;
}
