// SPDX-License-Identifier: GPL-3.0-or-later
//
// Mob simulation: see world/mob.h for what is mirrored and what is not.
#include "world/mob.h"

#include <algorithm>
#include <cmath>
#include <limits>

#include "world/axis_step.h" // Entity.move's Direction.axisStepOrder
#include "world/damage.h"    // damage_after_absorb: CombatRules' armour step
#include "world/item.h"      // normalize_item_name: the shared identifier normalizer
#include "world/mob_category.h" // MobCategory's despawn distances (check_despawn)

namespace mc::world {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kRadToDeg = 180.0 / kPi;

double unit(const MobEnvironment& env) {
  return env.unit_random ? env.unit_random() : 0.0;
}

double ranged(const MobEnvironment& env, double lo, double hi) {
  return lo + unit(env) * (hi - lo);
}

int ranged_int(const MobEnvironment& env, int lo, int hi) {
  if (hi <= lo)
    return lo;
  const int v = lo + static_cast<int>(unit(env) * static_cast<double>(hi - lo + 1));
  return std::min(v, hi);
}

bool solid_at(const MobEnvironment& env, int x, int y, int z) {
  return env.is_solid && env.is_solid(x, y, z);
}

// Whether a mob-sized box at that position is clear of solid blocks. The box is
// shrunk by a hair so a mob resting exactly on a block's top face (feet y on the
// integer boundary) does not count the floor it stands on as a collision.
bool mob_box_free(const MobEnvironment& env, double x, double y, double z, double half,
                  double height) {
  constexpr double kEps = 1.0e-7;
  const int x0 = static_cast<int>(std::floor(x - half + kEps));
  const int x1 = static_cast<int>(std::floor(x + half - kEps));
  const int y0 = static_cast<int>(std::floor(y + kEps));
  const int y1 = static_cast<int>(std::floor(y + height - kEps));
  const int z0 = static_cast<int>(std::floor(z - half + kEps));
  const int z1 = static_cast<int>(std::floor(z + half - kEps));
  for (int bx = x0; bx <= x1; ++bx)
    for (int by = y0; by <= y1; ++by)
      for (int bz = z0; bz <= z1; ++bz)
        if (solid_at(env, bx, by, bz))
          return false;
  return true;
}

// The yaw that faces a horizontal direction: MoveControl's
// `(atan2(dz, dx) * 180/pi) - 90`, so the look vector (-sin yaw, 0, cos yaw)
// points that way.
float facing_yaw(double dx, double dz) {
  if (dx == 0.0 && dz == 0.0)
    return 0.0f;
  return static_cast<float>(std::atan2(dz, dx) * kRadToDeg - 90.0);
}

NavEnvironment nav_env(const MobEnvironment& env, const GeneratedMob& type) {
  return NavEnvironment{env.is_solid, static_cast<double>(type.height)};
}

const MobPlayer* find_player(const MobEnvironment& env, int32_t entity_id) {
  if (entity_id < 0)
    return nullptr;
  for (const MobPlayer& p : env.players)
    if (p.entity_id == entity_id)
      return &p;
  return nullptr;
}

// MeleeAttackGoal.getAttackReachSqr: (bbWidth * 2)^2 + target width.
double attack_reach_sqr(const Mob& mob, const MobPlayer& p) {
  const double reach = static_cast<double>(mob.type->width) * 2.0;
  return reach * reach + static_cast<double>(p.width);
}

// MeleeAttackGoal's perceived distance: the gap between the mob's position and
// the target's bounding box (0 inside it), squared.
double perceived_distance_sqr(const Mob& mob, const MobPlayer& p) {
  const double dx = std::max(0.0, std::abs(p.x - mob.x) - p.width * 0.5);
  const double dz = std::max(0.0, std::abs(p.z - mob.z) - p.width * 0.5);
  const double dy =
      std::max(0.0, std::max(p.y - (mob.y + mob.body_height()), mob.y - (p.y + p.height)));
  return dx * dx + dy * dy + dz * dz;
}

// One tick of physics: gravity, the drag, then the axis-separated collision
// response, in `Entity.move`'s order — Y first (`Direction.axisStepOrder`,
// world/axis_step.h), then whichever of X and Z the mob is moving along harder.
// `dir_x`/`dir_z` is the unit direction the AI wants to walk in; `walking` false
// means "coast to a stop".
void move_mob(Mob& mob, const MobEnvironment& env, double dir_x, double dir_z, bool walking) {
  const double half = mob.half_width();
  const double height = mob.body_height();
  // `PathNavigation.followThePath`'s `speedModifier * mob.getSpeed()`: the
  // modifier is whatever the last `moveTo` set (`follow_path` writes it here),
  // 1.0 for every goal this engine carries except `FollowParentGoal`.
  const double speed = mob_speed_per_tick(*mob.type) * mob.move_speed_scale;

  // The horizontal acceleration that makes the terminal speed exactly `speed`:
  // each tick vanilla adds `amount` and then multiplies the whole delta by the
  // friction, so the terminal value is amount / (1 - friction) and adding
  // `speed * (1 - friction)` lands on `speed`. An airborne mob gets no push here
  // (vanilla's flying speed, 0.02, is a twentieth of a walk).
  const double friction = mob.on_ground ? kMobGroundFriction : kMobAirFriction;
  if (walking && mob.on_ground) {
    mob.vx += dir_x * speed * (1.0 - friction);
    mob.vz += dir_z * speed * (1.0 - friction);
  }
  mob.vy = std::max(mob.vy - kMobGravity, -kMobTerminalVelocity);

  // --- Y ---
  // Entity.move sweeps the movement and stops at the first block it meets. This
  // walks the same distance in sub-steps no larger than the smallest mob, so a
  // fast fall cannot tunnel through a one-block floor, and then snaps to the
  // surface it landed on (a mob rests *on* the block, not wherever the last
  // free sub-step left it).
  constexpr double kMaxSubStep = 0.5;
  {
    double remaining = mob.vy;
    while (remaining != 0.0) {
      const double step = std::max(-kMaxSubStep, std::min(kMaxSubStep, remaining));
      // The fall starts at the y the mob last stood at, which is where this
      // downward step began (Entity.fallDistance measures the whole drop).
      if (step < 0.0 && !mob.falling) {
        mob.falling = true;
        mob.fall_start_y = mob.y;
      }
      const double next = mob.y + step;
      if (mob_box_free(env, mob.x, next, mob.z, half, height)) {
        mob.y = next;
        remaining -= step;
        mob.on_ground = false;
        continue;
      }
      if (remaining < 0.0) {
        mob.on_ground = true; // landed: snap down onto the block's top face
        const double surface = std::floor(mob.y + 1.0e-7);
        if (surface < mob.y && mob_box_free(env, mob.x, surface, mob.z, half, height))
          mob.y = surface;
      }
      mob.vy = 0.0;
      break;
    }
  }

  // --- X and Z, in `Direction.axisStepOrder`'s order ---
  // Not X-then-Z: `collideWithShapes` walks whichever horizontal axis carries
  // the larger movement first, and which one wins decides the corner a mob
  // walking diagonally slides around. Read from the delta before either axis is
  // resolved.
  int step_order[3];
  axis_step_order(mob.vx, mob.vz, step_order);
  mob.horizontal_collision = false;
  for (int slot = 1; slot < 3; ++slot) {
    const int axis = step_order[slot];
    double* const pos = axis == 0 ? &mob.x : &mob.z;
    double* const vel = axis == 0 ? &mob.vx : &mob.vz;
    if (*vel == 0.0)
      continue;
    const double next = *pos + *vel;
    const bool free = axis == 0 ? mob_box_free(env, next, mob.y, mob.z, half, height)
                                : mob_box_free(env, mob.x, mob.y, next, half, height);
    if (free)
      *pos = next;
    else {
      *vel = 0.0;
      mob.horizontal_collision = true;
    }
  }

  // --- the drag ---
  if (mob.on_ground) {
    mob.vx *= kMobGroundFriction;
    mob.vz *= kMobGroundFriction;
  } else {
    mob.vx *= kMobAirFriction;
    mob.vz *= kMobAirFriction;
  }
  mob.vy *= kMobVerticalDrag;
  if (mob.on_ground) {
    if (std::abs(mob.vx) < 1.0e-4)
      mob.vx = 0.0;
    if (std::abs(mob.vz) < 1.0e-4)
      mob.vz = 0.0;
  }

  // Entity.checkFallDamage spends the whole drop on the landing; the distance is
  // the exact difference so rounding never turns a four-block fall into three.
  if (mob.on_ground && mob.falling) {
    mob.fall_distance = std::max(0.0, mob.fall_start_y - mob.y);
    mob.falling = false;
  }
}

// PathNavigation.followThePath + JumpControl: re-plan when the goal moved or the
// plan aged out, then walk toward the current waypoint. `walk`/`dir_*` are the
// movement input the caller gives the physics.
//
// `replan` is MeleeAttackGoal.tick's gate on *looking* for a new path —
// `followingTargetEvenIfNotSeen || hasLineOfSight(target)` — so a blind mob
// walks the path it already had. A stroll's goal is a fixed spot no one can
// hide from, so it always passes true.
void follow_path(Mob& mob, const MobEnvironment& env, double goal_x, double goal_y, double goal_z,
                 bool replan, double speed, bool* walk, double* dir_x, double* dir_z) {
  // `PathNavigation.moveTo` sets the speed modifier the path follower scales the
  // mob's own speed by: every caller here passes its goal registration's number
  // — 1.0 for the stroll, the chase and the breed, 1.1/1.25 for the follow.
  mob.move_speed_scale = speed;
  *walk = false;
  *dir_x = 0.0;
  *dir_z = 0.0;
  const NavEnvironment nav = nav_env(env, *mob.type);
  const NavCell goal = nav_cell_at(goal_x, goal_y, goal_z);

  const double gx = mob.path_to_x - goal_x;
  const double gy = mob.path_to_y - goal_y;
  const double gz = mob.path_to_z - goal_z;
  // MeleeAttackGoal.tick's `target.distanceToSqr(pathedTarget*) >= 1.0`.
  const bool goal_moved =
      !mob.has_path_goal || gx * gx + gy * gy + gz * gz >= kMobRepathDistance * kMobRepathDistance;
  bool plan = false;
  if (replan) {
    plan = !mob.has_path_goal || mob.path_cooldown <= 0 || goal_moved ||
           (mob.path.done() && nav_cell_at(mob.path_to_x, mob.path_to_y, mob.path_to_z) != goal);
  } else {
    // Blind: MeleeAttackGoal.canContinueToUse is `!navigation.isDone()`, so the
    // goal only ends when the mob has walked the whole path — and canUse, whose
    // `lastCanUseCheck` gate allows one start per twenty ticks, is the only way
    // back in. That fresh path aims at the target's *current* position, since
    // Navigation.createPath does not care about sight.
    plan = mob.path.done() && mob.path_cooldown <= 0;
  }
  if (plan) {
    mob.path = find_path(nav_cell_at(mob.x, mob.y, mob.z), goal, nav, nullptr);
    mob.path_to_x = goal_x;
    mob.path_to_y = goal_y;
    mob.path_to_z = goal_z;
    mob.has_path_goal = true;
    // MeleeAttackGoal.tick's `4 + random.nextInt(7)`, or the twenty-tick restart
    // gate when the mob is feeling its way blind.
    mob.path_cooldown = replan ? ranged_int(env, kMobRepathMinInterval, kMobRepathMaxInterval)
                               : kMobBlindRepathInterval;
  }
  if (mob.path.done())
    return;

  const NavCell* node = mob.path.current();
  double tx = nav_cell_centre_x(*node);
  double tz = nav_cell_centre_z(*node);
  const double reach = std::max(kMobWaypointReach, mob.half_width() * 0.75);
  if ((tx - mob.x) * (tx - mob.x) + (tz - mob.z) * (tz - mob.z) <= reach * reach) {
    mob.path.advance();
    if (mob.path.done())
      return;
    node = mob.path.current();
    tx = nav_cell_centre_x(*node);
    tz = nav_cell_centre_z(*node);
  }
  const double dx = tx - mob.x;
  const double dz = tz - mob.z;
  const double len = std::sqrt(dx * dx + dz * dz);
  if (len > 1.0e-6) {
    *dir_x = dx / len;
    *dir_z = dz / len;
    *walk = true;
    mob.yaw = facing_yaw(*dir_x, *dir_z);
  }
  // JumpControl: a node above the mob's feet is a block to climb; a horizontal
  // collision with the node level or above is a lip to get over.
  const int feet = static_cast<int>(std::floor(mob.y + 1.0e-7));
  if (mob.on_ground && (node->y > feet || (mob.horizontal_collision && node->y >= feet)))
    mob.vy = kMobJumpVelocity;
}

// WaterAvoidingRandomStrollGoal: walk to a random spot a few blocks away, then
// rest before choosing again.
void stroll(Mob& mob, const MobEnvironment& env, bool* walk, double* dir_x, double* dir_z) {
  *walk = false;
  *dir_x = 0.0;
  *dir_z = 0.0;
  const bool walking_plan = mob.has_path_goal && !mob.path.done();
  if (!walking_plan) {
    // The walk is over — either the spot was reached, or the path could not be
    // finished — and both end the stroll (`Navigation.isDone` is the goal's own
    // `canContinueToUse`) — so the target is dropped and a fresh one is picked
    // off the cooldown. A done path with the spot still away must drop it too:
    // nothing walks a finished path, and holding the target would leave the mob
    // standing for the rest of its life. A path another goal left behind — the
    // breed's partner, the chase's target, the follow's parent — is exactly that
    // shape when the goal that owns it stops mid-walk.
    mob.has_path_goal = false;
    if (mob.stray_cooldown > 0) {
      --mob.stray_cooldown;
      mob.goal = MobGoal::Idle;
      return;
    }
    // A random spot 1..3 blocks away in a random direction.
    const double angle = ranged(env, 0.0, 2.0 * kPi);
    const double dist = ranged(env, 1.0, 3.0);
    mob.path = NavPath{};
    mob.path_cooldown = 0;
    mob.path_to_x = mob.x + std::cos(angle) * dist;
    mob.path_to_y = mob.y;
    mob.path_to_z = mob.z + std::sin(angle) * dist;
    mob.has_path_goal = true;
    mob.stray_cooldown = ranged_int(env, kMobStrayMinDelay, kMobStrayMaxDelay);
  }
  mob.goal = MobGoal::Stroll;
  follow_path(mob, env, mob.path_to_x, mob.path_to_y, mob.path_to_z, /*replan=*/true, /*speed=*/1.0,
              walk, dir_x, dir_z);
}

// --- the target selector (TargetGoal and its two subclasses) -----------------

// TargetGoal.stop() plus MeleeAttackGoal.stop(): they share the TARGET and MOVE
// flags in vanilla, so losing the target also clears the navigation and the mob
// falls back to whatever else wants to move it — here, strolling.
void drop_target(Mob& mob) {
  mob.target_entity_id = -1;
  mob.target_provoked = false;
  mob.target_visible = false;
  mob.unseen_ticks = 0;
  mob.path = NavPath{};
  mob.has_path_goal = false;
}

// TargetGoal.start() on a newly acquired target: the sight memory restarts, and
// the goal that takes over builds a fresh path (MeleeAttackGoal.start calls
// `navigation.moveTo`).
void set_target(Mob& mob, int32_t entity_id, bool provoked) {
  if (mob.target_entity_id != entity_id) {
    mob.path = NavPath{};
    mob.has_path_goal = false;
    mob.path_cooldown = 0;
  }
  mob.target_entity_id = entity_id;
  mob.target_provoked = provoked;
  mob.unseen_ticks = 0;
}

// The target selector, in vanilla's priority order: HurtByTargetGoal (1) then
// NearestAttackableTargetGoal (2). Both hold the TARGET flag, and GoalSelector
// only asks a goal to start when none is running, so the scan below is reached
// only when the mob has no target — which is why a mob does not switch to a
// nearer player while it is chasing one it already has.
void update_target(Mob& mob, const MobEnvironment& env) {
  mob.target_visible = false;
  // A mob that neither hunts (hostile) nor retaliates (HurtByTargetGoal) has no
  // targeting goal this engine models at all — a passive animal is not merely a
  // hostile with an empty scan, it is a separate selector.
  if (!mob.hostile() && !mob.retaliates()) {
    if (mob.target_entity_id >= 0)
      drop_target(mob);
    return;
  }

  // --- HurtByTargetGoal.canUse: a fresh `lastHurtByMob` timestamp, and
  // `canAttack(target, HURT_BY_TARGETING)` whose conditions ignore line of sight
  // and invisibility — so being hit is enough, even from out of sight. ---
  if (mob.provoked_fresh) {
    mob.provoked_fresh = false;
    const MobPlayer* attacker = find_player(env, mob.provoked_entity_id);
    if (attacker != nullptr && attacker->can_be_targeted)
      set_target(mob, attacker->entity_id, /*provoked=*/true);
    // No `return`: the retention below is what fills in `target_visible` for the
    // brand new target, and the goal that takes over reads it this same tick.
  }

  const MobPlayer* target = find_player(env, mob.target_entity_id);
  if (mob.target_entity_id >= 0 && target == nullptr)
    drop_target(mob); // they left the world

  // --- the running goal's TargetGoal.canContinueToUse ---
  if (target != nullptr) {
    if (!target->can_be_targeted) {
      // Mob.getTarget() runs asValidTarget, so a target that turned creative,
      // went spectator or died stops being a target at all.
      drop_target(mob);
    } else {
      const double follow = mob.type->follow_range;
      const double dx = target->x - mob.x;
      const double dy = target->y - mob.y;
      const double dz = target->z - mob.z;
      const bool in_range = dx * dx + dy * dy + dz * dz <= follow * follow;
      const bool seen =
          mob_has_line_of_sight(mob, env, target->x, player_eye_y(*target), target->z);
      mob.target_visible = seen;
      if (!in_range) {
        // The follow distance is a hard limit on the *running* goal too, so a
        // target that walks out of FOLLOW_RANGE is forgotten at once.
        drop_target(mob);
      } else if (seen) {
        // TargetGoal.canContinueToUse keeps the target it has — and the scan
        // below is what "no goal is running" means, so a visible target must
        // *not* fall through to it or a nearer player would steal the chase.
        mob.unseen_ticks = 0;
        return;
      } else if (++mob.unseen_ticks > mob.unseen_memory_ticks()) {
        // The unseen memory ran out: the goal stops and the mob forgets.
        drop_target(mob);
      } else {
        return; // still after something it cannot see
      }
    }
  }

  // --- NearestAttackableTargetGoal.canUse: the nearest targetable player inside
  // FOLLOW_RANGE that passes `TargetingConditions.forCombat()`, which for a
  // `mustSee` goal is the line of sight test. The 1-in-10 random interval on the
  // every-other-tick goal tick is about one scan per ten real ticks. ---
  //
  // Only a *hostile* mob has this goal: a retaliator's targeting selector holds
  // HurtByTargetGoal and nothing else, so a dropped provocation leaves it with
  // no target rather than falling through to a hunt.
  if (!mob.hostile())
    return;
  if (mob.target_scan_cooldown > 0)
    return;
  mob.target_scan_cooldown = kMobTargetScanInterval;
  const double follow = mob.type->follow_range;
  double best = follow * follow;
  int32_t best_id = -1;
  for (const MobPlayer& p : env.players) {
    if (!p.can_be_targeted)
      continue;
    const double dx = p.x - mob.x;
    const double dy = p.y - mob.y;
    const double dz = p.z - mob.z;
    const double d2 = dx * dx + dy * dy + dz * dz;
    if (d2 >= best)
      continue;
    if (mob.must_see() && !mob_has_line_of_sight(mob, env, p.x, player_eye_y(p), p.z))
      continue;
    best = d2;
    best_id = p.entity_id;
  }
  if (best_id >= 0)
    set_target(mob, best_id, /*provoked=*/false);
}

} // namespace

