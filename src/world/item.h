// SPDX-License-Identifier: GPL-3.0-or-later
//
// Items: the runtime view over the generated item table
// (world/item_registry.h) plus the ItemStack value type and its wire codec.
//
// ItemStack shape on the wire (ItemStack.OPTIONAL_STREAM_CODEC, confirmed from
// the decompiled 26.2 codecs — see docs/PHASE3.md):
//
//     [varint count]                     0 means "empty", and nothing follows
//     [varint item id]                   present only when count != 0
//     [DataComponentPatch]
//
// The patch is `[varint added][varint removed]` followed by the entries; each
// entry is `[varint component type id][value]`. The *untrusted* variant the
// client sends (DELIMITED_STREAM_CODEC, used by set_creative_mode_slot and
// container_click) wraps every value in a byte-length varint so a server can
// skip components it does not model — see read_item_stack.
//
// Components are modelled as far as the engine needs them for Phase 3: the
// damage (durability) component only. Everything else on a stack is carried as
// opaque bytes when reading and dropped when writing; that is a documented
// limitation, not an accident (docs/PHASE3.md).
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "net/byte_buffer.h"
#include "world/item_registry.h"

namespace mc::world {

// minecraft:air. A stack with this item (or count 0) is empty.
constexpr int32_t kAirItemId = 0;

// "stone" / "minecraft:stone" / "STONE" -> "minecraft:stone". Anything that is
// not a plain identifier is rejected by returning an empty string.
std::string normalize_item_name(std::string_view raw);

// Lookups over the generated table. The table's ids are registry indices and
// are dense (pinned by the item-table test), so id -> entry is an array index.
class ItemRegistry {
public:
  static const ItemRegistry& instance();

  // Normalizes `name` first; returns nullopt for an unknown or malformed name.
  std::optional<int32_t> id_of(std::string_view name) const;
  // nullptr when the id is out of range (including negatives).
  const GeneratedItem* by_id(int32_t id) const;
  // "" for an out-of-range id.
  std::string_view name_of(int32_t id) const;

  int max_stack_size(int32_t id) const;
  bool is_empty_stack(int32_t id) const {
    return id == kAirItemId;
  }
  bool is_block_item(int32_t id) const;
  bool is_damageable(int32_t id) const;

private:
  ItemRegistry();
  std::unordered_map<std::string_view, int32_t> by_name_;
};

// A stack of items: the unit every inventory slot, container and recipe
// interaction works in.
struct ItemStack {
  int32_t item = kAirItemId;
  int32_t count = 0;
  // The minecraft:damage component (durability used); 0 for a fresh item.
  int32_t damage = 0;

  bool empty() const {
    return count <= 0 || item == kAirItemId;
  }
  void clear() {
    item = kAirItemId;
    count = 0;
    damage = 0;
  }
  int max_stack_size() const {
    return ItemRegistry::instance().max_stack_size(item);
  }
  bool is_damageable() const {
    return count > 0 && ItemRegistry::instance().is_damageable(item);
  }
  // Whether the item carries a tool component (pickaxe/axe/shovel/hoe/shears/
  // sword). Vanilla damages these — and only these — when a block is broken.
  bool has_tool() const;

  // The player's `minecraft:attack_damage` attribute while holding this stack:
  // the base 1.0 plus the item's modifier (a diamond sword is 7.0, an iron axe
  // 9.0). Player.attack's base damage, before the attack-strength scale and the
  // critical multiplier.
  float attack_damage() const;
  // The player's `minecraft:attack_speed` attribute while holding this stack:
  // the base 4.0 plus the item's (negative) modifier — a diamond sword reaches
  // 1.6, which is what makes its swing take 12.5 ticks
  // (Player.getCurrentItemAttackStrengthDelay).
  float attack_speed() const;
  int max_damage() const;
  // The remaining durability, or -1 when the item is not damageable.
  int remaining_durability() const;
  bool max_damaged() const;
  // Applies `amount` of durability damage. Returns true when the item broke
  // (the caller should clear the slot); a non-damageable stack never changes.
  bool damage_by(int amount);

  // Two stacks merge only when they are the same item in the same state.
  bool same_item(const ItemStack& other) const {
    return item == other.item && damage == other.damage;
  }
  bool can_merge_with(const ItemStack& other) const {
    return !empty() && !other.empty() && same_item(other) && count < max_stack_size();
  }

  // Moves up to `n` items in. Returns how many were accepted.
  int grow(int n);
  // Removes up to `n` items. Returns how many were actually removed.
  int shrink(int n);

  static ItemStack of_id(int32_t item, int32_t count = 1);
  // Returns an empty stack for an unknown name.
  static ItemStack of(std::string_view name, int32_t count = 1);
};

// Writes a stack the way the client expects (the trusted, non-delimited patch).
void write_item_stack(mc::net::Writer& w, const ItemStack& stack);

// Reads a stack from a client-sent packet (the delimited, untrusted patch).
// Returns false on truncation; `*out` is untouched on failure. The reader is
// left positioned after the stack, so callers can keep parsing.
bool read_item_stack(mc::net::Reader& r, ItemStack* out);

} // namespace mc::world
