// SPDX-License-Identifier: GPL-3.0-or-later
//
// Mobs: the first entities in this engine that *act* (Phase 3 milestone I).
// One `Mob` is a living entity with gravity, collision, a health pool, a goal
// and — for the hostile ones — a target it walks to and hits.
//
// The shape is the same as world/experience_orb.h: the simulation is pure, it
// takes the world as a predicate (no chunk, no session, no client), and it
// reports what happened so the *caller* turns that into packets. That is what
// lets path finding, the AI and the damage arithmetic be unit-tested directly.
//
// What is mirrored, and from where:
//   * gravity 0.08 and the vertical air drag 0.98 (Attributes.GRAVITY,
//     LivingEntity.travelInAir); the horizontal friction is the ground block's
//     0.6 times the air drag 0.91, or 0.91 in the air;
//   * jump velocity 0.42 (Attributes.JUMP_STRENGTH; a full block is a jump
//     because STEP_HEIGHT is 0.6 and blocks are 1.0 tall);
//   * the AI: `Monster`'s target selector in its vanilla priority order —
//     `HurtByTargetGoal` (whoever hit the mob becomes its target, and is
//     remembered for 300 unseen ticks) then `NearestAttackableTargetGoal` (the
//     nearest non-creative, non-spectator player inside FOLLOW_RANGE *that the
//     mob can see*, re-scanned every 10 ticks while no target is held) — over
//     `MeleeAttackGoal` / `ZombieAttackGoal` (walk to the target at the goal's
//     speed modifier, re-path only while it can be seen, attack when inside
//     `getAttackReachSqr` *and* in line of sight, a 20-tick cooldown between
//     hits); passive mobs get `WaterAvoidingRandomStrollGoal`'s behaviour — walk
//     to a random nearby spot, rest, repeat;
//   * the target *memory*: a mob keeps the target it has for sixty ticks of not
//     seeing it (TargetGoal.unseenMemoryTicks), three hundred when it was hit
//     (HurtByTargetGoal.start), and does not switch to a nearer player while the
//     running goal holds one (GoalSelector only consults `canUse` when nothing
//     is running); out of FOLLOW_RANGE is forgotten at once either way;
//   * `LivingEntity.hurtServer`'s gates (the invulnerability window, the
//     `BYPASSES_ARMOR` step) and `LivingEntity.knockback`;
//   * `Entity.checkFallDamage`: fall distance accumulates while falling and is
//     spent on landing as `minecraft:fall` (safe fall distance 3.0);
//   * `Mob.doHurtTarget`, whose damage source is `minecraft:mob_attack`.
//
// Deliberately NOT modelled, all of it documented rather than approximated:
//   * fluids: no swimming, floating, drowning, burning or lava. A mob that
//     walks into water keeps falling;
//   * collision *shapes*: a block is solid or it is not ("not air and not a
//     fluid"), so slabs, stairs, fences and doors are all full cubes here —
//     which is why a mob cannot walk through a doorway but also cannot be
//     trapped by a trapdoor;
//   * sunlight burning, spawn cycles (the *creation* half is world/mob_spawn.h),
//     breeding, babies, mob equipment, status effects, and every mob-specific
//     goal (door breaking, climbing, ranged attacks, explosions, riding);
//   * `Mob.checkDespawn`'s PEACEFUL branch: it is keyed on a server-wide
//     difficulty this engine fixes at normal (the same constant the world tick's
//     fire odds read — see world/mob_spawn.h's own note). The discard itself
//     *is* modelled; see `check_despawn`.
//   * the client's own prediction: this server owns the mob's position every
//     tick and sends it, instead of integrating the client-side step and only
//     correcting it (vanilla sends small `entity_move` deltas).
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "world/fire.h"
#include "world/mob_table.h"
#include "world/pathfinding.h"