double mob_speed_per_tick(const GeneratedMob& type) {
  return type.movement_speed * type.movement_speed * 43.1718 / 20.0;
}

double mob_eye_y(const Mob& mob) {
  // Entity.getEyeY is `getY() + getEyeHeight()`, and EntityType.Builder.sized
  // fills in EntityDimensions' eye height as `height * 0.85` for every mob.
  return mob.y + mob.body_height() * 0.85;
}

double player_eye_y(const MobPlayer& player) {
  // Player.getEyeHeight while standing (PLAYER_DIMENSIONS eyeHeight 1.62).
  return player.y + player.eye_height;
}

bool eye_line_of_sight(const std::function<bool(int, int, int)>& is_solid, double from_x,
                       double from_y, double from_z, double to_x, double to_y, double to_z) {
  // LivingEntity.hasLineOfSight(target): the segment from this entity's eye to
  // the other's reaches nothing on the way (`Block.COLLIDER`, fluids ignored),
  // and it is refused outright past 128 blocks.
  if (!is_solid)
    return true;
  const double dx = to_x - from_x;
  const double dy = to_y - from_y;
  const double dz = to_z - from_z;
  const double distance = std::sqrt(dx * dx + dy * dy + dz * dz);
  if (distance > kMobMaxSightDistance)
    return false;
  if (distance <= 1.0e-9)
    return true;
  // Vanilla clips the segment voxel by voxel; sampling it in half-block steps
  // (a block is one wide) reaches the same answer for every block the segment
  // crosses rather than corners, which is the approximation the rest of this
  // module's collision also makes.
  const int steps = static_cast<int>(std::ceil(distance / 0.5));
  for (int i = 1; i < steps; ++i) {
    const double t = static_cast<double>(i) / static_cast<double>(steps);
    const int bx = static_cast<int>(std::floor(from_x + dx * t));
    const int by = static_cast<int>(std::floor(from_y + dy * t));
    const int bz = static_cast<int>(std::floor(from_z + dz * t));
    if (is_solid(bx, by, bz))
      return false;
  }
  return true;
}

