// SPDX-License-Identifier: GPL-3.0-or-later

#include "inventory.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <string_view>

#include "world/item.h"
#include "world/item_registry.h"

namespace mc::client {
namespace {

// A value this client refuses rather than trusts. Every count below is a length
// the server states, so a hostile or desynced body must not turn one into an
// allocation; the caps are generous against real data (26.3 carries at most a
// handful of components per stack).
constexpr std::uint32_t kMaxSlots = 512;
constexpr std::uint32_t kMaxComponents = 256;
constexpr std::uint32_t kMaxEnchantments = 1024;
constexpr std::uint32_t kMaxEffectList = 256;
constexpr std::uint32_t kMaxNbtElements = 1u << 20;
constexpr int kMaxNbtDepth = 64;
constexpr int kMaxEffectDepth = 8;
// A stack count no item has (vanilla's largest stack is 64).
constexpr std::uint32_t kMaxStackCount = 255;
constexpr std::uint32_t kMaxItemId = 1u << 20;

// --- NBT, as much as it takes to walk one ------------------------------------
//
// `minecraft:custom_name` is a network-NBT text component: a tag tree with no
// outer length, so the tree itself has to be consumed. Only the tree's shape
// matters here (the HUD draws no name), so this parses and discards.

bool skip_nbt_payload(mc::net::Reader& reader, std::uint8_t type, int depth, std::string* error);

// An NBT string is a u16 length and that many UTF-8 bytes (DataOutput.writeUTF),
// not the protocol's varint string. A text component's names and values are NBT
// — `Writer::component_text` writes exactly that — so a label read with
// `Reader::string` would leave the stream one byte short per string.
bool read_nbt_string(mc::net::Reader& reader, std::string* out, std::string* error) {
  std::uint16_t length = 0;
  if (!reader.u16(&length)) {
    *error = "an NBT string's length is truncated";
    return false;
  }
  std::vector<std::uint8_t> bytes;
  if (!reader.bytes(length, &bytes)) {
    *error = "an NBT string is truncated";
    return false;
  }
  if (out != nullptr)
    out->assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  return true;
}

bool skip_nbt_string(mc::net::Reader& reader, std::string* error) {
  std::string text;
  if (!reader.string(&text)) {
    *error = "an NBT string is truncated";
    return false;
  }
  return true;
}

// A sized array (byte/int/long): a u32 length and that many elements.
bool skip_nbt_array(mc::net::Reader& reader, int element_size, std::string* error) {
  std::uint32_t count = 0;
  if (!reader.u32(&count)) {
    *error = "an NBT array length is truncated";
    return false;
  }
  if (count > kMaxNbtElements) {
    *error = "an NBT array claims more elements than this client reads";
    return false;
  }
  std::vector<std::uint8_t> sink;
  if (!reader.bytes(count * static_cast<std::uint32_t>(element_size), &sink)) {
    *error = "an NBT array is truncated";
    return false;
  }
  return true;
}

bool skip_nbt_payload(mc::net::Reader& reader, std::uint8_t type, int depth, std::string* error) {
  static constexpr std::uint8_t kNumberSizes[7] = {0, 1, 2, 4, 8, 4, 8};
  switch (type) {
  case 0: // TAG_End: no payload (only meaningful inside a compound)
    return true;
  case 1:   // TAG_Byte
  case 2:   // TAG_Short
  case 3:   // TAG_Int
  case 4:   // TAG_Long
  case 5:   // TAG_Float
  case 6: { // TAG_Double
    std::vector<std::uint8_t> sink;
    if (!reader.bytes(kNumberSizes[type], &sink)) {
      *error = "an NBT number is truncated";
      return false;
    }
    return true;
  }
  case 7: // TAG_Byte_Array
    return skip_nbt_array(reader, 1, error);
  case 8: // TAG_String
    return skip_nbt_string(reader, error);
  case 9: { // TAG_List
    std::uint8_t element = 0;
    std::uint32_t count = 0;
    if (!reader.u8(&element) || !reader.u32(&count)) {
      *error = "an NBT list header is truncated";
      return false;
    }
    if (count > kMaxNbtElements) {
      *error = "an NBT list claims more entries than this client reads";
      return false;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
      if (!skip_nbt_payload(reader, element, depth + 1, error))
        return false;
    }
    return true;
  }
  case 10: { // TAG_Compound: named children until TAG_End
    if (depth >= kMaxNbtDepth) {
      *error = "NBT compounds are nested too deeply";
      return false;
    }
    for (;;) {
      std::uint8_t child = 0;
      if (!reader.u8(&child)) {
        *error = "an NBT compound is truncated";
        return false;
      }
      if (child == 0)
        return true;
      if (!skip_nbt_string(reader, error))
        return false;
      if (!skip_nbt_payload(reader, child, depth + 1, error))
        return false;
    }
  }
  case 11: // TAG_Int_Array
    return skip_nbt_array(reader, 4, error);
  case 12: // TAG_Long_Array
    return skip_nbt_array(reader, 8, error);
  default:
    *error = "unknown NBT tag type " + std::to_string(type);
    return false;
  }
}

// --- the components a clientbound stack can carry ---------------------------

bool skip_varint(mc::net::Reader& reader, std::string* error, const char* what) {
  std::uint32_t value = 0;
  if (!reader.varint(&value)) {
    *error = std::string(what) + " is truncated";
    return false;
  }
  return true;
}

bool skip_bool(mc::net::Reader& reader, std::uint8_t* out, std::string* error, const char* what) {
  if (!reader.u8(out)) {
    *error = std::string(what) + " is truncated";
    return false;
  }
  return true;
}

bool skip_float(mc::net::Reader& reader, std::string* error, const char* what) {
  float value = 0.0f;
  if (!reader.f32(&value)) {
    *error = std::string(what) + " is truncated";
    return false;
  }
  return true;
}

// MobEffectInstance.Details: amplifier, duration, three flags, then an optional
// nested hidden layer of the same shape.
bool skip_effect_details(mc::net::Reader& reader, int depth, std::string* error) {
  if (depth > kMaxEffectDepth) {
    *error = "a potion effect's hidden layers are nested too deeply";
    return false;
  }
  std::uint32_t amplifier = 0, duration = 0;
  std::uint8_t ambient = 0, visible = 0, show_icon = 0, has_hidden = 0;
  if (!reader.varint(&amplifier) || !reader.varint(&duration) || !reader.u8(&ambient) ||
      !reader.u8(&visible) || !reader.u8(&show_icon) || !reader.u8(&has_hidden)) {
    *error = "potion effect details are truncated";
    return false;
  }
  if (has_hidden != 0)
    return skip_effect_details(reader, depth + 1, error);
  return true;
}

// PotionContents: an optional potion holder, an optional display colour, the
// custom-effect list, then an optional display name.
bool skip_potion_contents(mc::net::Reader& reader, std::string* error) {
  std::uint8_t has_potion = 0;
  if (!skip_bool(reader, &has_potion, error, "potion contents"))
    return false;
  if (has_potion != 0 && !skip_varint(reader, error, "the potion id"))
    return false;
  std::uint8_t has_colour = 0;
  if (!skip_bool(reader, &has_colour, error, "potion contents"))
    return false;
  if (has_colour != 0) {
    std::uint32_t colour = 0;
    if (!reader.u32(&colour)) {
      *error = "the potion's display colour is truncated";
      return false;
    }
  }
  std::uint32_t effects = 0;
  if (!reader.varint(&effects)) {
    *error = "the potion's effect count is truncated";
    return false;
  }
  if (effects > kMaxEffectList) {
    *error = "the potion claims more effects than this client reads";
    return false;
  }
  for (std::uint32_t i = 0; i < effects; ++i) {
    if (!skip_varint(reader, error, "a potion effect id"))
      return false;
    if (!skip_effect_details(reader, 0, error))
      return false;
  }
  std::uint8_t has_name = 0;
  if (!skip_bool(reader, &has_name, error, "potion contents"))
    return false;
  if (has_name != 0) {
    std::string name;
    if (!reader.string(&name)) {
      *error = "the potion's display name is truncated";
      return false;
    }
  }
  return true;
}

// A registry Holder: `id + 1`, or 0 followed by the value inline. This server
// only writes references, and a direct holder's payload is the entry's own
// definition (which has no fixed size), so it is refused by name.
bool skip_holder(mc::net::Reader& reader, std::string* error, const char* what) {
  std::uint32_t holder = 0;
  if (!reader.varint(&holder)) {
    *error = std::string(what) + " is truncated";
    return false;
  }
  if (holder == 0) {
    *error = std::string("a direct registry holder in ") + what + " is not modelled by this client";
    return false;
  }
  return true;
}

// HolderSet: 0 + tag name, otherwise a count of Holder references.
bool skip_holder_set(mc::net::Reader& reader, std::string* error) {
  std::uint32_t count = 0;
  if (!reader.varint(&count)) {
    *error = "a holder set is truncated";
    return false;
  }
  if (count == 0) {
    std::string tag;
    if (!reader.string(&tag)) {
      *error = "a holder set's tag name is truncated";
      return false;
    }
    return true;
  }
  for (std::uint32_t i = 0; i + 1 < count; ++i) {
    if (!skip_holder(reader, error, "a holder set"))
      return false;
  }
  return true;
}

// Holder<SoundEvent>: a reference, or a direct identifier and optional range.
bool skip_sound_event(mc::net::Reader& reader, std::string* error) {
  std::uint32_t holder = 0;
  if (!reader.varint(&holder)) {
    *error = "a sound event is truncated";
    return false;
  }
  if (holder != 0)
    return true;
  std::string location;
  if (!reader.string(&location)) {
    *error = "a direct sound event's identifier is truncated";
    return false;
  }
  std::uint8_t has_range = 0;
  if (!skip_bool(reader, &has_range, error, "a direct sound event's range"))
    return false;
  if (has_range != 0)
    return skip_float(reader, error, "a direct sound event's range");
  return true;
}

// The `minecraft:tool` component: each rule's holder set, two optionals, then
// the tool's default speed, damage per block and creative flag.
bool skip_tool(mc::net::Reader& reader, std::string* error) {
  std::uint32_t rules = 0;
  if (!reader.varint(&rules)) {
    *error = "the tool component's rule count is truncated";
    return false;
  }
  if (rules > kMaxComponents) {
    *error = "the tool component claims more rules than this client reads";
    return false;
  }
  for (std::uint32_t i = 0; i < rules; ++i) {
    if (!skip_holder_set(reader, error))
      return false;
    std::uint8_t has_speed = 0;
    if (!skip_bool(reader, &has_speed, error, "a tool rule's speed"))
      return false;
    if (has_speed != 0 && !skip_float(reader, error, "a tool rule's speed"))
      return false;
    std::uint8_t has_correct = 0;
    if (!skip_bool(reader, &has_correct, error, "a tool rule's correct_for_drops"))
      return false;
    if (has_correct != 0) {
      std::uint8_t correct = 0;
      if (!skip_bool(reader, &correct, error, "a tool rule's correct_for_drops"))
        return false;
    }
  }
  if (!skip_float(reader, error, "the tool's default mining speed"))
    return false;
  if (!skip_varint(reader, error, "the tool's damage per block"))
    return false;
  std::uint8_t can_destroy = 0;
  return skip_bool(reader, &can_destroy, error, "the tool's creative flag");
}

// The `minecraft:equippable` component: slot, sounds, three optionals, five
// flags, then the shearing sound.
bool skip_equippable(mc::net::Reader& reader, std::string* error) {
  if (!skip_varint(reader, error, "the equippable slot"))
    return false;
  if (!skip_sound_event(reader, error))
    return false;
  for (int i = 0; i < 3; ++i) {
    std::uint8_t present = 0;
    if (!skip_bool(reader, &present, error, "an equippable optional"))
      return false;
    if (present == 0)
      continue;
    if (i == 0) { // asset id
      std::string asset;
      if (!reader.string(&asset)) {
        *error = "the equippable asset id is truncated";
        return false;
      }
    } else if (i == 1) { // camera overlay
      std::string overlay;
      if (!reader.string(&overlay)) {
        *error = "the equippable camera overlay is truncated";
        return false;
      }
    } else if (!skip_holder_set(reader, error)) { // allowed entities
      return false;
    }
  }
  std::uint8_t flags[5] = {};
  for (std::uint8_t& flag : flags) {
    if (!reader.u8(&flag)) {
      *error = "the equippable flags are truncated";
      return false;
    }
  }
  return skip_sound_event(reader, error);
}

// The `minecraft:custom_model_data` component: four separately counted lists.
bool skip_custom_model_data(mc::net::Reader& reader, std::string* error) {
  for (int list = 0; list < 4; ++list) {
    std::uint32_t count = 0;
    if (!reader.varint(&count)) {
      *error = "a custom_model_data count is truncated";
      return false;
    }
    if (count > kMaxComponents) {
      *error = "custom_model_data claims more entries than this client reads";
      return false;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
      switch (list) {
      case 0: // floats
        if (!skip_float(reader, error, "a custom_model_data float"))
          return false;
        break;
      case 1: { // flags
        std::uint8_t flag = 0;
        if (!reader.u8(&flag)) {
          *error = "a custom_model_data flag is truncated";
          return false;
        }
        break;
      }
      case 2: { // strings
        std::string text;
        if (!reader.string(&text)) {
          *error = "a custom_model_data string is truncated";
          return false;
        }
        break;
      }
      default: { // colours
        std::uint32_t colour = 0;
        if (!reader.u32(&colour)) {
          *error = "a custom_model_data colour is truncated";
          return false;
        }
        break;
      }
      }
    }
  }
  return true;
}

// One added DataComponentPatch entry's value. The ids are the 26.3
// `minecraft:data_component_type` registry's, the same table
// `src/world/item_registry.h` names.
bool skip_component_value(mc::net::Reader& reader, std::uint32_t type, std::string* error) {
  switch (type) {
  case 1: // minecraft:max_stack_size
  case 2: // minecraft:max_damage
  case 3: // minecraft:damage
    return skip_varint(reader, error, "an integer component");
  case 6: { // minecraft:custom_name: a network-NBT text component
    std::uint8_t tag = 0;
    if (!reader.u8(&tag)) {
      *error = "the custom name component is truncated";
      return false;
    }
    if (tag != 0x08 && tag != 0x0A) {
      // A plain UTF string, as the simplified encoders write it.
      std::string text;
      if (!reader.string(&text)) {
        *error = "the custom name component is truncated";
        return false;
      }
      return true;
    }
    // Network NBT: the tag type, then its root name (always empty on the
    // wire), then the payload. The root name is a real field, so skipping it
    // would leave the reader one byte off for every child.
    std::string root_name;
    if (!reader.string(&root_name)) {
      *error = "the custom name component's NBT root name is truncated";
      return false;
    }
    return skip_nbt_payload(reader, tag, 0, error);
  }
  case 13: { // minecraft:enchantments: count + [holder, level] pairs
    std::uint32_t entries = 0;
    if (!reader.varint(&entries)) {
      *error = "the enchantments component is truncated";
      return false;
    }
    if (entries > kMaxEnchantments) {
      *error = "the enchantments component claims more entries than a stack holds";
      return false;
    }
    for (std::uint32_t i = 0; i < entries; ++i) {
      if (!skip_varint(reader, error, "an enchantment holder") ||
          !skip_varint(reader, error, "an enchantment level"))
        return false;
    }
    return true;
  }
  case 17: // minecraft:custom_model_data
    return skip_custom_model_data(reader, error);
  case 21: { // minecraft:enchantment_glint_override
    std::uint8_t glint = 0;
    return skip_bool(reader, &glint, error, "the glint override component");
  }
  case 23: { // minecraft:food: nutrition, saturation, always-edible
    std::uint32_t nutrition = 0;
    std::uint8_t always_eat = 0;
    if (!reader.varint(&nutrition)) {
      *error = "the food component is truncated";
      return false;
    }
    if (!skip_float(reader, error, "the food component's saturation"))
      return false;
    return skip_bool(reader, &always_eat, error, "the food component");
  }
  case 28: // minecraft:tool
    return skip_tool(reader, error);
  case 32: // minecraft:equippable
    return skip_equippable(reader, error);
  case 53: // minecraft:potion_contents
    return skip_potion_contents(reader, error);
  case 58: // minecraft:trim: [material holder][pattern holder]
    if (!skip_holder(reader, error, "an armour trim"))
      return false;
    return skip_holder(reader, error, "an armour trim");
  default:
    *error = "item component " + std::to_string(type) +
             " has no decoder in this client, so the stack after it cannot be found";
    return false;
  }
}

// A menu title's translate key, as the client's own language file would render
// it. This build ships no language table, so the keys the server's menus use
// are named here and an unknown key is shown as itself (which is what a vanilla
// client does with a key its language file does not have).
std::string translate_label(const std::string& key) {
  static constexpr const char* kTitles[][2] = {
      {"container.chest", "Chest"},
      {"container.chestDouble", "Large Chest"},
      {"container.barrel", "Barrel"},
      {"container.enderchest", "Ender Chest"},
      {"container.furnace", "Furnace"},
      {"container.blast_furnace", "Blast Furnace"},
      {"container.smoker", "Smoker"},
      {"container.brewing", "Brewing Stand"},
      {"container.crafting", "Crafting"},
      {"container.upgrade", "Upgrade Gear"},
      {"container.stonecutter", "Stonecutter"},
      {"container.enchant", "Enchant"},
      {"container.repair", "Repair & Name"},
      {"container.dispenser", "Dispenser"},
      {"container.dropper", "Dropper"},
      {"container.hopper", "Item Hopper"},
      {"container.shulkerBox", "Shulker Box"},
  };
  for (const auto& entry : kTitles) {
    if (key == entry[0])
      return entry[1];
  }
  return key;
}

// A text component as the wire carries it (NbtIo.writeAnyTag): a bare TAG_String
// is the literal, otherwise a compound whose `text` is the literal or whose
// `translate` is a key. Only the label is kept, so every other entry is skipped
// by its own tag type; a tree this does not understand still consumes exactly
// its bytes or is refused.
bool read_component_label(mc::net::Reader& reader, std::string* out, std::string* error) {
  std::uint8_t tag = 0;
  if (!reader.u8(&tag)) {
    *error = "a text component is truncated";
    return false;
  }
  if (tag == 0x08) // TAG_String: the literal component
    return read_nbt_string(reader, out, error);
  if (tag != 0x0A) { // TAG_Compound
    *error = "a text component is neither a string nor a compound";
    return false;
  }
  for (;;) {
    std::uint8_t child = 0;
    if (!reader.u8(&child)) {
      *error = "a text component is truncated";
      return false;
    }
    if (child == 0)
      return true; // TAG_End
    std::string name;
    if (!read_nbt_string(reader, &name, error))
      return false;
    if (child == 0x08 && (name == "text" || name == "translate")) {
      std::string value;
      if (!read_nbt_string(reader, &value, error))
        return false;
      if (name == "text" || out->empty())
        *out = name == "translate" ? translate_label(value) : value;
    } else if (!skip_nbt_payload(reader, child, 1, error)) {
      return false;
    }
  }
}

} // namespace

int PlayerInventory::non_empty() const {
  int count = 0;
  for (const ItemStack& stack : slots) {
    if (!stack.empty())
      ++count;
  }
  return count;
}

ItemStack PlayerInventory::held() const {
  if (held_slot < 0 || held_slot >= kHotbarSlots)
    return ItemStack{};
  return slots[kHotbarMenuFirst + held_slot];
}

ItemStack& PlayerInventory::hotbar(int slot) {
  static ItemStack empty_stack;
  if (slot < 0 || slot >= kHotbarSlots)
    return empty_stack;
  return slots[kHotbarMenuFirst + slot];
}

const ItemStack& PlayerInventory::hotbar(int slot) const {
  static const ItemStack empty_stack;
  if (slot < 0 || slot >= kHotbarSlots)
    return empty_stack;
  return slots[kHotbarMenuFirst + slot];
}

void PlayerInventory::clear() {
  for (ItemStack& stack : slots)
    stack = ItemStack{};
  carried = ItemStack{};
}

int stack_limit(int item_id) {
  const mc::world::ItemRegistry& registry = mc::world::ItemRegistry::instance();
  const mc::world::GeneratedItem* entry = registry.by_id(item_id);
  if (entry == nullptr)
    return 64; // synthetic test item: ordinary full-stack default
  return std::max(1, static_cast<int>(entry->max_stack_size));
}

namespace {

bool name_ends_with(std::string_view name, std::string_view suffix) {
  return name.size() >= suffix.size() &&
         name.substr(name.size() - suffix.size()) == suffix;
}

// Place as much of `carried` as fits into a slot, leaving any remainder on the
// cursor. Returns true when anything moved.
bool place_from_cursor(PlayerInventory* inventory, int slot, bool single) {
  if (inventory == nullptr || slot < 0 || slot >= kPlayerMenuSlots)
    return false;
  ItemStack& cursor = inventory->carried;
  ItemStack& target = inventory->slots[slot];
  if (cursor.empty() || !player_inventory_slot_accepts(slot, cursor.item))
    return false;
  const int limit = stack_limit(cursor.item);
  if (target.empty()) {
    const int moved = std::min(cursor.count, single ? 1 : limit);
    if (moved <= 0)
      return false;
    target.item = cursor.item;
    target.count = moved;
    cursor.count -= moved;
    if (cursor.count <= 0)
      cursor = ItemStack{};
    return true;
  }
  if (target.item != cursor.item || target.count >= limit)
    return false;
  const int moved = std::min({cursor.count, single ? 1 : limit - target.count, limit - target.count});
  if (moved <= 0)
    return false;
  target.count += moved;
  cursor.count -= moved;
  if (cursor.count <= 0)
    cursor = ItemStack{};
  return true;
}

// Move as much as possible from `source` into the menu slots `first..first+count`.
void move_into_range(PlayerInventory* inventory, ItemStack* source, int first, int count) {
  if (source == nullptr || source->empty())
    return;
  const int limit = stack_limit(source->item);
  // Merge into matching stacks first, as InventoryMenu.quickMoveStack does.
  for (int slot = first; slot < first + count && source->count > 0; ++slot) {
    if (!player_inventory_slot_accepts(slot, source->item))
      continue;
    ItemStack& target = inventory->slots[slot];
    if (target.empty() || target.item != source->item || target.count >= limit)
      continue;
    const int moved = std::min(source->count, limit - target.count);
    target.count += moved;
    source->count -= moved;
  }
  // Then fill empty slots.
  for (int slot = first; slot < first + count && source->count > 0; ++slot) {
    if (!player_inventory_slot_accepts(slot, source->item))
      continue;
    ItemStack& target = inventory->slots[slot];
    if (!target.empty())
      continue;
    const int moved = std::min(source->count, limit);
    target.item = source->item;
    target.count = moved;
    source->count -= moved;
  }
  if (source->count <= 0)
    *source = ItemStack{};
}

} // namespace

bool player_inventory_slot_xy(int menu_slot, int* out_x, int* out_y) {
  if (menu_slot < 0 || menu_slot >= kPlayerMenuSlots)
    return false;
  int x = 0, y = 0;
  if (menu_slot == kCraftResultSlot) {
    x = 154;
    y = 28;
  } else if (menu_slot >= kCraftGridFirst && menu_slot < kCraftGridFirst + kCraftGridSlots) {
    // AbstractCraftingMenu.addCraftingGridSlots loops the two columns outer and
    // the two rows inner, so 1/2 are the left column and 3/4 the right one.
    const int index = menu_slot - kCraftGridFirst;
    x = 98 + (index / 2) * 18;
    y = 18 + (index % 2) * 18;
  } else if (menu_slot >= kArmorMenuFirst && menu_slot < kArmorMenuFirst + kArmorSlots) {
    x = 8;
    y = 8 + (menu_slot - kArmorMenuFirst) * 18;
  } else if (menu_slot >= kMainMenuFirst && menu_slot < kMainMenuFirst + kMainSlots) {
    const int index = menu_slot - kMainMenuFirst;
    x = 8 + (index % 9) * 18;
    y = 84 + (index / 9) * 18;
  } else if (menu_slot >= kHotbarMenuFirst && menu_slot < kHotbarMenuFirst + kHotbarSlots) {
    x = 8 + (menu_slot - kHotbarMenuFirst) * 18;
    y = 142;
  } else if (menu_slot == kOffhandSlot) {
    x = 77;
    y = 62;
  } else {
    return false;
  }
  if (out_x != nullptr)
    *out_x = x;
  if (out_y != nullptr)
    *out_y = y;
  return true;
}

int player_inventory_slot_at(int logical_x, int logical_y, int panel_left, int panel_top) {
  const int local_x = logical_x - panel_left;
  const int local_y = logical_y - panel_top;
  for (int slot = 0; slot < kPlayerMenuSlots; ++slot) {
    int x = 0, y = 0;
    if (!player_inventory_slot_xy(slot, &x, &y))
      continue;
    if (local_x >= x && local_x < x + 16 && local_y >= y && local_y < y + 16)
      return slot;
  }
  return -1;
}

bool player_inventory_slot_accepts(int menu_slot, int item_id) {
  if (menu_slot < 0 || menu_slot >= kPlayerMenuSlots || item_id < 0)
    return false;
  if (menu_slot == kCraftResultSlot)
    return false;
  if (menu_slot >= kArmorMenuFirst && menu_slot < kArmorMenuFirst + kArmorSlots) {
    const std::string_view name = mc::world::ItemRegistry::instance().name_of(item_id);
    const int armor_index = menu_slot - kArmorMenuFirst;
    if (armor_index == 0) // helmet
      return name_ends_with(name, "_helmet") || name == "minecraft:turtle_helmet" ||
             name == "minecraft:carved_pumpkin" || name_ends_with(name, "_head");
    if (armor_index == 1) // chestplate
      return name_ends_with(name, "_chestplate") || name == "minecraft:elytra";
    if (armor_index == 2) // leggings
      return name_ends_with(name, "_leggings");
    return name_ends_with(name, "_boots"); // boots
  }
  return true;
}

bool player_inventory_click(PlayerInventory* inventory, int slot, int button, bool quick_move) {
  if (inventory == nullptr || (button != 0 && button != 1))
    return false;
  if (slot < 0) {
    // A click outside the window drops what is carried. In creative that is the
    // delete gesture, and the local creative inventory has no item entity to
    // hand it to, so clearing the cursor is the exact local result.
    if (!quick_move && button == 0 && !inventory->carried.empty()) {
      inventory->carried = ItemStack{};
      return true;
    }
    return false;
  }
  if (slot >= kPlayerMenuSlots)
    return false;
  ItemStack& target = inventory->slots[slot];
  ItemStack& cursor = inventory->carried;
  if (quick_move) {
    if (target.empty())
      return false;
    const int before = target.count;
    if (slot >= kHotbarMenuFirst && slot < kHotbarMenuFirst + kHotbarSlots) {
      // Hotbar -> main inventory only, as InventoryMenu.quickMoveStack does.
      move_into_range(inventory, &target, kMainMenuFirst, kMainSlots);
    } else if (slot >= kMainMenuFirst && slot < kMainMenuFirst + kMainSlots) {
      move_into_range(inventory, &target, kHotbarMenuFirst, kHotbarSlots);
    } else {
      // Crafting grid, result, armour and offhand all move into the main
      // inventory first and then the hotbar.
      move_into_range(inventory, &target, kMainMenuFirst, kMainSlots);
      if (!target.empty())
        move_into_range(inventory, &target, kHotbarMenuFirst, kHotbarSlots);
    }
    return target.count != before;
  }
  if (button == 0) {
    if (cursor.empty()) {
      if (target.empty())
        return false;
      cursor = target;
      target = ItemStack{};
      return true;
    }
    if (target.empty()) {
      if (!player_inventory_slot_accepts(slot, cursor.item))
        return false;
      const int limit = stack_limit(cursor.item);
      const int moved = std::min(cursor.count, limit);
      target.item = cursor.item;
      target.count = moved;
      cursor.count -= moved;
      if (cursor.count <= 0)
        cursor = ItemStack{};
      return true;
    }
    if (target.item == cursor.item && player_inventory_slot_accepts(slot, cursor.item)) {
      const int limit = stack_limit(cursor.item);
      const int moved = std::min(cursor.count, std::max(0, limit - target.count));
      if (moved <= 0)
        return false;
      target.count += moved;
      cursor.count -= moved;
      if (cursor.count <= 0)
        cursor = ItemStack{};
      return true;
    }
    if (!player_inventory_slot_accepts(slot, cursor.item))
      return false;
    std::swap(target, cursor);
    return true;
  }
  // Right click: pick up half, place one, or top up a matching stack by one.
  if (cursor.empty()) {
    if (target.empty())
      return false;
    const int half = (target.count + 1) / 2;
    cursor = target;
    cursor.count = half;
    target.count -= half;
    if (target.count <= 0)
      target = ItemStack{};
    return true;
  }
  return place_from_cursor(inventory, slot, true);
}

bool player_inventory_swap_with_hotbar(PlayerInventory* inventory, int slot, int hotbar_slot) {
  if (inventory == nullptr || slot < 0 || slot >= kPlayerMenuSlots || hotbar_slot < 0 ||
      hotbar_slot >= kHotbarSlots || !inventory->carried.empty())
    return false;
  const int hotbar_menu_slot = kHotbarMenuFirst + hotbar_slot;
  if (slot == hotbar_menu_slot)
    return false;
  ItemStack& target = inventory->slots[slot];
  ItemStack& source = inventory->slots[hotbar_menu_slot];
  if (!source.empty() && !player_inventory_slot_accepts(slot, source.item))
    return false;
  if (target.item == source.item && target.count == source.count)
    return false;
  std::swap(target, source);
  return true;
}

int seed_creative_inventory(PlayerInventory* inventory, bool keep_existing) {
  if (inventory == nullptr)
    return 0;
  const mc::world::ItemRegistry& registry = mc::world::ItemRegistry::instance();
  if (!keep_existing)
    inventory->clear();
  inventory->window = 0;
  inventory->slots_reported = kPlayerMenuSlots;
  inventory->held_slot = std::clamp(inventory->held_slot, 0, kHotbarSlots - 1);
  static constexpr std::array<const char*, kHotbarSlots> kHotbar{
      "minecraft:stone",     "minecraft:grass_block", "minecraft:dirt",
      "minecraft:oak_planks", "minecraft:oak_log",     "minecraft:bricks",
      "minecraft:sand",      "minecraft:obsidian",    "minecraft:glowstone",
  };
  static constexpr std::array<const char*, kMainSlots> kMain{
      "minecraft:cobblestone",      "minecraft:stone_bricks",    "minecraft:glass",
      "minecraft:sandstone",        "minecraft:gravel",          "minecraft:deepslate",
      "minecraft:oak_leaves",       "minecraft:white_wool",      "minecraft:iron_block",
      "minecraft:gold_block",       "minecraft:diamond_block",   "minecraft:emerald_block",
      "minecraft:redstone_block",   "minecraft:bookshelf",       "minecraft:crafting_table",
      "minecraft:furnace",          "minecraft:chest",           "minecraft:torch",
      "minecraft:apple",            "minecraft:bread",           "minecraft:iron_pickaxe",
      "minecraft:diamond_sword",    "minecraft:iron_helmet",     "minecraft:iron_chestplate",
      "minecraft:iron_leggings",    "minecraft:iron_boots",      "minecraft:shield",
  };
  static constexpr std::array<int, kMainSlots> kMainCounts{
      64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 1,
      1,  1,  64, 16, 16, 1,  1,  1,  1,  1,  1,  1,
  };
  int written = 0;
  const auto put = [&](int menu_slot, const char* name, int count) {
    const auto id = registry.id_of(name);
    if (!id || menu_slot < 0 || menu_slot >= kPlayerMenuSlots)
      return;
    if (keep_existing && !inventory->slots[menu_slot].empty())
      return;
    const int stack = std::min(count, stack_limit(*id));
    if (stack <= 0)
      return;
    inventory->slots[menu_slot] = ItemStack{*id, stack};
    ++written;
  };
  for (int i = 0; i < kHotbarSlots; ++i)
    put(kHotbarMenuFirst + i, kHotbar[static_cast<std::size_t>(i)], 64);
  for (int i = 0; i < kMainSlots; ++i)
    put(kMainMenuFirst + i, kMain[static_cast<std::size_t>(i)],
        kMainCounts[static_cast<std::size_t>(i)]);
  return written;
}

bool read_item_stack(mc::net::Reader& reader, ItemStack* out, std::string* error) {
  std::uint32_t count = 0;
  if (!reader.varint(&count)) {
    *error = "an item stack's count is truncated";
    return false;
  }
  if (count == 0) {
    *out = ItemStack{};
    return true;
  }
  if (count > kMaxStackCount) {
    *error = "an item stack claims more items than a stack can hold";
    return false;
  }
  std::uint32_t item = 0;
  if (!reader.varint(&item) || item > kMaxItemId) {
    *error = "an item stack's item id is truncated or out of range";
    return false;
  }
  std::uint32_t added = 0, removed = 0;
  if (!reader.varint(&added) || !reader.varint(&removed)) {
    *error = "an item stack's component counts are truncated";
    return false;
  }
  if (added > kMaxComponents || removed > kMaxComponents) {
    *error = "an item stack claims more components than this client reads";
    return false;
  }
  for (std::uint32_t i = 0; i < added; ++i) {
    std::uint32_t type = 0;
    if (!reader.varint(&type)) {
      *error = "an item component's id is truncated";
      return false;
    }
    if (!skip_component_value(reader, type, error))
      return false;
  }
  // A removed component is a bare type id.
  for (std::uint32_t i = 0; i < removed; ++i) {
    if (!skip_varint(reader, error, "a removed component id"))
      return false;
  }
  out->item = static_cast<int>(item);
  out->count = static_cast<int>(count);
  return true;
}

int ContainerWindow::non_empty() const {
  int count = 0;
  for (const ItemStack& stack : slots) {
    if (!stack.empty())
      ++count;
  }
  return count;
}

void ContainerWindow::clear() {
  window = -1;
  menu_type = -1;
  state_id = 0;
  title.clear();
  slots.clear();
  carried = ItemStack{};
  data.clear();
  slots_reported = 0;
  updates = 0;
}

bool read_open_screen(const std::vector<std::uint8_t>& body, ContainerWindow* out,
                      std::string* error) {
  mc::net::Reader reader(body);
  std::uint32_t window = 0, menu_type = 0;
  if (!reader.varint(&window) || !reader.varint(&menu_type)) {
    *error = "Open Screen is truncated";
    return false;
  }
  std::string title;
  if (!read_component_label(reader, &title, error)) {
    *error = "Open Screen title: " + *error;
    return false;
  }
  out->clear();
  out->window = static_cast<int>(window);
  out->menu_type = static_cast<int>(menu_type);
  out->title = std::move(title);
  return true;
}

bool read_container_close(const std::vector<std::uint8_t>& body, ContainerWindow* out,
                          std::string* error) {
  mc::net::Reader reader(body);
  std::uint32_t window = 0;
  if (!reader.varint(&window)) {
    *error = "Container Close is truncated";
    return false;
  }
  if (out->window == static_cast<int>(window))
    out->clear();
  return true;
}

bool read_container_content(const std::vector<std::uint8_t>& body, PlayerInventory* out,
                            std::string* error, ContainerWindow* window_store) {
  mc::net::Reader reader(body);
  std::uint32_t window = 0, state = 0, count = 0;
  if (!reader.varint(&window) || !reader.varint(&state) || !reader.varint(&count)) {
    *error = "Set Container Content is truncated";
    return false;
  }
  if (count > kMaxSlots) {
    *error = "Set Container Content claims more slots than a menu has";
    return false;
  }
  // Decode every stack first: a component this build cannot walk fails the
  // packet whole, and a half-applied menu would be worse than the old one.
  ItemStack decoded[kMaxSlots];
  for (std::uint32_t i = 0; i < count; ++i) {
    if (!read_item_stack(reader, &decoded[i], error)) {
      *error = "Set Container Content slot " + std::to_string(i) + ": " + *error;
      return false;
    }
  }
  ItemStack carried;
  if (!read_item_stack(reader, &carried, error)) {
    *error = "Set Container Content carried stack: " + *error;
    return false;
  }
  // Only the player menu (window 0) is this client's inventory. `window` records
  // what the socket last said, so a slot update for another window is recognised
  // and dropped; the player menu's state id, slot count and cursor are its own,
  // and another window's content must not overwrite them — a client that waits
  // for a non-zero count (the inventory smoke does) would otherwise draw a hotbar
  // from a menu it never received, and a click would carry a stale state id.
  out->window = static_cast<int>(window);
  ++out->syncs;
  if (window != 0) {
    // A chest, a furnace or another block menu: the screen for the window
    // `open_screen` named keeps the stacks. Content for a window that is not the
    // open one has been decoded, and is dropped.
    if (window_store != nullptr && window_store->window == static_cast<int>(window)) {
      window_store->state_id = static_cast<int>(state);
      window_store->slots_reported = static_cast<int>(count);
      window_store->slots.assign(decoded, decoded + count);
      window_store->carried = carried;
    }
    return true;
  }
  // The player menu's own: its state id, its slot count and its cursor.
  out->state_id = static_cast<int>(state);
  out->slots_reported = static_cast<int>(count);
  for (int i = 0; i < kPlayerMenuSlots; ++i)
    out->slots[i] = i < static_cast<int>(count) ? decoded[i] : ItemStack{};
  out->carried = carried;
  return true;
}

bool read_container_slot(const std::vector<std::uint8_t>& body, PlayerInventory* out,
                         std::string* error, ContainerWindow* window_store) {
  mc::net::Reader reader(body);
  std::uint32_t window = 0, state = 0;
  std::uint16_t slot = 0;
  if (!reader.varint(&window) || !reader.varint(&state) || !reader.u16(&slot)) {
    *error = "Set Container Slot is truncated";
    return false;
  }
  ItemStack stack;
  if (!read_item_stack(reader, &stack, error)) {
    *error = "Set Container Slot: " + *error;
    return false;
  }
  if (window != 0) {
    if (window_store == nullptr || window_store->window != static_cast<int>(window))
      return true;
    const int container_slot = static_cast<std::int16_t>(slot);
    if (container_slot < 0 ||
        container_slot >= static_cast<int>(window_store->slots.size())) {
      *error = "Set Container Slot names slot " + std::to_string(container_slot) +
               ", which the open window does not have";
      return false;
    }
    window_store->slots[static_cast<std::size_t>(container_slot)] = stack;
    window_store->state_id = static_cast<int>(state);
    ++window_store->updates;
    return true;
  }
  out->state_id = static_cast<int>(state);
  const int menu_slot = static_cast<std::int16_t>(slot);
  if (menu_slot < 0 || menu_slot >= kPlayerMenuSlots) {
    *error = "Set Container Slot names menu slot " + std::to_string(menu_slot) +
             ", which the player menu does not have";
    return false;
  }
  out->slots[menu_slot] = stack;
  ++out->updates;
  return true;
}

namespace {

// The serverbound HashedStack: [u8 present][varint item][varint count]
// [varint added][varint removed]. The server compares only the item and count
// with its cursor, so a client that keeps no per-component hashes writes none.
void write_hashed_stack(mc::net::Writer& writer, const ItemStack& stack) {
  if (stack.empty()) {
    writer.u8(0);
    return;
  }
  writer.u8(1);
  writer.varint(static_cast<std::uint32_t>(stack.item));
  writer.varint(static_cast<std::uint32_t>(stack.count));
  writer.varint(0); // added components
  writer.varint(0); // removed components
}

} // namespace

bool read_container_data(const std::vector<std::uint8_t>& body, ContainerWindow* out,
                         std::string* error) {
  mc::net::Reader reader(body);
  std::uint32_t window = 0;
  std::uint16_t data_slot = 0, raw_value = 0;
  if (!reader.varint(&window) || !reader.u16(&data_slot) || !reader.u16(&raw_value)) {
    *error = "Set Container Data is truncated";
    return false;
  }
  if (out->window != static_cast<int>(window))
    return true; // another window's data, or none open: decoded and dropped
  const int slot = static_cast<std::int16_t>(data_slot);
  if (slot < 0 || slot >= kMaxWindowDataSlots) {
    *error = "Set Container Data names data slot " + std::to_string(slot) +
             ", which no menu has";
    return false;
  }
  if (static_cast<std::size_t>(slot) >= out->data.size())
    out->data.resize(static_cast<std::size_t>(slot) + 1, 0);
  out->data[static_cast<std::size_t>(slot)] = static_cast<std::int16_t>(raw_value);
  return true;
}

bool read_cursor_item(const std::vector<std::uint8_t>& body, ContainerWindow* out,
                      std::string* error) {
  mc::net::Reader reader(body);
  ItemStack cursor;
  if (!read_item_stack(reader, &cursor, error)) {
    *error = "Set Cursor Item: " + *error;
    return false;
  }
  out->carried = cursor;
  return true;
}

std::vector<std::uint8_t> write_container_click(
    int window, int state_id, int slot, int button, int click_type, const ItemStack& carried,
    const std::vector<std::pair<int, ItemStack>>& changed) {
  mc::net::Writer writer;
  writer.varint(static_cast<std::uint32_t>(window));
  writer.varint(static_cast<std::uint32_t>(state_id));
  // The menu slot is a short, and -1 (a click outside the window) rides as
  // 0xFFFF.
  writer.u16(static_cast<std::uint16_t>(static_cast<std::int16_t>(slot)));
  writer.u8(static_cast<std::uint8_t>(button));
  writer.varint(static_cast<std::uint32_t>(click_type));
  writer.varint(static_cast<std::uint32_t>(changed.size()));
  for (const auto& [changed_slot, predicted] : changed) {
    writer.u16(static_cast<std::uint16_t>(static_cast<std::int16_t>(changed_slot)));
    write_hashed_stack(writer, predicted);
  }
  write_hashed_stack(writer, carried);
  return std::move(writer).take();
}

} // namespace mc::client