namespace mc::world {

// ---- vanilla constants ------------------------------------------------------

constexpr double kMobGravity = 0.08;       // Attributes.GRAVITY
constexpr double kMobJumpVelocity = 0.42;  // Attributes.JUMP_STRENGTH
constexpr double kMobStepHeight = 0.6;     // Attributes.STEP_HEIGHT
// LivingEntity.travelInAir: the horizontal multiplier is the friction of the
// block below (0.6 for every ordinary block) times the 0.91 air drag; in the air
// it is the air drag alone. The vertical drag is 0.98.
constexpr double kMobGroundFriction = 0.6 * 0.91;
constexpr double kMobAirFriction = 0.91;
constexpr double kMobVerticalDrag = 0.98;
// Entity.getEffectiveGravity clamps a falling entity's speed at 3 blocks/tick.
constexpr double kMobTerminalVelocity = 3.0;
// LivingEntity.getMaxAirSupply-ish fall rule: safe_fall_distance 3.0 with a
// fall_damage_multiplier of 1.0 (Player.causeFallDamage's arithmetic).
constexpr double kMobSafeFallDistance = 3.0;

// LivingEntity.hurtServer sets invulnerableTime to 20 and ignores a hit while it
// is still above 10 (the `BYPASSES_COOLDOWN` tag is empty in vanilla, so a
// second hit only lands for the part that exceeds the first).
constexpr float kMobInvulnerableTicks = 20.0f;
constexpr float kMobInvulnerableThreshold = 10.0f;

// MeleeAttackGoal.resetAttackCooldown: adjustedTickDelay(20). MeleeAttackGoal
// requiresUpdateEveryTick(), so the delay is *not* halved: twenty real ticks.
constexpr int kMobAttackInterval = 20;
// NearestAttackableTargetGoal.randomInterval: 10, and its canUse runs every other
// tick (Mob.serverAiStep gates the whole goal selector on the tick parity), so the
// scan lands about every ten real ticks. TargetGoal.canUse's 1/5 chance per check
// is the same budget, and this keeps the single pass a tick model honest.
constexpr int kMobTargetScanInterval = 10;
// TargetGoal.unseenMemoryTicks (60) against the same every-other-tick cadence:
// reducedTickDelay(60) = 30 *checked* ticks, which is sixty real ticks of a mob
// having lost sight of a target it already had before the goal gives up.
constexpr int kMobUnseenMemoryTicks = 60;
// HurtByTargetGoal.start sets `unseenMemoryTicks = 300`, so a mob that was hit
// keeps coming after whoever hit it for fifteen seconds of not seeing them
// (HurtByTargetGoal.java:100). Its *acquisition* conditions ignore line of sight
// entirely (HURT_BY_TARGETING is `forCombat().ignoreLineOfSight()`), but the
// running goal is still a TargetGoal, so the same sight memory governs it.
constexpr int kMobProvokedMemoryTicks = 300;
// MeleeAttackGoal.tick: `ticksUntilNextPathRecalculation = 4 + random.nextInt(7)`,
// re-planned from `tick` only while the target is in sight (or the goal was built
// with followingTargetEvenIfNotSeen).
constexpr int kMobRepathMinInterval = 4;
constexpr int kMobRepathMaxInterval = 10;
// MeleeAttackGoal.canContinueToUse is `!navigation.isDone()` and canUse's
// `lastCanUseCheck` gate is twenty game ticks, so a mob that *cannot* see its
// target keeps walking the path it took and, once that path runs out, re-plans
// through the restart path instead: at most one fresh path every twenty ticks.
constexpr int kMobBlindRepathInterval = 20;
// MeleeAttackGoal.tick's `target.distanceToSqr(pathedTarget*) >= 1.0`: the target
// has moved a block from where the path was built, so the path is stale.
constexpr double kMobRepathDistance = 1.0;
// LivingEntity.hasLineOfSight refuses anything further than 128 blocks.
constexpr double kMobMaxSightDistance = 128.0;
// WaterAvoidingRandomStrollGoal's interval between strolls.
constexpr int kMobStrayMinDelay = 40;
constexpr int kMobStrayMaxDelay = 160;
// `Mob.checkDespawn`'s slow branch: a mob that has done nothing for 600 ticks
// and is further than its category's no-despawn distance away is discarded on a
// 1-in-800 roll. `nextInt(800) == 0` is a uniform 1/800, which is what the
// caller's unit random is compared against.
constexpr int kMobDespawnTicks = 600;
constexpr double kMobDespawnChance = 1.0 / 800.0;
// PathNavigation.followThePath's node reach: bbWidth * 0.75, floored at 0.5.
constexpr double kMobWaypointReach = 0.5;

// ---- the world a mob ticks in ----------------------------------------------

// One player, as a mob sees them. `can_be_targeted` is false for a dead,
// creative or spectator player (EntitySelector.NO_CREATIVE_OR_SPECTATOR, which
// Mob.asValidTarget applies to `getTarget()` as well as to the scan).
// `eye_height` is Player.getEyeHeight() (1.62 standing): LivingEntity
// .hasLineOfSight aims at `target.getX(), target.getEyeY(), target.getZ()`.
struct MobPlayer {
  int32_t entity_id = 0;
  double x = 0.0, y = 0.0, z = 0.0;
  float width = 0.6f;
  float height = 1.8f;
  float eye_height = 1.62f;
  bool can_be_targeted = true;
  // `Player.isSpectator()`, which is the *only* thing `Mob.checkDespawn`'s
  // `Level.getNearestPlayer(this, -1.0)` filters on (NO_SPECTATORS — a creative
  // player still keeps the mobs around them alive). `can_be_targeted` is a
  // different, narrower question (NO_CREATIVE_OR_SPECTATOR), so the two cannot
  // share a flag.
  bool spectator = false;
};

struct MobEnvironment {
  std::vector<MobPlayer> players;
  // Whether the block at those world coordinates stops a mob. May be empty (the
  // void world): then nothing is solid, no cell is walkable and mobs simply fall.
  std::function<bool(int, int, int)> is_solid;
  // The block at those coordinates, for the fire a mob is standing in
  // (world/fire.h). Empty means no block is fire, which is what a bare unit test
  // wants.
  std::function<mc::world::BlockStateKey(int, int, int)> get_block;
  // `Level.isRainingAt(pos)` (world/weather.h): rain puts a burning mob out via
  // `Entity.applyEffectsFromBlocks`'s `isInRain` -> `clearFire`. Empty means no
  // weather, which leaves a mob burning exactly as it did before there was any.
  std::function<bool(int, int, int)> is_raining_at;
  // One uniform draw in [0, 1): target scans, stroll directions and attack
  // timing. The caller owns the randomness so a test can pin it.
  std::function<double()> unit_random;
};

// ---- one mob ----------------------------------------------------------------

// The AI's current intent, mirroring the goal that is running in vanilla.
enum class MobGoal : uint8_t {
  Idle = 0,  // no goal: standing still
  Stroll,    // WaterAvoidingRandomStrollGoal: walking to a random spot
  Chase,     // MeleeAttackGoal, target out of reach
  Attack,    // MeleeAttackGoal, target inside reach
};

struct Mob {
  int32_t entity_id = 0;
  const GeneratedMob* type = nullptr;
  // Entity.remainingFireTicks (world/fire.h). A mob's `getFireImmuneTicks` is
  // 0, so this idles at 0 rather than at a player's -20.
  Burning burning;
  // Position of the feet centre, delta movement in blocks per tick, yaw in
  // degrees (Entity.getYRot; 0 faces +z, and the look vector is
  // (-sin yaw, 0, cos yaw)).
  double x = 0.0, y = 0.0, z = 0.0;
  double vx = 0.0, vy = 0.0, vz = 0.0;
  float yaw = 0.0f;
  float health = 0.0f;
  float invulnerable_time = 0.0f;
  float last_hurt = 0.0f;
  bool on_ground = false;
  bool removed = false;
  // Entity.horizontalCollision for the tick just simulated (the path follower
  // uses it to decide a jump, like PathNavigation.followThePath).
  bool horizontal_collision = false;
  int age = 0;
  // `LivingEntity.noActionTime`: bumped once a tick by `Mob.serverAiStep`, and
  // zeroed by `checkDespawn` itself whenever the mob is within its category's
  // no-despawn distance. It is what the slow despawn branch counts.
  int no_action_time = 0;
  // `Mob.isPersistenceRequired()`: a mob that must not despawn however far it
  // wanders. Nothing in the engine sets it yet (a name tag, a spawn egg, a mob
  // that picked something up all would), but the field is read by both
  // `check_despawn` and the natural spawner's population scan, so it has to
  // exist for either to be complete.
  bool persistence_required = false;
  // Entity.fallDistance, computed exactly: the fall starts at the last y the mob
  // was standing at (`fall_start_y`) and the distance is the difference when it
  // lands, so a four-block drop costs exactly one point of fall damage.
  double fall_distance = 0.0;
  double fall_start_y = 0.0;
  bool falling = false;