bool mob_has_line_of_sight(const Mob& mob, const MobEnvironment& env, double target_x,
                           double target_y, double target_z) {
  return eye_line_of_sight(env.is_solid, mob.x, mob_eye_y(mob), mob.z, target_x, target_y,
                           target_z);
}

void mob_place(Mob& mob, const GeneratedMob& type, const MobEnvironment& env, double x, double y,
               double z, float yaw) {
  mob.type = &type;
  mob.x = x;
  mob.y = y;
  mob.z = z;
  mob.vx = mob.vy = mob.vz = 0.0;
  mob.yaw = yaw;
  mob.health = type.max_health;
  mob.invulnerable_time = 0.0f;
  mob.last_hurt = 0.0f;
  mob.on_ground = false;
  mob.removed = false;
  // A fresh entity has no target and no memory of being hurt.
  mob.goal = MobGoal::Idle;
  mob.target_entity_id = -1;
  mob.target_provoked = false;
  mob.target_visible = false;
  mob.unseen_ticks = 0;
  mob.provoked_entity_id = -1;
  mob.provoked_fresh = false;
  mob.path = NavPath{};
  mob.has_path_goal = false;
  mob.path_cooldown = 0;
  mob.stray_cooldown = 0;
  mob.attack_cooldown = 0;
  // A fresh entity has never been idle and is not persistent.
  mob.no_action_time = 0;
  mob.persistence_required = false;
  // ExperienceOrb-style unstuck: a mob summoned into a block is lifted until its
  // box is clear (bounded, so a mob summoned into solid rock is merely buried
  // rather than teleported into the sky).
  const double half = mob.half_width();
  const double height = mob.body_height();
  for (int i = 0; i < 4 && !mob_box_free(env, mob.x, mob.y, mob.z, half, height); ++i)
    mob.y += 1.0;
}

