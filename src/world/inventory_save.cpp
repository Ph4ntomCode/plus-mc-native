// SPDX-License-Identifier: GPL-3.0-or-later
#include "world/inventory_save.h"
#include <zlib.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "core/log.h"
#include "world/container.h"
#include <set>

namespace mc::world {

namespace {

// The gzip/deflate pair the other save files carry (private per translation
// unit, so it lives here too rather than one save file reaching into another's).
bool gzip_compress(const std::vector<uint8_t>& in, std::vector<uint8_t>* out) {
  z_stream zs{};
  if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK)
    return false;
  zs.next_in = const_cast<uint8_t*>(in.data());
  zs.avail_in = static_cast<uInt>(in.size());
  std::vector<uint8_t> buf(1 << 16);
  int rc = Z_OK;
  while (rc == Z_OK) {
    zs.next_out = buf.data();
    zs.avail_out = static_cast<uInt>(buf.size());
    rc = deflate(&zs, Z_FINISH);
    if (rc == Z_STREAM_ERROR) {
      deflateEnd(&zs);
      return false;
    }
    const size_t produced = buf.size() - zs.avail_out;
    out->insert(out->end(), buf.data(), buf.data() + produced);
    if (rc == Z_STREAM_END)
      break;
  }
  deflateEnd(&zs);
  return rc == Z_STREAM_END;
}

// The same 16 MiB ceiling the other save readers put on a decompressed record.
constexpr size_t kMaxDecompressedBytes = 16 * 1024 * 1024;
constexpr size_t kMaxCompressedBytes = kMaxDecompressedBytes + 64 * 1024;

bool inflate_any(const uint8_t* in, size_t in_len, std::vector<uint8_t>* out) {
  out->clear();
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
      return false;
    }
    out->insert(out->end(), buf.data(), buf.data() + produced);
  }
  inflateEnd(&zs);
  return rc == Z_STREAM_END && zs.avail_in == 0;
}

} // namespace

nbt::Value inventory_state_to_nbt(const InventoryState& state) {
  std::vector<nbt::Value> rows;
  for (const auto& player : state.players) {
    auto row = nbt::make_compound({{"UUID", nbt::make_string(player.uuid)}});
    write_block_entity_items(&row, player.slots);
    std::vector<nbt::Value> raw_slots;
    for (size_t slot = 0; slot < player.slots.size(); ++slot) {
      std::vector<nbt::Value> components;
      for (const auto& raw : player.slots[slot].raw_components)
        components.push_back(nbt::make_compound(
            {{"Type", nbt::make_int(raw.type)}, {"Value", nbt::make_byte_array_u8(raw.value)}}));
      if (!components.empty())
        raw_slots.push_back(nbt::make_compound(
            {{"Slot", nbt::make_int(static_cast<int>(slot))},
             {"Components", nbt::make_list(nbt::Tag::Compound, std::move(components))}}));
    }
    row.fields.emplace_back("Opaque", nbt::make_list(nbt::Tag::Compound, std::move(raw_slots)));
    rows.push_back(std::move(row));
  }
  return nbt::make_compound({{"DataVersion", nbt::make_int(5023)},
                             {"Players", nbt::make_list(nbt::Tag::Compound, std::move(rows))}});
}