  // ---- AI state ----
  MobGoal goal = MobGoal::Idle;
  int32_t target_entity_id = -1;
  int attack_cooldown = 0;
  int target_scan_cooldown = 0;
  int path_cooldown = 0;
  int stray_cooldown = 0;
  // Whether the mob had line of sight to its target on this tick
  // (LivingEntity.hasLineOfSight, aimed eye to eye), and for how long it has not
  // (TargetGoal.unseenTicks, spent against kMobUnseenMemoryTicks).
  bool target_visible = false;
  int unseen_ticks = 0;
  // Where the target came from: the nearest-visible scan, or being *hurt*
  // (HurtByTargetGoal). A provoked target is picked up without line of sight —
  // its acquisition conditions ignore it — but it is still held by
  // TargetGoal.canContinueToUse's sight memory, which for this goal is the 300
  // ticks HurtByTargetGoal.start sets rather than the scan's 60.
  bool target_provoked = false;
  // HurtByTargetGoal's "last hurt by" record: who hit this mob and whether the
  // tick has already reacted to it (`LivingEntity.setLastHurtByMob` bumps the
  // timestamp HurtByTargetGoal.canUse watches).
  int32_t provoked_entity_id = -1;
  bool provoked_fresh = false;
  NavPath path;
  // The position the current path was built toward (PathNavigation's
  // "pathed target"), so a moved target forces a re-plan
  // (MeleeAttackGoal.tick's `distanceToSqr(pathedTarget*) >= 1.0`).
  double path_to_x = 0.0, path_to_y = 0.0, path_to_z = 0.0;
  bool has_path_goal = false;

