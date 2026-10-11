// SPDX-License-Identifier: GPL-3.0-or-later
//
// Enchantments: the minecraft:enchantment registry as the engine reads it, and
// the two parts of the enchantment machinery a hit needs —
// EnchantmentHelper.getDamageProtection (Phase 3 milestone G) and the melee
// value effects, EnchantmentHelper.modifyDamage/modifyKnockback (Phase 4
// milestone G).
//
// The table itself is generated (world/enchantment_table.h) from
// data/minecraft/enchantment plus the captured wire order, because
// minecraft:enchantment is a *datapack* registry: the id that a
// `minecraft:enchantments` item component carries is the index in the order the
// client was told during configuration, not any built-in registration order.
//
// What is modelled, and what is deliberately not: of the 31 data-driven
// enchantment effect components, five are applied. `minecraft:damage_protection`
// is what makes Protection, Blast Protection, Fire Protection, Projectile
// Protection and Feather Falling turn damage aside; `minecraft:damage` and
// `minecraft:knockback` are the melee hooks — Sharpness' unconditional add,
// Smite's and Bane of Arthropods' against the victim's own entity type,
// Impaling's likewise, Knockback's and Punch's push;
// `minecraft:smash_damage_per_fallen_block` is Density's damage per fallen
// block, the one hook that is a *rate* rather than a flat bonus (the mace's
// smash multiplies it by the attacker's fall distance — world/combat.h's
// `mace_smash_bonus`); and `minecraft:attributes` is read for Sweeping Edge's
// `sweeping_damage_ratio` alone. The generated table records
// which components every enchantment carries (the `effects` bitmask), so an
// enchantment whose only effect is, say, `minecraft:post_attack` (Fire Aspect) or
// `minecraft:projectile_piercing` (Piercing) is *visible* as unimplemented rather
// than silently inert — see docs/PHASE3.md for the list.
//
// Two of those five reach the entity-type tags vanilla gates them on. The
// generator expands `#minecraft:sensitive_to_smite` and friends into
// world/entity_type_tags.h (nested tag references resolved), so the requirement
// is evaluated against a *name* and stays correct for a type this engine has no
// mob row for — which is the reason Power's `minecraft:arrows` gate is
// implementable here at all.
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

// --- the melee hooks --------------------------------------------------------

// The value effects a *weapon* contributes against one victim, as the four
// deltas the swing consumes. Nothing here depends on a damage type: a melee
// swing's source is `minecraft:player_attack` whatever the weapon, and
// `minecraft:mace_smash` while the mace's smash gate holds, and no one of the
// four reads it.
struct MeleeEnchantments {
  float damage = 0.0f;       // EnchantmentHelper.modifyDamage's delta
  float knockback = 0.0f;    // EnchantmentHelper.modifyKnockback's delta
  float sweep_ratio = 0.0f;  // Attributes.SWEEPING_DAMAGE_RATIO (Sweeping Edge)
  // EnchantmentHelper.modifyFallBasedDamage's delta — Density's add per fallen
  // block, which only the mace's smash has a fall distance for.
  float smash_damage = 0.0f;
};

// EnchantmentHelper.modifyDamage + modifyKnockback + modifyFallBasedDamage +
// AttributeInstance for one weapon stack, against one victim.
//
// `victim_type` is the `minecraft:entity_type` name the requirements' `entity:
// this` tag is tested against (Smite's zombie) and `attacker_type` the one a
// `direct_attacker` requirement is (Power's arrow, which a player's melee swing
// never is). Both are names rather than ids for the reason the tag table holds
// names: vanilla tests the tag, not a registry entry this engine happens to have.
MeleeEnchantments item_melee_enchantments(const ItemStack& stack,
                                          std::string_view victim_type,
                                          std::string_view attacker_type);

} // namespace mc::world
