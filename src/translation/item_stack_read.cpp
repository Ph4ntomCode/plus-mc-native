// SPDX-License-Identifier: GPL-3.0-or-later
#include "translation/item_stack_read.h"

#include <algorithm>
#include <string>
#include <utility>

#include "world/effect.h"
#include "world/item_registry.h"

namespace mc::translation {

namespace {

// MobEffectInstance.Details.STREAM_CODEC, the shape `write_effect_details`
// writes: amplifier, duration, the three flags and an optional hidden layer.
// The hidden layer is a self-reference in vanilla, so the reader bounds the
// chain instead of trusting the body to end.
constexpr int kMaxHiddenEffectDepth = 8;
constexpr uint32_t kMaxPotionEffects = 64;

bool read_effect_details(mc::net::Reader& r, const ProjectedItemMaps& maps,
                         mc::world::MobEffectInstance* out, int depth) {
  uint32_t amplifier = 0, duration = 0;
  uint8_t ambient = 0, visible = 0, show_icon = 0, has_hidden = 0;
  if (!r.varint(&amplifier) || !r.varint(&duration) || !r.u8(&ambient) || !r.u8(&visible) ||
      !r.u8(&show_icon) || !r.u8(&has_hidden))
    return false;
  out->amplifier = static_cast<int>(amplifier);
  out->duration = static_cast<int>(duration);
  out->ambient = ambient != 0;
  out->visible = visible != 0;
  out->show_icon = show_icon != 0;
  if (has_hidden == 0)
    return true;
  if (depth >= kMaxHiddenEffectDepth)
    return false;
  // The hidden layer is a whole instance, so it carries its own effect id.
  uint32_t effect = 0;
  if (!r.varint(&effect))
    return false;
  const int32_t canonical = maps.canonical_mob_effect(maps.context, static_cast<int32_t>(effect));
  if (canonical < 0)
    return false;
  mc::world::MobEffectInstance hidden;
  hidden.effect = canonical;
  if (!read_effect_details(r, maps, &hidden, depth + 1))
    return false;
  out->hidden = {std::move(hidden)};
  return true;
}

// PotionContents.STREAM_CODEC, the shape `write_target_potion_contents`
// writes. An effect the canonical registry cannot name is skipped; a list the
// body does not contain in full fails, and the caller drops the component.
bool read_potion_contents(mc::net::Reader& r, const ProjectedItemMaps& maps,
                          mc::world::StackPotionContents* out) {
  uint8_t has_potion = 0, has_color = 0, has_name = 0;
  if (!r.u8(&has_potion))
    return false;
  if (has_potion != 0) {
    uint32_t potion = 0;
    if (!r.varint(&potion))
      return false;
    out->potion = maps.canonical_potion(maps.context, static_cast<int32_t>(potion));
  }
  if (!r.u8(&has_color))
    return false;
  if (has_color != 0) {
    uint32_t color = 0;
    if (!r.u32(&color))
      return false;
    out->custom_color = static_cast<int32_t>(color);
  }
  uint32_t count = 0;
  if (!r.varint(&count) || count > kMaxPotionEffects)
    return false;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t effect = 0;
    if (!r.varint(&effect))
      return false;
    const int32_t canonical = maps.canonical_mob_effect(maps.context, static_cast<int32_t>(effect));
    mc::world::MobEffectInstance instance;
    instance.effect = canonical;
    if (!read_effect_details(r, maps, &instance, 0))
      return false;
    if (canonical >= 0)
      out->custom_effects.push_back(std::move(instance));
  }
  if (!r.u8(&has_name))
    return false;
  if (has_name != 0) {
    std::string name;
    if (!r.string(&name))
      return false;
    out->custom_name = std::move(name);
  }
  return true;
}

} // namespace

