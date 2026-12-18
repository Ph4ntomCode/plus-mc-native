// SPDX-License-Identifier: GPL-3.0-or-later
//
// `EntityType.updateInterval()`: how many server ticks apart a tracked entity's
// movement is sent. Vanilla's `ServerEntity.sendChanges` gates its move/rotate
// block on `this.tickCount % this.updateInterval == 0` (or `hasImpulse`, or a
// dirty synched datum, which forces the block early). The builder's default is
// 3; a type that wants a slower stream overrides it — an arrow 20, a dropped
// item 20, a potion or a thrown item 10, the player 2 — and a type that never
// needs a position stream at all (a cloud, a frame, a leash knot) asks for
// `Integer.MAX_VALUE`.
//
// The engine's entity relay used to send a moved entity's position every tick,
// which ported each type's *range* (world/entity_tracking_table.h) but not its
// *rate*. The relay now asks this table, one call per kind, before it builds a
// movement packet; see `entity_sync_due`.
//
// Where the numbers come from: the 26.2 data probe (`data/vanilla/26.2/
// entity_types.tsv`) has no column for this — it is code on `EntityType.Builder`,
// not registry data — so the table is read from the vanilla source instead
// (`net/minecraft/world/EntityTypes.java`, 1.21.11, cross-checked against
// 1.20.1: every override below is identical in both). The default is the
// builder's 3. Types this engine does not simulate are absent and fall through
// to that default.
//
// The *phase* is the server's tick index, not vanilla's per-pairing
// `ServerEntity.tickCount`: an entity's syncs then land on the ticks divisible
// by its interval rather than on ticks offset by when it was first paired. The
// rate, which is what the type asks for, is exactly the ported property; the
// phase is unobservable on the wire beyond which tick inside the interval a
// packet arrives on.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <utility>
#include <vector>

namespace mc::world {

// `Integer.MAX_VALUE`: the type's movement is never sent in practice (`tick %
// MAX_VALUE == 0` holds only at tick 0 and at the interval's own multiple,
// 2^31 - 1 ticks — three and a half years — later).
inline constexpr uint32_t kEntityUpdateIntervalNever = 2147483647u;
// `private int updateInterval = 3;` in `EntityType.Builder`.
inline constexpr uint32_t kDefaultEntityUpdateInterval = 3;

// The network registry id -> `EntityType.updateInterval()`. The ids are the
// ones this engine's relays carry (protocol/ids.h); entity_update_interval_test
// pins them against those constants so a registry renumbering cannot silently
// retarget the table.
constexpr uint32_t entity_update_interval(uint32_t type_id) {
  switch (type_id) {
  case 2: // minecraft:allay
    return 2;
  case 3: // minecraft:area_effect_cloud
    return kEntityUpdateIntervalNever;
  case 6: // minecraft:arrow
    return 20;
  case 40: // minecraft:egg
    return 10;
  case 45: // minecraft:ender_pearl
    return 10;
  case 50: // minecraft:experience_orb
    return 20;
  case 72: // minecraft:item
    return 20;
  case 108: // minecraft:splash_potion
  case 109: // minecraft:lingering_potion
    return 10;
  case 123: // minecraft:snowball
    return 10;
  case 126: // minecraft:spectral_arrow
    return 20;
  case 136: // minecraft:tnt
    return 10;
  case 151: // minecraft:wither_skull
    return 10;
  case 159: // minecraft:player
    return 2;
  default:
    return kDefaultEntityUpdateInterval;
  }
}

// Whether the relay owes this type a movement packet on `tick` — vanilla's
// `tickCount % updateInterval == 0`. Tick 0 is due for every type (that is
// vanilla's first `sendChanges`), and a negative index — which the tick counter
// never produces — is treated as due rather than silently dropping the packet.
constexpr bool entity_sync_due(uint32_t type_id, int64_t tick) {
  const uint32_t interval = entity_update_interval(type_id);
  if (interval <= 1 || tick <= 0)
    return true;
  return static_cast<uint64_t>(tick) % static_cast<uint64_t>(interval) == 0;
}

// The gate, and the state a per-tick "moved" list cannot carry: a report's
// "moved" list only holds entities that changed position on *this* tick, so an
// entity that walks during ticks 18 and 19 and stops on 19 is absent from tick
// 20's list. A gate that only looked at fresh movement would never send the
// position it came to rest at, and the client would keep the penultimate one
// for the entity's whole life. Vanilla's `ServerEntity` runs every tick for
// every tracked entity and, on the due tick, compares against the position it
// last sent, so the rest position goes out within one interval.
//
// `schedule_movement_syncs` is that comparison: it replaces `syncs` with the
// ones due on `tick`, keeps the latest sync of an entity whose type is not due
// in `pending`, and sends a kept one on its next due tick even though the entity
// did not move then. `enabled` false is the pre-rate arm
// (PLUSMC_ENTITY_SYNC_RATES=0): every sync goes out and no state is kept.
// `keep` forces one out anyway — vanilla's `hasImpulse || dataDirty` clause, the
// arrow whose in-ground datum changed. Survivors keep their order: the fresh
// ones in population order, then the waiting ones in id order. The return value
// is how many syncs were stored for a later due tick: zero on the pre-rate arm,
// and a number a relay can report as its own evidence that the kept-sync path
// ran on the wire.
template <typename Sync, typename TypeOf, typename Keep>
std::size_t schedule_movement_syncs(std::map<int32_t, Sync>& pending, std::vector<Sync>& syncs,
                                    int64_t tick, bool enabled, TypeOf type_of, Keep keep) {
  std::vector<Sync> fresh = std::move(syncs);
  syncs.clear();
  if (!enabled) {
    syncs = std::move(fresh);
    pending.clear();
    return 0;
  }
  std::size_t kept = 0;
  for (const Sync& sync : fresh) {
    if (keep(sync) || entity_sync_due(type_of(sync), tick)) {
      syncs.push_back(sync);
      pending.erase(sync.entity_id);
    } else {
      pending[sync.entity_id] = sync;
      ++kept;
    }
  }
  for (auto it = pending.begin(); it != pending.end();) {
    if (entity_sync_due(type_of(it->second), tick)) {
      syncs.push_back(it->second);
      it = pending.erase(it);
    } else {
      ++it;
    }
  }
  return kept;
}

template <typename Sync, typename TypeOf>
std::size_t schedule_movement_syncs(std::map<int32_t, Sync>& pending, std::vector<Sync>& syncs,
                                    int64_t tick, bool enabled, TypeOf type_of) {
  return schedule_movement_syncs(pending, syncs, tick, enabled, type_of,
                                 [](const Sync&) { return false; });
}

} // namespace mc::world
