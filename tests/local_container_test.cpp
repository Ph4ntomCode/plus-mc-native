// SPDX-License-Identifier: GPL-3.0-or-later
#include <cmath>
#include <cstdio>
#include <filesystem>

#include "chunk_store.h"
#include "inventory.h"
#include "local_world.h"
#include "player.h"
#include "world/container.h"
#include "world/registry.h"

using namespace mc::client;

namespace {
int checks = 0;
int failed = 0;

void check(bool ok, const char* what) {
  ++checks;
  if (!ok) {
    ++failed;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}
} // namespace

int main() {
  constexpr int kClickPickup = 0;
  constexpr int kClickQuickMove = 1;
  constexpr int kClickSwap = 2;

  std::filesystem::remove("/tmp/plusmc_local_container_test.pmc");
  LocalSave save;
  save.name = "container-test";
  save.seed = 1;
  save.path = "/tmp/plusmc_local_container_test.pmc";

  ChunkStore store;
  PlayerState player;
  DirtyColumns dirty;
  LocalWorld world(save, store, player, dirty);
  PlayerInventory inventory;
  world.set_player_inventory(&inventory);
  seed_creative_inventory(&inventory, false);
  inventory.clear();
  const auto stone = mc::world::ItemRegistry::instance().id_of("minecraft:stone");
  const auto dirt = mc::world::ItemRegistry::instance().id_of("minecraft:dirt");
  check(stone.has_value() && dirt.has_value(), "stone and dirt registry entries exist");
  if (!stone || !dirt)
    return 1;
  inventory.hotbar(0) = ItemStack{*stone, 10};
  inventory.hotbar(1) = ItemStack{};

  while (!world.ready)
    world.update();

  auto chest = mc::world::default_block_state("minecraft:chest");
  check(chest.has_value(), "chest block state exists");
  if (!chest)
    return 1;
  int x = static_cast<int>(std::floor(player.x));
  int y = static_cast<int>(std::floor(player.y)) + 2;
  int z = static_cast<int>(std::floor(player.z));
  check(world.change(x, y, z, chest->id), "chest block placed");

  check(world.open_container_at(x, y, z), "chest container opened");
  ContainerWindow& window = world.container();
  check(window.menu_type == 2, "menu type is chest (2)");
  const int own = static_cast<int>(window.slots.size()) - 36;
  check(own == 27, "chest has 27 own slots");
  check(window.slots.size() == 27 + 36, "chest window has 63 slots");

  window.slots[0] = ItemStack{*dirt, 8};
  check(window.slots[0].item == *dirt && window.slots[0].count == 8, "seeded slot 0 holds 8 dirt");

  // Left click pickup.
  check(world.click_container_slot(0, 0, kClickPickup), "left-click pickup succeeds");
  check(window.slots[0].empty(), "left-click emptied slot 0");
  check(window.carried.item == *dirt && window.carried.count == 8,
        "left-click put 8 dirt on the cursor");

  // Left click place.
  check(world.click_container_slot(1, 0, kClickPickup), "left-click place succeeds");
  check(window.slots[1].item == *dirt && window.slots[1].count == 8,
        "left-click placed 8 dirt in slot 1");
  check(window.carried.empty(), "cursor is empty after left-click place");

  // Right click pickup half.
  check(world.click_container_slot(1, 1, kClickPickup), "right-click half pickup succeeds");
  check(window.slots[1].item == *dirt && window.slots[1].count == 4,
        "right-click left 4 dirt in slot 1");
  check(window.carried.item == *dirt && window.carried.count == 4,
        "right-click put 4 dirt on the cursor");

  // Right click place one.
  check(world.click_container_slot(2, 1, kClickPickup), "right-click single place succeeds");
  check(window.slots[2].item == *dirt && window.slots[2].count == 1,
        "right-click placed 1 dirt in slot 2");
  check(window.carried.item == *dirt && window.carried.count == 3,
        "cursor holds 3 dirt after right-click place");

  // Shift-click quick move from hotbar slot 1 (window slot own + 27).
  const int hotbar0_slot = own + 27;
  check(world.click_container_slot(hotbar0_slot, 0, kClickQuickMove),
        "Shift-click quick move succeeds");
  check(window.slots[0].item == *stone && window.slots[0].count == 10,
        "Shift-click moved 10 stone to the first empty chest slot");
  check(inventory.hotbar(0).empty(), "Shift-click cleared player hotbar slot 1");

  // Number-key swap: hover slot 1, press key 2 (hotbar index 1).
  check(world.click_container_slot(1, 1, kClickSwap), "number-key swap succeeds");
  check(window.slots[1].empty(), "number-key swap emptied slot 1");
  check(inventory.hotbar(1).item == *dirt && inventory.hotbar(1).count == 4,
        "number-key swap moved 4 dirt to player hotbar slot 2");

  world.close_container();
  check(!world.container_open(), "container closed after Escape-equivalent close");
  check(world.save(), "world saved");
  check(world.container_open() == false, "container stays closed");

  auto reloaded = LocalSave::read(save.path);
  check(reloaded.has_value(), "saved world reloaded");
  if (!reloaded)
    return 1;
  ChunkStore store2;
  PlayerState player2;
  DirtyColumns dirty2;
  LocalWorld world2(*reloaded, store2, player2, dirty2);
  PlayerInventory inventory2;
  world2.set_player_inventory(&inventory2);
  while (!world2.ready)
    world2.update();

  check(world2.open_container_at(x, y, z), "saved chest reopened");
  ContainerWindow& window2 = world2.container();
  check(window2.slots[0].item == *stone && window2.slots[0].count == 10,
        "saved chest kept 10 stone in slot 0");
  check(window2.slots[2].item == *dirt && window2.slots[2].count == 1,
        "saved chest kept 1 dirt in slot 2");

  if (failed != 0) {
    std::fprintf(stderr, "local container test: %d/%d checks failed\n", failed, checks);
    return 1;
  }
  std::printf("local container test: OK (%d checks)\n", checks);
  return 0;
}
