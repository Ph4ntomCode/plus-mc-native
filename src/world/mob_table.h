// SPDX-License-Identifier: GPL-3.0-or-later
//
// The mob stat table (Phase 3 milestone I).
//
// Unlike the item, block, recipe and damage tables, this one is **hand-written**,
// because the numbers are not in any data report: a mob's dimensions are a
// `EntityType.Builder.sized(w, h)` call and its attributes are a
// `createAttributes()` method, both compiled into the game. Every row is
// transcribed from the decompiled 26.2 server and cites its source, so a
// reviewer can check it against `build/_decomp` directly:
//
//   * dimensions — `world/entity/EntityTypes.java` (`EntityType.Builder.sized`);
//   * attributes — the mob's `createAttributes()`, falling back through
//     `Monster.createMonsterAttributes` (`Mob.createMobAttributes().add(
//     ATTACK_DAMAGE)`) and `Mob.createMobAttributes`
//     (`LivingEntity.createLivingAttributes().add(FOLLOW_RANGE, 16.0)`) to the
//     attribute defaults in `world/entity/ai/attributes/Attributes.java`
//     (MAX_HEALTH 20, MOVEMENT_SPEED 0.7, ATTACK_DAMAGE 2.0, ARMOR 0);
//   * XP — `Monster`'s constructor sets `xpReward = 5`;
//     `Animal.getExperienceReward` is `1 + random.nextInt(3)`, the same formula
//     `animal/AgeableWaterCreature.java` spells out for the aquatic animals.
//
// `movement_speed` is the vanilla attribute, *not* a speed in blocks per tick:
// world/mob.cpp converts it with the empirically documented conversion
// `m/s = attribute^2 * 43.1718` (Minecraft Wiki, Talk:Attribute — the linear
// `* 43.1` only holds for the player and horses).
//
// `category` is the type's `MobCategory`, which since Phase 4 milestone C is
// what natural spawning filters and caps on (world/mob_spawn.h) and what
// `Mob.checkDespawn` measures distances against (world/mob_category.h). It is
// written as the generated `MobSpawnCategory` constant so the two tables cannot
// drift, and a unit test pins each row's category *by name*.
//
// `flags`' `kMobNoFarDespawn` is `removeWhenFarAway(distSqr) == false`: true for
// every `Animal` (`Animal.java:133`) and false for every `Mob` unless overridden,
// which is why the four farm animals are the rows that carry it. It is the gate
// `Mob.checkDespawn`'s 128-block branch asks before discarding a mob.
//
// What a row cannot express, and why — all of it is "not modelled yet", none of
// it is silently wrong:
//   * equipment, `DropChances` (`getBaseExperienceReward`'s +0..2 XP per
//     equipped piece) — no mob equipment;
//   * baby variants (half size, 2.5x zombie XP), `notInPeaceful`, fire immunity
//     (which `magma_block`'s spawn rule would need), riders, breeding, and every
//     mob-specific goal (door breaking, climbing, ranged attacks, explosions);
//   * `Mob.finalizeSpawn`'s group data (a zombie's reinforcements, a slime's
//     size), `getMaxSpawnClusterSize` (4 for all six, `Mob.java:851`) and the
//     per-biome spawn costs, which are keyed by type name against the generated
//     table rather than by anything a row holds.
#pragma once

#include <cstdint>
#include <string_view>

#include "world/biome_spawn_table.h" // MobSpawnCategory (the `category` column)