bool inventory_state_from_nbt(const nbt::Value& root, InventoryState* out) {
  if (!out || root.type != nbt::Tag::Compound)
    return false;
  const auto* version = nbt::child(root, "DataVersion");
  const auto* players = nbt::child(root, "Players");
  if (!version || version->type != nbt::Tag::Int || nbt::as_int(*version) != 5023 || !players ||
      players->type != nbt::Tag::List || players->list_type != nbt::Tag::Compound ||
      players->items.size() > 4096)
    return false;
  InventoryState state;
  std::set<std::string> identities;
  for (const auto& row : players->items) {
    const auto* uuid = nbt::child(row, "UUID");
    const auto* items = nbt::child(row, "Items");
    if (!uuid || uuid->type != nbt::Tag::String || uuid->s.size() != 36 || !items ||
        items->type != nbt::Tag::List || items->list_type != nbt::Tag::Compound ||
        items->items.size() > 41 || !identities.insert(uuid->s).second)
      return false;
    for (size_t i = 0; i < 36; ++i) {
      const char c = uuid->s[i];
      if (i == 8 || i == 13 || i == 18 || i == 23) {
        if (c != '-')
          return false;
      } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
        return false;
    }
    // Inventory saves use the canonical container encoding. Refuse a record
    // the permissive world-container reader would silently skip or normalize.
    std::set<int> occupied;
    for (const auto& entry : items->items) {
      const auto* index = nbt::child(entry, "Slot");
      const auto* count = nbt::child(entry, "count");
      const auto* name = nbt::child(entry, "id");
      const auto slot = index ? nbt::as_int(*index) : std::nullopt;
      const auto amount = count ? nbt::as_int(*count) : std::nullopt;
      const auto id = name && name->type == nbt::Tag::String
                          ? ItemRegistry::instance().id_of(name->s)
                          : std::nullopt;
      if (!slot || *slot < 0 || *slot >= 41 || !occupied.insert(static_cast<int>(*slot)).second ||
          !amount || *amount < 1 || *amount > 2147483647 || !id || *id == kAirItemId ||
          ItemRegistry::instance().name_of(*id) != name->s)
        return false;
    }
    PlayerInventoryState player{uuid->s, read_block_entity_items(row, 41)};
    auto canonical = nbt::make_compound({});
    write_block_entity_items(&canonical, player.slots);
    if (nbt::serialize(*nbt::child(canonical, "Items")) != nbt::serialize(*items))
      return false;
    for (auto& stack : player.slots) {
      if (stack.empty()) {
        stack.clear();
        continue;
      }
      if (stack.count < 1 || stack.count > stack.max_stack_size() || stack.damage < 0 ||
          (stack.damage && (!stack.is_damageable() || stack.damage >= stack.max_damage())))
        return false;
    }
    if (const auto* opaque = nbt::child(row, "Opaque")) {
      if (opaque->type != nbt::Tag::List || opaque->list_type != nbt::Tag::Compound ||
          opaque->items.size() > 41)
        return false;
      std::set<int> slots;
      for (const auto& entry : opaque->items) {
        const auto* index = nbt::child(entry, "Slot");
        const auto* components = nbt::child(entry, "Components");
        auto slot = index ? nbt::as_int(*index) : std::nullopt;
        if (!slot || *slot < 0 || *slot >= 41 || !slots.insert(static_cast<int>(*slot)).second ||
            player.slots[static_cast<size_t>(*slot)].empty() || !components ||
            components->type != nbt::Tag::List || components->list_type != nbt::Tag::Compound ||
            components->items.size() > 128)
          return false;
        std::set<int> types;
        for (const auto& value : components->items) {
          const auto* typev = nbt::child(value, "Type");
          const auto* bytes = nbt::child(value, "Value");
          auto type = typev ? nbt::as_int(*typev) : std::nullopt;
          if (!type || *type < 0 || *type > 4096 || *type == 3 || *type == 13 || *type == 53 ||
              *type == 56 || !types.insert(static_cast<int>(*type)).second || !bytes ||
              bytes->type != nbt::Tag::ByteArray || bytes->bytes.size() > 1024 * 1024)
            return false;
          player.slots[static_cast<size_t>(*slot)].raw_components.push_back(
              {static_cast<int32_t>(*type),
               std::vector<uint8_t>(bytes->bytes.begin(), bytes->bytes.end())});
        }
      }
    }
    state.players.push_back(std::move(player));
  }
  *out = std::move(state);
  return true;
}

