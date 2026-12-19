// SPDX-License-Identifier: GPL-3.0-or-later
#include "world/installed_templates.h"
#include "content/installed_jar.h"
#include "world/nbt.h"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <type_traits>

namespace mc::world {
namespace {
// These registry indices, sizes and palette counts match the 26.3 and 26.2
// template layouts. Require both the installed profile and the jar that
// supplied this metadata.
const content::InstalledJar* source() {
  static const auto jar = []() -> std::unique_ptr<content::InstalledJar> {
    struct Candidate {
      const char* version;
      const char* sha1;
    };
    // Prefer the installed 26.3 jar (the client's version); the 997 piece and
    // fossil layouts are identical to the 26.2 tables, with only the palette
    // key spelling and one corrected jigsaw final_state. Keep 26.2 as a
    // verified fallback for 26.2-only installs.
    static constexpr Candidate kCandidates[] = {
        {"26.3", "e877b6a07acd633fb3bb475002175cec036e7b87"},
        {"26.2", "2dc72797acbc1b63fc16a11c4ac393605f453754"},
    };
    std::string error;
    for (const auto& root : content::game_roots()) {
      for (const Candidate& candidate : kCandidates) {
        auto reader = std::make_unique<content::InstalledJar>();
        const auto path = root / "versions" / candidate.version /
                          (std::string(candidate.version) + ".jar");
        if (reader->open(path, &error, candidate.sha1))
          return reader;
      }
    }
    std::fprintf(stderr, "PlusMC: template structures and fossils unavailable. Install Minecraft "
                         "26.2 or 26.3, or set PLUSMC_MINECRAFT_DIR.\n");
    return nullptr;
  }();
  return jar.get();
}

using nbt::Value;
const Value& field(const Value& v, std::string_view key) {
  if (auto* value = nbt::child(v, key))
    return *value;
  static const Value empty;
  return empty;
}

// 26.2 structure palettes spell an entry `Name`/`Properties`; 26.3's compact
// palette uses `id`/`properties`. Read either so both installed formats decode.
const Value& palette_field(const Value& entry, const char* old_key, const char* new_key) {
  if (auto* value = nbt::child(entry, old_key))
    return *value;
  return field(entry, new_key);
}

// Four 2 MiB gzip decode buffers retained for reuse across template decodes;
// released buffers beyond the cap are freed instead of accumulating.
constexpr std::size_t kDecodeBufferBytes = 2 * 1024 * 1024;
constexpr std::size_t kDecodePoolMax = 4;
struct DecodeBufferPool {
  std::mutex mu;
  std::vector<std::unique_ptr<std::uint8_t[]>> free;
};
DecodeBufferPool& decode_pool() {
  static DecodeBufferPool pool;
  return pool;
}
std::unique_ptr<std::uint8_t[]> acquire_decode_buffer() {
  DecodeBufferPool& pool = decode_pool();
  std::lock_guard<std::mutex> lock(pool.mu);
  if (!pool.free.empty()) {
    auto buffer = std::move(pool.free.back());
    pool.free.pop_back();
    return buffer;
  }
  return std::make_unique<std::uint8_t[]>(kDecodeBufferBytes);
}
void release_decode_buffer(std::unique_ptr<std::uint8_t[]> buffer) {
  DecodeBufferPool& pool = decode_pool();
  std::lock_guard<std::mutex> lock(pool.mu);
  if (pool.free.size() < kDecodePoolMax)
    pool.free.push_back(std::move(buffer));
}

Value read_template(const char* name) {
  std::string path = "data/minecraft/structure/";
  path += std::string_view(name).substr(10);
  path += ".nbt";
  std::vector<uint8_t> gzip;
  if (!source()->read(path, &gzip))
    throw std::runtime_error("missing installed template");
  auto buffer = acquire_decode_buffer();
  struct PoolGuard {
    std::unique_ptr<std::uint8_t[]> buffer;
    ~PoolGuard() {
      if (buffer)
        release_decode_buffer(std::move(buffer));
    }
  } guard{std::move(buffer)};
  z_stream stream{};
  stream.next_in = gzip.data();
  stream.avail_in = static_cast<uInt>(gzip.size());
  stream.next_out = guard.buffer.get();
  stream.avail_out = static_cast<uInt>(kDecodeBufferBytes);
  if (inflateInit2(&stream, MAX_WBITS + 16) != Z_OK)
    throw std::runtime_error("gzip initialization failed");
  const int result = inflate(&stream, Z_FINISH);
  const auto length = stream.total_out;
  inflateEnd(&stream);
  if (result != Z_STREAM_END || length > kDecodeBufferBytes)
    throw std::runtime_error("invalid template gzip");
  auto root = nbt::parse(guard.buffer.get(), length);
  if (!root)
    throw std::runtime_error("invalid template NBT");
  return std::move(*root);
}

template <size_t N> uint16_t id(const char* const (&names)[N], std::string_view name) {
  for (size_t i = 0; i < N; ++i)
    if (name == names[i])
      return static_cast<uint16_t>(i);
  throw std::runtime_error("unknown template identifier");
}

template <size_t N>
std::vector<uint16_t> palette(const Value& entries, const WgState (&states)[N]) {
  std::vector<uint16_t> result;
  for (const auto& entry : entries.items) {
    std::vector<std::string> props;
    for (const auto& [key, value] : palette_field(entry, "Properties", "properties").fields)
      props.push_back(key + "=" + value.s);
    std::sort(props.begin(), props.end());
    std::string suffix;
    for (const auto& prop : props) {
      if (!suffix.empty())
        suffix += ',';
      suffix += prop;
    }
    const auto& name = palette_field(entry, "Name", "id").s;
    const auto* state = std::find_if(std::begin(states), std::end(states), [&](const auto& s) {
      return s.name == name && s.properties == suffix;
    });
    if (state == std::end(states))
      throw std::runtime_error("unknown template block state");
    result.push_back(static_cast<uint16_t>(state - states));
  }
  return result;
}

template <typename Block> Block block_at(const Value& entry) {
  const auto& pos = field(entry, "pos").items;
  Block b{};
  b.x = static_cast<int16_t>(pos.at(0).i);
  b.y = static_cast<int16_t>(pos.at(1).i);
  b.z = static_cast<int16_t>(pos.at(2).i);
  b.state = static_cast<uint16_t>(field(entry, "state").i);
  return b;
}

PieceLayout decode(const WgPieceTemplate& t) {
  // The ancient-city pool has one intentionally empty reference with no NBT entry.
  if (t.palette_count == 0 && t.block_count == 0 && t.jigsaw_count == 0)
    return {};
  const auto root = read_template(t.name);
  PieceLayout layout;
  const auto& rows = field(root, "palettes").items;
  if (rows.empty())
    layout.palettes.push_back(palette(field(root, "palette"), kWgPieceStates));
  for (const auto& row : rows)
    layout.palettes.push_back(palette(row, kWgPieceStates));
  if (layout.palettes.size() != t.palette_count)
    throw std::runtime_error("palette count mismatch");
  const size_t width = layout.palettes.at(0).size();
  for (const auto& row : layout.palettes)
    if (row.size() != width)
      throw std::runtime_error("palette width mismatch");
  layout.blocks.reserve(t.block_count);
  for (const auto& entry : field(root, "blocks").items) {
    auto b = block_at<WgPieceBlock>(entry);
    if (b.state >= width)
      throw std::runtime_error("invalid palette index");
    const auto& data = field(entry, "nbt");
    const auto& marker = field(data, "metadata").s;
    if (!marker.empty())
      b.marker = static_cast<uint8_t>(1 + id(kWgPieceMarkers, marker));
    const auto& loot = field(data, "LootTable").s;
    b.loot_table = loot.empty() ? 0xffff : id(kWgPieceLootTables, loot);
    layout.blocks.push_back(b);
    if (field(data, "id").s != "minecraft:jigsaw")
      continue;
    const auto& row = rows.empty() ? field(root, "palette") : rows.front();
    const auto& entry_palette = row.items.at(b.state);
    const auto& orientation =
        field(palette_field(entry_palette, "Properties", "properties"), "orientation").s;
    const auto split = orientation.find('_');
    static constexpr const char* directions[] = {"down", "up", "north", "south", "west", "east"};
    WgPieceJigsaw j{};
    j.x = b.x;
    j.y = b.y;
    j.z = b.z;
    j.front = static_cast<uint8_t>(id(directions, orientation.substr(0, split)));
    j.top = static_cast<uint8_t>(id(directions, orientation.substr(split + 1)));
    j.joint = field(data, "joint").s == "aligned";
    j.name = id(kWgJigsawStringTable, field(data, "name").s);
    j.target = id(kWgJigsawStringTable, field(data, "target").s);
    j.pool = id(kWgJigsawStringTable, field(data, "pool").s);
    std::string final_state = field(data, "final_state").s;
    if (final_state.empty())
      final_state = "minecraft:air";
    // 26.2 shipped savanna_lamp_post_01 with a stray trailing ']' in this
    // final state; 26.3 corrected it. Normalise the 26.2 spelling to the
    // corrected table entry so both jars decode to the same valid state.
    if (final_state.size() >= 2 && final_state.ends_with("]]"))
      final_state.pop_back();
    const uint16_t final_state_index = id(kWgJigsawFinalStates, final_state);
    j.final_state = final_state_index;
    j.placement_priority = static_cast<int16_t>(field(data, "placement_priority").i);
    j.selection_priority = static_cast<int16_t>(field(data, "selection_priority").i);
    layout.connectors.push_back(j);
  }
  if (layout.blocks.size() != t.block_count || layout.connectors.size() != t.jigsaw_count)
    throw std::runtime_error("template size mismatch");
  return layout;
}

std::vector<WgFossilBlock> decode(const WgFossilTemplate& t) {
  const auto root = read_template(t.name);
  const auto states = palette(field(root, "palette"), kWgFossilStates);
  std::vector<WgFossilBlock> result;
  result.reserve(t.block_count);
  for (const auto& entry : field(root, "blocks").items) {
    auto b = block_at<WgFossilBlock>(entry);
    b.state = states.at(b.state);
    result.push_back(b);
  }
  if (result.size() != t.block_count)
    throw std::runtime_error("fossil size mismatch");
  return result;
}

std::size_t layout_bytes(const PieceLayout& layout) {
  std::size_t bytes = sizeof(PieceLayout);
  bytes += layout.blocks.capacity() * sizeof(WgPieceBlock);
  bytes += layout.connectors.capacity() * sizeof(WgPieceJigsaw);
  bytes += layout.palettes.capacity() * sizeof(std::vector<uint16_t>);
  for (const auto& row : layout.palettes)
    bytes += row.capacity() * sizeof(uint16_t);
  return bytes;
}

std::size_t layout_bytes(const std::vector<WgFossilBlock>& layout) {
  return sizeof(std::vector<WgFossilBlock>) + layout.capacity() * sizeof(WgFossilBlock);
}

// One bounded LRU shared by piece layouts and fossils. Entries hold typed
// shared pointers so an evicted template stays alive for any caller already
// holding it; an entry that does not fit the budget is returned but not cached.
struct CacheKey {
  bool fossil = false;
  std::size_t index = 0;
  bool operator<(const CacheKey& other) const {
    if (fossil != other.fossil)
      return fossil < other.fossil;
    return index < other.index;
  }
};

struct CacheEntry {
  CacheKey key;
  std::size_t bytes = 0;
  PieceLayoutPtr piece;
  FossilLayoutPtr fossil;
};

struct TemplateCache {
  std::mutex mu;
  std::condition_variable cv;
  std::size_t budget = 4 * 1024 * 1024;
  std::size_t used = 0;
  std::uint64_t hits = 0;
  std::uint64_t misses = 0;
  std::uint64_t evictions = 0;
  std::list<CacheEntry> lru; // newest at front
  std::map<CacheKey, std::list<CacheEntry>::iterator> index;

