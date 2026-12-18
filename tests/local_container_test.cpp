// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include <filesystem>

#include "chunk_store.h"
#include "inventory.h"
#include "local_world.h"
#include "player.h"
#include "world/container.h"
#include "world/registry.h"

using namespace mc::client;

int main() {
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

  while (!world.ready)
    world.update();

  auto chest = mc::world::default_block_state("minecraft:chest");
  if (!chest) return 1;
  int x = static_cast<int>(std::floor(player.x));
  int y = static_cast<int>(std::floor(player.y)) + 2;
  int z = static_cast<int>(std::floor(player.z));
  if (!world.change(x, y, z, chest->id)) return 1;

  if (!world.open_container_at(x, y, z)) return 1;
  ContainerWindow& window = world.container();
  const int own = static_cast<int>(window.slots.size()) - 36;
  if (window.menu_type != 2 || own != 27) return 1;

  int hotbar_slot = own + 27;
  if (!world.click_container_slot(hotbar_slot, 0, 1)) return 1;
  if (window.slots[0].empty() || !inventory.hotbar(0).empty()) return 1;

  world.close_container();
  if (world.container_open()) return 1;
  if (!world.save()) return 1;

  auto reloaded = LocalSave::read(save.path);
  if (!reloaded) return 1;
  ChunkStore store2;
  PlayerState player2;
  DirtyColumns dirty2;
  LocalWorld world2(*reloaded, store2, player2, dirty2);
  PlayerInventory inventory2;
  world2.set_player_inventory(&inventory2);
  while (!world2.ready)
    world2.update();

  if (!world2.open_container_at(x, y, z)) return 1;
  ContainerWindow& window2 = world2.container();
  if (window2.slots[0].empty() && inventory2.hotbar(0).empty()) return 1;
  printf("local container test: OK\n");
  return 0;
}
