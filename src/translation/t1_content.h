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

#include "net/byte_buffer.h"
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

// Writes an ItemStack using 1.21.11's count/item/patch layout. The item id is
// projected; the component patch is currently empty because 1.21.11's
// component registry and some payload codecs predate the canonical release.
// A 0-count write means the target release does not have the item.
void write_item_stack(mc::net::Writer& w, const mc::world::ItemStack& stack);

} // namespace mc::translation::t1
