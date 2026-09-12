// SPDX-License-Identifier: GPL-3.0-or-later
//
// Clientbound entity packets emitted by the block-drop path (Milestone F).
// Kept in a header, not a .cpp, so the byte layout can be pinned by a unit test
// without a live client (mirrors the vanilla 26.2 codecs exactly).
#pragma once

#include <cstdint>
#include <utility>
#include <vector>

#include "net/byte_buffer.h"
#include "protocol/ids.h"
#include "protocol/lp_vec.h"

namespace mc::server {

// Index of ItemEntity.DATA_ITEM in synched-entity-data order: Entity defines 8
// values (flags, air supply, custom name, name visible, silent, no gravity,
// pose, frozen ticks), so the first ItemEntity accessor lands on 8.
constexpr uint8_t kItemEntityItemIndex = 8;

// ITEM_STACK serializer id — EntityDataSerializers registration order is
// BYTE, INT, LONG, FLOAT, STRING, COMPONENT, OPTIONAL_COMPONENT, ITEM_STACK.
constexpr uint32_t kItemStackSerializerId = 7;

// One item entity's item stack, as Set Entity Data carries it:
//
//   0x63 set_entity_data:  varint entity id, then repeated
//                          [u8 data index][varint serializer id][value],
//                          terminated by 0xFF.
//   ITEM_STACK value:      ItemStack.OPTIONAL_STREAM_CODEC = varint count
//                          (0 = empty), then Item.STREAM_CODEC (registry
//                          varint) and the DataComponentPatch (empty patch =
//                          two zero varints).
//
// Note: there is NO byte between the count and the item id — the 1.20.5+ stack
// format dropped the old "present" flag (empty is count == 0). An extra byte
// here desyncs the client's decoder for the rest of the packet.
inline std::vector<uint8_t> make_item_entity_data(int32_t eid, int32_t item_id, int32_t count) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlaySetEntityDataId));
  w.varint(static_cast<uint32_t>(eid));
  w.u8(kItemEntityItemIndex);
  w.varint(kItemStackSerializerId);
  w.varint(static_cast<uint32_t>(count));
  w.varint(static_cast<uint32_t>(item_id));
  w.varint(0); // DataComponentPatch: no added components
  w.varint(0); // DataComponentPatch: no removed components
  w.u8(0xFF);  // end of synched data
  return std::move(w).take();
}

// Clientbound Add Entity (0x01) for a dropped item. Velocity is the zero
// LpVec3 (a single 0x00 byte), which is what vanilla sends for a drop's first
// update; there is no item physics yet, so the stack rests where it spawned.
inline std::vector<uint8_t> make_item_entity_spawn(int32_t eid, const uint8_t uuid[16], double x,
                                                   double y, double z) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlaySpawnEntityId));
  w.varint(static_cast<uint32_t>(eid));
  w.bytes(uuid, 16);
  w.varint(mc::protocol::kItemEntityTypeId);
  w.f64(x);
  w.f64(y);
  w.f64(z);
  mc::protocol::write_lp_vec3(w, 0.0, 0.0, 0.0);
  w.u8(0); // xRot
  w.u8(0); // yRot
  w.u8(0); // yHeadRot
  w.varint(0);
  return std::move(w).take();
}

} // namespace mc::server
