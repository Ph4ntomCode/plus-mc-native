// SPDX-License-Identifier: GPL-3.0-or-later
#include "world/item.h"

#include <array>
#include <cctype>
#include <cstdio>

namespace mc::world {

namespace {

// A minecraft identifier: [a-z0-9_.-]+ with an optional namespace, both
// non-empty. Deliberately strict — the names come from /give and the wire.
bool is_valid_identifier(std::string_view s) {
  if (s.empty())
    return false;
  bool colon = false;
  for (size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    if (c == ':') {
      if (colon || i == 0 || i + 1 == s.size())
        return false;
      colon = true;
      continue;
    }
    const bool ok =
        (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
    if (!ok)
      return false;
  }
  return true;
}

} // namespace

std::string normalize_item_name(std::string_view raw) {
  std::string s;
  s.reserve(raw.size() + 10);
  for (char c : raw) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u == ' ')
      continue; // players type "minecraft:stone " all the time
    s.push_back(static_cast<char>(std::tolower(u)));
  }
  if (s.empty())
    return s;
  if (s.find(':') == std::string::npos)
    s.insert(0, "minecraft:");
  if (!is_valid_identifier(s))
    return {};
  return s;
}

ItemRegistry::ItemRegistry() {
  by_name_.reserve(static_cast<size_t>(kItemCount) * 2);
  for (int i = 0; i < kItemCount; ++i)
    by_name_.emplace(kItems[i].name, kItems[i].id);
}

const ItemRegistry& ItemRegistry::instance() {
  static const ItemRegistry registry;
  return registry;
}

std::optional<int32_t> ItemRegistry::id_of(std::string_view name) const {
  const std::string normalized = normalize_item_name(name);
  if (normalized.empty())
    return std::nullopt;
  const auto it = by_name_.find(std::string_view(normalized));
  if (it == by_name_.end())
    return std::nullopt;
  return it->second;
}

const GeneratedItem* ItemRegistry::by_id(int32_t id) const {
  if (id < 0 || id >= kItemCount)
    return nullptr;
  return &kItems[id];
}

std::string_view ItemRegistry::name_of(int32_t id) const {
  const GeneratedItem* item = by_id(id);
  return item ? std::string_view(item->name) : std::string_view();
}

int ItemRegistry::max_stack_size(int32_t id) const {
  const GeneratedItem* item = by_id(id);
  // An unknown item still has to behave: treat it as unstackable rather than
  // silently handing out a 64-stack of nothing.
  return item ? static_cast<int>(item->max_stack_size) : 1;
}

bool ItemRegistry::is_block_item(int32_t id) const {
  const GeneratedItem* item = by_id(id);
  return item && (item->flags & kItemIsBlock) != 0;
}

bool ItemRegistry::is_damageable(int32_t id) const {
  const GeneratedItem* item = by_id(id);
  return item && (item->flags & kItemIsDamageable) != 0;
}

bool ItemStack::has_tool() const {
  const GeneratedItem* def = ItemRegistry::instance().by_id(item);
  return count > 0 && def && (def->flags & kItemHasTool) != 0;
}

float ItemStack::attack_damage() const {
  // Attributes.ATTACK_DAMAGE's default base value is 2.0 for a *mob*; a player's
  // is overridden to 1.0 in Player.createAttributes. Player.attack reads the
  // player's, so 1.0 is the base an item modifier adds to.
  const float base = 1.0f;
  const GeneratedItem* def = ItemRegistry::instance().by_id(item);
  if (empty() || def == nullptr)
    return base;
  return base + def->attack_damage;
}

float ItemStack::attack_speed() const {
  const float base = 4.0f; // Attributes.DEFAULT_ATTACK_SPEED
  const GeneratedItem* def = ItemRegistry::instance().by_id(item);
  if (empty() || def == nullptr)
    return base;
  return base + def->attack_speed;
}

