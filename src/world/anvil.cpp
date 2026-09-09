// SPDX-License-Identifier: GPL-3.0-or-later
#include "world/anvil.h"

#include <zlib.h>

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <list>
#include <map>
#include <mutex>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/log.h"
#include "world/nbt.h"

namespace mc::world {

namespace {

// Region geometry: 32x32 chunks per region; header entry for (lx, lz) lives
// at byte (lz * 32 + lx) * 4; data sectors start after the 4 KiB header.
constexpr int kRegionSize = 32;
constexpr int kMaxRecordBytes = 4 * 1024 * 1024;  // far beyond any real record
// Upper bound on decompressed chunk NBT (defense in depth against malicious region files).
constexpr size_t kMaxDecompressedBytes = 16 * 1024 * 1024;

int floor_div(int a, int b) {
  int q = a / b;
  if ((a % b != 0) && ((a < 0) != (b < 0)))
    --q;
  return q;
}

// Decompresses one region record payload. Handles zlib (id 2), gzip (id 1)
// and raw (id 3); returns false on a corrupt stream. windowBits 15+32 lets
// zlib auto-detect both zlib and gzip headers.
bool inflate_payload(uint8_t compression, const uint8_t* in, size_t in_len,
                     std::vector<uint8_t>* out) {
  if (compression == 3) {
    out->assign(in, in + in_len);
    return true;
  }
  if (compression != 1 && compression != 2)
    return false;
  z_stream zs{};
  if (inflateInit2(&zs, 15 + 32) != Z_OK)
    return false;
  zs.next_in = const_cast<uint8_t*>(in);
  zs.avail_in = static_cast<uInt>(in_len);
  std::vector<uint8_t> buf(1 << 16);
  int rc = Z_OK;
  while (rc == Z_OK) {
    zs.next_out = buf.data();
    zs.avail_out = static_cast<uInt>(buf.size());
    rc = inflate(&zs, Z_NO_FLUSH);
    const size_t produced = buf.size() - zs.avail_out;
    if (out->size() + produced > kMaxDecompressedBytes) {
      inflateEnd(&zs);
      return false;  // decompressed payload exceeds safety cap
    }
    out->insert(out->end(), buf.data(), buf.data() + produced);
  }
  inflateEnd(&zs);
  return rc == Z_STREAM_END;
}

// Parses one chunk record body (the full NBT payload) into a Chunk.
bool parse_nbt_to_chunk(const std::vector<uint8_t>& nbt, int min_section_y, int section_count,
                        Chunk* out) {
  auto root = nbt::parse(nbt.data(), nbt.size());
  if (!root)
    return false;
  return parse_chunk_nbt(*root, min_section_y, section_count, out);
}

}  // namespace

// Reads and caches a whole region file in memory (a region is at most a few
// MiB; serving from memory keeps chunk loads allocation-light). Thread
// safety is provided by the AnvilWorld mutex around all Impl state.
struct AnvilWorld::Impl {
  std::filesystem::path region_dir;
  std::optional<std::filesystem::path> world_root;  // set by open_world
  int min_section_y = 0;
  int section_count = 0;
  std::mutex mu;
  // Region coordinate -> whole-file bytes (loaded on first chunk access).
  std::map<std::pair<int, int>, std::vector<uint8_t>> regions;

  // LRU chunk cache: at most kMaxCachedChunks entries.  A miss evicts the
  // least-recently-used entry so the cache stays bounded during long sessions
  // with players exploring far from spawn.
  static constexpr size_t kMaxCachedChunks = 4096;
  using LruKey = std::pair<int, int>;
  using LruList = std::list<std::pair<LruKey, std::optional<Chunk>>>;
  LruList lru_order;                       // front = most recent
  std::map<LruKey, LruList::iterator> lru_map;

  std::optional<Chunk> load_locked(int cx, int cz) {
    const std::pair<int, int> key = std::make_pair(cx, cz);
    auto it = lru_map.find(key);
    if (it != lru_map.end()) {
      lru_order.splice(lru_order.begin(), lru_order, it->second);
      return it->second->second;
    }
    std::optional<Chunk> found = load_from_disk(cx, cz);
    lru_order.emplace_front(key, found);
    lru_map[key] = lru_order.begin();
    // Evict LRU entries when over capacity.
    while (lru_map.size() > kMaxCachedChunks) {
      auto& back = lru_order.back();
      lru_map.erase(back.first);
      lru_order.pop_back();
    }
    return found;
  }

