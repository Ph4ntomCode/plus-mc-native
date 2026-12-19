// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin_host.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
void require(bool condition, const std::string& message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    std::exit(1);
  }
}
void scenario(mc::plugins::Host& host, const char* name) {
  std::string reply;
  require(host.dispatch_command("ContractPlayer", {"contract", name},
                                [&](const std::string& line) { reply = line; }),
          std::string("contract command unavailable: ") + name);
  require(reply == std::string("PASS ") + name, reply);
}
} // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::cerr << "usage: plugin_api_contract_test <module> <run-dir>\n";
    return 2;
  }
  const std::filesystem::path root(argv[2]);
  const std::filesystem::path module(argv[1]);
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
  require(!ec, "clear isolated run directory");
  const auto dir = root / "api-contract";
  std::filesystem::create_directories(dir);
  std::filesystem::copy_file(module, dir / module.filename(),
                             std::filesystem::copy_options::overwrite_existing);
  {
    std::ofstream manifest(dir / "+mc-plugin.toml");
    manifest << "name = \"api-contract\"\nversion = \"1.0.0\"\napi = 1\nlibrary = \""
             << module.filename().string() << "\"\n";
    require(bool(manifest), "write fixture manifest");
  }
  mc::plugins::Host host;
  std::string error;
  require(host.load_directory(root.string(), &error), "discover fixture: " + error);
  host.enable_all();
  require(host.plugin_count() == 1 && host.failed_count() == 0, "fixture enabled");
  for (const char* name : {"contract.name", "contract-level", "contract:permission"}) {
    std::string response;
    require(host.dispatch_command("ContractPlayer", {name},
                                  [&](const std::string& line) { response = line; }) &&
                response == "valid-name",
            "slash/case normalized command remains dispatchable");
  }
  scenario(host, "missing");

  unsigned provider_calls = 0;
  bool throw_providers = false;
  auto called = [&] {
    ++provider_calls;
    if (throw_providers)
      throw std::runtime_error("injected engine-provider failure");
  };
  host.set_accessors(
      [&](const std::string&, mc::plugins::PlayerView* out) {
        called();
        out->name = "Player";
        out->entity_id = 77;
        out->vx = 0.25;
        return true;
      },
      [&](int32_t x, int32_t y, int32_t z, std::string* block, std::string* biome) {
        called();
        require(x == 12 && y == 64 && z == -9, "world lookup coordinates");
        *block = "minecraft:stone";
        *biome = "minecraft:plains";
        return true;
      });
  host.set_writer([&](int32_t, int32_t, int32_t, const std::string&) {
    called();
    return PMC_BLOCK_OK;
  });
  host.set_inventory(
      [&](const std::string&, int, mc::plugins::ItemView*) {
        called();
        return PMC_INVENTORY_OK;
      },
      [&](const std::string&, int, const std::string&, int) {
        called();
        return PMC_INVENTORY_OK;
      });
  auto fill_entity = [&](mc::plugins::EntityView* out) {
    called();
    out->entity_id = 81;
    out->type = "minecraft:cow";
    out->name = "Cow";
    out->vz = -0.5;
    return PMC_ENTITY_OK;
  };
  host.set_entity_getter([&](int32_t, mc::plugins::EntityView* out) { return fill_entity(out); });
  host.set_entity_finder(
      [&](const std::string&, mc::plugins::EntityView* out) { return fill_entity(out); });
  host.set_entity_writes(
      [&](int32_t) {
        called();
        return PMC_ENTITY_OK;
      },
      [&](int32_t, float) {
        called();
        return PMC_ENTITY_OK;
      },
      [&](int32_t, double, double, double) {
        called();
        return PMC_ENTITY_OK;
      });
  host.set_world_state(
      [&]() -> int64_t {
        called();
        return 12345;
      },
      [&](int64_t) {
        called();
        return PMC_WORLD_OK;
      },
      [&]() -> int {
        called();
        return PMC_WEATHER_THUNDER;
      },
      [&](int, int32_t duration) {
        called();
        require(duration == 17, "weather duration forwarded");
        return PMC_WORLD_OK;
      });
  host.set_messaging(
      [&](const std::string&, const std::string& line) {
        called();
        require(line.size() == 4096, "exact direct-message byte limit forwarded");
        return PMC_MESSAGE_OK;
      },
      [&](const std::string& line) {
        called();
        require(line.size() == 4096, "exact broadcast byte limit forwarded");
        return 2;
      },
      [&] {
        called();
        return 2;
      });
  host.set_player_state(
      [&](const std::string&, int) {
        called();
        return PMC_PLAYER_OK;
      },
      [&](const std::string&, float) {
        called();
        return PMC_PLAYER_OK;
      },
      [&](const std::string&, int, float) {
        called();
        return PMC_PLAYER_OK;
      });
  host.set_op_levels([&](const std::string&) {
    called();
    return 4;
  });

  scenario(host, "invalid");
  require(provider_calls == 0, "invalid ABI inputs reached an engine provider");
  scenario(host, "boundaries");
  require(provider_calls > 0, "valid calls did not reach engine providers");
  throw_providers = true;
  scenario(host, "throwing");
  throw_providers = false;
  scenario(host, "boundaries");

  // Every declared event is dispatched through the public host boundary. The
  // first listener corrupts its envelope and throws; the second validates all
  // payloads, sends replies, and attempts to cancel notifications as well.
  host.tick(7);
  const std::string player = "ContractPlayer";
  const std::string message = "contract-message";
  unsigned replies = 0;
  auto reply = [&](const std::string& line) {
    require(line == "event-reply", "event reply");
    ++replies;
  };
  require(!host.fire(PMC_EVENT_SERVER_START, nullptr, nullptr, {}, false), "start cannot cancel");
  require(!host.fire(PMC_EVENT_SERVER_STOP, nullptr, nullptr, {}, false), "stop cannot cancel");
  require(host.fire(PMC_EVENT_PLAYER_CHAT, &player, &message, reply, true),
          "chat cancels after throwing listener");
  require(!host.fire(PMC_EVENT_PLAYER_JOIN, &player, nullptr, reply, false), "join cannot cancel");
  require(!host.fire(PMC_EVENT_PLAYER_LEAVE, &player, nullptr, {}, false), "leave cannot cancel");
  mc::plugins::BlockEvent block;
  block.x = 12;
  block.y = 64;
  block.z = -9;
  block.block = "minecraft:stone";
  block.previous = "minecraft:air";
  block.block_id = 42;
  require(host.fire(PMC_EVENT_BLOCK_PLACE, &player, nullptr, reply, true, &block), "place cancels");
  require(host.fire(PMC_EVENT_BLOCK_BREAK, &player, nullptr, reply, true, &block), "break cancels");
  mc::plugins::ItemUseEvent use;
  use.x = 12;
  use.y = 64;
  use.z = -9;
  use.block = "minecraft:stone";
  use.block_id = 42;
  use.item = "minecraft:snowball";
  use.face = 5;
  require(host.fire(PMC_EVENT_ITEM_USE_ON, &player, nullptr, reply, true, nullptr, &use),
          "item use on cancels");
  mc::plugins::ItemUseEvent air;
  air.item = "minecraft:snowball";
  require(!host.fire(PMC_EVENT_ITEM_USE, &player, nullptr, {}, false, nullptr, &air),
          "air use cannot cancel");
  mc::plugins::EntityDeathEvent death;
  death.entity_id = 81;
  death.type = "minecraft:cow";
  death.x = 1.5;
  death.y = 65;
  death.z = -2.5;
  require(!host.fire(PMC_EVENT_ENTITY_DEATH, nullptr, nullptr, {}, false, nullptr, nullptr, &death),
          "entity death cannot cancel");
  death.type = "minecraft:player";
  require(!host.fire(PMC_EVENT_PLAYER_DEATH, &player, nullptr, {}, false, nullptr, nullptr, &death),
          "player death cannot cancel");
  require(replies == 5, "reply handles survive earlier event mutation");
  mc::plugins::PlayerDamageEvent damage;
  damage.entity_id = 81;
  damage.type = "minecraft:arrow";
  damage.amount = 6.5f;
  damage.attacker_entity_id = 79;
  damage.direct_entity_id = 80;
  require(host.fire(PMC_EVENT_PLAYER_DAMAGE, &player, nullptr, {}, true, nullptr, nullptr, nullptr,
                    &damage),
          "damage cancels after throwing listener");
  scenario(host, "events");
  host.unload_all();
  require(!host.dispatch_command(player, {"contract", "events"}, reply),
          "unload retires contract command");
  std::filesystem::remove_all(root, ec);
  require(!ec, "clean isolated run directory");
  std::cout << "PASS: native API invalid boundaries, bounded ABI writes, no-engine fallbacks, "
               "engine exception containment and all 13 declared event envelopes\n";
}