MobHurtResult hurt_mob(Mob& mob, float damage, int32_t attacker_entity_id,
                       std::string_view attacker_name, double knockback, double knockback_x,
                       double knockback_z, bool bypasses_armor) {
  MobHurtResult out;
  if (mob.type == nullptr || !mob.is_alive() || damage <= 0.0f)
    return out;

  // LivingEntity.hurtServer's invulnerability window. The BYPASSES_COOLDOWN tag
  // is empty in vanilla, so a hit inside the window only lands for the part that
  // exceeds the previous one.
  float landed = damage;
  if (mob.invulnerable_time > kMobInvulnerableThreshold) {
    if (landed <= mob.last_hurt)
      return out;
    landed -= mob.last_hurt;
    mob.last_hurt = damage;
    out.reduced = true;
  } else {
    mob.last_hurt = damage;
    mob.invulnerable_time = kMobInvulnerableTicks;
  }

  // Mob.actuallyHurt: getDamageAfterArmorAbsorb, then the enchantment step (no
  // enchantments here). A type that bypasses armour skips the whole thing.
  const float after_armor =
      bypasses_armor ? landed : damage_after_absorb(landed, mob.type->armor, 0.0f);
  const float to_health = std::max(after_armor, 0.0f);
  out.accepted = true;
  if (to_health <= 0.0f)
    return out;

  if (attacker_entity_id >= 0) {
    mob.last_attacker_entity_id = attacker_entity_id;
    mob.last_attacker_name.assign(attacker_name);
    mob.killed_by_player = true;
    // LivingEntity.hurtServer's `setLastHurtByMob(attacker)`: the timestamp is
    // what HurtByTargetGoal.canUse watches, and the target selector turns it into
    // a target on the next tick — which is how a player's sword and a /damage
    // both make a mob come looking for them.
    mob.provoked_entity_id = attacker_entity_id;
    mob.provoked_fresh = true;
  }
  mob.health = std::max(mob.health - to_health, 0.0f);
  out.applied = to_health;

  // LivingEntity.knockback.
  if (knockback > 0.0) {
    double dx = knockback_x;
    double dz = knockback_z;
    const double len = std::sqrt(dx * dx + dz * dz);
    if (len > 1.0e-6) {
      dx /= len;
      dz /= len;
    } else {
      dx = 0.0;
      dz = 0.0;
    }
    const double vertical = mob.on_ground ? std::min(0.4, mob.vy / 2.0 + knockback) : mob.vy;
    mob.vx = mob.vx / 2.0 - dx * knockback;
    mob.vz = mob.vz / 2.0 - dz * knockback;
    mob.vy = vertical;
    mob.on_ground = false;
  }

  if (!mob.is_alive()) {
    mob.health = 0.0f;
    out.died = true;
    mob.path = NavPath{};
    mob.has_path_goal = false;
  }
  return out;
}

bool mob_within_player_reach(const Mob& mob, double eye_x, double eye_y, double eye_z,
                             double reach) {
  const double half = mob.half_width();
  const double dx = std::max(0.0, std::abs(eye_x - mob.x) - half);
  const double dz = std::max(0.0, std::abs(eye_z - mob.z) - half);
  const double dy = std::max(0.0, std::max(mob.y - eye_y, eye_y - (mob.y + mob.body_height())));
  return dx * dx + dy * dy + dz * dz < reach * reach;
}

bool mob_in_sweep_range(const Mob& target, const Mob& other) {
  // Player.doSweepAttack: `entity.getBoundingBox().inflate(1.0, 0.25, 1.0)`,
  // with `Level.getEntitiesOfClass` having already kept the boxes that
  // intersect it. AABB.intersects is an overlap on all three axes.
  const double reach_x = target.half_width() + 1.0 + other.half_width();
  const double reach_z = reach_x;
  const double low = target.y - 0.25;
  const double high = target.y + target.body_height() + 0.25;
  if (std::abs(other.x - target.x) > reach_x || std::abs(other.z - target.z) > reach_z)
    return false;
  if (other.y + other.body_height() <= low || other.y >= high)
    return false;
  // `!(this.distanceToSqr(nearby) < 9.0)`: Entity.distanceToSqr measures between
  // the two positions (the feet centres), not between their boxes.
  const double dx = other.x - target.x;
  const double dy = other.y - target.y;
  const double dz = other.z - target.z;
  return dx * dx + dy * dy + dz * dz < 9.0;
}

bool check_despawn(Mob& mob, const MobEnvironment& env) {
  if (mob.type == nullptr)
    return false;
  // `if (level.getDifficulty() == PEACEFUL && !type.isAllowedInPeaceful())
  // discard();` — the server has no difficulty (world/mob_spawn.h documents the
  // same boundary), so this branch is unreachable here.
  //
  // `if (isPersistenceRequired() || requiresCustomPersistence()) {
  // noActionTime = 0; return; }` — nothing in the engine requires custom
  // persistence (no passengers, no leads), so only the flag is left.
  if (mob.persistence_required) {
    mob.no_action_time = 0;
    return false;
  }
  // `Level.getNearestPlayer(this, -1.0)`: unbounded, spectators excluded.
  double nearest = -1.0;
  for (const MobPlayer& player : env.players) {
    if (player.spectator)
      continue;
    const double dx = player.x - mob.x;
    const double dy = player.y - mob.y;
    const double dz = player.z - mob.z;
    const double d2 = dx * dx + dy * dy + dz * dz;
    if (nearest < 0.0 || d2 < nearest)
      nearest = d2;
  }
  if (nearest < 0.0)
    return false; // nobody around: `getNearestPlayer` answered null
  const MobCategoryStats& stats = mob_category_stats(mob.type->category);
  // `removeWhenFarAway(distSqr)`: false for every Animal, true for everything
  // else this engine has (world/mob_table.h's kMobNoFarDespawn).
  const bool removes_when_far = (mob.type->flags & kMobNoFarDespawn) == 0;
  const double despawn_sqr =
      static_cast<double>(stats.despawn_distance) * static_cast<double>(stats.despawn_distance);
  if (nearest > despawn_sqr && removes_when_far)
    return true;
  const double no_despawn_sqr = static_cast<double>(stats.no_despawn_distance) *
                                static_cast<double>(stats.no_despawn_distance);
  // `noActionTime > 600 && random.nextInt(800) == 0 && distSqr > 32^2 &&
  // removeWhenFarAway(distSqr)` — the draw happens only once the activity
  // counter has run out, and `nextInt(800) == 0` is a uniform 1 in 800.
  if (mob.no_action_time > kMobDespawnTicks && env.unit_random &&
      env.unit_random() < kMobDespawnChance && nearest > no_despawn_sqr && removes_when_far)
    return true;
  if (nearest < no_despawn_sqr)
    mob.no_action_time = 0;
  return false;
}

