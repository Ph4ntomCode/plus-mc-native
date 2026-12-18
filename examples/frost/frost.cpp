// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin.h"
#include <array>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <string_view>

namespace {
const pmc_host_api* api;
struct Piece {
  int slot;
  const char* id;
  const char* enchantment;
  int level;
};
constexpr std::array<Piece, 5> gear{{
    {0, "frost:blade", "minecraft:sharpness", 4},
    {36, "frost:boots", "minecraft:frost_walker", 2},
    {37, "frost:legs", "minecraft:swift_sneak", 3},
    {38, "frost:chest", "minecraft:protection", 4},
    {39, "frost:helm", "minecraft:respiration", 3},
}};
struct Delivery {
  size_t next = 0;
  uint64_t receipt = 0;
  bool abandoned = false;
};
struct Ward {
  uint64_t expires = 0;
  uint64_t ready = 0;
};
std::mutex gate;
std::map<std::string, Delivery> deliveries;
std::map<std::string, Ward> wards;

bool read(const char* player, const Piece& piece, pmc_item_stack& stack) {
  pmc_item_enchantment entries[32]{};
  stack.struct_size = sizeof(stack);
  return api->inventory_stack_get(api->host, player, piece.slot, &stack, entries, 32) == 0;
}
bool matches(const pmc_item_stack& stack, const Piece& piece) {
  return stack.count == 1 && std::strcmp(stack.name, piece.id) == 0;
}
bool equipped(const char* player, size_t index) {
  pmc_item_stack stack{};
  return read(player, gear[index], stack) && matches(stack, gear[index]);
}
int armor(const char* player) {
  int count = 0;
  for (size_t i = 1; i < gear.size(); ++i)
    count += equipped(player, i);
  return count;
}
void kit(void*, pmc_command* cmd) {
  std::lock_guard<std::mutex> lock(gate);
  auto reply = [&](const char* text) { api->reply(api->host, cmd->reply, text); };
  pmc_player p{};
  p.struct_size = sizeof(p);
  if (!cmd->player || api->player_get(api->host, cmd->player, &p) || p.gamemode == 3 ||
      p.health <= 0)
    return reply("Only a living player can equip Frost.");
  if (deliveries.count(p.name))
    return reply("Frost is already equipping.");
  bool complete = true;
  for (const auto& piece : gear) {
    pmc_item_stack stack{};
    if (!read(p.name, piece, stack))
      return reply("Cannot read your inventory.");
    if (!stack.count)
      complete = false;
    else if (!matches(stack, piece))
      return reply("Clear hotbar slot 1 and occupied armour slots first.");
  }
  if (complete)
    return reply("Frost is already equipped.");
  deliveries.emplace(p.name, Delivery{});
  reply("Equipping Frost...");
}

// Each write advances the entire inventory's revision. Wait for the receipt
// before taking the next snapshot, and never replace an occupied slot.
bool advance(const char* player, Delivery& job) {
  auto finish = [&](const char* text) {
    if (!job.abandoned)
      api->player_message(api->host, player, text);
    return true;
  };
  constexpr auto changed = "Frost stopped. Check your inventory and retry /frostkit.";
  if (job.receipt) {
    const int status = api->inventory_stack_status(api->host, job.receipt, 1);
    if (status == PMC_STACK_PENDING)
      return false;
    if (status != PMC_STACK_APPLIED)
      return finish(changed);
    job.receipt = 0;
  }
  if (job.abandoned)
    return true;
  while (job.next < gear.size()) {
    const Piece& piece = gear[job.next++];
    pmc_item_stack stack{};
    if (!read(player, piece, stack))
      return finish(changed);
    if (matches(stack, piece))
      continue;
    if (stack.count)
      return finish(changed);
    std::strcpy(stack.name, piece.id);
    stack.count = 1;
    stack.enchantment_count = 1;
    pmc_item_enchantment enchant{};
    std::strcpy(enchant.name, piece.enchantment);
    enchant.level = piece.level;
    if (api->inventory_stack_replace(api->host, player, piece.slot, &stack, &enchant, 1,
                                     &job.receipt) != PMC_STACK_PENDING)
      return finish(changed);
    return false;
  }
  if (!equipped(player, 0) || armor(player) != 4)
    return finish(changed);
  return finish("Frost equipped! Use /frost ward to shield the next hit.");
}
void tick(void*, pmc_event* event) {
  std::lock_guard<std::mutex> lock(gate);
  for (auto it = deliveries.begin(); it != deliveries.end();) {
    if (advance(it->first.c_str(), it->second))
      it = deliveries.erase(it);
    else
      ++it;
  }
  for (auto it = wards.begin(); it != wards.end();) {
    if (event->tick >= it->second.ready)
      it = wards.erase(it);
    else
      ++it;
  }
}
void logout(void*, pmc_event* event) {
  if (!event->player)
    return;
  std::lock_guard<std::mutex> lock(gate);
  auto job = deliveries.find(event->player);
  if (job != deliveries.end())
    job->second.abandoned = true;
  auto ward = wards.find(event->player);
  if (ward != wards.end())
    ward->second.expires = 0; // keep the cooldown across reconnects
}
void frost(void*, pmc_command* cmd) {
  std::lock_guard<std::mutex> lock(gate);
  auto reply = [&](const char* text) { api->reply(api->host, cmd->reply, text); };
  pmc_player p{};
  p.struct_size = sizeof(p);
  if (!cmd->player || api->player_get(api->host, cmd->player, &p))
    return reply("Players only.");
  const std::string_view op = cmd->argc > 1 ? cmd->argv[1] : "help";
  const auto now = api->tick_count(api->host);
  const auto it = wards.find(p.name);
  const Ward current = it == wards.end() ? Ward{} : it->second;
  if (op == "status") {
    char line[160];
    std::snprintf(line, sizeof(line), "Frost | armour %d/4 | blade %s | ward %s | health %.2f",
                  armor(p.name), equipped(p.name, 0) ? "ready" : "missing",
                  now < current.expires ? "active"
                  : now < current.ready ? "cooling"
                                        : "ready",
                  p.health);
    return reply(line);
  }
  if (op != "ward")
    return reply(
        "/frost status | /frost ward | Boots stop falls. Full armour blocks fire and freezing.");
  if (p.gamemode == 3 || p.health <= 0)
    return reply("Only a living player can ward.");
  if (!equipped(p.name, 0))
    return reply("Place Glacier Edge in hotbar slot 1.");
  if (now < current.ready)
    return reply("Glacier Edge is recharging.");
  wards[p.name] = {now + 100, now + 300};
  reply("Ice Ward active for 5 seconds. Recharge takes 15 seconds.");
}
void damage(void*, pmc_event* event) {
  if (!event->cancelable || event->cancel || !event->player || !event->damage_type)
    return;
  const std::string_view type = event->damage_type;
  if (type == "minecraft:generic_kill" || type == "minecraft:out_of_world")
    return;
  std::lock_guard<std::mutex> lock(gate);
  if (type == "minecraft:fall" && equipped(event->player, 1)) {
    event->cancel = 1;
  } else if ((type == "minecraft:freeze" || type == "minecraft:in_fire" ||
              type == "minecraft:on_fire") &&
             armor(event->player) == 4) {
    event->cancel = 1;
  } else {
    auto it = wards.find(event->player);
    if (it == wards.end() || api->tick_count(api->host) >= it->second.expires ||
        !equipped(event->player, 0))
      return;
    it->second.expires = 0;
    event->cancel = 1;
    api->player_message(api->host, event->player, "Ice Ward shattered!");
  }
}
int load(const pmc_host_api* host, void**) {
  if (host->struct_size <
      offsetof(pmc_host_api, inventory_stack_status) + sizeof(host->inventory_stack_status))
    return 1;
  api = host;
  return api->command_level(api->host, "frostkit", "/frostkit", 2, kit, nullptr) ||
         api->command(api->host, "frost", "/frost <ward|status|help>", frost, nullptr) ||
         api->on(api->host, PMC_EVENT_TICK, tick, nullptr) ||
         api->on(api->host, PMC_EVENT_PLAYER_LEAVE, logout, nullptr) ||
         api->on(api->host, PMC_EVENT_PLAYER_DEATH, logout, nullptr) ||
         api->on(api->host, PMC_EVENT_PLAYER_DAMAGE, damage, nullptr);
}
const pmc_plugin plugin{sizeof(pmc_plugin),
                        PMC_PLUGIN_ABI_VERSION,
                        "frost",
                        "1.0.0",
                        "+MC",
                        "Glacier Edge and the Frost armour set",
                        load,
                        nullptr,
                        nullptr,
                        nullptr};
} // namespace
extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry() {
  return &plugin;
}