bool read_projected_item_stack(mc::net::Reader& r, const ProjectedItemMaps& maps,
                               mc::world::ItemStack* out) {
  out->clear();
  uint32_t count = 0;
  if (!r.varint(&count))
    return false;
  if (count == 0)
    return true;
  uint32_t item = 0;
  if (!r.varint(&item))
    return false;
  const int32_t canonical_item =
      maps.canonical_item(maps.context, static_cast<int32_t>(item));
  if (canonical_item < 0)
    return false;
  // The same invariant the canonical reader enforces. A VarInt of 2^32-1
  // narrows to -1, which `empty()` reports as empty and every downstream
  // `count > max_stack_size()` test accepts.
  if (count > static_cast<uint32_t>(
                  mc::world::ItemRegistry::instance().max_stack_size(canonical_item)))
    return false;
  out->item = canonical_item;
  out->count = static_cast<int32_t>(count);

  uint32_t added = 0, removed = 0;
  if (!r.varint(&added) || !r.varint(&removed))
    return false;
  for (uint32_t i = 0; i < added; ++i) {
    uint32_t target_type = 0, len = 0;
    if (!r.varint(&target_type) || !r.varint(&len))
      return false;
    // The value is length-delimited, so a component the canonical registry has
    // no entry for is skipped by its own length and cannot shift the next one.
    std::vector<uint8_t> value;
    if (!r.bytes(len, &value))
      return false;
    const int32_t type =
        maps.canonical_component(maps.context, static_cast<int32_t>(target_type));
    if (type < 0)
      continue; // no canonical component with this name: drop it
    // A modelled component whose payload does not read in full is dropped, the
    // same way an unmodelled one is: the stack still has a nameable item, and
    // one unreadable component is not a reason to discard the write.
    mc::net::Reader value_reader(value);
    if (type == mc::world::kComponentDamageId) {
      uint32_t damage = 0;
      if (value_reader.varint(&damage))
        out->damage = static_cast<int32_t>(damage);
    } else if (type == mc::world::kComponentEnchantmentsId) {
      uint32_t entries = 0;
      if (!value_reader.varint(&entries) || entries > mc::world::kMaxEnchantmentsPerStack)
        continue;
      for (uint32_t e = 0; e < entries; ++e) {
        uint32_t target_enchantment = 0, level = 0;
        if (!value_reader.varint(&target_enchantment) || !value_reader.varint(&level))
          break;
        const int32_t canonical =
            maps.canonical_enchantment(maps.context, static_cast<int32_t>(target_enchantment));
        if (canonical >= 0)
          out->enchantments.push_back({canonical, static_cast<int32_t>(level)});
      }
    } else if (type == mc::world::kComponentPotionContentsId) {
      mc::world::StackPotionContents contents;
      if (read_potion_contents(value_reader, maps, &contents))
        out->potion_contents = std::move(contents);
    } else if (type == mc::world::kComponentTrimId) {
      uint32_t material = 0, pattern = 0;
      if (!value_reader.varint(&material) || !value_reader.varint(&pattern))
        continue;
      // The wire carries `id + 1`, because 0 is a direct holder.
      mc::world::StackArmorTrim trim;
      if (material > 0 && pattern > 0) {
        trim.material =
            maps.canonical_trim_material(maps.context, static_cast<int32_t>(material - 1));
        trim.pattern = maps.canonical_trim_pattern(maps.context, static_cast<int32_t>(pattern - 1));
      }
      if (trim.complete())
        out->trim = trim;
    } else {
      // Carried opaquely, under the canonical type id, exactly as the
      // canonical serverbound reader carries it.
      out->raw_components.push_back({type, std::move(value)});
    }
  }
  for (uint32_t i = 0; i < removed; ++i) {
    uint32_t type = 0;
    if (!r.varint(&type))
      return false;
  }
  // The canonical form keeps enchantments sorted, so the wire order of the
  // client's map does not make two equal stacks compare unequal.
  std::sort(out->enchantments.begin(), out->enchantments.end(),
            [](const mc::world::ItemEnchantment& a, const mc::world::ItemEnchantment& b) {
              return a.enchantment < b.enchantment;
            });
  return true;
}

} // namespace mc::translation
