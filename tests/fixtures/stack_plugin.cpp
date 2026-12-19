// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin.h"
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>

namespace {
const pmc_host_api* api;
uint64_t first = 0, second = 0;
pmc_item_stack previous{};
void check(bool yes, const char* text) {
  if (!yes)
    throw std::runtime_error(text);
}
pmc_item_stack read(const char* player, int slot, pmc_item_enchantment* entries) {
  pmc_item_stack out{};
  out.struct_size = sizeof(out);
  check(api->inventory_stack_get(api->host, player, slot, &out, entries, 32) == 0, "read");
  return out;
}
void command(void*, pmc_command* cmd) {
  const char* op = cmd->argc > 1 ? cmd->argv[1] : "get";
  const char* player = cmd->argc > 2 ? cmd->argv[2] : cmd->player;
  const int slot = cmd->argc > 3 ? std::atoi(cmd->argv[3]) : 0;
  char line[1024]{};
  try {
    std::array<pmc_item_enchantment, 32> entries{};
    if (!std::strcmp(op, "table")) {
      pmc_player out{};
      out.struct_size = sizeof(out);
      check(api->player_get(api->host, player, &out) == 0, "position");
      const int x = static_cast<int>(std::floor(out.x)) + 2;
      const int y = static_cast<int>(std::floor(out.y));
      const int z = static_cast<int>(std::floor(out.z));
      check(api->world_set_block(api->host, x, y, z, "minecraft:crafting_table") == 0, "table");
      std::snprintf(line, sizeof(line), "stack table %d %d %d", x, y, z);
    } else if (!std::strcmp(op, "stale")) {
      auto out = read(player, slot, entries.data());
      out.revision = previous.revision;
      uint64_t id = 123;
      check(api->inventory_stack_replace(api->host, player, slot, &out, entries.data(),
                                         out.enchantment_count, &id) == PMC_STACK_STALE &&
                id == 123,
            "reconnect revision");
      std::snprintf(line, sizeof(line), "PASS stale");
    } else if (!std::strcmp(op, "get")) {
      const auto out = read(player, slot, entries.data());
      std::snprintf(line, sizeof(line),
                    "stack get item=%s count=%d damage=%d rev=%llu ench=%u %s=%d %s=%d", out.name,
                    out.count, out.damage, static_cast<unsigned long long>(out.revision),
                    out.enchantment_count, entries[0].name, entries[0].level, entries[1].name,
                    entries[1].level);
    } else if (!std::strcmp(op, "set") || !std::strcmp(op, "pair") || !std::strcmp(op, "noop")) {
      auto out = read(player, slot, entries.data());
      previous = out;
      if (std::strcmp(op, "noop")) {
        std::strcpy(out.name, slot == 39 ? "minecraft:diamond_helmet" : "minecraft:diamond_sword");
        out.count = 1;
        out.damage = 7;
        out.enchantment_count = 2;
        std::strcpy(entries[0].name, "minecraft:sharpness");
        entries[0].level = 10;
        std::strcpy(entries[1].name, "minecraft:unbreaking");
        entries[1].level = 3;
      }
      const int a = api->inventory_stack_replace(api->host, player, slot, &out, entries.data(),
                                                 out.enchantment_count, &first);
      int b = 99;
      if (!std::strcmp(op, "pair") || !std::strcmp(op, "noop")) {
        out.damage = !std::strcmp(op, "pair") ? 8 : out.damage;
        b = api->inventory_stack_replace(api->host, player, slot, &out, entries.data(),
                                         out.enchantment_count, &second);
      }
      std::snprintf(line, sizeof(line), "stack queued a=%d b=%d", a, b);
    } else if (!std::strcmp(op, "status") || !std::strcmp(op, "consume")) {
      const int consume = !std::strcmp(op, "consume");
      std::snprintf(line, sizeof(line), "stack status a=%d b=%d",
                    api->inventory_stack_status(api->host, first, consume),
                    api->inventory_stack_status(api->host, second, consume));
    } else if (!std::strcmp(op, "bounds")) {
      check(api->entity_get(api->host, 1, nullptr) == PMC_ENTITY_INVALID, "null entity_get");
      check(api->entity_find(api->host, player, nullptr) == PMC_ENTITY_INVALID, "null entity_find");
      check(api->inventory_get(api->host, player, slot, nullptr) == PMC_INVENTORY_OUT_OF_RANGE,
            "null inventory_get");
      auto out = read(player, slot, entries.data());
      struct Buffer {
        pmc_item_stack value;
        uint64_t canary;
      } buffer{out, UINT64_C(0x123456789abcdef0)};
      std::array<pmc_item_enchantment, 32> untouched;
      std::memset(untouched.data(), 0xa5, sizeof(untouched));
      const auto before = untouched;
      check(api->inventory_stack_get(api->host, player, slot, &buffer.value, untouched.data(), 0) ==
                PMC_STACK_BUFFER_TOO_SMALL,
            "small result");
      check(buffer.canary == UINT64_C(0x123456789abcdef0) && buffer.value.enchantment_count == 2,
            "bounded header");
      check(!std::memcmp(before.data(), untouched.data(), sizeof(before)), "atomic small array");
      out.struct_size = sizeof(out) - 1;
      check(api->inventory_stack_get(api->host, player, slot, &out, entries.data(), 32) ==
                PMC_STACK_INVALID,
            "short structure");
      out.struct_size = sizeof(out);
      check(api->inventory_stack_get(nullptr, player, slot, &out, entries.data(), 32) ==
                PMC_STACK_INVALID,
            "null host");
      check(api->inventory_stack_get(api->host, player, slot, &out, nullptr, 1) ==
                PMC_STACK_INVALID,
            "null array");
      check(api->inventory_stack_get(api->host, player, 41, &out, entries.data(), 32) ==
                PMC_STACK_INVALID,
            "slot range");
      check(api->inventory_stack_get(api->host, player, slot, &out, entries.data(), 33) ==
                PMC_STACK_INVALID,
            "array cap");
      std::snprintf(line, sizeof(line), "PASS bounds");
    } else if (!std::strcmp(op, "invalid")) {
      auto out = read(player, slot, entries.data());
      uint64_t receipt = UINT64_C(0xdeadbeef);
      auto put = [&](int expected) {
        check(api->inventory_stack_replace(api->host, player, slot, &out, entries.data(),
                                           out.enchantment_count, &receipt) == expected,
              "invalid result");
        check(receipt == UINT64_C(0xdeadbeef), "receipt changed on refusal");
      };
      out.revision = previous.revision;
      put(PMC_STACK_STALE);
      out = read(player, slot, entries.data());
      std::strcpy(out.name, "diamond_sword");
      put(PMC_STACK_UNKNOWN_ITEM);
      std::strcpy(out.name, "minecraft:no_such_item");
      put(PMC_STACK_UNKNOWN_ITEM);
      std::strcpy(out.name, "minecraft:diamond_sword");
      out.count = 2;
      put(PMC_STACK_INVALID);
      out.count = 1;
      out.damage = 999999;
      put(PMC_STACK_INVALID);
      out.damage = 7;
      entries[1] = entries[0];
      put(PMC_STACK_INVALID);
      read(player, slot, entries.data());
      entries[0].level = 256;
      put(PMC_STACK_INVALID);
      entries[0].level = 0;
      put(PMC_STACK_INVALID);
      out.enchantment_count = 33;
      put(PMC_STACK_INVALID);
      std::snprintf(line, sizeof(line), "PASS invalid");
    } else if (!std::strcmp(op, "limit")) {
      auto out = read(player, slot, entries.data());
      for (unsigned i = 0; i < 128; ++i) {
        uint64_t id = 0;
        check(api->inventory_stack_replace(api->host, player, slot, &out, entries.data(),
                                           out.enchantment_count, &id) == PMC_STACK_PENDING,
              "receipt retention");
      }
      uint64_t id = 123;
      check(api->inventory_stack_replace(api->host, player, slot, &out, entries.data(),
                                         out.enchantment_count, &id) == PMC_STACK_LIMIT &&
                id == 123,
            "receipt limit");
      std::snprintf(line, sizeof(line), "PASS limit");
    } else if (!std::strcmp(op, "missing")) {
      pmc_item_stack out{};
      out.struct_size = sizeof(out);
      uint64_t id = 123;
      check(api->inventory_stack_get(api->host, player, slot, &out, nullptr, 0) ==
                PMC_STACK_NO_PLAYER,
            "missing read");
      out.revision = 1; // A valid empty replacement must reach player lookup.
      check(api->inventory_stack_replace(api->host, player, slot, &out, nullptr, 0, &id) ==
                    PMC_STACK_NO_PLAYER &&
                id == 123,
            "missing write");
      std::snprintf(line, sizeof(line), "PASS missing");
    } else if (!std::strcmp(op, "throwing")) {
      pmc_item_stack out{};
      out.struct_size = sizeof(out);
      uint64_t id = 123;
      check(api->inventory_stack_get(api->host, player, slot, &out, nullptr, 0) == PMC_STACK_FAILED,
            "throw read");
      check(api->inventory_stack_replace(api->host, player, slot, &out, nullptr, 0, &id) ==
                    PMC_STACK_FAILED &&
                id == 123,
            "throw write");
      std::snprintf(line, sizeof(line), "PASS throwing");
    } else
      throw std::runtime_error("unknown op");
  } catch (const std::exception& error) {
    std::snprintf(line, sizeof(line), "FAIL %s: %s", op, error.what());
  }
  api->reply(api->host, cmd->reply, line);
}
int load(const pmc_host_api* host, void**) {
  api = host;
  return api->struct_size <
             offsetof(pmc_host_api, inventory_stack_status) + sizeof(api->inventory_stack_status) ||
         api->command(api->host, "stack", "/stack <operation> [player] [slot]", command, nullptr);
}
const pmc_plugin plugin{sizeof(pmc_plugin),
                        PMC_PLUGIN_ABI_VERSION,
                        "stack-probe",
                        "1.0.0",
                        "+MC",
                        "Native stack contract",
                        load,
                        nullptr,
                        nullptr,
                        nullptr};
} // namespace
extern "C" PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry() {
  return &plugin;
}
