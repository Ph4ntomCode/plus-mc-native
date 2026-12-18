// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "inventory.h"
#include "player.h"
#include "world/container.h"
#include <array>
#include <atomic>
#include <filesystem>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace mc::world {
class WgOverworldGenerator;
}
namespace mc::client {
using Column = std::pair<int, int>;
using DirtyColumns = std::vector<Column>;
inline constexpr const char* kDimensions[] = {"Overworld", "Nether", "End"};
struct Destination {
  int dimension;
  std::string biome;
};
const std::vector<Destination>& destinations();

// Rebuild terrain from its seed. Only player changes and position go on disk.
struct LocalSave {
  std::filesystem::path path;
  std::string name;
  std::int64_t seed = 0;
  int dimension = 0;
  struct Visit {
    bool visited = false, flying = false;
    PlayerState player;
    std::map<Column, std::map<std::array<int, 3>, int>> edits;
    // Persisted singleplayer containers: one entry per part (a chest half,
    // a furnace, ...) so a double chest's two halves keep their own items.
    std::map<world::BlockPosKey, std::string> container_blocks;
    std::map<world::BlockPosKey, std::vector<ItemStack>> container_items;
    std::map<world::BlockPosKey, std::vector<int>> container_data;
  } visits[3];
  bool write(std::string& error) const;
  static std::optional<LocalSave> read(const std::filesystem::path& path, bool header_only = false);
};

class LocalWorld {
public:
  static constexpr int radius = 3;
  LocalWorld(LocalSave data, ChunkStore& store, PlayerState& player, DirtyColumns& dirty);
  ~LocalWorld();
  void travel(int dimension, bool reset = false);
  void locate(Destination target);
  void cancel_search();
  bool searching() const {
    return search.valid();
  }
  // Poll on the render thread. No worker touches live chunks or player state.
  bool update();
  void move(PlayerInput input, bool down, double dt);
  bool change(int x, int y, int z, int id);
  bool container_open() const;
  ContainerWindow& container();
  const ContainerWindow& container() const;
  void set_player_inventory(PlayerInventory* inventory);
  bool open_container_at(int x, int y, int z);
  void close_container();
  bool click_container_slot(int slot, int button, int click_type);
  bool save();
  std::string biome() const;
  int dimension() const {
    return data.dimension;
  }
  bool flying = false, ready = false;
  std::string status;

private:
  LocalSave data;
  ChunkStore& store;
  PlayerState& player;
  PlayerInventory* player_inventory_ = nullptr;
  DirtyColumns& dirty;
  std::shared_ptr<const world::WgOverworldGenerator> generator;
  // One background rectangle batch at a time. The batch generator itself
  // carves, structures and decorates its columns in parallel (up to four
  // threads), sharing neighbours across the whole rectangle instead of
  // regenerating a 3x3 region per output column.
  struct BatchJob {
    int dimension = -1;
    int x0 = 0, z0 = 0, w = 0, h = 0;
    std::future<std::vector<DecodedChunk>> task;
    std::shared_ptr<std::atomic<bool>> cancel;
  } batch;
  void cancel_batch();
  std::future<std::optional<PlayerState>> search;
  std::atomic<bool> cancelled{false};
  Destination target{};
  int target_y = 0, attempts = 0;
  // A fresh spawn scans up to 3x3 loaded columns from the top down; rerun it
  // only when a new column arrived instead of once per frame.
  bool spawn_dirty = true;
  std::map<world::BlockPosKey, std::shared_ptr<world::BlockContainer>> containers_;
  ContainerWindow container_window_;
  int next_container_window_id_ = 1;
  std::optional<world::BlockPosKey> open_container_pos_;
  void load_containers(int dimension);
  void remember_containers();
  std::shared_ptr<world::BlockContainer> container_at(int x, int y, int z);
  void sync_container_window();
  void write_back_container();
  void tick_containers();
  void start_search(Destination dest);
  void remember();
  bool spawn();
  void invalidate(int x, int z);
};
} // namespace mc::client
