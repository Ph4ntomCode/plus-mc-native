// SPDX-License-Identifier: GPL-3.0-or-later
//
// Unit tests for mobs (Phase 3 milestone I):
//   * the stat table — lookup by name and entity id, the vanilla attribute
//     values, and the measured speed conversion,
//   * Entity.move's physics: gravity, the landing, the fall distance, the jump
//     arc and the wall a mob cannot walk through,
//   * the AI: a hostile mob finds a player, walks to it and hits it on the
//     20-tick interval; a passive mob never attacks; a creative player is not
//     targetable,
//   * the target goals: acquisition needs line of sight (`mustSee`), a target it
//     already has is kept — and chased — for the sixty ticks of unseen memory
//     (three hundred for one that hit it) before the goal gives up, a nearer
//     player does not steal a target that is already held, being hurt provokes a
//     chase that ignores line of sight, and a blind mob cannot land a blow,
//   * hurt_mob: the armour step, the invulnerability window, knockback, death
//     attribution and the death report,
//   * fire: a mob standing in a `minecraft:fire` block catches on the first tick
//     (it has no `getFireImmuneTicks` to walk up from) for the full eight
//     seconds, reports the flame flag on the change, takes `minecraft:in_fire`
//     while it is inside, and then burns down for eight `minecraft:on_fire`
//     ticks once it is out,
//   * the entity loot table (resolve_mob_drops) and the mob packets' bytes.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "server/entity_packets.h"
#include "world/loot.h"
#include "world/mob.h"

using namespace mc::world;

static int failures = 0;

#define CHECK(cond)                                                                                \
  do {                                                                                             \
    if (!(cond)) {                                                                                 \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                         \
      ++failures;                                                                                  \
    }                                                                                              \
  } while (0)

