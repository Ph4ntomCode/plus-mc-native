// SPDX-License-Identifier: GPL-3.0-or-later
//
// The reverse of a tier's `write_item_stack`: an ItemStack a legacy client sent
// in that release's own item and data-component ids, read into the canonical
// form.
//
// The forward writers project canonical ids onto the target release. A
// serverbound stack — the creative screen's `set_creative_mode_slot` is the one
// packet that carries a whole stack — has to be projected back, or the
// canonical stack would carry 1.21.11's component ids and be re-emitted under
// the wrong type (an enchantment naming another enchantment, a trim read as an
// opaque blob). The four components the engine models — damage, enchantments,
// potion contents and armour trim — are parsed term by term with their registry
// ids mapped back. A component the engine does not model is carried verbatim
// under its canonical type id, exactly as `world::read_item_stack` does for the
// canonical wire. An item or component the canonical registry has no entry for
// is dropped rather than guessed at.
#pragma once

#include <cstdint>

#include "net/byte_buffer.h"
#include "world/item.h"

namespace mc::translation {

// A tier's reverse lookups. Each returns the canonical id, or -1 when the
// target id names nothing the canonical registry has. `context` carries
// whatever the tier needs (the T0 tables are selected by protocol).
struct ProjectedItemMaps {
  void* context = nullptr;
  int32_t (*canonical_item)(void* context, int32_t target) = nullptr;
  int32_t (*canonical_component)(void* context, int32_t target) = nullptr;
  int32_t (*canonical_enchantment)(void* context, int32_t target) = nullptr;
  int32_t (*canonical_potion)(void* context, int32_t target) = nullptr;
  int32_t (*canonical_mob_effect)(void* context, int32_t target) = nullptr;
  int32_t (*canonical_trim_material)(void* context, int32_t target) = nullptr;
  int32_t (*canonical_trim_pattern)(void* context, int32_t target) = nullptr;
};

// `[count][item][DataComponentPatch]` in the target release's ids. Returns
// false on a truncated body (the caller drops the packet); an empty stack is a
// successful read. An item id the canonical registry does not know is a false
// return, because there is no canonical stack to write.
bool read_projected_item_stack(mc::net::Reader& r, const ProjectedItemMaps& maps,
                               mc::world::ItemStack* out);

} // namespace mc::translation
