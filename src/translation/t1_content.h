// SPDX-License-Identifier: GPL-3.0-or-later
//
// Content adapters for the 1.21.11 translated play path.
//
// The canonical 26.3 column is re-encoded through this table: block states are
// matched by name/properties against 1.21.11's own built-in registry, items,
// entity types and menu types are projected by generated registry maps, and
// the client's configuration supplies the biome order.
#pragma once

#include <cstdint>
#include <vector>

#include "net/byte_buffer.h"
#include "world/effect.h"
#include "world/item.h"
#include "world/registry.h"

namespace mc::translation::t1 {

// Block-state table for a 1.21.11 client. Unknown canonical states resolve to
// air rather than failing the whole chunk.
const world::BlockStateTable& block_states();

// Built-in registry ids. Items, entity types and menu types are not in the
// synchronized configuration registries, so these come from the generated
// maps in t1_registries.generated.h. Each returns -1 when 1.21.11 has no entry
// with the canonical name.
int32_t target_item_id(int32_t canonical_item_id);
// Reverse lookup for a serverbound HashedStack.
int32_t canonical_item_id(int32_t target_item_id);
int32_t target_entity_type_id(int32_t canonical_entity_type_id);
int32_t target_menu_id(int32_t canonical_menu_id);

// Writes an ItemStack using 1.21.11's count/item/patch layout, projected the
// way the canonical and T0 writers are: the item id, the component type ids
// (`t1_item_components.generated.h`, from 1.21.11's own data-generator report)
// and the enchantment/potion/effect/trim registry ids inside the four modelled
// components are all re-mapped by name. A component 1.21.11 does not have is
// dropped; opaque components keep their type id remap and their bytes. The
// payload shapes are the ones `world::write_item_stack` writes for 26.3, which
// are the same compositions 1.21.11 uses. A 0-count write means the target
// release does not have the item.
void write_item_stack(mc::net::Writer& w, const mc::world::ItemStack& stack);

// The reverse projection: a stack 1.21.11 sent (the creative screen's
// `set_creative_mode_slot`) read back into canonical ids. The item, the four
// modelled components and every registry id inside them are mapped back by
// name; a component 1.21.11 has that 26.3 does not is dropped, and an opaque
// payload keeps its bytes. Returns false on a truncated body or an item the
// canonical registry does not know (there is no canonical stack to write).
bool read_item_stack(mc::net::Reader& r, mc::world::ItemStack* out);
// Reverse component-id lookup; -1 when 26.3 has no such component.
int32_t canonical_component_id(int32_t target_component_id);

// Appends one 1.21.11 synched-data entry and the `0xFF` terminator: `[index]
// [serializer id][value]`. The ids are 1.21.11's own
// (`t1_mob_metadata.generated.h`, read out of the release's bytecode): 1.20.5
// reordered `LivingEntity`'s accessors, so health is index 13 there with the
// float serializer, not 26.3's index 9 — sending the canonical index would name
// the *effect particle list* and the client would read a float as a list.
// The baby bit kept index 16 (Mob's flags are 15 on both), and the BOOLEAN
// serializer is 8 on both.
void write_entity_data_health(mc::net::Writer& w, float health);
void write_entity_data_baby(mc::net::Writer& w, bool baby);

// Appends 1.21.11's `Villager.DATA_VILLAGER_DATA` entry and the `0xFF`
// terminator: `[index][serializer id][type][profession][level]`. The index is 18
// there, not 26.3's 19: `AbstractVillager` appends its `DATA_UNHAPPY_COUNTER`
// first, so the villager value lands one slot earlier even though the release
// is older. 1.21.11's `Villager` defines exactly one value (the generator
// measures the class chain), so there is no `DATA_VILLAGER_DATA_FINALIZED` word
// to follow it — 26.3 added that accessor, and a 1.21.11 client has no business
// receiving one.
//
// The two registry ids are re-mapped by name through
// `t1_villager_registries.generated.h` (both releases' own data-generator
// reports): the canonical values are `world/trade.h`'s enum order, and 1.21.11's
// ids are its report's. A type or profession 1.21.11 does not have returns
// false and writes nothing — the caller drops the word rather than send an id
// the client would resolve as a different villager.
bool write_entity_data_villager(mc::net::Writer& w, uint8_t type, uint8_t profession, int level);

// Appends 1.21.11's `LivingEntity.DATA_EFFECT_PARTICLES` entry: `[index][17]
// [count]` and then, per entry, the particle's own `minecraft:particle_type` id
// and — only for the tintable `minecraft:entity_effect` — the u32 colour. The
// index is 9 there and 10 on 26.3: this release's `LivingEntity` puts health at
// 13, after the arrow and stinger counts, and the two effect values before
// them; `t1_mob_metadata.generated.h` is what measures the order.
//
// The particle ids are re-mapped through `translation/particle_ids.h`: 1.21.11
// registers `entity_effect` at 21 (26.3 has 28) and the two omens at 111/112
// (26.3 has 123/124), so the canonical ids are not valid on this wire. An id
// with no counterpart returns false and writes nothing — a truncated list is a
// different value, not a shorter one.
bool write_entity_data_effect_particles(mc::net::Writer& w,
                                        const std::vector<mc::world::EffectParticle>& particles);

// Appends 1.21.11's `LivingEntity.DATA_EFFECT_AMBIENCE_ID` entry (index 10, the
// BOOLEAN serializer): `LivingEntity.areAllEffectsAmbient`, the byte that makes
// the client draw the swirls sparsely. 26.3 keeps it at 11.
void write_entity_data_effect_ambience(mc::net::Writer& w, bool ambience);

} // namespace mc::translation::t1