// ---- animal feeding + breeding (Phase 4 milestone I) ------------------------

bool mob_eats(const Mob& mob, std::string_view item_name) {
  if (!mob.animal())
    return false;
  const char* mob_name = mob.type->name;
  // Eleven rows, walked in one pass: `Animal.isFood` is one `is(tag)` call per
  // right-click, and the table is already sorted by (mob, item) for a reader.
  for (int i = 0; i < kAnimalFoodCount; ++i) {
    if (std::string_view(kAnimalFoods[i].mob) != mob_name)
      continue;
    if (std::string_view(kAnimalFoods[i].item) == item_name)
      return true;
  }
  return false;
}

// `Animal.getSpeedUpSecondsWhenFeeding(ticksUntilAdult)`: the whole seconds a
// feeding takes off, `(int)((ticksUntilAdult / 20) * 0.1f)`. The integer
// division happens *before* the tenth, which is what keeps the amount below the
// remainder: for `ticksUntilAdult = 24000` that is 120 seconds (2400 ticks),
// and the last feeding before adulthood (`ticksUntilAdult < 20`) is zero.
int animal_speed_up_seconds(int ticks_until_adult) {
  return static_cast<int>(static_cast<float>(ticks_until_adult / 20) * 0.1f);
}

void mob_age_up(Mob& mob, int seconds, bool forced) {
  const int old_age = mob.breed_age;
  int age = old_age + seconds * 20;
  if (age > 0)
    age = 0;
  const int delta = age - old_age;
  mob.breed_age = age;
  if (forced)
    mob.forced_age += delta;
  if (mob.breed_age == 0)
    mob.breed_age = mob.forced_age;
}

MobFeedResult feed_mob(Mob& mob, bool is_food, std::string_view love_cause) {
  MobFeedResult out;
  if (!is_food || !mob.animal())
    return out;
  // `Animal.mobInteract` reads the age *once*, before either branch.
  const int age = mob.breed_age;
  // The adult branch is `age == 0 && this.canFallInLove()`: an adult that is
  // already in love is not fed a second time (the stack is not spent and no
  // second heart burst is broadcast), and an adult on its post-breeding
  // cooldown has an age that is not 0, so it is refused here too.
  if (age == 0 && mob.can_fall_in_love()) {
    mob.in_love = kAnimalInLoveTicks;
    // `setInLove(player)`: the cause is recorded beside the countdown, and only
    // the adult branch has one to record.
    mob.love_cause = std::string(love_cause);
    out.consumed = true;
    out.fell_in_love = true;
    return out;
  }
  // The baby branch: `canAgeUp()` — a baby fed its food grows a tenth of the
  // way up, and a baby whose age has stalled below the feeding floor (see
  // `animal_speed_up_seconds`) is still fed: vanilla spends the item and adds
  // nothing. There is no love to clear here (`Animal.aiStep` clears it for any
  // age that is not 0).
  if (mob.can_age_up()) {
    mob_age_up(mob, animal_speed_up_seconds(-age), /*forced=*/true);
    out.consumed = true;
    out.aged_up = true;
  }
  return out;
}