bool write_inventory_state(const std::filesystem::path& world_dir, const InventoryState& state) {
  std::error_code ec;
  if (!std::filesystem::is_directory(world_dir, ec)) {
    log::warn("inventory.dat: ", world_dir.string(), " is not a directory");
    return false;
  }
  if (state.players.size() > 4096)
    return false;
  for (const auto& player : state.players)
    if (player.slots.size() != 41)
      return false;
  size_t payload_bytes = 0;
  for (const auto& player : state.players)
    for (const auto& stack : player.slots) {
      if (stack.raw_components.size() > 128)
        return false;
      for (const auto& raw : stack.raw_components) {
        if (raw.value.size() > 1024 * 1024 ||
            raw.value.size() > kMaxDecompressedBytes - payload_bytes)
          return false;
        payload_bytes += raw.value.size();
      }
      if (stack.potion_contents && stack.potion_contents->custom_name) {
        const auto bytes = stack.potion_contents->custom_name->size();
        if (bytes > 65535 || bytes > kMaxDecompressedBytes - payload_bytes)
          return false;
        payload_bytes += bytes;
      }
    }
  const auto root = inventory_state_to_nbt(state);
  InventoryState checked;
  if (!inventory_state_from_nbt(root, &checked))
    return false;
  for (size_t i = 0; i < state.players.size(); ++i)
    for (size_t slot = 0; slot < 41; ++slot) {
      const auto& a = state.players[i].slots[slot];
      const auto& b = checked.players[i].slots[slot];
      if (a.count != b.count || !a.same_item(b))
        return false;
    }
  const std::vector<uint8_t> nbt_bytes = nbt::serialize(root);
  if (nbt_bytes.size() > kMaxDecompressedBytes)
    return false;
  std::vector<uint8_t> gz;
  if (!gzip_compress(nbt_bytes, &gz) || gz.size() > kMaxCompressedBytes) {
    log::error("inventory.dat: failed to compress the state");
    return false;
  }
  const std::filesystem::path path = world_dir / kInventoryStateFileName;
  const auto target_status = std::filesystem::symlink_status(path, ec);
  if (ec && ec != std::errc::no_such_file_or_directory)
    return false;
  if (!ec && target_status.type() != std::filesystem::file_type::not_found &&
      !std::filesystem::is_regular_file(target_status))
    return false;
  // Exclusive creation prevents a stale temporary symlink from truncating an
  // unrelated file. Independent saves never share a temporary pathname.
  static std::atomic<uint64_t> sequence{0};
  std::filesystem::path tmp;
  std::FILE* file = nullptr;
  for (int attempt = 0; attempt < 32 && !file; ++attempt) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    tmp = world_dir / (std::string(kInventoryStateFileName) + ".tmp." + std::to_string(stamp) +
                       "." + std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)));
#ifdef _WIN32
    file = _wfopen(tmp.c_str(), L"wbx");
#else
    file = std::fopen(tmp.c_str(), "wbx");
#endif
    if (!file && errno != EEXIST)
      break;
  }
  if (!file) {
    log::error("inventory.dat: cannot create an exclusive temporary file");
    return false;
  }
  const bool wrote = std::fwrite(gz.data(), 1, gz.size(), file) == gz.size();
  const bool closed = std::fclose(file) == 0;
  if (!wrote || !closed) {
    std::filesystem::remove(tmp, ec);
    return false;
  }
  std::error_code rename_ec;
#ifdef _WIN32
  if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    rename_ec = std::error_code(static_cast<int>(GetLastError()), std::system_category());
#else
  std::filesystem::rename(tmp, path, rename_ec);
#endif
  if (rename_ec) {
    log::error("inventory.dat: rename failed: ", rename_ec.message());
    std::filesystem::remove(tmp, ec);
    return false; // Never remove the previously durable file after a failure.
  }
  return true;
}

bool read_inventory_state(const std::filesystem::path& world_dir, InventoryState* out) {
  if (!out)
    return false;
  const std::filesystem::path path = world_dir / kInventoryStateFileName;
  std::error_code ec;
  const auto status = std::filesystem::symlink_status(path, ec);
  if (ec == std::errc::no_such_file_or_directory ||
      (!ec && status.type() == std::filesystem::file_type::not_found)) {
    *out = {};
    return true;
  }
  if (ec || !std::filesystem::is_regular_file(status))
    return false;
  const auto bytes = std::filesystem::file_size(path, ec);
  if (ec || bytes == 0 || bytes > kMaxCompressedBytes)
    return false;
  std::ifstream f(path, std::ios::binary);
  if (!f) {
    log::warn("inventory.dat: cannot open ", path.string());
    return false;
  }
  std::vector<uint8_t> raw(static_cast<size_t>(bytes));
  f.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
  if (!f || f.peek() != std::char_traits<char>::eof())
    return false;
  std::vector<uint8_t> nbt_bytes;
  if (!inflate_any(raw.data(), raw.size(), &nbt_bytes)) {
    log::warn("inventory.dat: ", path.string(), " is not gzip NBT");
    return false;
  }
  const std::optional<nbt::Value> root = nbt::parse(nbt_bytes.data(), nbt_bytes.size());
  if (!root) {
    log::warn("inventory.dat: ", path.string(), " did not parse");
    return false;
  }
  return inventory_state_from_nbt(*root, out);
}

} // namespace mc::world