  struct Flight {
    bool done = false;
    PieceLayoutPtr piece;
    FossilLayoutPtr fossil;
  };
  std::map<CacheKey, std::shared_ptr<Flight>> pending;
};

TemplateCache& cache() {
  static TemplateCache instance;
  return instance;
}

PieceLayoutPtr empty_piece() {
  static const PieceLayoutPtr empty = std::make_shared<const PieceLayout>();
  return empty;
}
FossilLayoutPtr empty_fossil() {
  static const FossilLayoutPtr empty =
      std::make_shared<const std::vector<WgFossilBlock>>();
  return empty;
}

void erase_entry_locked(TemplateCache& c, std::list<CacheEntry>::iterator it) {
  c.used -= it->bytes;
  c.index.erase(it->key);
  c.lru.erase(it);
  ++c.evictions;
}

void fill_stats(TemplateCache& c, InstalledTemplateCacheStats* out) {
  std::lock_guard<std::mutex> lock(c.mu);
  out->budget_bytes = c.budget;
  out->used_bytes = c.used;
  out->entries = c.lru.size();
  out->hits = c.hits;
  out->misses = c.misses;
  out->evictions = c.evictions;
  out->budget = c.budget;
  out->used = c.used;
}

template <typename T, size_t N>
std::size_t registry_index(const T& t, const T (&registry)[N]) {
  const auto* match =
      std::lower_bound(std::begin(registry), std::end(registry), t.block_offset,
                       [](const T& row, uint32_t offset) { return row.block_offset < offset; });
  if (match == std::end(registry) || match->block_offset != t.block_offset)
    return N;
  return static_cast<std::size_t>(match - registry);
}

// Look up or decode one template with cross-thread in-flight deduplication.
template <typename T, typename DecodeFn>
std::shared_ptr<const T> lookup_cached(const CacheKey& key, DecodeFn&& decode_fn) {
  TemplateCache& c = cache();
  const auto from_entry = [](const CacheEntry& entry) -> std::shared_ptr<const T> {
    if constexpr (std::is_same_v<T, PieceLayout>)
      return entry.piece;
    else
      return entry.fossil;
  };
  const auto from_flight = [](const TemplateCache::Flight& flight) -> std::shared_ptr<const T> {
    if constexpr (std::is_same_v<T, PieceLayout>)
      return flight.piece;
    else
      return flight.fossil;
  };
  const auto empty_value = []() -> std::shared_ptr<const T> {
    if constexpr (std::is_same_v<T, PieceLayout>)
      return empty_piece();
    else
      return empty_fossil();
  };
  std::unique_lock<std::mutex> lock(c.mu);
  const auto cached = c.index.find(key);
  if (cached != c.index.end()) {
    c.lru.splice(c.lru.begin(), c.lru, cached->second);
    ++c.hits;
    return from_entry(*cached->second);
  }
  std::shared_ptr<TemplateCache::Flight> flight;
  const auto pending = c.pending.find(key);
  if (pending != c.pending.end()) {
    flight = pending->second;
    c.cv.wait(lock, [&]() { return flight->done; });
    ++c.hits;
    return from_flight(*flight);
  }
  flight = std::make_shared<TemplateCache::Flight>();
  c.pending.emplace(key, flight);
  lock.unlock();

  std::shared_ptr<const T> result;
  try {
    auto decoded = decode_fn();
    result = std::make_shared<const T>(std::move(decoded));
  } catch (const std::exception& e) {
    std::fprintf(stderr, "PlusMC: cannot load installed template (%s)\n", e.what());
    result = empty_value();
  } catch (...) {
    std::fprintf(stderr, "PlusMC: cannot load installed template (unknown error)\n");
    result = empty_value();
  }

  lock.lock();
  const auto still_pending = c.pending.find(key);
  if (still_pending != c.pending.end()) {
    if constexpr (std::is_same_v<T, PieceLayout>)
      flight->piece = result;
    else
      flight->fossil = result;
    flight->done = true;
    c.pending.erase(still_pending);
    c.cv.notify_all();
  }
  ++c.misses;
  std::size_t bytes = 0;
  if constexpr (std::is_same_v<T, PieceLayout>)
    bytes = layout_bytes(*result);
  else
    bytes = layout_bytes(*result);
  const auto existing = c.index.find(key);
  if (existing != c.index.end()) {
    c.used -= existing->second->bytes;
    c.lru.erase(existing->second);
    c.index.erase(existing);
  }
  if (bytes <= c.budget) {
    while (!c.lru.empty() && c.used + bytes > c.budget)
      erase_entry_locked(c, std::prev(c.lru.end()));
    CacheEntry entry;
    entry.key = key;
    entry.bytes = bytes;
    if constexpr (std::is_same_v<T, PieceLayout>)
      entry.piece = result;
    else
      entry.fossil = result;
    c.lru.push_front(std::move(entry));
    c.index[key] = c.lru.begin();
    c.used += bytes;
  }
  return result;
}

} // namespace

bool installed_templates_available() {
  return source() != nullptr;
}

PieceLayoutPtr installed_piece(const WgPieceTemplate& t) {
  if (!source())
    return empty_piece();
  const std::size_t index = registry_index(t, kWgPieceTemplates);
  if (index >= std::size(kWgPieceTemplates))
    return empty_piece();
  const CacheKey key{false, index};
  return lookup_cached<PieceLayout>(
      key, [&]() { return decode(kWgPieceTemplates[index]); });
}

FossilLayoutPtr installed_fossil(const WgFossilTemplate& t) {
  if (!source())
    return empty_fossil();
  const std::size_t index = registry_index(t, kWgFossilTemplates);
  if (index >= std::size(kWgFossilTemplates))
    return empty_fossil();
  const CacheKey key{true, index};
  return lookup_cached<std::vector<WgFossilBlock>>(
      key, [&]() { return decode(kWgFossilTemplates[index]); });
}

InstalledTemplateCacheStats installed_template_cache_stats() {
  InstalledTemplateCacheStats out;
  fill_stats(cache(), &out);
  return out;
}

void installed_template_cache_clear_for_test() {
  TemplateCache& c = cache();
  std::lock_guard<std::mutex> lock(c.mu);
  c.lru.clear();
  c.index.clear();
  c.used = 0;
  c.hits = 0;
  c.misses = 0;
  c.evictions = 0;
}

void installed_template_cache_set_budget_for_test(std::size_t bytes) {
  TemplateCache& c = cache();
  std::lock_guard<std::mutex> lock(c.mu);
  c.budget = bytes;
  while (!c.lru.empty() && c.used > c.budget)
    erase_entry_locked(c, std::prev(c.lru.end()));
}

} // namespace mc::world