namespace {

// The mob a mate id refers to, or nullptr. The population is a vector the whole
// breed step already walks, so this is a lookup rather than an index.
Mob* find_mob(std::vector<Mob>& mobs, int32_t entity_id) {
  if (entity_id < 0)
    return nullptr;
  for (Mob& mob : mobs)
    if (mob.entity_id == entity_id)
      return &mob;
  return nullptr;
}

// `Mob.serverAiStep` and the goal selector's cadence: the full selector tick is
// `(tickCount + id) % 2 == 0 || tickCount <= 1`, and the goals that do not
// `requiresUpdateEveryTick` (BreedGoal among them) only get their `canUse` and
// `tick` on those ticks. The engine's goal step runs every tick, so this is the
// gate the *observable* part of the cadence uses: `love_time` advances and a
// partner is looked for only on the vanilla parity.
bool goal_selector_tick(const Mob& mob) {
  return ((mob.age + mob.entity_id) % 2) == 0 || mob.age <= 1;
}

// `BreedGoal`, for one mob: acquire the nearest same-species animal that can
// mate inside the eight-block partner range, walk to it, and breed once the
// goal has run its thirty goal ticks (sixty real ticks) inside three blocks.
//
// Both parents are mutated here — `finalizeSpawnChildFromBreeding` sets *their*
// age to 6000 and clears *both* loves — and the child is reported rather than
// created: the module owns no population, so the caller makes the entity (see
// `MobBirth`).
void breed_step(Mob& mob, std::vector<Mob>& mobs, const MobEnvironment& env, bool goal_tick,
                MobTickReport* report, bool* walk, double* dir_x, double* dir_z) {
  *walk = false;
  *dir_x = 0.0;
  *dir_z = 0.0;
  Mob* partner = find_mob(mobs, mob.mate_entity_id);
  // `BreedGoal.canContinueToUse`: the partner must still be alive and in love
  // (this engine has no panic state, so the decomp's `!isPanicking()` is
  // vacuously true), and the goal has not run its raw sixty goal ticks.
  if (partner != nullptr && !(partner->is_alive() && mob.can_mate_with(*partner) &&
                              mob.love_time < kAnimalLoveContinueTime))
    partner = nullptr;
  if (partner == nullptr) {
    // `GoalSelector.tick`'s cleanup runs `stop()` on a goal whose
    // `canContinueToUse` said no — partner cleared, loveTime back to 0.
    mob.mate_entity_id = -1;
    mob.love_time = 0;
    if (!goal_tick)
      return; // `canUse` is only consulted on a full selector tick
    // `BreedGoal.canUse` → `getFreePartner`: the nearest animal of the same
    // class in `getBoundingBox().inflate(8.0)` that this mob `canMate`s. The
    // partner conditions are `forNonCombat().range(8.0)`, so the search is an
    // eight-block distance test (there is no line-of-sight condition to
    // evaluate — `ignoreLineOfSight`).
    double best = kAnimalBreedRange * kAnimalBreedRange;
    for (Mob& other : mobs) {
      if (other.removed || !mob.can_mate_with(other))
        continue;
      const double dx = other.x - mob.x;
      const double dy = other.y - mob.y;
      const double dz = other.z - mob.z;
      const double d2 = dx * dx + dy * dy + dz * dz;
      if (d2 <= best) {
        best = d2;
        partner = &other;
      }
    }
    if (partner == nullptr)
      return;
    mob.mate_entity_id = partner->entity_id;
  }
  // `BreedGoal.tick`: look at the partner and `navigation.moveTo(partner, 1.0)`
  // — every goal tick, so the path follower is asked to re-plan on its own
  // cadence (the engine's one path follower). A mob already inside the
  // waypoint reach stands still and turns.
  follow_path(mob, env, partner->x, partner->y, partner->z, /*replan=*/true, /*speed=*/1.0, walk,
              dir_x, dir_z);
  if (!*walk)
    mob.yaw = facing_yaw(partner->x - mob.x, partner->z - mob.z);
  if (goal_tick)
    ++mob.love_time;
  const double dx = partner->x - mob.x;
  const double dy = partner->y - mob.y;
  const double dz = partner->z - mob.z;
  if (mob.love_time >= kAnimalBreedLoveTime &&
      dx * dx + dy * dy + dz * dz < kAnimalBreedDistanceSqr) {
    // `Animal.spawnChildFromBreeding` + `finalizeSpawnChildFromBreeding`. The
    // child is `setBaby(true)` and `snapTo`'d at the initiator's own position
    // (`this` is the mob whose goal bred); the caller creates it.
    MobBirth birth;
    birth.parent_entity_id = mob.entity_id;
    birth.partner_entity_id = partner->entity_id;
    birth.type = mob.type;
    // `finalizeSpawnChildFromBreeding`'s cause: this mob's own love cause, or
    // the partner's when only the partner was fed by hand.
    birth.love_cause = mob.love_cause.empty() ? partner->love_cause : mob.love_cause;
    birth.x = mob.x;
    birth.y = mob.y;
    birth.z = mob.z;
    birth.yaw = 0.0f;
    report->births.push_back(birth);
    mob.breed_age = kAnimalParentAgeAfterBreeding;
    partner->breed_age = kAnimalParentAgeAfterBreeding;
    // `resetLove()`: the countdown and the cause go together.
    mob.in_love = 0;
    partner->in_love = 0;
    mob.love_cause.clear();
    partner->love_cause.clear();
    mob.mate_entity_id = -1;
    mob.love_time = 0;
    partner->mate_entity_id = -1;
    partner->love_time = 0;
  }
}

// `FollowParentGoal`, for one mob: a baby looks for the nearest *adult* of its
// own class whose box touches its own inflated by (8, 4, 8), and walks to it —
// refusing the goal while the nearest of them is still inside three blocks, and
// letting a parent go again past sixteen. The parent is held by entity id across
// ticks, and the goal asks the navigation for a path once every five of its own
// ticks (`adjustedTickDelay(10)`); the one path follower walks the path it was
// given in between.
//
// Returns whether the goal is running — and so owns the movement this tick. A
// baby with no parent in range falls through to the stroll, which is what
// `GoalSelector` does when this goal's `canUse` says no.
bool follow_parent_step(Mob& mob, std::vector<Mob>& mobs, const MobEnvironment& env, bool goal_tick,
                        bool* walk, double* dir_x, double* dir_z) {
  *walk = false;
  *dir_x = 0.0;
  *dir_z = 0.0;
  Mob* parent = find_mob(mobs, mob.parent_entity_id);
  if (parent != nullptr) {
    // `canContinueToUse`: a baby (the grow-up crossing is what ends it), a
    // parent that is still alive, and a gap that has neither closed under three
    // blocks nor opened past sixteen.
    const double dx = parent->x - mob.x;
    const double dy = parent->y - mob.y;
    const double dz = parent->z - mob.z;
    const double d2 = dx * dx + dy * dy + dz * dz;
    if (!(mob.baby() && parent->is_alive() && !(d2 < kAnimalFollowMinDistanceSqr) &&
          !(d2 > kAnimalFollowMaxDistanceSqr)))
      parent = nullptr; // `GoalSelector.tick`'s cleanup -> `stop()`
  }
  if (parent == nullptr) {
    // `stop()`: the parent is dropped, and the goal can only come back through
    // `canUse`, which is a question for the selector's full ticks.
    mob.parent_entity_id = -1;
    mob.follow_repath = 0;
    if (!goal_tick || !mob.baby())
      return false;
    // `canUse`: the same-class adults the inflated box touches (the query is a
    // *box* query, so `AABB.intersects` — strict on every axis — is the test),
    // the nearest of those by `distanceToSqr`, and a nearest that is still
    // closer than three blocks refuses the goal outright. A candidate of the
    // class that is itself a baby is skipped (`parent.getAge() < 0`), which is
    // also what skips the baby's own box: it intersects its own query.
    const auto in_box = [&mob](const Mob& other) {
      const double reach = kAnimalFollowHorizontalRange + mob.half_width() + other.half_width();
      if (std::abs(other.x - mob.x) >= reach || std::abs(other.z - mob.z) >= reach)
        return false;
      return other.y + other.body_height() > mob.y - kAnimalFollowVerticalRange &&
             other.y < mob.y + mob.body_height() + kAnimalFollowVerticalRange;
    };
    double closest = std::numeric_limits<double>::max();
    for (Mob& other : mobs) {
      // A dead or removed entity is not in the level's entity list any more
      // (`LivingEntity.die` removes it), so the query cannot return it.
      if (other.removed || !other.is_alive() || other.type != mob.type || other.baby() ||
          !in_box(other))
        continue;
      const double dx = other.x - mob.x;
      const double dy = other.y - mob.y;
      const double dz = other.z - mob.z;
      const double d2 = dx * dx + dy * dy + dz * dz;
      if (d2 <= closest) { // `> closestDistSqr` skips, so a tie keeps the later one
        closest = d2;
        parent = &other;
      }
    }
    if (parent == nullptr || closest < kAnimalFollowMinDistanceSqr)
      return false;
    // `start()`: the countdown starts at zero, so the run's first tick plans at
    // once.
    mob.parent_entity_id = parent->entity_id;
    mob.follow_repath = 0;
  }
  // `tick()`: `if (--this.timeToRecalcPath > 0) return; this.timeToRecalcPath =
  // this.adjustedTickDelay(10); this.animal.getNavigation().moveTo(parent,
  // this.speedModifier);`. The countdown moves only on the goal's own ticks,
  // and the early return skips only the *re-plan* — the path follower walks the
  // path every tick either way. The speed modifier is the goal registration's
  // own (1.1 for the pig, sheep and chicken, 1.25 for the cow).
  bool replan = false;
  if (goal_tick) {
    --mob.follow_repath;
    if (mob.follow_repath <= 0) {
      mob.follow_repath = kAnimalFollowRepathTicks;
      replan = true;
    }
  }
  mob.goal = MobGoal::FollowParent;
  follow_path(mob, env, parent->x, parent->y, parent->z, replan,
              static_cast<double>(mob.type->follow_parent_speed), walk, dir_x, dir_z);
  return true;
}

} // namespace