  // ---- damage attribution (for the death message, drops and XP) ----
  int32_t last_attacker_entity_id = -1;
  std::string last_attacker_name;
  bool killed_by_player = false;

  bool is_alive() const {
    return health > 0.0f;
  }
  bool hostile() const {
    return type != nullptr && (type->flags & kMobHostile) != 0;
  }
  // NearestAttackableTargetGoal was built with mustSee for this type, so it can
  // only *acquire* a target it can see (TargetingConditions.forCombat's
  // checkLineOfSight).
  bool must_see() const {
    return type != nullptr && (type->flags & kMobMustSee) != 0;
  }
  // MeleeAttackGoal's followingTargetEvenIfNotSeen, which is the *tick* re-plan
  // gate: without it the mob still walks the path it had (and re-plans through
  // the goal's restart, twenty ticks at a time).
  bool follows_target_unseen() const {
    return type != nullptr && (type->flags & kMobFollowsUnseen) != 0;
  }
  // The sight memory the running target goal holds its target with: the nearest
  // scan's 60 ticks, or the 300 HurtByTargetGoal gives a target that hit back.
  int unseen_memory_ticks() const {
    return target_provoked ? kMobProvokedMemoryTicks : kMobUnseenMemoryTicks;
  }
  // Mob.getBbWidth / getBbHeight, from the type's dimensions.
  double half_width() const {
    return type ? static_cast<double>(type->width) * 0.5 : 0.3;
  }
  double body_height() const {
    return type ? static_cast<double>(type->height) : 1.8;
  }
  const char* display_name() const {
    return type ? type->display_name : "?";
  }
};

// ---- line of sight ----------------------------------------------------------

// Entity.getEyeY for a mob: the position plus EntityDimensions' default eye
// height, which EntityType.Builder.sized() sets to `height * 0.85`.
double mob_eye_y(const Mob& mob);
double player_eye_y(const MobPlayer& player);

// The geometry of Entity.hasLineOfSight on its own: whether the segment between
// two eye positions reaches anything solid on the way (`Block.COLLIDER`, so a
// block that is not a collider never stops it), refused outright past 128 blocks.
// An empty predicate means "no world, nothing to hide behind".
//
// It is deliberately direction-free — vanilla's check does not care which end it
// is called from, and neither does this — because both sides of a fight want it:
// `mob_has_line_of_sight` is this with the mob's own eye at one end, and the
// session's player-attack path is this with the *player's*.
bool eye_line_of_sight(const std::function<bool(int, int, int)>& is_solid, double from_x,
                       double from_y, double from_z, double to_x, double to_y, double to_z);

// LivingEntity.hasLineOfSight(target): the segment from this mob's eye to the
// other entity's eye.
bool mob_has_line_of_sight(const Mob& mob, const MobEnvironment& env, double target_x,
                           double target_y, double target_z);

// Mob's movement speed in blocks per tick, from the vanilla attribute. The
// conversion is the measured one (m/s = attribute^2 * 43.1718; the linear
// * 43.1 only holds for the player and horses — Minecraft Wiki, Talk:Attribute),
// divided by the 20 ticks in a second.
double mob_speed_per_tick(const GeneratedMob& type);

// Gives `mob` a type, a position and full health, and lifts it out of a block
// it spawned inside (the experience orb's unstuck pass: `/summon` at a block
// position would otherwise leave a mob buried for its whole life).
void mob_place(Mob& mob, const GeneratedMob& type, const MobEnvironment& env, double x,
               double y, double z, float yaw);

// ---- what one tick produced -------------------------------------------------

// A mob hit a player: the caller raises `minecraft:mob_attack` for it.
struct MobAttack {
  int32_t mob_entity_id = 0;
  int32_t player_entity_id = 0;
  float damage = 0.0f;
  std::string mob_name;
};

// A mob died this tick. Everything the caller needs to drop the loot and spawn
// the orbs is copied out before the mob is erased from the population.
struct MobDeath {
  int32_t entity_id = 0;
  const GeneratedMob* type = nullptr;
  double x = 0.0, y = 0.0, z = 0.0;
  bool killed_by_player = false;
  int32_t killer_entity_id = -1;
  std::string killer_name;
};

struct MobTickReport {
  std::vector<int32_t> moved;   // position and/or yaw changed: send a sync
  std::vector<MobAttack> attacks;
  std::vector<int32_t> hurt;    // took damage: play the hurt animation
  std::vector<int32_t> caught_fire; // `setSharedFlagOnFire` changed: send the flag
  std::vector<MobDeath> deaths;
  // `Mob.checkDespawn` discarded these: `Entity.discard`, so the client is told
  // to forget the entity and *nothing else happens* — no death event, no loot,
  // no experience.
  std::vector<int32_t> despawned;
};

// Advances every mob by one tick: the despawn check, the target scan, the goal,
// the path, the movement, the fall damage and the melee attack. Mobs that died
// or despawned are erased from `mobs` (a death's data survives in the report;
// a despawn's is a bare entity id, because nothing follows it).
MobTickReport tick_mobs(std::vector<Mob>& mobs, const MobEnvironment& env);

// `Mob.checkDespawn`: whether this mob should be discarded right now. Called for
// every mob at the top of its tick, before the AI (vanilla's `ServerLevel` runs
// it in its entity forEach, ahead of `entity.tick()`). A mob further than its
// category's despawn distance from the nearest non-spectator player goes at
// once — unless the type is one of the animals that `removeWhenFarAway` keeps
// (`kMobNoFarDespawn`) — and one that has done nothing for 600 ticks and is
// beyond the 32-block no-despawn distance goes on a 1-in-800 roll. Nothing
// follows a discard: the caller is told the id and no more.
bool check_despawn(Mob& mob, const MobEnvironment& env);

// ---- damage from outside (a player's attack, /damage, fall damage) ----------

struct MobHurtResult {
  bool accepted = false;
  float applied = 0.0f;
  bool died = false;
  // The invulnerability window clipped the hit (LivingEntity.hurt's
  // "only the part above the last hit lands" branch).
  bool reduced = false;
};

// LivingEntity.hurtServer + Mob.actuallyHurt for one mob. `bypasses_armor` is
// `damage_has_tag(type, kDamageTagBypassesArmor)` of the type the caller is
// applying — true for `minecraft:fall`, false for a player's attack — because
// the armour step is the one place the damage *type* changes the arithmetic
// (world/damage.h's `damage_after_armor` does the same test for a player).
// `knockback_x` / `knockback_z` is the direction the hit pushes
// (LivingEntity.knockback takes the attacker's look vector), `knockback` its
// strength; 0 leaves the mob's movement alone. `attacker_*` name the responsible
// player for the death message, the loot's "killed by player" gate and the XP.
MobHurtResult hurt_mob(Mob& mob, float damage, int32_t attacker_entity_id,
                       std::string_view attacker_name, double knockback, double knockback_x,
                       double knockback_z, bool bypasses_armor = false);

// Player.isWithinAttackRange, for the serverbound attack packet's range gate:
// the distance from the attacker's eyes to the mob's box, inside
// `reach` blocks (ENTITY_INTERACTION_RANGE 3.0 plus the packet handler's 3.0
// lag buffer in vanilla's `handleAttack`).
bool mob_within_player_reach(const Mob& mob, double eye_x, double eye_y, double eye_z,
                             double reach);

} // namespace mc::world
