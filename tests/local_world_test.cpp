// SPDX-License-Identifier: GPL-3.0-or-later
#include "local_world.h"
#include "world/registry.h"
#include <iostream>
#include <random>
#include <thread>
using namespace mc::client;
using namespace std::chrono_literals;
#define CHECK(x)                                                                                   \
  do {                                                                                             \
    if (!(x)) {                                                                                    \
      std::cerr << "Failed at " << __LINE__ << ": " #x << std::endl;                               \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)
int main() {
  LocalSave data;
  data.name = "Test World";
  data.seed = 42;
  data.path = std::filesystem::temp_directory_path() /
              ("plusmc-world-test-" + std::to_string(std::random_device{}())) / "test.pmcw";
  ChunkStore store;
  PlayerState p;
  DirtyColumns dirty;
  // Completion condition: the world has produced a spawn and the player's
  // column (including the biomes locate() searches for) is loaded. The
  // generation search itself is CPU-bound and can be starved under parallel
  // CTest load, so the safety bound is deliberately generous rather than a
  // short wall-clock assumption.
  auto wait = [&](LocalWorld& w) {
    auto until = std::chrono::steady_clock::now() + std::chrono::minutes(5);
    do {
      if (w.update() && !w.searching() &&
          store.find(int(std::floor(p.x)) >> 4, int(std::floor(p.z)) >> 4))
        return true;
      std::this_thread::sleep_for(2ms);
    } while (std::chrono::steady_clock::now() < until);
    return false;
  };
  const int stone = mc::world::default_block_state("minecraft:stone")->id;
  const int water = mc::world::default_block_state("minecraft:water")->id;
  {
    // A save from the old buggy spawn sits in the air over the river. Loading
    // it must recover onto dry, open land instead of stranding the player there.
    LocalSave legacy = data;
    legacy.path = data.path.parent_path() / "legacy.pmcw";
    legacy.visits[0].visited = true;
    legacy.visits[0].flying = true;
    legacy.visits[0].player.x = 8.5;
    legacy.visits[0].player.y = 63.0;
    legacy.visits[0].player.z = 8.5;
    legacy.visits[0].player.yaw = 0.0;
    legacy.visits[0].player.pitch = 0.0;
    ChunkStore legacy_store;
    PlayerState legacy_player;
    DirtyColumns legacy_dirty;
    LocalWorld legacy_world(legacy, legacy_store, legacy_player, legacy_dirty);
    auto legacy_until = std::chrono::steady_clock::now() + std::chrono::minutes(5);
    bool legacy_ready = false;
    do {
      if (legacy_world.update() && legacy_store.find(int(std::floor(legacy_player.x)) >> 4,
                                                     int(std::floor(legacy_player.z)) >> 4)) {
        legacy_ready = true;
        break;
      }
      std::this_thread::sleep_for(2ms);
    } while (std::chrono::steady_clock::now() < legacy_until);
    CHECK(legacy_ready);
    CHECK(!legacy_world.flying);
    const int lx = int(std::floor(legacy_player.x));
    const int ly = int(std::floor(legacy_player.y));
    const int lz = int(std::floor(legacy_player.z));
    CHECK(legacy_store.id_at(lx, ly - 1, lz) != water);
    CHECK(block_solid_at(legacy_store, lx, ly - 1, lz));
    CHECK(!block_solid_at(legacy_store, lx, ly, lz));
    CHECK(!block_solid_at(legacy_store, lx, ly + 1, lz));
    std::filesystem::remove(legacy.path);
  }
  {
    LocalWorld world(data, store, p, dirty);
    for (int dim = 0; dim < 3; ++dim) {
      if (dim)
        world.travel(dim);
      CHECK(wait(world));
      std::cerr << dim << " " << p.x << " " << p.y << " " << p.z << " " << world.biome()
                << std::endl;
      CHECK(!block_solid_at(store, int(p.x), int(p.y), int(p.z)));
      if (dim == 0) {
        const int sx = int(std::floor(p.x)), sy = int(std::floor(p.y)), sz = int(std::floor(p.z));
        CHECK(!world.flying); // fresh overworld spawn is on dry land, not flying
        CHECK(store.id_at(sx, sy - 1, sz) != water);
        CHECK(block_solid_at(store, sx, sy - 1, sz));
        CHECK(!block_solid_at(store, sx, sy, sz));
        CHECK(!block_solid_at(store, sx, sy + 1, sz));
      }
      CHECK(!dirty.empty());
      CHECK(world.change(int(p.x), int(p.y) + 3, int(p.z), stone));
    }
    world.travel(0);
    CHECK(wait(world));
    CHECK(store.id_at(int(p.x), int(p.y) + 3, int(p.z)) == stone);
    p.x = -200.5;
    p.z = -100.5;
    world.flying = true;
    CHECK(wait(world));
    CHECK(!store.find(0, 0));
    CHECK(world.change(-201, 250, -101, stone));
    CHECK(world.save());
  }
  auto load = LocalSave::read(data.path);
  CHECK(load && load->seed == 42 && load->name == data.name);
  LocalWorld world(*load, store, p, dirty);
  CHECK(wait(world));
  CHECK(world.flying && p.x == -200.5);
  CHECK(store.id_at(-201, 250, -101) == stone);
  int missed = 0;
  for (auto dest : destinations()) {
    world.locate(dest);
    CHECK(wait(world));
    auto name = world.biome();
    std::cerr << dest.biome << " -> " << name << " " << p.y << std::endl;
    if (name != dest.biome || world.dimension() != dest.dimension)
      ++missed;
  }
  std::filesystem::remove(data.path);
  std::filesystem::remove(data.path.parent_path());
  CHECK(missed == 0);
}