MobTickReport tick_mobs(std::vector<Mob>& mobs, const MobEnvironment& env) {
  MobTickReport report;
  // LivingEntity.die runs on the server's tick, not in the packet handler that
  // landed the last hit: a mob whose health reached zero on another thread is
  // therefore picked up here on the very next tick, and both paths share this.
  const auto record_death = [&report](Mob& mob) {
    MobDeath death;
    death.entity_id = mob.entity_id;
    death.type = mob.type;
    death.x = mob.x;
    death.y = mob.y;
    death.z = mob.z;
    death.killed_by_player = mob.killed_by_player;
    death.killer_entity_id = mob.last_attacker_entity_id;
    death.killer_name = mob.last_attacker_name;
    report.deaths.push_back(std::move(death));
    mob.removed = true;
  };
  for (Mob& mob : mobs) {
    if (mob.type == nullptr || mob.removed)
      continue;
    if (!mob.is_alive()) {
      record_death(mob);
      continue;
    }
    // `ServerLevel`'s entity forEach calls `checkDespawn` *before* `entity.tick`,
    // so a mob that is gone is gone before it can move, hit or catch fire.
    if (check_despawn(mob, env)) {
      report.despawned.push_back(mob.entity_id);
      mob.removed = true;
      continue;
    }
    const double before_x = mob.x, before_y = mob.y, before_z = mob.z;
    const float before_yaw = mob.yaw;
    const bool was_on_fire = mob.burning.on_fire();
    const bool was_glowing = mob.glowing;
    ++mob.age;
    // `Mob.serverAiStep`: the activity counter the slow despawn branch reads.
    ++mob.no_action_time;
    // Entity.baseTick's fire block: the countdown, and the 1.0 `minecraft:on_fire`
    // damage every 20 ticks of it. A mob's `getFireImmuneTicks` is 0, so unlike a
    // player it has no grace period at all before it catches — and a fire-immune
    // type clears instead of counting down, because `Burning::tick` is
    // `Entity.isInvulnerableTo`'s `IS_FIRE` refusal in countdown form.
    if (mob.burning.tick(mob.type->fire_immune)) {
      // `minecraft:on_fire` is in DamageTypeTags.BYPASSES_ARMOR.
      if (hurt_mob(mob, 1.0f, -1, {}, 0.0, 0.0, 0.0, /*bypasses_armor=*/true).accepted)
        report.hurt.push_back(mob.entity_id);
      if (!mob.is_alive()) {
        record_death(mob);
        continue;
      }
    }
    // `Entity.baseTick`'s `checkBelowWorld()`, right after the fire block: an
    // entity whose feet fall more than 64 blocks under the dimension's min
    // build height is taken by `onBelowWorld()` -> `discard()` — the client is
    // told to forget it and nothing else follows (no death event, no loot, no
    // experience), exactly like `checkDespawn`'s discard above. The overworld's
    // min build height is -64, so a mob falling through the void goes at
    // y = -128 instead of falling forever.
    if (mob.y < static_cast<double>(env.min_y - 64)) {
      report.despawned.push_back(mob.entity_id);
      mob.removed = true;
      continue;
    }
    if (mob.invulnerable_time > 0.0f)
      mob.invulnerable_time = std::max(0.0f, mob.invulnerable_time - 1.0f);
    if (mob.attack_cooldown > 0)
      --mob.attack_cooldown;
    if (mob.path_cooldown > 0)
      --mob.path_cooldown;
    if (mob.target_scan_cooldown > 0)
      --mob.target_scan_cooldown;
    // `LivingEntity.tick` -> `tickEffects()`, on the same clock as the rest of
    // the living tick: the lasting effects age here and the one bit the wire
    // shows (the glowing flag) is refreshed from the set the tick just pruned.
    mob_tick_effects(mob);

    // --- `Villager.customServerAiStep`'s merchant block (milestone L) ---
    // The 40-tick countdown `rewardTradeXp` arms. It only runs while nobody is
    // trading (`!this.isTrading()`, which is `tradingPlayer == null`), so a
    // player who leaves the trade screen open keeps the villager at its old
    // level; at zero `increaseMerchantCareer` raises the level and appends the
    // new level's offers. The regeneration the same branch adds is a real
    // effect on the mob; the raid/gossip lines above it have no state here, and
    // the `lastTradedPlayer` branch below is what `villager_traded` reports.
    if (mob.is_villager()) {
      if (mob.villager.trading_player < 0 && mob.villager.update_merchant_timer > 0) {
        --mob.villager.update_merchant_timer;
        if (mob.villager.update_merchant_timer <= 0) {
          if (mob.villager.increase_level_on_update) {
            villager_increase_career(&mob.villager, mob.entity_id);
            mob.villager.increase_level_on_update = false;
            report.villager_leveled.push_back(mob.entity_id);
          }
          // `addEffect(new MobEffectInstance(REGENERATION, 200, 0))`: ten
          // seconds at level one, on the mob's own effect set.
          if (const GeneratedMobEffect* regeneration =
                  mob_effect_by_name("minecraft:regeneration")) {
            MobEffectInstance instance;
            instance.effect = mob_effect_id_of(*regeneration);
            instance.duration = 200;
            mob_add_effect(mob, instance);
          }
        }
      }
      // `if (this.lastTradedPlayer != null)`: the trade's reputation event
      // (unmodelled) and a happy-villager burst for every client tracking the
      // villager, then the field is cleared — so each trade raises exactly one
      // event, on the first tick after it.
      if (mob.villager.last_traded_player >= 0) {
        mob.villager.last_traded_player = -1;
        report.villager_traded.push_back(mob.entity_id);
      }
    }

    // --- the animal half of `LivingEntity.aiStep` (milestone I) ---
    // `AgeableMob.aiStep`'s server branch: a baby grows a tick, and an adult's
    // post-breeding age counts down. Then `Animal.aiStep`/`customServerAiStep`:
    // love does not survive an age that is not 0 — a baby and a parent on its
    // cooldown both clear it — and a love that does lasts one tick less.
    if (mob.animal()) {
      const bool was_baby = mob.baby();
      if (mob.can_age_up())
        ++mob.breed_age;
      else if (mob.breed_age > 0)
        --mob.breed_age;
      if (mob.breed_age != 0)
        mob.in_love = 0;
      if (mob.in_love > 0)
        --mob.in_love;
      // `AgeableMob.setAge` flips `DATA_BABY_ID` exactly on the crossing.
      if (was_baby && !mob.baby())
        report.grew_up.push_back(mob.entity_id);
    }

    // --- the target selector (HurtByTargetGoal, then the nearest-target
    // scan) before the goals that read the target ---
    update_target(mob, env);

    // --- the goal ---
    bool walk = false;
    double dir_x = 0.0, dir_z = 0.0;
    const MobPlayer* target = find_player(env, mob.target_entity_id);
    if ((mob.hostile() || mob.retaliates()) && target != nullptr) {
      const bool in_reach =
          perceived_distance_sqr(mob, *target) <= attack_reach_sqr(mob, *target);
      if (in_reach) {
        mob.goal = MobGoal::Attack;
        mob.yaw = facing_yaw(target->x - mob.x, target->z - mob.z);
        mob.path = NavPath{};
        mob.has_path_goal = false; // PathNavigation.stop()
        // MeleeAttackGoal's "reached the target" branch stops the mob and hits
        // on the interval — and `canPerformAttack` wants line of sight as well,
        // so a mob on the wrong side of a wall swings at nothing. A mob with no
        // ATTACK_DAMAGE attribute at all (a ghast, a shulker, the dragon, a
        // sulfur cube) closes in and never swings: its real attack is one of the
        // unmodelled abilities the table's header names.
        if (mob.attack_cooldown <= 0 && mob.target_visible && mob.type->attack_damage > 0.0f) {
          mob.attack_cooldown = kMobAttackInterval;
          MobAttack attack;
          attack.mob_entity_id = mob.entity_id;
          attack.player_entity_id = target->entity_id;
          attack.damage = mob.type->attack_damage;
          attack.mob_name = mob.display_name();
          report.attacks.push_back(std::move(attack));
        }
      } else {
        mob.goal = MobGoal::Chase;
        // MeleeAttackGoal.tick: re-plan the path while the target can be seen
        // (or the goal was built with followingTargetEvenIfNotSeen), and walk
        // the path already taken when it cannot.
        follow_path(mob, env, target->x, target->y, target->z,
                    mob.follows_target_unseen() || mob.target_visible, /*speed=*/1.0, &walk, &dir_x,
                    &dir_z);
      }
    } else if (mob.animal() && mob.is_in_love()) {
      // `BreedGoal` outranks `FollowParentGoal` and `WaterAvoidingRandomStrollGoal`
      // (priority 2 or 3 against 4/5 and 5/6), and a mob only ever acquires a
      // partner while in love. A baby is never in love — `Animal.aiStep` clears
      // it for any age that is not 0 — so the breed and follow goals cannot both
      // want the mob.
      breed_step(mob, mobs, env, goal_selector_tick(mob), &report, &walk, &dir_x, &dir_z);
    } else if (mob.animal() && follow_parent_step(mob, mobs, env, goal_selector_tick(mob), &walk,
                                                  &dir_x, &dir_z)) {
      // `FollowParentGoal` is running: the baby is walking to its parent and the
      // stroll is outranked while that holds. It already set the movement.
    } else {
      // A mob that is not in love has no running breed goal (`canUse` fails),
      // and `GoalSelector.tick`'s cleanup stops one that was running: the
      // partner and the love clock go with it. A baby with no parent in range
      // reaches this branch the same way, and strolls like any other animal.
      mob.mate_entity_id = -1;
      mob.love_time = 0;
      stroll(mob, env, &walk, &dir_x, &dir_z);
    }

    move_mob(mob, env, dir_x, dir_z, walk);

    // --- the landing (Entity.checkFallDamage) ---
    // move_mob filled `fall_distance` in when the fall ended, so this is the
    // "landed with a distance to spend" branch.
    if (mob.on_ground && mob.fall_distance > 0.0) {
      const double distance = mob.fall_distance;
      mob.fall_distance = 0.0;
      mob.falling = false;
      const double damage = std::floor(std::max(0.0, distance - kMobSafeFallDistance));
      // minecraft:fall bypasses armour (DamageTypeTags.BYPASSES_ARMOR).
      if (damage > 0.0 && hurt_mob(mob, static_cast<float>(damage), -1, {}, 0.0, 0.0, 0.0,
                                   /*bypasses_armor=*/true)
                               .accepted)
        report.hurt.push_back(mob.entity_id);
    }

    // --- the block the mob is standing in (`LivingEntity.tick` ->
    // `applyEffectsFromBlocks`) ---
    // BaseFireBlock.entityInside: ignite, then take the block's own damage (1.0
    // for fire, 2.0 for soul fire) on every tick the box overlaps it. A mob has
    // no `nextInt(1, 3)` — that is a player's — and its idle countdown is 0, so
    // the eight-second ignite lands on the first tick.
    {
      // `Entity.isInRain`: the feet cell or the cell at the top of the box, so a
      // mob under a roof is not put out by the storm above it. This runs even
      // with no fire block in reach — vanilla's `clearFire` is unconditional.
      bool in_rain = false;
      if (env.is_raining_at) {
        const int fx = static_cast<int>(std::floor(mob.x));
        const int fz = static_cast<int>(std::floor(mob.z));
        in_rain = env.is_raining_at(fx, static_cast<int>(std::floor(mob.y)), fz) ||
                  env.is_raining_at(fx, static_cast<int>(std::floor(mob.y + mob.body_height())),
                                    fz);
      }
      float fire_damage = 0.0f;
      bool ignited = false;
      if (env.get_block) {
        mc::world::FireWorld fire;
        fire.get_block = env.get_block;
        const double half = mob.half_width();
        if (mc::world::fire_entity_inside(fire, mob.x - half, mob.y, mob.z - half, mob.x + half,
                                          mob.y + mob.body_height(), mob.z + half,
                                          &fire_damage)) {
          const bool fire_immune = mob.type->fire_immune;
          ignited = mc::world::fire_ignite(mob.burning, fire_immune, /*is_player=*/false, 0);
          // `Entity.isInvulnerableTo` refuses `minecraft:in_fire` for a
          // fire-immune type (`source.is(DamageTypeTags.IS_FIRE) &&
          // this.fireImmune()`), on top of `fireIgnite`'s own early return — so a
          // blaze in a fire is neither lit nor scratched. `minecraft:in_fire` is
          // also *not* in DamageTypeTags.BYPASSES_ARMOR.
          if (!fire_immune && hurt_mob(mob, fire_damage, -1, {}, 0.0, 0.0, 0.0).accepted)
            report.hurt.push_back(mob.entity_id);
        }
      }
      mob.burning.reset_if_not_burning(ignited, in_rain);
    }

    if (!mob.is_alive()) {
      record_death(mob);
      continue;
    }

    // The flags the clients draw, both of them through SynchedEntityData.set
    // (which only fires on a change): the flames of `setSharedFlagOnFire` and
    // the outline of `updateGlowingStatus`. They share one byte, so either bit
    // moving resends it with both.
    if (mob.burning.on_fire() != was_on_fire || mob.glowing != was_glowing)
      report.flags_changed.push_back(mob.entity_id);

    if (mob.x != before_x || mob.y != before_y || mob.z != before_z || mob.yaw != before_yaw)
      report.moved.push_back(mob.entity_id);
  }

  // Drop the dead (their data lives on in the report).
  mobs.erase(std::remove_if(mobs.begin(), mobs.end(), [](const Mob& m) { return m.removed; }),
             mobs.end());
  return report;
}