#define CHECK_EQ(a, b)                                                                             \
  do {                                                                                             \
    const long long va = static_cast<long long>(a), vb = static_cast<long long>(b);                \
    if (va != vb) {                                                                                \
      std::fprintf(stderr, "FAIL %s:%d: %s == %lld, want %lld\n", __FILE__, __LINE__, #a, va, vb);  \
      ++failures;                                                                                  \
    }                                                                                              \
  } while (0)

#define CHECK_NEAR(a, b, eps)                                                                      \
  do {                                                                                             \
    const double va = (a), vb = (b);                                                               \
    if (std::fabs(va - vb) > (eps)) {                                                              \
      std::fprintf(stderr, "FAIL %s:%d: %s == %f, want %f\n", __FILE__, __LINE__, #a, va, vb);      \
      ++failures;                                                                                  \
    }                                                                                              \
  } while (0)

namespace {

std::function<double()> high_roll() {
  return [] { return 0.9; };
}

MobEnvironment flat_world(double height = 1.95) {
  (void)height;
  MobEnvironment env;
  env.is_solid = [](int, int y, int) { return y <= 0; };
  env.unit_random = [] { return 0.5; }; // deterministic: no stray variety
  return env;
}

MobPlayer player_at(double x, double y, double z, bool targetable = true, int32_t id = 100) {
  MobPlayer p;
  p.entity_id = id;
  p.x = x;
  p.y = y;
  p.z = z;
  p.can_be_targeted = targetable;
  return p;
}

Mob make_mob(const char* name, double x, double y, double z, int32_t id = 1) {
  Mob mob;
  mob.entity_id = id;
  const GeneratedMob* type = mob_by_name(name);
  CHECK(type != nullptr);
  if (type == nullptr)
    return mob;
  MobEnvironment env = flat_world();
  mob_place(mob, *type, env, x, y, z, 0.0f);
  return mob;
}

void test_table() {
  const GeneratedMob* zombie = mob_by_name("zombie");
  CHECK(zombie != nullptr && std::strcmp(zombie->name, "minecraft:zombie") == 0);
  CHECK(mob_by_name("Minecraft:ZOMBIE") == zombie);
  CHECK(mob_by_name("minecraft:zombie") == zombie);
  CHECK(mob_by_name("creeper") == nullptr); // not in the table
  CHECK(mob_by_entity_type_id(151) == zombie);
  CHECK(mob_by_entity_type_id(124) != nullptr);
  CHECK(mob_by_entity_type_id(9999) == nullptr);
  CHECK((zombie->flags & kMobHostile) != 0);
  CHECK(zombie->max_health == 20.0f);
  CHECK(zombie->attack_damage == 3.0f);
  CHECK(zombie->follow_range == 35.0);
  CHECK(zombie->armor == 2.0f);
  CHECK(zombie->xp_min == 5 && zombie->xp_max == 5);
  CHECK_NEAR(zombie->width, 0.6, 1e-6);
  CHECK_NEAR(zombie->height, 1.95, 1e-6);

  const GeneratedMob* pig = mob_by_name("pig");
  CHECK(pig != nullptr && (pig->flags & kMobHostile) == 0);
  CHECK(pig->attack_damage == 0.0f);
  CHECK(pig->xp_min == 1 && pig->xp_max == 3);

  const GeneratedMob* spider = mob_by_name("spider");
  CHECK(spider != nullptr && (spider->flags & kMobHostile) != 0);
  CHECK(spider->max_health == 16.0f && spider->attack_damage == 2.0f);

  // The measured conversion: m/s = attribute^2 * 43.1718, / 20 ticks.
  CHECK_NEAR(mob_speed_per_tick(*zombie), 0.23 * 0.23 * 43.1718 / 20.0, 1e-9);
  CHECK_NEAR(mob_speed_per_tick(*zombie), 0.1142, 1e-3);
  CHECK_NEAR(mob_speed_per_tick(*spider), 0.194, 1e-3);
}

void test_place_and_gravity() {
  Mob mob = make_mob("zombie", 0.5, 5.0, 0.5);
  CHECK(mob.health == 20.0f);
  CHECK(mob.type != nullptr && mob.type == mob_by_name("zombie"));

  // It falls and lands on the floor at y = 1, and stops there.
  MobEnvironment env = flat_world();
  std::vector<Mob> mobs{mob};
  for (int i = 0; i < 200; ++i)
    tick_mobs(mobs, env);
  CHECK(mobs.size() == 1);
  CHECK_NEAR(mobs[0].y, 1.0, 1e-6);
  CHECK(mobs[0].on_ground);

  // The drop is 4 blocks (5 -> 1), which is 1 above the safe fall distance, so
  // the landing costs exactly 1.0 and the mob survives.
  CHECK_NEAR(mobs[0].health, 20.0f - 1.0f, 1e-4);
  CHECK_NEAR(mobs[0].fall_distance, 0.0, 1e-9);

  // Unstuck: a mob summoned inside a block is lifted out of it.
  MobEnvironment with_roof;
  with_roof.is_solid = [](int, int y, int) { return y <= 0 || y == 1; };
  Mob buried;
  mob_place(buried, *mob_by_name("pig"), with_roof, 0.5, 1.0, 0.5, 0.0f);
  CHECK(buried.y >= 2.0);
}

void test_wall_stops_it() {
  // A one-block-high ridge across the whole world: the zombie can see the player
  // over it (the eyes are at 2.62, well above a single block) so it chases, and
  // the collision response — not the sight — is what stops it. The ridge runs the
  // full length of z so there is nothing to path around.
  MobEnvironment wall;
  wall.is_solid = [](int x, int y, int) {
    if (y <= 0)
      return true;
    return y == 1 && x >= 2;
  };
  wall.unit_random = [] { return 0.0; };
  wall.players.push_back(player_at(8.5, 1.0, 0.5));
  std::vector<Mob> mobs{make_mob("zombie", 0.5, 1.0, 0.5)};
  for (int i = 0; i < 120; ++i)
    tick_mobs(mobs, wall);
  CHECK(!mobs.empty());
  CHECK(mobs[0].target_entity_id == 100); // it is chasing
  CHECK(mobs[0].x > 1.0);                 // and it walked up to the ridge
  CHECK(mobs[0].x < 2.0);                 // but never into it (box stops at 1.7)
}

void test_line_of_sight() {
  MobEnvironment open;
  open.is_solid = [](int, int y, int) { return y <= 0; };
  Mob zombie = make_mob("zombie", 0.5, 1.0, 0.5);
  // Entity.getEyeY: the dimensions' eye height is `height * 0.85`.
  CHECK_NEAR(mob_eye_y(zombie), 1.0 + 1.95 * 0.85, 1e-6);
  const MobPlayer p = player_at(3.5, 1.0, 0.5);
  CHECK_NEAR(player_eye_y(p), 2.62, 1e-6);
  CHECK(mob_has_line_of_sight(zombie, open, p.x, player_eye_y(p), p.z));

  // One block at eye level between them is enough (`Block.COLLIDER`), and the
  // clip is refused outright past 128 blocks.
  MobEnvironment wall;
  wall.is_solid = [](int x, int y, int) { return y <= 0 || (x == 2 && y == 2); };
  CHECK(!mob_has_line_of_sight(zombie, wall, p.x, player_eye_y(p), p.z));
  CHECK(!mob_has_line_of_sight(zombie, open, 200.0, 2.62, 0.5));

  // The raw segment is what the session's player-attack gate uses, with the
  // *player's* eye at the near end — LivingEntity.hasLineOfSight does not care
  // which way round it is called and neither does this, so a sword and a claw see
  // the same wall.
  CHECK(eye_line_of_sight(open.is_solid, p.x, player_eye_y(p), p.z, zombie.x, mob_eye_y(zombie),
                          zombie.z));
  CHECK(!eye_line_of_sight(wall.is_solid, p.x, player_eye_y(p), p.z, zombie.x, mob_eye_y(zombie),
                           zombie.z));
  CHECK(mob_has_line_of_sight(zombie, open, p.x, player_eye_y(p), p.z) ==
        eye_line_of_sight(open.is_solid, p.x, player_eye_y(p), p.z, zombie.x, mob_eye_y(zombie),
                          zombie.z));
  // A missing predicate is a world with nothing in it.
  const std::function<bool(int, int, int)> none;
  CHECK(eye_line_of_sight(none, p.x, player_eye_y(p), p.z, zombie.x, mob_eye_y(zombie), zombie.z));
}

void test_target_needs_sight() {
  // NearestAttackableTargetGoal was built with mustSee, so a player behind a
  // wall is never *acquired*: no target, and the mob just wanders.
  MobEnvironment blocked;
  blocked.is_solid = [](int x, int y, int) { return y <= 0 || (x == 3 && y >= 1); };
  blocked.unit_random = [] { return 0.5; };
  blocked.players.push_back(player_at(6.5, 1.0, 0.5));
  std::vector<Mob> mobs{make_mob("zombie", 0.5, 1.0, 0.5)};
  for (int i = 0; i < 40; ++i)
    tick_mobs(mobs, blocked);
  CHECK(mobs[0].target_entity_id == -1);
  CHECK(mobs[0].goal != MobGoal::Chase); // it wanders or stands, but never hunts
  CHECK(mobs[0].unseen_ticks == 0);
}

void test_target_memory_after_line_of_sight_breaks() {
  // The whole point of TargetGoal.unseenMemoryTicks: a mob that has seen a player
  // keeps after them — walking the path it had — when the player ducks out of
  // sight, instead of forgetting them the moment it cannot be seen.
  bool wall = false;
  MobEnvironment env;
  env.is_solid = [&wall](int x, int y, int) {
    return y <= 0 || (wall && x == 15 && y >= 1);
  };
  env.unit_random = [] { return 0.5; };
  env.players.push_back(player_at(20.5, 1.0, 0.5));
  std::vector<Mob> mobs{make_mob("zombie", 0.5, 1.0, 0.5)};
  for (int i = 0; i < 30; ++i)
    tick_mobs(mobs, env);
  CHECK(mobs[0].target_entity_id == 100);
  CHECK(mobs[0].target_visible);

  wall = true;
  const double seen_x = mobs[0].x;
  tick_mobs(mobs, env);
  CHECK(mobs[0].target_entity_id == 100);
  CHECK(!mobs[0].target_visible);
  CHECK(mobs[0].unseen_ticks == 1);
  for (int i = 0; i < kMobUnseenMemoryTicks - 1; ++i)
    tick_mobs(mobs, env);
  CHECK(mobs[0].unseen_ticks == kMobUnseenMemoryTicks);
  CHECK(mobs[0].target_entity_id == 100); // still inside the memory
  CHECK(mobs[0].goal == MobGoal::Chase);
  CHECK(mobs[0].x > seen_x + 4.0); // and it kept closing on where it last saw them

  tick_mobs(mobs, env); // one tick past the memory
  CHECK(mobs[0].target_entity_id == -1);
  CHECK(mobs[0].goal == MobGoal::Stroll); // MeleeAttackGoal.stop() -> wandering
  CHECK(mobs[0].unseen_ticks == 0);
}

void test_hurt_provokes_the_chase() {
  // HurtByTargetGoal: the player who hit the mob becomes its target even though
  // it can neither see nor be seen, and that target is remembered for 300 unseen
  // ticks rather than the scan's 60.
  MobEnvironment env;
  env.is_solid = [](int x, int y, int) { return y <= 0 || (x == 3 && y >= 1); };
  env.unit_random = [] { return 0.5; };
  env.players.push_back(player_at(6.5, 1.0, 0.5));
  std::vector<Mob> mobs{make_mob("zombie", 0.5, 1.0, 0.5)};
  for (int i = 0; i < 30; ++i)
    tick_mobs(mobs, env);
  CHECK(mobs[0].target_entity_id == -1); // out of sight, so not acquired

  hurt_mob(mobs[0], 4.0f, 100, "Steve", 0.0, 0.0, 0.0);
  CHECK(mobs[0].provoked_fresh);
  tick_mobs(mobs, env);
  CHECK(mobs[0].provoked_entity_id == 100);
  CHECK(!mobs[0].provoked_fresh); // the goal reacted to the hit once
  CHECK(mobs[0].target_entity_id == 100);
  CHECK(mobs[0].target_provoked);
  CHECK(mobs[0].goal == MobGoal::Chase);

  // Long past the nearest-target memory the provoked one still stands.
  for (int i = 0; i < kMobUnseenMemoryTicks + 20; ++i)
    tick_mobs(mobs, env);
  CHECK(mobs[0].target_entity_id == 100);
  CHECK(mobs[0].unseen_ticks > kMobUnseenMemoryTicks);
  CHECK(mobs[0].unseen_ticks <= kMobProvokedMemoryTicks);
  CHECK(mobs[0].x > 1.0); // it went looking for the player behind the wall

  // ...and then the memory runs out like any other.
  for (int i = 0; i < kMobProvokedMemoryTicks; ++i)
    tick_mobs(mobs, env);
  CHECK(mobs[0].target_entity_id == -1);
}

void test_target_is_not_swapped() {
  // GoalSelector only asks a goal to start when none is running, so a second,
  // much nearer player does not steal a target the mob already has. Once the
  // first one is gone the scan runs again and takes the nearest.
  MobEnvironment env = flat_world();
  env.players.push_back(player_at(6.5, 1.0, 0.5, true, 100));
  std::vector<Mob> mobs{make_mob("zombie", 0.5, 1.0, 0.5)};
  for (int i = 0; i < 20; ++i)
    tick_mobs(mobs, env);
  CHECK(mobs[0].target_entity_id == 100);

  env.players.push_back(player_at(2.0, 1.0, 0.5, true, 200));
  for (int i = 0; i < 40; ++i)
    tick_mobs(mobs, env);
  CHECK(mobs[0].target_entity_id == 100); // the nearer one did not win

  env.players[0].can_be_targeted = false; // the first one turns creative
  for (int i = 0; i < 5; ++i)
    tick_mobs(mobs, env);
  CHECK(mobs[0].target_entity_id == 200);
}

void test_blind_mob_cannot_hit() {
  // MeleeAttackGoal.canPerformAttack wants `isWithinMeleeAttackRange &&
  // hasLineOfSight`. A spider reaching past a block at eye level is in reach and
  // out of sight, so the swing never happens — and it starts the instant the
  // block is gone.
  bool blocked = true;
  MobEnvironment env;
  env.is_solid = [&blocked](int x, int y, int) {
    return y <= 0 || (blocked && x == 1 && y == 2);
  };
  env.unit_random = [] { return 0.5; };
  env.players.push_back(player_at(2.0, 1.0, 0.5));
  std::vector<Mob> mobs{make_mob("spider", 0.5, 1.0, 0.5)};
  CHECK(tick_mobs(mobs, env).attacks.empty());
  CHECK(mobs[0].target_entity_id == -1); // the scan needs sight too

  // Being hit still provokes it, and it comes and stands in range...
  hurt_mob(mobs[0], 4.0f, 100, "Steve", 0.0, 0.0, 0.0);
  for (int i = 0; i < 60; ++i)
    CHECK(tick_mobs(mobs, env).attacks.empty());
  CHECK(mobs[0].target_entity_id == 100);
  CHECK(mobs[0].goal == MobGoal::Attack);
  CHECK(!mobs[0].target_visible);

  // ...but not until it can see.
  blocked = false;
  bool hit = false;
  for (int i = 0; i < 5 && !hit; ++i)
    hit = !tick_mobs(mobs, env).attacks.empty();
  CHECK(hit);
}

void test_hostile_chase_and_attack() {
  MobEnvironment env = flat_world();
  env.players.push_back(player_at(6.5, 1.0, 0.5));
  std::vector<Mob> mobs{make_mob("zombie", 0.5, 1.0, 0.5)};
  const double start = mobs[0].x;
  int attacks = 0;
  int first_attack_tick = -1;
  for (int i = 0; i < 200; ++i) {
    const MobTickReport report = tick_mobs(mobs, env);
    if (!report.attacks.empty()) {
      ++attacks;
      if (first_attack_tick < 0)
        first_attack_tick = i;
      CHECK(report.attacks[0].player_entity_id == 100);
      CHECK_NEAR(report.attacks[0].damage, 3.0, 1e-6);
      CHECK(report.attacks[0].mob_name == "Zombie");
    }
  }
  CHECK(!mobs.empty());
  CHECK(mobs[0].x > start);                 // it closed the distance
  CHECK(mobs[0].x < 6.5);                   // and stayed outside the player
  CHECK(attacks > 3);                       // 200 ticks / 20-tick interval
  CHECK(first_attack_tick >= 0 && first_attack_tick < 100);

  // The melee interval is 20 ticks: no two attacks closer than that.
  MobEnvironment near = flat_world();
  near.players.push_back(player_at(1.0, 1.0, 0.5));
  std::vector<Mob> adjacent{make_mob("zombie", 0.5, 1.0, 0.5)};
  int ticks_since = 999;
  int seen = 0;
  for (int i = 0; i < 100; ++i) {
    ++ticks_since;
    if (!tick_mobs(adjacent, near).attacks.empty()) {
      if (seen > 0)
        CHECK(ticks_since >= kMobAttackInterval);
      ticks_since = 0;
      ++seen;
    }
  }
  CHECK(seen >= 4);
}

void test_passive_and_untargetable() {
  // A pig never attacks, even with a player standing on it.
  MobEnvironment env = flat_world();
  env.players.push_back(player_at(1.0, 1.0, 0.5));
  std::vector<Mob> pigs{make_mob("pig", 0.5, 1.0, 0.5)};
  for (int i = 0; i < 200; ++i)
    CHECK(tick_mobs(pigs, env).attacks.empty());
  CHECK(pigs[0].target_entity_id == -1);

  // A creative player is not a target (EntitySelector.NO_CREATIVE_OR_SPECTATOR).
  MobEnvironment creative = flat_world();
  creative.players.push_back(player_at(2.5, 1.0, 0.5, /*targetable=*/false));
  std::vector<Mob> mobs{make_mob("zombie", 0.5, 1.0, 0.5)};
  for (int i = 0; i < 40; ++i)
    CHECK(tick_mobs(mobs, creative).attacks.empty());
  CHECK(mobs[0].target_entity_id == -1);

  // Out of FOLLOW_RANGE (35) is out of mind; inside it, found.
  MobEnvironment far = flat_world();
  far.players.push_back(player_at(60.5, 1.0, 0.5));
  std::vector<Mob> walkers{make_mob("zombie", 0.5, 1.0, 0.5)};
  tick_mobs(walkers, far);
  CHECK(walkers[0].target_entity_id == -1);
}

void test_stray_walk() {
  // A passive mob wanders: with a fixed random draw it picks a direction and
  // actually moves, and it never leaves the ground.
  MobEnvironment env = flat_world();
  env.unit_random = [] { return 0.25; };
  std::vector<Mob> pigs{make_mob("pig", 0.5, 1.0, 0.5)};
  bool moved = false;
  for (int i = 0; i < 120; ++i) {
    tick_mobs(pigs, env);
    if (std::abs(pigs[0].x - 0.5) + std::abs(pigs[0].z - 0.5) > 0.5)
      moved = true;
  }
  CHECK(moved);
  CHECK_NEAR(pigs[0].y, 1.0, 1e-6);
}

void test_hurt_armour_and_window() {
  Mob mob = make_mob("zombie", 0.5, 1.0, 0.5);
  // CombatRules.getDamageAfterAbsorb with a zombie's 2.0 armour:
  //   f = 2 + 0/4 = 2; g = clamp(2 - 10/2, 0.4, 20) = 0.4; 10 * (1 - 0.4/25) = 9.84.
  const MobHurtResult hit = hurt_mob(mob, 10.0f, 100, "Steve", 0.0, 0.0, 0.0);
  CHECK(hit.accepted);
  CHECK_NEAR(hit.applied, 9.84f, 1e-3);
  CHECK_NEAR(mob.health, 20.0f - 9.84f, 1e-3);
  CHECK(mob.killed_by_player);
  CHECK(mob.last_attacker_entity_id == 100);
  CHECK(mob.last_attacker_name == "Steve");

  // Inside the invulnerability window a second, smaller hit is refused...
  const MobHurtResult second = hurt_mob(mob, 5.0f, 100, "Steve", 0.0, 0.0, 0.0);
  CHECK(!second.accepted);
  // ...and a bigger one only lands for the difference (LivingEntity.hurt).
  const MobHurtResult bigger = hurt_mob(mob, 12.0f, 100, "Steve", 0.0, 0.0, 0.0);
  CHECK(bigger.accepted && bigger.reduced);
  // Only the 2.0 above the first hit lands, then the same armour step:
  // g = clamp(2 - 2/2, 0.4, 20) = 1.0; 2 * (1 - 1/25) = 1.92.
  CHECK_NEAR(bigger.applied, 1.92f, 1e-3);

  // The window runs out on the simulation's clock.
  MobEnvironment env = flat_world();
  std::vector<Mob> mobs{mob};
  for (int i = 0; i < static_cast<int>(kMobInvulnerableTicks) + 1; ++i)
    tick_mobs(mobs, env);
  CHECK(mobs[0].invulnerable_time == 0.0f);
  const MobHurtResult third = hurt_mob(mobs[0], 4.0f, 100, "Steve", 0.0, 0.0, 0.0);
  CHECK(third.accepted && !third.reduced);
}

void test_hurt_knockback_and_death() {
  Mob mob = make_mob("pig", 0.5, 1.0, 0.5);
  mob.on_ground = true;
  // LivingEntity.knockback along +x: the mob's momentum halves and it is pushed.
  hurt_mob(mob, 1.0f, 100, "Steve", 0.5, 1.0, 0.0);
  CHECK(mob.vx < 0.0); // delta.x / 2 - push
  CHECK(mob.vy > 0.0);
  CHECK(!mob.on_ground);

  // A lethal hit kills and attributes it.
  Mob victim = make_mob("zombie", 0.5, 1.0, 0.5);
  const MobHurtResult lethal = hurt_mob(victim, 1000.0f, 42, "Alex", 0.0, 0.0, 0.0);
  CHECK(lethal.died);
  CHECK_NEAR(victim.health, 0.0f, 1e-6);

  // The next tick reports the death with the killer, the position and the
  // "killed by player" flag the loot gate reads, and erases the mob.
  MobEnvironment env = flat_world();
  std::vector<Mob> mobs{victim};
  const MobTickReport report = tick_mobs(mobs, env);
  CHECK(mobs.empty());
  CHECK(report.deaths.size() == 1);
  CHECK(report.deaths[0].killed_by_player);
  CHECK(report.deaths[0].killer_entity_id == 42);
  CHECK(report.deaths[0].killer_name == "Alex");
  CHECK(report.deaths[0].type != nullptr &&
        std::strcmp(report.deaths[0].type->name, "minecraft:zombie") == 0);
  CHECK_NEAR(report.deaths[0].y, 1.0, 1e-6);

  // A mob killed outside the tick is picked up on the next one (the session's
  // attack path relies on it).
  std::vector<Mob> pending{make_mob("sheep", 0.5, 1.0, 0.5)};
  mobs.swap(pending);
  hurt_mob(mobs[0], 100.0f, 7, "Alex", 0.0, 0.0, 0.0);
  const MobTickReport later = tick_mobs(mobs, env);
  CHECK(mobs.empty());
  CHECK(later.deaths.size() == 1 && later.deaths[0].killed_by_player);
}

void test_fall_damage_kills() {
  // A fall of 15 blocks: 12 damage, and the landing is attributed to nobody, so
  // it drops nothing (that is what the "killed by player" gate is for).
  MobEnvironment env = flat_world();
  std::vector<Mob> mobs{make_mob("chicken", 0.5, 16.0, 0.5)};
  // A chicken has 4 health; give it more so the fall is not lethal, to test the
  // arithmetic rather than the death.
  mobs[0].health = 20.0f;
  for (int i = 0; i < 200; ++i)
    tick_mobs(mobs, env);
  CHECK(!mobs.empty());
  CHECK_NEAR(mobs[0].y, 1.0, 1e-6);
  CHECK_NEAR(mobs[0].health, 20.0f - 12.0f, 1e-3); // floor(15 - 3)
}

void test_hurt_then_tick_reports_hurt() {
  MobEnvironment env = flat_world();
  std::vector<Mob> mobs{make_mob("chicken", 0.5, 8.0, 0.5)};
  bool saw_hurt = false;
  for (int i = 0; i < 200; ++i) {
    const MobTickReport report = tick_mobs(mobs, env);
    if (!report.hurt.empty())
      saw_hurt = true;
  }
  CHECK(saw_hurt); // the landing raised a hurt animation
}

void test_fire_burns_a_mob() {
  // A mob standing in a fire block. `LivingEntity.tick -> applyEffectsFromBlocks`
  // runs `BaseFireBlock.entityInside` for it every tick: the mob catches on the
  // *first* one (its `getFireImmuneTicks` is 0, where a player's is 20) for the
  // full eight seconds, takes `minecraft:in_fire` while it is inside, and reports
  // the flame-flag change exactly once.
  auto lit = std::make_shared<bool>(true);
  MobEnvironment env = flat_world();
  env.get_block = [lit](int, int y, int) {
    if (*lit && y == 1)
      return BlockStateKey{"minecraft:fire", "age=0"};
    return BlockStateKey{"minecraft:air", ""};
  };
  std::vector<Mob> mobs{make_mob("zombie", 0.5, 1.0, 0.5)};
  CHECK(mobs[0].health == 20.0f);
  CHECK(!mobs[0].burning.on_fire());

  int flames_on = 0;
  bool took_fire_damage = false;
  for (int i = 0; i < 3; ++i) {
    const MobTickReport report = tick_mobs(mobs, env);
    CHECK(!mobs.empty());
    if (!report.hurt.empty())
      took_fire_damage = true;
    for (int32_t id : report.caught_fire) {
      CHECK(id == mobs[0].entity_id);
      CHECK(mobs[0].burning.on_fire());
      ++flames_on;
    }
  }
  CHECK(took_fire_damage); // `minecraft:in_fire` landed
  CHECK_EQ(flames_on, 1);  // `setSharedFlagOnFire` only sends on the change
  CHECK(mobs[0].burning.on_fire());
  CHECK_EQ(mobs[0].burning.remaining_ticks, 160); // `igniteForSeconds(8.0f)`
  CHECK(mobs[0].health < 20.0f);

  // Out of the fire, the eight seconds burn down: `minecraft:on_fire` every 20
  // ticks (it bypasses armour, so each is a full 1.0) and the flag flips back
  // once at the end. A mob's idle countdown is 0, not a player's -20.
  *lit = false;
  const float before = mobs[0].health;
  int flames_off = 0;
  int on_fire_hits = 0;
  for (int i = 0; i < 200; ++i) {
    const MobTickReport report = tick_mobs(mobs, env);
    CHECK(!mobs.empty());
    for (int32_t id : report.hurt)
      if (id == mobs[0].entity_id)
        ++on_fire_hits;
    for (int32_t id : report.caught_fire) {
      CHECK(id == mobs[0].entity_id);
      CHECK(!mobs[0].burning.on_fire());
      ++flames_off;
    }
  }
  CHECK(!mobs[0].burning.on_fire());
  CHECK_EQ(mobs[0].burning.remaining_ticks, 0);
  CHECK_EQ(flames_off, 1);
  // The countdown is 160 ticks and `baseTick` hurts on the twentieth, so eight
  // ticks of the burn are due. The *first* of them can still fall inside the
  // tail of the last `in_fire` hit's ten-tick cooldown
  // (`LivingEntity.hurtServer`'s `invulnerableTime > 10` gate), which swallows
  // it — so the hits that land are counted from the report rather than assumed,
  // and each is a full point because `minecraft:on_fire` bypasses armour.
  CHECK(on_fire_hits >= 6);
  CHECK_NEAR(before - mobs[0].health, static_cast<float>(on_fire_hits), 1e-3);
}

void test_attack_reach() {
  Mob mob = make_mob("zombie", 0.5, 1.0, 0.5);
  // Eye position at the mob's own feet: always in reach.
  CHECK(mob_within_player_reach(mob, 0.5, 1.62, 0.5, 6.0));
  // Five blocks away is inside 6.0; seven is not.
  CHECK(mob_within_player_reach(mob, 5.5, 1.62, 0.5, 6.0));
  CHECK(!mob_within_player_reach(mob, 8.5, 1.62, 0.5, 6.0));
}

void test_mob_loot() {
  // A roll script: each draw comes from `values` in order (cycling), so a test
  // can control the chance roll and the count roll separately.
  auto scripted = [](std::vector<double> values) {
    auto index = std::make_shared<size_t>(0);
    return [values, index]() {
      const double v = values.empty() ? 0.5 : values[(*index)++ % values.size()];
      return v;
    };
  };

  // Every roll is 0.5: the count ranges land in the middle and the 2.5% rare
  // pool does not fire.
  const std::function<double()> mid = [] { return 0.5; };
  const std::vector<BlockDrop> zombie = resolve_mob_drops("minecraft:zombie", true, mid);
  CHECK(zombie.size() == 1);
  CHECK(zombie[0].item == "minecraft:rotten_flesh");
  CHECK(zombie[0].count == 1); // uniform 0..2 at 0.5 -> 1

  // 0.5 for the flesh count, then 0.0 for the rare pool's chance roll and its
  // candidate pick: one of the three items, the first (iron ingot).
  const std::function<double()> lucky_roll = scripted({0.5, 0.0, 0.0});
  const std::vector<BlockDrop> lucky = resolve_mob_drops("minecraft:zombie", true, lucky_roll);
  CHECK(lucky.size() == 2);
  CHECK(lucky[1].item == "minecraft:iron_ingot");
  CHECK(lucky[1].count == 1);
  // The rare pool is gated on a player kill: a mob that fell to its death drops
  // only the always-on pool.
  const std::function<double()> no_player = scripted({0.5, 0.0, 0.0});
  const std::vector<BlockDrop> self_inflicted =
      resolve_mob_drops("minecraft:zombie", false, no_player);
  CHECK(self_inflicted.size() == 1 && self_inflicted[0].item == "minecraft:rotten_flesh");

  // The spider's eye pool rolls a uniform -1..1, so it is *sometimes* nothing.
  const std::function<double()> zero = [] { return 0.0; };
  bool has_eye = false;
  for (const BlockDrop& d : resolve_mob_drops("minecraft:spider", true, zero))
    if (d.item == "minecraft:spider_eye")
      has_eye = true;
  CHECK(!has_eye); // -1: no eye, and the string count is 0 too
  bool eye_at_high = false;
  for (const BlockDrop& d : resolve_mob_drops("minecraft:spider", true, high_roll()))
    if (d.item == "minecraft:spider_eye" && d.count == 1)
      eye_at_high = true;
  CHECK(eye_at_high);

  // The animals: mutton and white wool, porkchop, leather and beef, feather and
  // chicken.
  bool mutton = false, wool = false;
  for (const BlockDrop& d : resolve_mob_drops("minecraft:sheep", true, mid)) {
    mutton = mutton || d.item == "minecraft:mutton";
    wool = wool || d.item == "minecraft:white_wool";
  }
  CHECK(mutton && wool);
  const std::function<double()> high = [] { return 0.9; };
  bool porkchop = false;
  for (const BlockDrop& d : resolve_mob_drops("minecraft:pig", true, high))
    porkchop = porkchop || (d.item == "minecraft:porkchop" && d.count == 3);
  CHECK(porkchop); // uniform 1..3 at 0.9 -> 3
  for (const char* mob : {"minecraft:cow", "minecraft:chicken"})
    CHECK(!resolve_mob_drops(mob, true, mid).empty());
  CHECK(resolve_mob_drops("minecraft:creeper", true, mid).empty());
}

void test_packets() {
  // Mth.packDegrees: 90 degrees is a quarter turn, 0 is 0, 180 is 128 (the wrap).
  CHECK(mc::server::pack_degrees(0.0f) == 0);
  CHECK(mc::server::pack_degrees(90.0f) == 64);
  CHECK(mc::server::pack_degrees(180.0f) == 128);
  CHECK(mc::server::pack_degrees(270.0f) == 192);

  uint8_t uuid[16] = {0};
  const std::vector<uint8_t> spawn = mc::server::make_mob_spawn(
      7, uuid, 151, 1.5, 2.5, 3.5, 90.0f, -30.0f, 90.0f);
  // varint packet id (0x01), varint entity id, uuid, varint type, three f64,
  // LpVec3 (one 0x00 byte), pitch, yaw, head yaw, varint data.
  CHECK(spawn.size() == 2 + 16 + 2 + 24 + 1 + 3 + 1);
  CHECK(spawn[0] == mc::protocol::kPlaySpawnEntityId);
  CHECK(spawn[1] == 7);
  CHECK(spawn[18] == 151); // the entity type after the 16-byte uuid
  CHECK(spawn.back() == 0);
  CHECK(spawn[spawn.size() - 4] == mc::server::pack_degrees(-30.0f));
  CHECK(spawn[spawn.size() - 3] == mc::server::pack_degrees(90.0f));
  CHECK(spawn[spawn.size() - 2] == mc::server::pack_degrees(90.0f));

  // set_entity_data carrying health: LivingEntity.DATA_HEALTH is index 9 and the
  // value is a FLOAT (serializer 3), then the 0xFF terminator.
  const std::vector<uint8_t> health = mc::server::make_mob_health(7, 17.5f);
  CHECK(health.size() == 1 + 1 + 1 + 1 + 4 + 1);
  CHECK(health[0] == mc::protocol::kPlaySetEntityDataId);
  CHECK(health[1] == 7);
  CHECK(health[2] == mc::server::kLivingEntityHealthIndex);
  CHECK(health[3] == mc::server::kFloatSerializerId);
  CHECK(health[8] == 0xFF); // the synched-data terminator comes after the float
  // 17.5f big-endian is 0x41 8C 00 00 (the writer is a network byte order float).
  CHECK(health[4] == 0x41);
  CHECK(health[5] == 0x8C);
  CHECK(health[6] == 0x00);
  CHECK(health[7] == 0x00);
}

} // namespace

int main() {
  test_table();
  test_place_and_gravity();
  test_wall_stops_it();
  test_line_of_sight();
  test_target_needs_sight();
  test_target_memory_after_line_of_sight_breaks();
  test_hurt_provokes_the_chase();
  test_target_is_not_swapped();
  test_blind_mob_cannot_hit();
  test_hostile_chase_and_attack();
  test_passive_and_untargetable();
  test_stray_walk();
  test_hurt_armour_and_window();
  test_hurt_knockback_and_death();
  test_fall_damage_kills();
  test_hurt_then_tick_reports_hurt();
  test_fire_burns_a_mob();
  test_attack_reach();
  test_mob_loot();
  test_packets();
  if (failures == 0)
    std::printf("mob: all checks passed\n");
  else
    std::printf("mob: %d check(s) failed\n", failures);
  return failures == 0 ? 0 : 1;
}