  // Reads + parses chunk (cx, cz) without consulting the chunk cache.
  std::optional<Chunk> load_from_disk(int cx, int cz) {
    const int rx = floor_div(cx, kRegionSize);
    const int rz = floor_div(cz, kRegionSize);
    const int lx = cx - rx * kRegionSize;
    const int lz = cz - rz * kRegionSize;
    const auto rkey = std::make_pair(rx, rz);
    const std::vector<uint8_t>* file = nullptr;
    auto rit = regions.find(rkey);
    if (rit == regions.end()) {
      const std::filesystem::path path =
          region_dir / ("r." + std::to_string(rx) + "." + std::to_string(rz) + ".mca");
      std::ifstream f(path, std::ios::binary);
      if (!f) {
        // No region file for this coordinate: the chunk does not exist.
        regions.emplace(rkey, std::vector<uint8_t>());
        return std::nullopt;
      }
      std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)),
                                 std::istreambuf_iterator<char>());
      regions.emplace(rkey, std::move(bytes));
      file = &regions.find(rkey)->second;
    } else {
      file = &rit->second;
    }
    if (file->empty())
      return std::nullopt;

    // Header entry: location = sector << 8 | sector count (0 = absent).
    const size_t entry_off = static_cast<size_t>(lz * kRegionSize + lx) * 4;
    if (entry_off + 4 > file->size())
      return std::nullopt;
    const uint32_t location =
        (static_cast<uint32_t>((*file)[entry_off]) << 24) |
        (static_cast<uint32_t>((*file)[entry_off + 1]) << 16) |
        (static_cast<uint32_t>((*file)[entry_off + 2]) << 8) |
        static_cast<uint32_t>((*file)[entry_off + 3]);
    const uint32_t sector = location >> 8;
    const uint32_t count = location & 0xFF;
    if (sector == 0 || count == 0)
      return std::nullopt;
    const size_t record_off = static_cast<size_t>(sector) * 4096;
    if (record_off + 5 > file->size())
      return std::nullopt;
    const uint32_t length =
        (static_cast<uint32_t>((*file)[record_off]) << 24) |
        (static_cast<uint32_t>((*file)[record_off + 1]) << 16) |
        (static_cast<uint32_t>((*file)[record_off + 2]) << 8) |
        static_cast<uint32_t>((*file)[record_off + 3]);
    if (length < 2 || length > kMaxRecordBytes ||
        record_off + 4 + static_cast<size_t>(length) > file->size())
      return std::nullopt;
    const uint8_t compression = (*file)[record_off + 4];
    const uint8_t* payload = file->data() + record_off + 5;
    const size_t payload_len = length - 1;

    std::vector<uint8_t> nbt;
    if (!inflate_payload(compression, payload, payload_len, &nbt))
      return std::nullopt;
    Chunk chunk;
    if (!parse_nbt_to_chunk(nbt, min_section_y, section_count, &chunk))
      return std::nullopt;
    if (chunk.x != cx || chunk.z != cz)
      return std::nullopt;  // header lied (should never happen)
    return chunk;
  }
};

AnvilWorld::AnvilWorld(std::filesystem::path region_dir, int min_section_y, int section_count)
    : impl_(std::make_shared<Impl>()), region_dir_(std::move(region_dir)) {
  impl_->region_dir = region_dir_;
  impl_->min_section_y = min_section_y;
  impl_->section_count = section_count;
  min_section_y_ = min_section_y;
  section_count_ = section_count;
}

std::shared_ptr<AnvilWorld> AnvilWorld::open_world(const std::filesystem::path& world_dir,
                                                   int min_section_y, int section_count) {
  std::error_code ec;
  if (!std::filesystem::is_directory(world_dir, ec))
    return nullptr;
  // Modern 26.2 layout; fall back to the legacy root region/ folder.
  std::filesystem::path region_dir =
      world_dir / "dimensions" / "minecraft" / "overworld" / "region";
  if (!std::filesystem::is_directory(region_dir, ec))
    region_dir = world_dir / "region";
  auto world = std::shared_ptr<AnvilWorld>(
      new AnvilWorld(region_dir, min_section_y, section_count));
  world->impl_->world_root = world_dir;
  world->valid_ = true;
  return world;
}

std::shared_ptr<AnvilWorld> AnvilWorld::open_region_dir(const std::filesystem::path& region_dir,
                                                        int min_section_y, int section_count) {
  std::error_code ec;
  if (!std::filesystem::is_directory(region_dir, ec))
    return nullptr;
  auto world = std::shared_ptr<AnvilWorld>(
      new AnvilWorld(region_dir, min_section_y, section_count));
  world->valid_ = true;
  return world;
}

std::optional<Chunk> AnvilWorld::load_chunk(int cx, int cz) const {
  if (!valid_)
    return std::nullopt;
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->load_locked(cx, cz);
}