bool mob_add_effect(Mob& mob, const MobEffectInstance& instance) {
  // The outcome's `events` are dropped on purpose (see the header): what a mob
  // can do with an effect today is hold it and show the glowing bit.
  EffectOutcome outcome;
  const bool changed = mob.effects.add(instance, outcome);
  mob.glowing = effects_glow(mob.effects);
  return changed;
}

bool mob_tick_effects(Mob& mob) {
  const bool was_glowing = mob.glowing;
  const EffectTickContext ctx{mob.health,
                             mob.type ? static_cast<float>(mob.type->max_health) : mob.health,
                             /*absorption=*/0.0f};
  EffectOutcome outcome;
  mob.effects.tick(mob.age, ctx, outcome);
  mob.glowing = effects_glow(mob.effects);
  return mob.glowing != was_glowing;
}

const GeneratedMob* mob_by_name(std::string_view name) {
  // The same normalizer /give and /summon use for item and block names: case
  // and the `minecraft:` prefix are both optional.
  const std::string normalized = normalize_item_name(name);
  if (normalized.empty())
    return nullptr;
  for (int i = 0; i < kMobTypeCount; ++i)
    if (normalized == kMobs[i].name)
      return &kMobs[i];
  return nullptr;
}

const GeneratedMob* mob_by_entity_type_id(int32_t entity_type_id) {
  for (int i = 0; i < kMobTypeCount; ++i)
    if (kMobs[i].entity_type_id == entity_type_id)
      return &kMobs[i];
  return nullptr;
}

} // namespace mc::world
