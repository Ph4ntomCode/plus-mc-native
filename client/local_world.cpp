// SPDX-License-Identifier: GPL-3.0-or-later
#include "local_world.h"
#include "inventory.h"
#include "world/brewing.h"
#include "world/container.h"
#include "world/cooking.h"
#include "world/generated_chunk.h"
#include "world/registry.h"
#include "world/worldgen_biome_table.h"
#include "world/worldgen_chunk.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <random>
#include <set>
#include <thread>

namespace mc::client {
namespace {
ItemStack to_client_item(const world::ItemStack& stack) {
  ItemStack result;
  result.item = stack.item;
  result.count = stack.count;
  return result;
}
world::ItemStack to_world_item(const ItemStack& stack) {
  world::ItemStack result;
  result.item = stack.item;
  result.count = stack.count;
  return result;
}
constexpr int limit = 29999000;
int block(double v) {
  return int(std::floor(v));
}
const world::WgDensityTable& table(int dim) {
  return dim == 1   ? world::wg_nether_table()
         : dim == 2 ? world::wg_end_table()
                    : world::wg_overworld_table();
}
DecodedChunk decode_raw(const world::Chunk& raw, int x, int z) {
  DecodedChunk result;
  result.x = x;
  result.z = z;
  result.min_section_y = raw.min_section_y;
  for (const auto& s : raw.sections) {
    auto& section = result.sections.emplace_back();
    section.y = s.y;
    for (const auto& key : s.block_palette) {
      auto id = world::full_block_states().lookup(key);
      if (!id) {
        const auto fallback = world::default_block_state(key.name);
        if (fallback)
          id = fallback->id;
      }
      section.palette.push_back(id.value_or(0));
    }
    if (section.palette.empty())
      section.palette.push_back(0);
    if (section.palette.size() != 1 || section.palette.front() != 0) {
      section.cells.resize(kCellsPerSection);
      for (size_t i = 0; i < s.block_cells.size(); ++i)
        section.cells[i] = s.block_cells[i];
    }
    // Carry the section's biome container: the mesher uses it for biome
    // water/foliage/grass tints.  The raw chunk's cells are palette indices in
    // the same (y*4+z)*4+x section order as the wire format.
    section.biome_palette = s.biome_palette;
    if (!s.biome_cells.empty() && !section.biome_palette.empty()) {
      constexpr size_t kBiomeCellsPerSection = 64;
      section.biome_cells.assign(kBiomeCellsPerSection, 0);
      const int max_index = static_cast<int>(section.biome_palette.size()) - 1;
      const size_t count = std::min(kBiomeCellsPerSection, s.biome_cells.size());
      for (size_t i = 0; i < count; ++i)
        section.biome_cells[i] =
            static_cast<uint16_t>(std::clamp(s.biome_cells[i], 0, max_index));
    }
    if (s.sky_light)
      section.sky_light.assign(s.sky_light->begin(), s.sky_light->end());
    if (s.block_light)
      section.block_light.assign(s.block_light->begin(), s.block_light->end());
  }
  return result;
}
DecodedChunk generate(const world::WgOverworldGenerator& generator, int dim, int x, int z) {
  world::Chunk raw;
  if (dim == 0)
    world::fill_generated_local_decorated_chunk(generator, x, z, raw);
  else
    world::fill_generated_dimension_decorated_chunk(generator, x, z, raw);
  return decode_raw(raw, x, z);
}
} // namespace

const std::vector<Destination>& destinations() {
  static const auto list = [] {
    std::vector<Destination> result;
    std::set<std::string> names;
    for (const auto& row : world::kWgBiomeParameters)
      names.insert(row.biome);
    for (const auto& name : names)
      result.push_back({0, name.substr(10)});
    for (auto name :
         {"basalt_deltas", "crimson_forest", "nether_wastes", "soul_sand_valley", "warped_forest"})
      result.push_back({1, name});
    for (auto name :
         {"end_barrens", "end_highlands", "end_midlands", "small_end_islands", "the_end"})
      result.push_back({2, name});
    return result;
  }();
  return list;
}

bool LocalSave::write(std::string& error) const {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  const auto temp = path.string() + ".tmp";
  std::ofstream out(temp, std::ios::trunc);
  out << "PlusMC1 " << std::quoted(name) << ' ' << seed << ' ' << dimension << '\n'
      << std::setprecision(17);
  for (const auto& v : visits) {
    const auto& p = v.player;
    out << v.visited << ' ' << v.flying << ' ' << p.x << ' ' << p.y << ' ' << p.z << ' ' << p.yaw
        << ' ' << p.pitch << '\n';
    for (const auto& [column, edits] : v.edits)
      for (const auto& [pos, id] : edits)
        out << "b " << pos[0] << ' ' << pos[1] << ' ' << pos[2] << ' ' << id << '\n';
    for (const auto& [pos, block] : v.container_blocks) {
      out << "cc " << pos.x << ' ' << pos.y << ' ' << pos.z << ' ' << block << ' ';
      auto it = v.container_items.find(pos);
      std::size_t count = it == v.container_items.end() ? 0 : it->second.size();
      out << count;
      if (it != v.container_items.end())
        for (const ItemStack& stack : it->second)
          out << ' ' << stack.item << ' ' << stack.count;
      auto dit = v.container_data.find(pos);
      std::size_t dcount = dit == v.container_data.end() ? 0 : dit->second.size();
      out << ' ' << dcount;
      if (dit != v.container_data.end())
        for (int value : dit->second)
          out << ' ' << value;
      out << '\n';
    }
    out << "end\n";
  }
  out.close();
  if (out && !ec)
    std::filesystem::rename(temp, path, ec);
  if (!out || ec) {
    error = "Could not save world. Check disk space and permissions.";
    return false;
  }
  error.clear();
  return true;
}
std::optional<LocalSave> LocalSave::read(const std::filesystem::path& path, bool header_only) {
  std::ifstream in(path);
  LocalSave save;
  save.path = path;
  std::string tag;
  if (!(in >> tag >> std::quoted(save.name) >> save.seed >> save.dimension) || tag != "PlusMC1" ||
      save.name.size() > 64 || save.name.empty() || save.dimension < 0 || save.dimension > 2)
    return {};
  if (header_only)
    return save;
  for (auto& v : save.visits) {
    auto& p = v.player;
    if (!(in >> v.visited >> v.flying >> p.x >> p.y >> p.z >> p.yaw >> p.pitch) ||
        !(std::abs(p.x) <= limit && std::abs(p.z) <= limit && std::abs(p.y) <= 512 &&
          std::abs(p.pitch) <= 90 && std::isfinite(p.yaw)))
      return {};
    while (true) {
      if (!(in >> tag))
        return {};
      if (tag == "end")
        break;
      int x, y, z, id;
      if (tag == "b") {
        if (!(in >> x >> y >> z >> id) || x < -limit || x > limit || z < -limit || z > limit ||
            y < -64 || y > 319 || !world::block_state_by_id(id))
          return {};
        v.edits[{x >> 4, z >> 4}][{x, y, z}] = id;
      } else if (tag == "cc") {
        std::string block;
        int count = 0;
        if (!(in >> x >> y >> z >> block >> count) || count < 0 || count > 10000)
          return {};
        world::BlockPosKey pos{x, y, z};
        std::vector<ItemStack> items(static_cast<size_t>(count));
        for (int i = 0; i < count; ++i) {
          int item = -1, item_count = 0;
          if (!(in >> item >> item_count) || item_count < 0)
            return {};
          items[static_cast<size_t>(i)] = {item, item_count};
        }
        int dcount = 0;
        if (!(in >> dcount) || dcount < 0 || dcount > 100)
          return {};
        std::vector<int> data(static_cast<size_t>(dcount));
        for (int i = 0; i < dcount; ++i)
          if (!(in >> data[static_cast<size_t>(i)]))
            return {};
        v.container_blocks[pos] = block;
        v.container_items[pos] = std::move(items);
        v.container_data[pos] = std::move(data);
      } else {
        return {};
      }
    }
  }
  return save;
}
LocalWorld::LocalWorld(LocalSave saved, ChunkStore& s, PlayerState& p, DirtyColumns& d)
    : data(std::move(saved)), store(s), player(p), dirty(d) {
  travel(data.dimension);
  load_containers(data.dimension);
}
LocalWorld::~LocalWorld() {
  cancel_search();
  cancel_batch();
}
void LocalWorld::remember() {
  if (!ready)
    return;
  auto& v = data.visits[dimension()];
  v.visited = true;
  v.player = player;
  v.flying = flying;
  remember_containers();
}
bool LocalWorld::save() {
  remember();
  return data.write(status);
}
void LocalWorld::travel(int dim, bool reset) {
  remember();
  cancel_batch();
  ready = false;
  store.clear();
  dirty.clear();
  data.dimension = dim;
  generator = std::make_shared<world::WgOverworldGenerator>(data.seed, table(dim));
  auto& v = data.visits[dim];
  if (reset)
    v.visited = false;
  player = v.visited ? v.player : PlayerState{};
  if (!v.visited) {
    player.x = dim == 2 ? 100.5 : 8.5;
    player.z = dim == 2 ? 0.5 : 8.5;
    player.pitch = 15;
  }
  flying = v.visited && v.flying;
  target = {};
  target_y = 0;
  attempts = 0;
  spawn_dirty = true;
  status.clear();
  load_containers(dim);
}
void LocalWorld::cancel_search() {
  if (search.valid()) {
    cancelled = true;
    search.get();
    cancelled = false;
    target = {};
  }
}
void LocalWorld::cancel_batch() {
  if (!batch.task.valid())
    return;
  if (batch.cancel)
    batch.cancel->store(true, std::memory_order_relaxed);
  batch.task.wait();
  try {
    batch.task.get();
  } catch (...) {
  }
  batch.task = std::future<std::vector<DecodedChunk>>{};
  batch.cancel.reset();
  batch.dimension = -1;
}
void LocalWorld::locate(Destination dest) {
  cancel_search();
  cancel_batch();
  attempts = 0;
  start_search(dest);
}
void LocalWorld::start_search(Destination dest) {
  target = dest;
  status.clear();
  search = std::async(
      std::launch::async,
      [this, dest, seed = data.seed, attempt = attempts]() -> std::optional<PlayerState> {
        auto source = std::make_unique<world::WgOverworldGenerator>(seed, table(dest.dimension));
        const std::string wanted = "minecraft:" + dest.biome;
        // Sample across the seed, including subterranean climate cells and outer islands.
        std::mt19937 random(std::uint32_t(seed) ^ 0x527ac9u ^ (attempt * 0x9e3779b9u));
        for (int i = 0; i < 500000 && !cancelled; ++i) {
          int r = i < 2000 ? 1024 : i < 20000 ? 8192 : 131072;
          int x = (i || attempt) ? int(random() % (r * 2)) - r : 0,
              z = (i || attempt) ? int(random() % (r * 2)) - r : 0;
          int y = dest.biome == "deep_dark"        ? -10
                  : dest.biome.ends_with("_caves") ? int(random() % 20) - 10
                                                   : 16;
          if (source->biome_at_quart(x, y, z) == wanted) {
            PlayerState found;
            found.x = x * 4 + 1.5;
            found.y = y * 4 + 1;
            found.z = z * 4 + 1.5;
            found.pitch = 20;
            return found;
          }
        }
        return {};
      });
}
std::string LocalWorld::biome() const {
  std::string name =
      generator->biome_at_quart(block(player.x) >> 2, block(player.y) >> 2, block(player.z) >> 2);
  return name.starts_with("minecraft:") ? name.substr(10) : name;
}
bool LocalWorld::spawn() {
  const int x = block(player.x), z = block(player.z);
  const int bottom = dimension() == 0 ? -64 : 0;
  const int top = dimension() == 0 ? 319 : dimension() == 1 ? 118 : 255;
  int best = 100000;
  const bool cave = target.biome.ends_with("_caves") || target.biome == "deep_dark";
  const bool surface = dimension() == 0 && !cave;
  const auto water = world::default_block_state("minecraft:water")->id;
  const auto lava = world::default_block_state("minecraft:lava")->id;
  const auto block_name = [](int id) {
    const auto state = world::block_state_by_id(id);
    return state ? state->name : std::string();
  };
  const auto tree_material = [](const std::string& name) {
    return name.ends_with("_leaves") || name.ends_with("_log") || name.ends_with("_wood") ||
           name.ends_with("_stem") || name.ends_with("_hyphae") ||
           name == "minecraft:mangrove_roots" || name == "minecraft:bamboo_block";
  };
  bool recovering_save = false;
  if (target.biome.empty() && data.visits[dimension()].visited) {
    if (surface && flying) {
      const int px = block(player.x), py = block(player.y), pz = block(player.z);
      for (int dy = 1; dy <= 4; ++dy) {
        const int below = store.id_at(px, py - dy, pz);
        if (below == water || below == lava) {
          // An old save from the buggy spawn sits in the air directly above a
          // river or ocean. Recover it onto dry, open ground.
          recovering_save = true;
          break;
        }
        if (block_solid_at(store, px, py - dy, pz))
          break;
      }
    }
    if (!recovering_save)
      return true;
  }
  const bool initial_surface =
      surface && target.biome.empty() &&
      (!data.visits[dimension()].visited || recovering_save);
  if (initial_surface) {
    // A fresh overworld spawn belongs on dry, open ground: not on a river or
    // ocean surface and not inside a tree's leaves/trunk. Search every loaded
    // column near the requested point before accepting water.
    const int cx = x >> 4, cz = z >> 4;
    bool neighbours_loaded = true;
    for (int dz = -1; dz <= 1; ++dz)
      for (int dx = -1; dx <= 1; ++dx)
        if (!store.find(cx + dx, cz + dz))
          neighbours_loaded = false;
    struct Column {
      int bx, bz, dist;
    };
    std::vector<Column> columns;
    for (const auto& key : store.keys()) {
      if (std::abs(key.first - cx) > 1 || std::abs(key.second - cz) > 1)
        continue;
      for (int bx = key.first * 16; bx < key.first * 16 + 16; ++bx)
        for (int bz = key.second * 16; bz < key.second * 16 + 16; ++bz)
          columns.push_back({bx, bz, (bx - x) * (bx - x) + (bz - z) * (bz - z)});
    }
    std::sort(columns.begin(), columns.end(), [](const Column& a, const Column& b) {
      return a.dist != b.dist ? a.dist < b.dist
                               : (a.bx != b.bx ? a.bx < b.bx : a.bz < b.bz);
    });
    const auto find_surface = [&](const Column& col, bool require_open, bool allow_fluid,
                                  int* out_y, bool* out_fluid) {
      int clearance = 0;
      for (int y = top; y > bottom; --y) {
        const int id = store.id_at(col.bx, y - 1, col.bz);
        const bool fluid = id == water || id == lava;
        const bool solid = !fluid && id != 0 && block_solid_at(store, col.bx, y - 1, col.bz);
        if (!fluid && !solid) {
          ++clearance;
          continue;
        }
        if ((fluid && (!allow_fluid || id == lava)) || tree_material(block_name(id)))
          return false;
        if (clearance < 2)
          return false;
        if (require_open) {
          for (int dz = -1; dz <= 1; ++dz)
            for (int dx = -1; dx <= 1; ++dx) {
              if (dx == 0 && dz == 0)
                continue;
              for (int dy = 0; dy <= 1; ++dy) {
                const int nx = col.bx + dx, ny = y + dy, nz = col.bz + dz;
                const int nid = store.id_at(nx, ny, nz);
                if (nid == water || nid == lava)
                  return false;
                if (nid != 0 && (block_solid_at(store, nx, ny, nz) ||
                                 tree_material(block_name(nid))))
                  return false;
              }
            }
        }
        *out_y = y;
        *out_fluid = fluid;
        return true;
      }
      return false;
    };
    for (const Column& col : columns) {
      int y = 0;
      bool fluid = false;
      if (!find_surface(col, true, false, &y, &fluid))
        continue;
      player.x = col.bx + .5;
      player.y = y;
      player.z = col.bz + .5;
      flying = false;
      target = {};
      return true;
    }
    if (!neighbours_loaded)
      return false; // load the 3x3 around the spawn before settling for water
    for (const Column& col : columns) {
      int y = 0;
      bool fluid = false;
      if (!find_surface(col, false, false, &y, &fluid))
        continue;
      player.x = col.bx + .5;
      player.y = y;
      player.z = col.bz + .5;
      flying = false;
      target = {};
      return true;
    }
    for (const Column& col : columns) {
      int y = 0;
      bool fluid = false;
      if (!find_surface(col, false, true, &y, &fluid))
        continue;
      player.x = col.bx + .5;
      player.y = y;
      player.z = col.bz + .5;
      flying = true;
      target = {};
      return true;
    }
    // All columns covered by trees: lift the player clear of the canopy.
    player.x = x + .5;
    player.z = z + .5;
    player.y = 70;
    while (player.y < top && (block_solid_at(store, x, block(player.y), z) ||
                              block_solid_at(store, x, block(player.y) + 1, z)))
      ++player.y;
    flying = true;
    target = {};
    return true;
  }
  // Keep the arrival in the sampled climate cell. A surface trip should never
  // place the player in a cave under an ocean or beneath the Nether roof.
  for (int bz = z & ~15; bz < (z & ~15) + 16; ++bz)
    for (int bx = x & ~15; bx < (x & ~15) + 16; ++bx) {
      int dist = (bx - x) * (bx - x) + (bz - z) * (bz - z);
      if (dist >= best)
        continue;
      int clearance = 0;
      for (int y = top; y > bottom; --y) {
        int id = store.id_at(bx, y - 1, bz);
        bool fluid = id == water || id == lava;
        if (!fluid && (id == 0 || !block_solid_at(store, bx, y - 1, bz))) {
          ++clearance;
          continue;
        }
        if (clearance >= 2 && (!fluid || surface)) {
          int score = dist + (cave ? std::abs(y - target_y) : 0);
          if (score < best &&
              (target.biome.empty() || generator->biome_at_quart(bx >> 2, y >> 2, bz >> 2) ==
                                           "minecraft:" + target.biome)) {
            best = score;
            player.x = bx + .5;
            player.y = y;
            player.z = bz + .5;
            flying = !target.biome.empty() || fluid;
          }
        }
        if (surface || best == dist)
          break;
        clearance = 0;
      }
    }
  if (best == 100000) {
    flying = true;
    player.y = target.biome.empty() ? 70 : target_y;
    while (player.y < top && (block_solid_at(store, x, block(player.y), z) ||
                              block_solid_at(store, x, block(player.y) + 1, z)))
      ++player.y;
    if (!target.biome.empty() &&
        (biome() != target.biome || block_solid_at(store, x, block(player.y), z))) {
      // A sampled cave biome may be entirely buried in rock in this column.
      // Try another sample, without carving a hole in the user's terrain.
      if (++attempts < 12) {
        // Another sample is still being searched: the caller must keep the
        // world in its loading state, not mark this fallback position ready.
        start_search(target);
        return false;
      }
      status = "No safe landing found in this biome.";
    }
  }
  target = {};
  return true;
}
void LocalWorld::invalidate(int x, int z) {
  dirty.insert(dirty.end(), {{x, z}, {x - 1, z}, {x + 1, z}, {x, z - 1}, {x, z + 1}});
}
bool LocalWorld::update() {
  using namespace std::chrono_literals;
  if (search.valid() && search.wait_for(0s) == std::future_status::ready) {
    auto found = search.get();
    if (found) {
      auto dest = target;
      travel(dest.dimension);
      target = dest;
      player = *found;
      target_y = int(player.y);
      flying = true;
    } else {
      target = {};
      status = "Biome search found no match in this area.";
    }
  }
  const int cx = block(player.x) >> 4, cz = block(player.z) >> 4;
  tick_containers();
  auto dropped = store.prune(cx, cz, radius);
  dirty.insert(dirty.end(), dropped.begin(), dropped.end());
  if (batch.task.valid() && batch.task.wait_for(0s) == std::future_status::ready) {
    std::vector<DecodedChunk> chunks;
    try {
      chunks = batch.task.get();
    } catch (...) {
      chunks.clear();
    }
    const int finished_dimension = batch.dimension;
    batch.task = std::future<std::vector<DecodedChunk>>{};
    batch.cancel.reset();
    batch.dimension = -1;
    if (finished_dimension == dimension()) {
      for (DecodedChunk& chunk : chunks) {
        const int x = chunk.x, z = chunk.z;
        if (std::abs(x - cx) > radius || std::abs(z - cz) > radius)
          continue;
        if (store.find(x, z))
          continue;
        store.insert(std::move(chunk));
        const auto& edits = data.visits[dimension()].edits;
        auto it = edits.find({x, z});
        if (it != edits.end())
          for (const auto& [pos, id] : it->second)
            store.set_state(pos[0], pos[1], pos[2], id);
        invalidate(x, z);
        spawn_dirty = true;
      }
    }
  }
  if (!ready && store.find(cx, cz) && spawn_dirty) {
    // Each arrival can unlock a better dry, open column, so scan again then.
    // While waiting for the 3x3 ring there is no reason to repeat the scan on
    // every frame.
    spawn_dirty = false;
    if (spawn()) {
      ready = true;
      return true;
    }
  }
  if (searching())
    return ready;
  if (batch.task.valid())
    return ready;

  // Choose the rectangle of missing columns to build next. Before the player
  // is ready a biome search only needs its centre chunk; a normal world load
  // fills the full radius square in one pass. Once ready, only the bounding
  // box of missing columns within the radius (usually a moved-into strip) is
  // requested.
  int rx0 = 0, rz0 = 0, rw = 0, rh = 0;
  if (!ready) {
    if (!target.biome.empty()) {
      rx0 = cx;
      rz0 = cz;
      rw = 1;
      rh = 1;
    } else if (dimension() != 0) {
      // Nether/End keep their own dimension generator; bring the spawn 3x3
      // in first, then the rest of the radius streams in the background.
      rx0 = cx - 1;
      rz0 = cz - 1;
      rw = 3;
      rh = 3;
    } else {
      rx0 = cx - radius;
      rz0 = cz - radius;
      rw = radius * 2 + 1;
      rh = radius * 2 + 1;
    }
  } else {
    int min_x = 0, max_x = 0, min_z = 0, max_z = 0;
    bool any = false;
    for (int x = cx - radius; x <= cx + radius; ++x) {
      for (int z = cz - radius; z <= cz + radius; ++z) {
        if (store.find(x, z))
          continue;
        if (!any) {
          min_x = max_x = x;
          min_z = max_z = z;
          any = true;
        } else {
          min_x = std::min(min_x, x);
          max_x = std::max(max_x, x);
          min_z = std::min(min_z, z);
          max_z = std::max(max_z, z);
        }
      }
    }
    if (any) {
      rx0 = min_x;
      rz0 = min_z;
      rw = max_x - min_x + 1;
      rh = max_z - min_z + 1;
    }
  }
  if (rw <= 0 || rh <= 0)
    return ready;

  batch.dimension = dimension();
  batch.x0 = rx0;
  batch.z0 = rz0;
  batch.w = rw;
  batch.h = rh;
  batch.cancel = std::make_shared<std::atomic<bool>>(false);
  const auto cancel_flag = batch.cancel;
  const auto generator_copy = generator;
  const int dim = dimension();
  batch.task = std::async(
      std::launch::async,
      [generator_copy, dim, rx0, rz0, rw, rh, cancel_flag]() {
        std::vector<DecodedChunk> chunks;
        if (dim == 0) {
          std::vector<world::Chunk> raw;
          world::fill_generated_local_region(*generator_copy, rx0, rz0, rw, rh, raw,
                                            cancel_flag);
          if (raw.size() != static_cast<size_t>(rw) * static_cast<size_t>(rh))
            return chunks;
          chunks.reserve(raw.size());
          for (int oz = 0; oz < rh; ++oz)
            for (int ox = 0; ox < rw; ++ox)
              chunks.push_back(decode_raw(
                  raw[static_cast<size_t>(oz * rw + ox)], rx0 + ox, rz0 + oz));
        } else {
          const int count = rw * rh;
          std::vector<DecodedChunk> decoded(static_cast<size_t>(count));
          std::atomic<int> next{0};
          const auto worker = [&]() {
            for (;;) {
              if (cancel_flag->load(std::memory_order_relaxed))
                return;
              const int index = next.fetch_add(1, std::memory_order_relaxed);
              if (index >= count)
                return;
              const int ox = index % rw;
              const int oz = index / rw;
              decoded[static_cast<size_t>(index)] =
                  generate(*generator_copy, dim, rx0 + ox, rz0 + oz);
            }
          };
          const unsigned hardware = std::thread::hardware_concurrency();
          const unsigned workers = std::max(1u, std::min(4u, hardware == 0 ? 4u : hardware));
          if (workers == 1) {
            worker();
          } else {
            std::vector<std::thread> threads;
            threads.reserve(workers);
            for (unsigned i = 0; i < workers; ++i)
              threads.emplace_back(worker);
            for (std::thread& thread : threads)
              thread.join();
          }
          if (cancel_flag->load(std::memory_order_relaxed))
            return chunks;
          chunks = std::move(decoded);
        }
        return chunks;
      });
  return ready;
}
bool LocalWorld::change(int x, int y, int z, int id) {
  if (!ready || !world::block_state_by_id(id) || x < -limit || x > limit || z < -limit || z > limit)
    return false;
  if (id && player.x + kPlayerHalfWidth > x && player.x - kPlayerHalfWidth < x + 1 &&
      player.z + kPlayerHalfWidth > z && player.z - kPlayerHalfWidth < z + 1 &&
      player.y + kPlayerHeight > y && player.y < y + 1)
    return false;
  if (!store.set_state(x, y, z, id))
    return false;
  data.visits[dimension()].edits[{x >> 4, z >> 4}][{x, y, z}] = id;
  invalidate(x >> 4, z >> 4);
  return true;
}

bool LocalWorld::container_open() const {
  return container_window_.open();
}

ContainerWindow& LocalWorld::container() {
  return container_window_;
}

const ContainerWindow& LocalWorld::container() const {
  return container_window_;
}

void LocalWorld::set_player_inventory(PlayerInventory* inventory) {
  player_inventory_ = inventory;
  if (inventory != nullptr && container_window_.open())
    sync_container_window();
}

std::shared_ptr<world::BlockContainer> LocalWorld::container_at(int x, int y, int z) {
  auto state = world::block_state_by_id(store.id_at(x, y, z));
  if (!state)
    return nullptr;
  auto spec = world::container_spec_for_block(state->name);
  if (!spec)
    return nullptr;
  world::BlockPosKey pos{x, y, z};
  std::vector<world::BlockPosKey> parts{pos};
  if (world::is_double_block(state->name) && !world::chest_type_is(state->properties, "single")) {
    auto partner = world::chest_partner_pos(pos, state->properties);
    if (partner) {
      auto other_state = world::block_state_by_id(store.id_at(partner->x, partner->y, partner->z));
      if (other_state && other_state->name == state->name) {
        const std::string my_type = world::chest_type_is(state->properties, "left") ? "left" : "right";
        const std::string want = my_type == "left" ? "right" : "left";
        if (world::chest_type_is(other_state->properties, want)) {
          const std::string facing = world::chest_facing(state->properties);
          if (!facing.empty() && world::chest_facing(other_state->properties) == facing) {
            if (my_type == "right")
              parts = {pos, *partner};
            else
              parts = {*partner, pos};
          }
        }
      }
    }
  }
  auto it = containers_.find(pos);
  if (it != containers_.end() && it->second->parts == parts)
    return it->second;
  std::shared_ptr<world::BlockContainer> existing = it != containers_.end() ? it->second : nullptr;
  auto container = std::make_shared<world::BlockContainer>(std::string(state->name), *spec, parts);
  for (size_t i = 0; i < parts.size(); ++i) {
    std::vector<world::ItemStack> items;
    auto sit = data.visits[dimension()].container_items.find(parts[i]);
    if (sit != data.visits[dimension()].container_items.end()) {
      items.reserve(sit->second.size());
      for (const ItemStack& stack : sit->second)
        items.push_back(to_world_item(stack));
    } else {
      auto cit = containers_.find(parts[i]);
      if (cit != containers_.end() && cit->second->total_slots() == spec->slots)
        items = cit->second->inventory.slots();
    }
    if (items.size() < static_cast<size_t>(spec->slots))
      items.resize(static_cast<size_t>(spec->slots));
    const int base = static_cast<int>(i) * spec->slots;
    for (int s = 0; s < spec->slots; ++s)
      container->inventory.set(base + s, items[static_cast<size_t>(s)]);
  }
  auto dit = data.visits[dimension()].container_data.find(parts.empty() ? pos : parts.front());
  if (dit != data.visits[dimension()].container_data.end()) {
    if (container->is_cooking() && dit->second.size() >= 4) {
      container->furnace.lit_time_remaining = dit->second[0];
      container->furnace.lit_total_time = dit->second[1];
      container->furnace.cooking_timer = dit->second[2];
      container->furnace.cooking_total_time = dit->second[3];
    } else if (container->is_brewing() && dit->second.size() >= 2) {
      container->brewing.brew_time = dit->second[0];
      container->brewing.fuel = dit->second[1];
    } else if (container->spec.menu_id == 24 && dit->second.size() >= 1) {
      container->spec = container->spec;
    }
  }
  if (existing)
    for (const world::BlockPosKey& p : existing->parts) {
      auto cit = containers_.find(p);
      if (cit != containers_.end() && cit->second.get() == existing.get())
        containers_.erase(cit);
    }
  for (const world::BlockPosKey& p : parts)
    containers_[p] = container;
  return container;
}

bool LocalWorld::open_container_at(int x, int y, int z) {
  auto container = container_at(x, y, z);
  if (!container)
    return false;
  if (container_window_.open())
    close_container();
  container_window_.clear();
  container_window_.window = next_container_window_id_;
  next_container_window_id_ = next_container_window_id_ % 100 + 1;
  container_window_.menu_type = container->menu_id();
  container_window_.title = container->spec.title;
  container_window_.slots.resize(static_cast<size_t>(container->total_slots() + 36));
  for (int i = 0; i < container->total_slots(); ++i)
    container_window_.slots[static_cast<size_t>(i)] = to_client_item(container->inventory.get(i));
  if (player_inventory_ != nullptr) {
    for (int i = 0; i < 36; ++i)
      container_window_.slots[static_cast<size_t>(container->total_slots() + i)] =
          player_inventory_->slots[i < 27 ? 9 + i : i - 27 + 36];
    // PlayerInventory slots order: 0 result,1-4 craft,5-8 armor,9-35 main,36-44 hotbar.
    // Container windows use main 27 then hotbar 9, matching multiplayer.
  }
  container_window_.carried = ItemStack{};
  container_window_.data.clear();
  if (container->is_cooking()) {
    container_window_.data = {container->furnace.lit_time_remaining,
                             container->furnace.lit_total_time,
                             container->furnace.cooking_timer,
                             container->furnace.cooking_total_time};
  } else if (container->is_brewing()) {
    container_window_.data = {container->brewing.brew_time, container->brewing.fuel};
  } else if (container->spec.menu_id == 24) {
    container_window_.data = {0};
  }
  container_window_.slots_reported = static_cast<int>(container_window_.slots.size());
  container_window_.updates = 0;
  open_container_pos_ = container->parts.empty() ? world::BlockPosKey{x, y, z} : container->parts.front();
  // Store opened container pointer by ensuring map contains it (container_at did).
  return true;
}

void LocalWorld::close_container() {
  if (!container_window_.open())
    return;
  write_back_container();
  container_window_.clear();
  open_container_pos_.reset();
}

void LocalWorld::sync_container_window() {
  if (!container_window_.open() || player_inventory_ == nullptr)
    return;
  const int own = static_cast<int>(container_window_.slots.size()) - 36;
  for (int i = 0; i < 36 && own + i < static_cast<int>(container_window_.slots.size()); ++i)
    container_window_.slots[static_cast<size_t>(own + i)] =
        player_inventory_->slots[i < 27 ? 9 + i : i - 27 + 36];
}

void LocalWorld::write_back_container() {
  if (!container_window_.open() || !open_container_pos_)
    return;
  auto it = containers_.find(*open_container_pos_);
  if (it == containers_.end())
    return;
  auto& c = *it->second;
  const int own = c.total_slots();
  for (int i = 0; i < own && i < static_cast<int>(container_window_.slots.size()); ++i)
    c.inventory.set(i, to_world_item(container_window_.slots[static_cast<size_t>(i)]));
  if (player_inventory_ != nullptr) {
    for (int i = 0; i < 36; ++i)
      player_inventory_->slots[i < 27 ? 9 + i : i - 27 + 36] =
          container_window_.slots[static_cast<size_t>(own + i)];
  }
  if (c.is_cooking() && container_window_.data.size() >= 4) {
    c.furnace.lit_time_remaining = container_window_.data[0];
    c.furnace.lit_total_time = container_window_.data[1];
    c.furnace.cooking_timer = container_window_.data[2];
    c.furnace.cooking_total_time = container_window_.data[3];
  } else if (c.is_brewing() && container_window_.data.size() >= 2) {
    c.brewing.brew_time = container_window_.data[0];
    c.brewing.fuel = container_window_.data[1];
  }
}

static bool move_stack_into_range(std::vector<ItemStack>& slots, int first, int count, ItemStack* source) {
  if (source == nullptr || source->empty() || count <= 0)
    return false;
  bool changed = false;
  const int limit = stack_limit(source->item);
  for (int slot = first; slot < first + count && source->count > 0; ++slot) {
    if (slots[static_cast<size_t>(slot)].empty()) {
      slots[static_cast<size_t>(slot)] = *source;
      *source = ItemStack{};
      changed = true;
      break;
    }
    if (slots[static_cast<size_t>(slot)].item == source->item) {
      int moved = std::min(source->count, std::max(0, limit - slots[static_cast<size_t>(slot)].count));
      if (moved > 0) {
        slots[static_cast<size_t>(slot)].count += moved;
        source->count -= moved;
        if (source->count <= 0)
          *source = ItemStack{};
        changed = true;
      }
    }
  }
  if (!source->empty()) {
    for (int slot = first; slot < first + count && source->count > 0; ++slot) {
      if (slots[static_cast<size_t>(slot)].empty()) {
        int moved = std::min(source->count, limit);
        if (moved <= 0)
          break;
        slots[static_cast<size_t>(slot)].item = source->item;
        slots[static_cast<size_t>(slot)].count = moved;
        source->count -= moved;
        if (source->count <= 0)
          *source = ItemStack{};
        changed = true;
      }
    }
  }
  return changed;
}

bool LocalWorld::click_container_slot(int slot, int button, int click_type) {
  if (!container_window_.open())
    return false;
  if (button != 0 && button != 1 && click_type != 2)
    return false;
  sync_container_window();
  const int total = static_cast<int>(container_window_.slots.size());
  const int own = total - 36;
  bool changed = false;
  ItemStack& cursor = container_window_.carried;
  if (slot == -1) {
    if (click_type == 0 && button == 0 && !cursor.empty()) {
      cursor = ItemStack{};
      changed = true;
    }
  } else if (slot >= 0 && slot < total) {
    ItemStack& target = container_window_.slots[static_cast<size_t>(slot)];
    if (click_type == 1) { // quick move
      if (!target.empty()) {
        ItemStack source = target;
        target = ItemStack{};
        bool moved = false;
        if (slot < own) {
          // container -> player main then hotbar
          moved = move_stack_into_range(container_window_.slots, own + 9, 27, &source) ||
                  move_stack_into_range(container_window_.slots, own + 36, 9, &source);
        } else {
          // player -> container
          moved = move_stack_into_range(container_window_.slots, 0, own, &source);
        }
        if (moved)
          changed = true;
        else
          target = source;
      }
    } else if (click_type == 2) { // swap
      const int hotbar_slot = button;
      if (hotbar_slot >= 0 && hotbar_slot < 9 && slot != own + 27 + hotbar_slot) {
        ItemStack& hotbar = container_window_.slots[static_cast<size_t>(own + 27 + hotbar_slot)];
        if (hotbar.empty() || target.empty() || hotbar.item == target.item) {
          // accept any item in container/player slots
          std::swap(target, hotbar);
          changed = true;
        }
      }
    } else if (button == 0) {
      if (cursor.empty()) {
        if (!target.empty()) {
          cursor = target;
          target = ItemStack{};
          changed = true;
        }
      } else if (target.empty()) {
        if (slot < own || slot >= own) { // all slots accept
          int moved = std::min(cursor.count, stack_limit(cursor.item));
          target.item = cursor.item;
          target.count = moved;
          cursor.count -= moved;
          if (cursor.count <= 0)
            cursor = ItemStack{};
          changed = true;
        }
      } else if (target.item == cursor.item) {
        int limit = stack_limit(cursor.item);
        int moved = std::min(cursor.count, std::max(0, limit - target.count));
        if (moved > 0) {
          target.count += moved;
          cursor.count -= moved;
          if (cursor.count <= 0)
            cursor = ItemStack{};
          changed = true;
        }
      } else {
        std::swap(target, cursor);
        changed = true;
      }
    } else if (button == 1) {
      if (cursor.empty()) {
        if (!target.empty()) {
          int half = (target.count + 1) / 2;
          cursor = target;
          cursor.count = half;
          target.count -= half;
          if (target.count <= 0)
            target = ItemStack{};
          changed = true;
        }
      } else {
        if (target.empty()) {
          int moved = std::min(cursor.count, 1);
          if (moved > 0) {
            target.item = cursor.item;
            target.count = moved;
            cursor.count -= moved;
            if (cursor.count <= 0)
              cursor = ItemStack{};
            changed = true;
          }
        } else if (target.item == cursor.item && target.count < stack_limit(cursor.item)) {
          target.count += 1;
          cursor.count -= 1;
          if (cursor.count <= 0)
            cursor = ItemStack{};
          changed = true;
        } else if (target.item != cursor.item) {
          std::swap(target, cursor);
          changed = true;
        }
      }
    }
  }
  if (changed) {
    write_back_container();
    container_window_.updates++;
  }
  return changed;
}

void LocalWorld::tick_containers() {
  for (auto& [pos, c] : containers_) {
    if (c->is_cooking()) {
      world::RecipeKind kind = world::cooking_kind_for_block(c->block);
      world::tick_furnace(kind, c->furnace, c->inventory);
    } else if (c->is_brewing()) {
      world::tick_brewing(c->brewing, c->inventory);
    }
  }
  if (container_window_.open() && open_container_pos_) {
    auto it = containers_.find(*open_container_pos_);
    if (it != containers_.end()) {
      auto& c = *it->second;
      if (c.is_cooking())
        container_window_.data = {c.furnace.lit_time_remaining, c.furnace.lit_total_time,
                                 c.furnace.cooking_timer, c.furnace.cooking_total_time};
      else if (c.is_brewing())
        container_window_.data = {c.brewing.brew_time, c.brewing.fuel};
    }
  }
}

void LocalWorld::load_containers(int dimension) {
  (void)dimension;
  containers_.clear();
  // Containers are reconstructed lazily in container_at() from the saved item
  // maps; keep them in LocalSave only.
}

void LocalWorld::remember_containers() {
  auto& v = data.visits[dimension()];
  v.container_blocks.clear();
  v.container_items.clear();
  v.container_data.clear();
  std::set<const world::BlockContainer*> seen;
  for (auto& [pos, c] : containers_) {
    if (!c || seen.count(c.get()))
      continue;
    seen.insert(c.get());
    const auto& anchor = c->parts.empty() ? pos : c->parts.front();
    v.container_blocks[anchor] = c->block;
    for (size_t i = 0; i < c->parts.size(); ++i) {
      auto pit = c->part_items(static_cast<int>(i));
      std::vector<ItemStack> converted;
      for (const world::ItemStack& stack : pit)
        converted.push_back(to_client_item(stack));
      v.container_items[c->parts[i]] = std::move(converted);
    }
    if (c->is_cooking())
      v.container_data[anchor] = {c->furnace.lit_time_remaining, c->furnace.lit_total_time,
                                 c->furnace.cooking_timer, c->furnace.cooking_total_time};
    else if (c->is_brewing())
      v.container_data[anchor] = {c->brewing.brew_time, c->brewing.fuel};
    else if (c->spec.menu_id == 24)
      v.container_data[anchor] = {0};
  }
}

void LocalWorld::move(PlayerInput input, bool down, double dt) {
  if (!ready || searching())
    return;
  const auto shape = [&](int x, int y, int z) {
    if (!store.find(x >> 4, z >> 4) || x < -limit || x >= limit || z < -limit || z >= limit) {
      BlockShape wall;
      wall.count = 1;
      return wall;
    }
    return block_shape_at(store, x, y, z);
  };
  if (flying) {
    const double a = player.yaw * 3.141592653589793 / 180.;
    double f = input.forward - input.back, r = input.right - input.left;
    const double speed = dt * (input.sprint ? 32 : 10) / std::max(1., std::hypot(f, r));
    double x = player.x - speed * (std::sin(a) * f + std::cos(a) * r),
           z = player.z + speed * (std::cos(a) * f - std::sin(a) * r);
    if (std::abs(x) < limit && std::abs(z) < limit && store.find(block(x) >> 4, block(z) >> 4)) {
      player.x = x;
      player.z = z;
    }
    const double ceiling = dimension() == 1 ? 126.0 : dimension() == 2 ? 256.0 : 320.0;
    player.y = std::clamp(player.y + dt * 10 * (input.jump - down),
                          dimension() == 0 ? -63.0 : 1.0, ceiling);
    player.vx = player.vy = player.vz = 0;
    player.on_ground = false;
  } else {
    if (input.jump) {
      auto state =
          world::block_state_by_id(store.id_at(block(player.x), block(player.y), block(player.z)));
      if (state && state->name == "minecraft:water")
        player.vy = 5;
    }
    step_player(&player, input, dt, shape);
    if (player.y < -75)
      travel(dimension(), true);
  }
}
} // namespace mc::client