int ItemStack::max_damage() const {
  const GeneratedItem* def = ItemRegistry::instance().by_id(item);
  return def ? static_cast<int>(def->max_damage) : 0;
}

bool ItemStack::damage_by(int amount) {
  if (!is_damageable() || amount <= 0)
    return false;
  damage += amount;
  if (damage < max_damage())
    return false;
  // Broken: vanilla destroys the stack outright rather than leaving it at 0
  // durability. The caller decides whether it also syncs or plays a sound.
  clear();
  return true;
}

int ItemStack::remaining_durability() const {
  if (!is_damageable())
    return -1;
  const int left = max_damage() - damage;
  return left > 0 ? left : 0;
}

bool ItemStack::max_damaged() const {
  const int left = remaining_durability();
  return left == 0;
}

int ItemStack::grow(int n) {
  if (n <= 0 || empty())
    return 0;
  const int room = max_stack_size() - count;
  const int taken = n < room ? n : room;
  count += taken;
  return taken;
}

int ItemStack::shrink(int n) {
  if (n <= 0)
    return 0;
  const int removed = n < count ? n : count;
  count -= removed;
  if (count == 0)
    clear();
  return removed;
}

ItemStack ItemStack::of_id(int32_t item, int32_t count) {
  ItemStack stack;
  if (item == kAirItemId || count <= 0)
    return stack;
  stack.item = item;
  stack.count = count;
  return stack;
}

ItemStack ItemStack::of(std::string_view name, int32_t count) {
  const auto id = ItemRegistry::instance().id_of(name);
  if (!id)
    return ItemStack{};
  return of_id(*id, count);
}

void write_item_stack(mc::net::Writer& w, const ItemStack& stack) {
  if (stack.empty()) {
    w.varint(0); // count 0 == empty, nothing else
    return;
  }
  w.varint(static_cast<uint32_t>(stack.count));
  w.varint(static_cast<uint32_t>(stack.item));
  if (stack.damage > 0) {
    // DataComponentPatch: one added entry, none removed.
    w.varint(1); // added
    w.varint(0); // removed
    w.varint(static_cast<uint32_t>(kComponentDamageId));
    w.varint(static_cast<uint32_t>(stack.damage)); // DataComponents.DAMAGE: VAR_INT
  } else {
    w.varint(0); // added
    w.varint(0); // removed
  }
}

bool read_item_stack(mc::net::Reader& r, ItemStack* out) {
  uint32_t count = 0;
  if (!r.varint(&count))
    return false;
  if (count == 0) {
    out->clear();
    return true;
  }
  uint32_t item = 0;
  if (!r.varint(&item))
    return false;

  // DataComponentPatch, delimited: each added entry's value is byte-length
  // prefixed, so unknown components can be skipped rather than desyncing.
  uint32_t added = 0, removed = 0;
  if (!r.varint(&added) || !r.varint(&removed))
    return false;
  int32_t damage = 0;
  for (uint32_t i = 0; i < added; ++i) {
    uint32_t type_id = 0;
    if (!r.varint(&type_id))
      return false;
    uint32_t len = 0;
    if (!r.varint(&len))
      return false;
    // Read exactly the delimited value bytes before looking inside them. This
    // keeps the reader aligned for every component, even a hostile one whose
    // inner varint claims more bytes than `len`: parsing from a slice can
    // never consume into the next component's region.
    std::vector<uint8_t> value;
    if (!r.bytes(len, &value))
      return false;
    if (type_id == static_cast<uint32_t>(kComponentDamageId)) {
      mc::net::Reader value_reader(value);
      uint32_t v = 0;
      if (value_reader.varint(&v))
        damage = static_cast<int32_t>(v);
    }
  }
  for (uint32_t i = 0; i < removed; ++i) {
    uint32_t type_id = 0;
    if (!r.varint(&type_id))
      return false;
  }

  out->item = static_cast<int32_t>(item);
  out->count = static_cast<int32_t>(count);
  out->damage = damage;
  return true;
}

} // namespace mc::world
