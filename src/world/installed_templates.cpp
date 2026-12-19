// SPDX-License-Identifier: GPL-3.0-or-later
#include "world/installed_templates.h"
#include "content/installed_jar.h"
#include "world/nbt.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string_view>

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

Value read_template(const char* name) {
  std::string path = "data/minecraft/structure/";
  path += std::string_view(name).substr(10);
  path += ".nbt";
  std::vector<uint8_t> gzip;
  if (!source()->read(path, &gzip))
    throw std::runtime_error("missing installed template");
  std::vector<uint8_t> bytes(2 * 1024 * 1024);
  z_stream stream{};
  stream.next_in = gzip.data();
  stream.avail_in = static_cast<uInt>(gzip.size());
  stream.next_out = bytes.data();
  stream.avail_out = static_cast<uInt>(bytes.size());
  if (inflateInit2(&stream, MAX_WBITS + 16) != Z_OK)
    throw std::runtime_error("gzip initialization failed");
  const int result = inflate(&stream, Z_FINISH);
  const auto length = stream.total_out;
  inflateEnd(&stream);
  if (result != Z_STREAM_END)
    throw std::runtime_error("invalid template gzip");
  auto root = nbt::parse(bytes.data(), length);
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
  for (const auto& entry : field(root, "blocks").items) {
    auto b = block_at<WgFossilBlock>(entry);
    b.state = states.at(b.state);
    result.push_back(b);
  }
  if (result.size() != t.block_count)
    throw std::runtime_error("fossil size mismatch");
  return result;
}

// Each template is decoded at most once, even on concurrent generation threads.
template <typename T, size_t N> const auto& lookup(const T& t, const T (&registry)[N]) {
  using Layout = decltype(decode(t));
  struct Slot {
    std::once_flag once;
    Layout layout;
  };
  static std::array<Slot, N> slots;
  static const Layout empty;
  if (!source())
    return empty;
  const auto* match =
      std::lower_bound(std::begin(registry), std::end(registry), t.block_offset,
                       [](const T& row, uint32_t offset) { return row.block_offset < offset; });
  if (match == std::end(registry) || match->block_offset != t.block_offset)
    return empty;
  auto& slot = slots[match - registry];
  std::call_once(slot.once, [&] {
    try {
      slot.layout = decode(*match);
    } catch (const std::exception& e) {
      std::fprintf(stderr, "PlusMC: cannot load %s (%s)\n", match->name, e.what());
    }
  });
  return slot.layout;
}
} // namespace

bool installed_templates_available() {
  return source() != nullptr;
}
const PieceLayout& installed_piece(const WgPieceTemplate& t) {
  return lookup(t, kWgPieceTemplates);
}
const std::vector<WgFossilBlock>& installed_fossil(const WgFossilTemplate& t) {
  return lookup(t, kWgFossilTemplates);
}
} // namespace mc::world
