// SPDX-License-Identifier: GPL-3.0-or-later
//
// Enchantments: the minecraft:enchantment registry as the engine reads it, and
// the one part of the enchantment machinery the damage pipeline needs —
// EnchantmentHelper.getDamageProtection (Phase 3 milestone G).
//
// The table itself is generated (world/enchantment_table.h) from
// data/minecraft/enchantment plus the captured wire order, because
// minecraft:enchantment is a *datapack* registry: the id that a
// `minecraft:enchantments` item component carries is the index in the order the
// client was told during configuration, not any built-in registration order.
//
// What is modelled, and what is deliberately not: of the 31 data-driven
// enchantment effect components, exactly one is applied —
// `minecraft:damage_protection`, which is what makes Protection, Blast
// Protection, Fire Protection, Projectile Protection and Feather Falling turn
// damage aside. The generated table records which components every enchantment
// carries (the `effects` bitmask), so an enchantment whose only effect is
// `minecraft:damage` (Sharpness) or `minecraft:attributes` (Depth Strider) is
// *visible* as unimplemented rather than silently inert — see docs/PHASE3.md
// for the list. Those components are gated on predicates this server has no
// registry for (entity-type properties for Smite, the attacker's projectile for
// Power), which is why the boundary sits here.
//
// An item's enchantments live on the ItemStack (see world/item.h), and the
// `minecraft:enchantments` component is written and read on the wire, so a real
// client draws the glint and lists them in the tooltip.
#pragma once

#include <cstdint>
#include <string_view>

#include "world/damage_table.h"
#include "world/enchantment_table.h"
#include "world/item.h"

namespace mc::world {

// --- the registry -----------------------------------------------------------

// nullptr for an unknown or malformed name ("protection" is normalized first,
// and so is the full "minecraft:protection").
const GeneratedEnchantment* enchantment_by_name(std::string_view name);
// nullptr when the id is out of range.
const GeneratedEnchantment* enchantment_by_id(int32_t id);
// Registry index (== the wire id), or -1.
int32_t enchantment_id_of(const GeneratedEnchantment& enchantment);

// --- applicability ----------------------------------------------------------

// Enchantment.canEnchant(ItemStack): `supported_items.contains(item)`. This is
// the check `/enchant` reports as `commands.enchant.failed.incompatible`.
bool enchantment_supports_item(const GeneratedEnchantment& enchantment, int32_t item_id);

// Enchantment.matchingSlot for one slot bit (kEnchantSlot*). The mask is a union
// of single-slot bits, so this is the whole of EquipmentSlotGroup.test.
bool enchantment_applies_to_slot(const GeneratedEnchantment& enchantment, uint8_t slot);

// EnchantmentHelper.isEnchantmentCompatible: no existing enchantment may be
// incompatible with the candidate, where Enchantment.areCompatible is false for
// two *equal* holders as well as for an exclusive set. The consequence is
// vanilla's: `/enchant` on an item that already carries the same enchantment is
// refused as incompatible, even at a different level.
bool enchantment_compatible_with(const ItemStack& stack, const GeneratedEnchantment& candidate);

// --- damage protection ------------------------------------------------------

// One equipment slot as EnchantmentHelper.runIterationOnEquipment walks them:
// every slot an enchantment can sit in, with the kEnchantSlot* bit that
// Enchantment.matchingSlot tests. The stack is held by value rather than by
// pointer so an equipment list can outlive the inventory it was read from —
// `runIterationOnEquipment` copies nothing, but a borrowed pointer into a
// mutated inventory is the kind of thing that stops being true later. An empty
// stack is skipped, as vanilla skips one.
struct EquipmentEntry {
  uint8_t slot = 0;
  ItemStack stack;
};

// The summed minecraft:damage_protection of one stack in one slot against
// `type`: 0.0 when the stack carries nothing that applies. Exposed separately
// so a test can pin a single piece.
float item_damage_protection(const ItemStack& stack, uint8_t slot,
                             const GeneratedDamageType& type);

// EnchantmentHelper.getDamageProtection: the total the equipment contributes,
// which LivingEntity.getDamageAfterMagicAbsorb hands to
// CombatRules.getDamageAfterMagicAbsorb.
float damage_protection(const EquipmentEntry* equipment, int count,
                        const GeneratedDamageType& type);

} // namespace mc::world
