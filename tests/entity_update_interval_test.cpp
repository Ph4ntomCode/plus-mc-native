// SPDX-License-Identifier: GPL-3.0-or-later
//
// The per-type entity sync rate (src/world/entity_update_interval.h,
// docs/MOB_VISIBILITY.md): `EntityType.updateInterval()` and the
// `ServerEntity.sendChanges` rule the relay applies with it.
//
// Two properties are load-bearing and are what this test exists to pin:
//
//   * **The ids are the relay's ids.** The table is keyed by the network
//     registry id, and the kinds it names are exactly the ones the engine's
//     relays carry. Each value is checked against protocol/ids.h rather than
//     against a literal twice, so a registry renumbering fails here instead of
//     silently giving arrows the item interval.
//   * **The rule is vanilla's.** A type is due on tick 0, on every multiple of
//     its interval after that, and nowhere in between; a type that never
//     streams (`Integer.MAX_VALUE`) is due only at 0.
//
// Usage: entity_update_interval_test
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

#include "protocol/ids.h"
#include "world/entity_update_interval.h"
#include "world/living_entity_table.h"

namespace {

int failures = 0;

void check(bool ok, const char* what, int line) {
  if (ok)
    return;
  std::fprintf(stderr, "FAIL line %d: %s\n", line, what);
  ++failures;
}

#define CHECK(cond) check((cond), #cond, __LINE__)

using mc::world::entity_sync_due;
using mc::world::entity_update_interval;
using mc::world::kDefaultEntityUpdateInterval;
using mc::world::kEntityUpdateIntervalNever;
using mc::world::schedule_movement_syncs;

// The living table's id for a name. The allay is the one simulated mob with an
// override, and the pig is the default; taking both from the generated table
// means the test and the table cannot disagree about what id 2 is.
uint32_t living_type_id(const char* name) {
  for (const mc::world::LivingEntityType& type : mc::world::kLivingEntityTypes)
    if (std::strcmp(type.name, name) == 0)
      return type.id;
  return 0;
}

// The vanilla builder default, for a type the table does not name (a future
// registry entry the engine has no relay for yet).
void check_default() {
  CHECK(entity_update_interval(0) == kDefaultEntityUpdateInterval);
  CHECK(entity_update_interval(999) == kDefaultEntityUpdateInterval);
  CHECK(kDefaultEntityUpdateInterval == 3);
}

// Every override the engine's relays can carry, against the protocol's own ids.
void check_types() {
  CHECK(entity_update_interval(mc::protocol::kArrowEntityTypeId) == 20);
  CHECK(entity_update_interval(mc::protocol::kSpectralArrowEntityTypeId) == 20);
  CHECK(entity_update_interval(mc::protocol::kExperienceOrbEntityTypeId) == 20);
  CHECK(entity_update_interval(mc::protocol::kItemEntityTypeId) == 20);

  CHECK(entity_update_interval(mc::protocol::kSnowballEntityTypeId) == 10);
  CHECK(entity_update_interval(mc::protocol::kEggEntityTypeId) == 10);
  CHECK(entity_update_interval(mc::protocol::kEnderPearlEntityTypeId) == 10);
  CHECK(entity_update_interval(mc::protocol::kSplashPotionEntityTypeId) == 10);
  CHECK(entity_update_interval(mc::protocol::kLingeringPotionEntityTypeId) == 10);
  CHECK(entity_update_interval(mc::protocol::kPrimedTntEntityTypeId) == 10);
  CHECK(entity_update_interval(mc::protocol::kWitherSkullEntityTypeId) == 10);

  CHECK(entity_update_interval(mc::protocol::kPlayerEntityTypeId) == 2);
  // minecraft:allay is the one simulated mob whose type overrides the default;
  // minecraft:pig is a mob with no override.
  const uint32_t allay = living_type_id("minecraft:allay");
  const uint32_t pig = living_type_id("minecraft:pig");
  CHECK(allay != 0);
  CHECK(pig != 0);
  CHECK(entity_update_interval(allay) == 2);
  CHECK(entity_update_interval(pig) == kDefaultEntityUpdateInterval);
  CHECK(entity_update_interval(mc::protocol::kAreaEffectCloudEntityTypeId) ==
        kEntityUpdateIntervalNever);
}

// `tickCount % updateInterval == 0`, with tick 0 always due.
void check_due_rule() {
  const uint32_t arrow = mc::protocol::kArrowEntityTypeId;
  CHECK(entity_sync_due(arrow, 0));
  CHECK(!entity_sync_due(arrow, 1));
  CHECK(!entity_sync_due(arrow, 19));
  CHECK(entity_sync_due(arrow, 20));
  CHECK(!entity_sync_due(arrow, 21));
  CHECK(entity_sync_due(arrow, 40));

  // The builder default: a mob every third tick.
  const uint32_t pig = living_type_id("minecraft:pig");
  CHECK(entity_sync_due(pig, 0));
  CHECK(!entity_sync_due(pig, 1));
  CHECK(!entity_sync_due(pig, 2));
  CHECK(entity_sync_due(pig, 3));
  CHECK(!entity_sync_due(pig, 4));
  CHECK(entity_sync_due(pig, 60));

  // An override smaller than the default (the allay's 2), by the id the
  // generated living table gives that name.
  const uint32_t allay = living_type_id("minecraft:allay");
  CHECK(allay != 0);
  CHECK(entity_sync_due(allay, 2));
  CHECK(!entity_sync_due(allay, 3));
  CHECK(entity_sync_due(allay, 4));

  // A thrown item's 10.
  CHECK(!entity_sync_due(mc::protocol::kSnowballEntityTypeId, 9));
  CHECK(entity_sync_due(mc::protocol::kSnowballEntityTypeId, 10));

  // A cloud never streams: only tick 0 and the interval's own multiple
  // satisfy `tick % MAX_VALUE == 0`.
  const uint32_t cloud = mc::protocol::kAreaEffectCloudEntityTypeId;
  CHECK(entity_sync_due(cloud, 0));
  CHECK(!entity_sync_due(cloud, 1));
  CHECK(!entity_sync_due(cloud, 2147483646));
  CHECK(entity_sync_due(cloud, 2147483647));

  // A negative index cannot come out of the tick counter; it is due rather
  // than silently swallowed.
  CHECK(entity_sync_due(arrow, -1));
}

// The gate: due syncs survive in order, the pre-rate arm keeps every sync, and a
// forced one survives a non-due tick. Then the rest position: a sync kept
// because its type was not due goes out on the next due tick even though the
// entity did not move then, so the position it stopped at reaches the client
// within one interval.
void check_schedule() {
  struct Sync {
    int32_t entity_id;
    uint32_t type;
    bool forced;
  };
  const uint32_t arrow = mc::protocol::kArrowEntityTypeId;
  const uint32_t pig = living_type_id("minecraft:pig");
  const auto type_of = [](const Sync& s) { return s.type; };
  const auto keep = [](const Sync& s) { return s.forced; };

  // Tick 21: the pig (3) is due and goes out, the forced arrow goes out, and
  // the plain arrow (20) is kept.
  std::map<int32_t, Sync> pending;
  std::vector<Sync> syncs{{1, arrow, false}, {2, pig, false}, {3, arrow, true}};
  CHECK(schedule_movement_syncs(pending, syncs, 21, true, type_of, keep) == 1);
  CHECK(syncs.size() == 2 && syncs[0].entity_id == 2 && syncs[1].entity_id == 3);
  CHECK(pending.size() == 1 && pending.count(1) == 1);

  // Tick 22: nothing moved and nothing is due. Tick 40 is the arrow's next due
  // tick, and the kept sync — its last position — goes out then. A send from
  // pending is not a new keep, so both calls return zero.
  std::vector<Sync> nothing;
  CHECK(schedule_movement_syncs(pending, nothing, 22, true, type_of) == 0);
  CHECK(nothing.empty());
  CHECK(pending.size() == 1);
  CHECK(schedule_movement_syncs(pending, nothing, 40, true, type_of) == 0);
  CHECK(nothing.size() == 1 && nothing[0].entity_id == 1);
  CHECK(pending.empty());

  // The pre-rate arm sends what it is given and holds no state.
  std::map<int32_t, Sync> off_pending;
  std::vector<Sync> off{{4, arrow, false}};
  CHECK(schedule_movement_syncs(off_pending, off, 22, true, type_of) == 1);
  CHECK(off_pending.size() == 1);
  std::vector<Sync> later;
  CHECK(schedule_movement_syncs(off_pending, later, 23, false, type_of) == 0);
  CHECK(later.empty());
  CHECK(off_pending.empty());
}

} // namespace

int main() {
  check_default();
  check_types();
  check_due_rule();
  check_schedule();
  if (failures != 0) {
    std::fprintf(stderr, "entity update interval: %d check(s) failed\n", failures);
    return 1;
  }
  std::printf("entity update interval: all checks passed\n");
  return 0;
}