std::optional<std::reference_wrapper<Chunk>> AnvilWorld::modify_chunk(int cx, int cz) {
  if (!valid_)
    return std::nullopt;
  std::lock_guard<std::mutex> lock(impl_->mu);
  const std::pair<int, int> key = std::make_pair(cx, cz);
  auto it = impl_->lru_map.find(key);
  if (it == impl_->lru_map.end()) {
    // Load from disk first, then allow mutation.
    impl_->load_locked(cx, cz);
    it = impl_->lru_map.find(key);
    if (it == impl_->lru_map.end())
      return std::nullopt;  // absent from disk
  }
  // Touch LRU and return mutable reference to the cached chunk.
  impl_->lru_order.splice(impl_->lru_order.begin(), impl_->lru_order, it->second);
  auto& opt_chunk = it->second->second;
  if (!opt_chunk)
    return std::nullopt;
  return std::ref(*opt_chunk);
}

bool AnvilWorld::set_block_state(int cx, int cz, int x, int y, int z,
                                 const BlockStateKey& key) {
  if (!valid_) return false;
  std::lock_guard<std::mutex> lock(impl_->mu);
  const std::pair<int, int> ckey = std::make_pair(cx, cz);
  auto it = impl_->lru_map.find(ckey);
  if (it == impl_->lru_map.end()) {
    impl_->load_locked(cx, cz);
    it = impl_->lru_map.find(ckey);
    if (it == impl_->lru_map.end()) return false;
  }
  impl_->lru_order.splice(impl_->lru_order.begin(), impl_->lru_order, it->second);
  auto& opt_chunk = it->second->second;
  if (!opt_chunk) return false;
  return opt_chunk->set_block_state(x, y, z, key);
}

std::optional<std::tuple<double, double, double>> AnvilWorld::world_spawn() const {
  if (!valid_ || !impl_->world_root)
    return std::nullopt;
  const std::filesystem::path path = *impl_->world_root / "level.dat";
  std::ifstream f(path, std::ios::binary);
  if (!f)
    return std::nullopt;
  std::vector<uint8_t> raw((std::istreambuf_iterator<char>(f)),
                           std::istreambuf_iterator<char>());
  std::vector<uint8_t> nbt;
  if (!inflate_payload(2, raw.data(), raw.size(), &nbt) &&
      !inflate_payload(1, raw.data(), raw.size(), &nbt)) {
    log::warn("anvil: level.dat is not gzip/zlib NBT");
    return std::nullopt;
  }
  auto root = nbt::parse(nbt.data(), nbt.size());
  if (!root)
    return std::nullopt;
  // Level data: the world-root compound is "Data" in both layouts; older
  // worlds put spawn in Data.SpawnX/Y/Z, 26.x nests it in Data.spawn.pos
  // (int[3]) with the player's facing alongside.
  const nbt::Value* data = &*root;
  if (nbt::child(*data, "SpawnX") == nullptr && nbt::child(*data, "spawn") == nullptr) {
    const nbt::Value* inner = nbt::child(*data, "Data");
    if (inner == nullptr)
      return std::nullopt;
    data = inner;
  }
  if (const nbt::Value* spawn = nbt::child(*data, "spawn"); spawn != nullptr) {
    const nbt::Value* pc = nbt::child(*spawn, "pos");
    const auto* pos = pc ? nbt::as_ints(*pc) : nullptr;
    if (pos == nullptr || pos->size() != 3)
      return std::nullopt;
    return std::tuple<double, double, double>(
        static_cast<double>((*pos)[0]) + 0.5, static_cast<double>((*pos)[1]),
        static_cast<double>((*pos)[2]) + 0.5);
  }
  auto sx = nbt::as_int(*nbt::child(*data, "SpawnX"));
  auto sy = nbt::as_int(*nbt::child(*data, "SpawnY"));
  auto sz = nbt::as_int(*nbt::child(*data, "SpawnZ"));
  if (!sx || !sy || !sz)
    return std::nullopt;
  return std::tuple<double, double, double>(static_cast<double>(*sx) + 0.5,
                                            static_cast<double>(*sy),
                                            static_cast<double>(*sz) + 0.5);
}

std::optional<Chunk> AnvilWorld::parse_chunk_record(const uint8_t* nbt, size_t len,
                                                    int min_section_y, int section_count) {
  Chunk chunk;
  auto root = nbt::parse(nbt, len);
  if (!root)
    return std::nullopt;
  if (!parse_chunk_nbt(*root, min_section_y, section_count, &chunk))
    return std::nullopt;
  return chunk;
}

} // namespace mc::world