namespace mc::world {

// Mob flags bit values.
constexpr uint8_t kMobHostile = 1;      // Monster: hunts players and attacks them.
// NearestAttackableTargetGoal's `mustSee`: the goal can only *acquire* a target it
// can see (TargetingConditions.forCombat checks line of sight), and once it has
// one it forgets it after 60 unseen ticks (TargetGoal.unseenMemoryTicks).
constexpr uint8_t kMobMustSee = 2;
// MeleeAttackGoal's `followingTargetEvenIfNotSeen`: the *tick* re-plan gate. With
// it the mob keeps re-planning its path while blind; without it the mob walks the
// path it had and only re-plans when the goal restarts (which happens through the
// 20-tick `lastCanUseCheck` gate), so a blind zombie commits to the last place it
// saw its target while a blind spider keeps correcting toward it.
constexpr uint8_t kMobFollowsUnseen = 4;
// LivingEntity.isInvertedHealAndHarm, i.e. membership of the
// `minecraft:inverted_healing_and_harm` entity-type tag — which 26.2 defines as
// `#minecraft:undead` (`data/minecraft/tags/entity_type/`), so a thrown instant
// health *damages* this mob and an instant damage heals it. It also flips the
// amounts: `HealOrHarmMobEffect` is `4 << amplifier` when the target heals and
// `6 << amplifier` when it is hurt, so a Healing potion hurts a zombie for 6
// rather than healing it for 4.
constexpr uint8_t kMobInvertedHealAndHarm = 8;
// `Mob.removeWhenFarAway(distSqr)` is false, i.e. this mob is *not* discarded
// for being far from every player: every `Animal` returns false
// (`Animal.java:133`), every other `Mob` inherits `Mob.java:710`'s true. It
// gates only `Mob.checkDespawn`'s 128-block branch, not the slow one.
constexpr uint8_t kMobNoFarDespawn = 16;

struct GeneratedMob {
  const char* name;         // "minecraft:zombie"
  const char* display_name; // "Zombie" (the death message's attacker name)
  int32_t entity_type_id;   // minecraft:entity_type protocol id (wire spawn)
  uint8_t category;         // MobSpawnCategory (EntityType.Builder.of(.., category))
  uint8_t flags;
  float width;              // EntityType.Builder.sized
  float height;
  float max_health;         // Attributes.MAX_HEALTH
  double movement_speed;    // Attributes.MOVEMENT_SPEED
  float attack_damage;      // Attributes.ATTACK_DAMAGE (0 for a passive mob)
  double follow_range;      // Attributes.FOLLOW_RANGE (target acquisition)
  float armor;              // Attributes.ARMOR
  int xp_min;               // XP the kill awards, rolled in [xp_min, xp_max]
  int xp_max;
};

// clang-format off
inline constexpr GeneratedMob kMobs[] = {
    // Zombie: Monster.createMonsterAttributes() with FOLLOW_RANGE 35 and
    // MOVEMENT_SPEED 0.23, ATTACK_DAMAGE 3.0, ARMOR 2.0 (Zombie.java:137);
    // dimension 0.6 x 1.95 (EntityTypes.java:316); xpReward 5 (Monster.java:39).
    // Goals: `ZombieAttackGoal(this, 1.0, false)` — a MeleeAttackGoal that does
    // *not* track a target it cannot see — with
    // `NearestAttackableTargetGoal<Player>(this, Player.class, true)`
    // (Zombie.java:128-130), so must_see without following the unseen.
    {"minecraft:zombie", "Zombie", 151, kSpawnMonster,
     kMobHostile | kMobMustSee | kMobInvertedHealAndHarm, 0.6f, 1.95f, 20.0f, 0.23, 3.0f, 35.0,
     2.0f, 5, 5},
    // Spider: MAX_HEALTH 16 and MOVEMENT_SPEED 0.3, ATTACK_DAMAGE left at the
    // Monster default of 2.0 (Spider.java:98); dimension 1.4 x 0.9
    // (EntityTypes.java:289); xpReward 5. Goals: `SpiderAttackGoal` is a
    // MeleeAttackGoal built with followingTargetEvenIfNotSeen **true**
    // (Spider.java:187) and its `SpiderTargetGoal` is a must-see nearest-target
    // scan (Spider.java:207). The sunlight gate on that scan
    // (`getLightLevelDependentMagicValue() >= 0.5f`) is not modelled: the engine
    // has light (Phase 4 milestone B) but the *goal* that reads it — a scan that
    // only acquires a target in the dark — is not one this engine carries.
    {"minecraft:spider", "Spider", 124, kSpawnMonster,
     kMobHostile | kMobMustSee | kMobFollowsUnseen, 1.4f, 0.9f, 16.0f, 0.3, 2.0f, 16.0, 0.0f, 5,
     5},
    // Pig: Animal.createAnimalAttributes() with MAX_HEALTH 10 and
    // MOVEMENT_SPEED 0.25 (Pig.java:104); dimension 0.9 x 0.9
    // (EntityTypes.java:265); no attack damage (passive).
    {"minecraft:pig", "Pig", 100, kSpawnCreature, kMobNoFarDespawn, 0.9f, 0.9f, 10.0f, 0.25, 0.0f,
     16.0, 0.0f, 1, 3},
    // Cow: MAX_HEALTH 10 and MOVEMENT_SPEED 0.2, on AbstractCow so the
    // mooshroom shares them (AbstractCow.java:63); dimension 0.9 x 1.4
    // (EntityTypes.java:195).
    {"minecraft:cow", "Cow", 30, kSpawnCreature, kMobNoFarDespawn, 0.9f, 1.4f, 10.0f, 0.2, 0.0f,
     16.0, 0.0f, 1, 3},
    // Sheep: MAX_HEALTH 8 and MOVEMENT_SPEED 0.23 (Sheep.java:115); dimension
    // 0.9 x 1.3 (EntityTypes.java:276).
    {"minecraft:sheep", "Sheep", 111, kSpawnCreature, kMobNoFarDespawn, 0.9f, 1.3f, 8.0f, 0.23, 0.0f,
     16.0, 0.0f, 1, 3},
    // Chicken: MAX_HEALTH 4 and MOVEMENT_SPEED 0.25 (Chicken.java:119);
    // dimension 0.4 x 0.7 (EntityTypes.java:191).
    {"minecraft:chicken", "Chicken", 26, kSpawnCreature, kMobNoFarDespawn, 0.4f, 0.7f, 4.0f, 0.25,
     0.0f, 16.0, 0.0f, 1, 3},
};
// clang-format on

inline constexpr int kMobTypeCount = sizeof(kMobs) / sizeof(kMobs[0]);

// The mob a name refers to ("zombie" / "minecraft:zombie" / "ZOMBIE"), or
// nullptr. The name is normalized first.
const GeneratedMob* mob_by_name(std::string_view name);

// The mob an entity id in an Add Entity packet refers to, or nullptr.
const GeneratedMob* mob_by_entity_type_id(int32_t entity_type_id);

} // namespace mc::world
