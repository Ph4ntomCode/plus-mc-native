// SPDX-License-Identifier: GPL-3.0-or-later
//
// The 51 26.2 vanilla damage types, in wire order (generated — do not
// hand-edit).
//
// `id` is the index this type has in the minecraft:damage_type registry, which
// is a *synchronized* registry: the client is sent the same order during the
// configuration phase (clientconfig/registries/damage_type.txt), so the id is
// both a wire holder id (damage_event) and the lookup key here.
//
// `tags` is a bitmask over the minecraft:damage_type tags — the vanilla damage
// pipeline gates on tags, not on names (getDamageAfterArmorAbsorb checks
// BYPASSES_ARMOR, is_fire gates igniting, and so on). Sixty-four bits, not
// thirty-two: vanilla ships 34 tags and `1u << 32` would be undefined.
//
// Regenerate with tools/gen_damage_table.py.
#pragma once

#include <cstdint>

namespace mc::world {

// DamageScaling: whether the (difficulty-scaled) damage amount applies.
constexpr uint8_t kDamageScalingNever = 0;
constexpr uint8_t kDamageScalingWhenCausedByLivingNonPlayer = 1;
constexpr uint8_t kDamageScalingAlways = 2;

// DeathMessageType: which lang key the death message is built from.
constexpr uint8_t kDeathMessageDefault = 0;
constexpr uint8_t kDeathMessageFallVariants = 1;
constexpr uint8_t kDeathMessageIntentionalGameDesign = 2;

// minecraft:damage_type tag bits, in sorted-tag order.
constexpr uint64_t kDamageTagAlwaysHurtsEnderDragons = 1ull << 0;
constexpr uint64_t kDamageTagAlwaysKillsArmorStands = 1ull << 1;
constexpr uint64_t kDamageTagAlwaysMostSignificantFall = 1ull << 2;
constexpr uint64_t kDamageTagAlwaysTriggersSilverfish = 1ull << 3;
constexpr uint64_t kDamageTagAvoidsGuardianThorns = 1ull << 4;
constexpr uint64_t kDamageTagBurnFromStepping = 1ull << 5;
constexpr uint64_t kDamageTagBurnsArmorStands = 1ull << 6;
constexpr uint64_t kDamageTagBypassesArmor = 1ull << 7;
constexpr uint64_t kDamageTagBypassesEffects = 1ull << 8;
constexpr uint64_t kDamageTagBypassesEnchantments = 1ull << 9;
constexpr uint64_t kDamageTagBypassesInvulnerability = 1ull << 10;
constexpr uint64_t kDamageTagBypassesResistance = 1ull << 11;
constexpr uint64_t kDamageTagBypassesShield = 1ull << 12;
constexpr uint64_t kDamageTagBypassesWolfArmor = 1ull << 13;
constexpr uint64_t kDamageTagCanBreakArmorStand = 1ull << 14;
constexpr uint64_t kDamageTagDamagesHelmet = 1ull << 15;
constexpr uint64_t kDamageTagIgnitesArmorStands = 1ull << 16;
constexpr uint64_t kDamageTagIsDrowning = 1ull << 17;
constexpr uint64_t kDamageTagIsExplosion = 1ull << 18;
constexpr uint64_t kDamageTagIsFall = 1ull << 19;
constexpr uint64_t kDamageTagIsFire = 1ull << 20;
constexpr uint64_t kDamageTagIsFreezing = 1ull << 21;
constexpr uint64_t kDamageTagIsLightning = 1ull << 22;
constexpr uint64_t kDamageTagIsPlayerAttack = 1ull << 23;
constexpr uint64_t kDamageTagIsProjectile = 1ull << 24;
constexpr uint64_t kDamageTagMaceSmash = 1ull << 25;
constexpr uint64_t kDamageTagNoAnger = 1ull << 26;
constexpr uint64_t kDamageTagNoImpact = 1ull << 27;
constexpr uint64_t kDamageTagNoKnockback = 1ull << 28;
constexpr uint64_t kDamageTagPanicCauses = 1ull << 29;
constexpr uint64_t kDamageTagPanicEnvironmentalCauses = 1ull << 30;
constexpr uint64_t kDamageTagSulfurCubeWithBlockImmuneTo = 1ull << 31;
constexpr uint64_t kDamageTagWitchResistantTo = 1ull << 32;
constexpr uint64_t kDamageTagWitherImmuneTo = 1ull << 33;

struct GeneratedDamageType {
  const char* name;               // minecraft:fall
  const char* message_id;         // fall (death.attack.<message_id>)
  uint8_t scaling;                // kDamageScaling*
  uint8_t death_message_type;     // kDeathMessage*
  const char* effects;            // hurt|drowning|burning|poking|freezing
  float exhaustion;               // Player.causeFoodExhaustion per hit
  uint64_t tags;                  // kDamageTag* bits
};

// clang-format off
inline constexpr GeneratedDamageType kDamageTypes[] = {
    {"minecraft:arrow", "arrow", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.1f, 0x00000000a1000002ull},
    {"minecraft:bad_respawn_point", "badRespawnPoint", kDamageScalingAlways, kDeathMessageIntentionalGameDesign, "hurt", 0.1f, 0x0000000090040011ull},
    {"minecraft:cactus", "cactus", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.1f, 0x00000000f0001000ull},
    {"minecraft:campfire", "inFire", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "burning", 0.1f, 0x0000000010111020ull},
    {"minecraft:cramming", "cramming", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.0f, 0x0000000010003080ull},
    {"minecraft:dragon_breath", "dragonBreath", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.0f, 0x0000000030001080ull},
    {"minecraft:drown", "drown", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "drowning", 0.0f, 0x0000000218023080ull},
    {"minecraft:dry_out", "dryout", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.1f, 0x0000000090003000ull},
    {"minecraft:ender_pearl", "fall", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageFallVariants, "hurt", 0.0f, 0x0000000010081080ull},
    {"minecraft:explosion", "explosion", kDamageScalingAlways, kDeathMessageDefault, "hurt", 0.1f, 0x00000000b0040011ull},
    {"minecraft:fall", "fall", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageFallVariants, "hurt", 0.0f, 0x0000000090081080ull},
    {"minecraft:falling_anvil", "anvil", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.1f, 0x0000000080009000ull},
    {"minecraft:falling_block", "fallingBlock", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.1f, 0x0000000080008000ull},
    {"minecraft:falling_stalactite", "fallingStalactite", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.1f, 0x0000000080009000ull},
    {"minecraft:fireball", "fireball", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "burning", 0.1f, 0x0000000021100002ull},
    {"minecraft:fireworks", "fireworks", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.1f, 0x00000000a0040011ull},
    {"minecraft:fly_into_wall", "flyIntoWall", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.0f, 0x0000000010001080ull},
    {"minecraft:freeze", "freeze", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "freezing", 0.0f, 0x00000000f0203080ull},
    {"minecraft:generic", "generic", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.0f, 0x0000000010001080ull},
    {"minecraft:generic_kill", "genericKill", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.0f, 0x0000000010003c80ull},
    {"minecraft:hot_floor", "hotFloor", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "burning", 0.1f, 0x00000000f0101020ull},
    {"minecraft:in_fire", "inFire", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "burning", 0.1f, 0x0000000070111000ull},
    {"minecraft:in_wall", "inWall", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.0f, 0x0000000010003080ull},
    {"minecraft:indirect_magic", "indirectMagic", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.0f, 0x0000000120003080ull},
    {"minecraft:lava", "lava", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "burning", 0.1f, 0x0000000070101000ull},
    {"minecraft:lightning_bolt", "lightningBolt", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.1f, 0x0000000070401000ull},
    {"minecraft:mace_smash", "mace_smash", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.1f, 0x00000000a2804000ull},
    {"minecraft:magic", "magic", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.0f, 0x0000000130003098ull},
    {"minecraft:mob_attack", "mob", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.1f, 0x00000000a0000000ull},
    {"minecraft:mob_attack_no_aggro", "mob", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.1f, 0x0000000084000000ull},
    {"minecraft:mob_projectile", "mob", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.1f, 0x00000000a1000000ull},
    {"minecraft:on_fire", "onFire", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "burning", 0.0f, 0x00000000701010c0ull},
    {"minecraft:out_of_world", "outOfWorld", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.0f, 0x0000000010003c84ull},
    {"minecraft:outside_border", "outsideBorder", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.0f, 0x0000000010003080ull},
    {"minecraft:player_attack", "player", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.1f, 0x00000000a0804000ull},
    {"minecraft:player_explosion", "explosion.player", kDamageScalingAlways, kDeathMessageDefault, "hurt", 0.1f, 0x00000000b0044011ull},
    {"minecraft:sonic_boom", "sonic_boom", kDamageScalingAlways, kDeathMessageDefault, "hurt", 0.0f, 0x0000000120001280ull},
    {"minecraft:spear", "spear", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.1f, 0x00000000b0804000ull},
    {"minecraft:spit", "mob", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.1f, 0x0000000080000000ull},
    {"minecraft:stalagmite", "stalagmite", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.0f, 0x0000000090081080ull},
    {"minecraft:starve", "starve", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.0f, 0x0000000010003180ull},
    {"minecraft:sting", "sting", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.1f, 0x00000000a0000000ull},
    {"minecraft:sulfur_cube_hot", "sulfurCubeHot", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "burning", 0.1f, 0x00000000f0101020ull},
    {"minecraft:sweet_berry_bush", "sweetBerryBush", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "poking", 0.1f, 0x0000000090001000ull},
    {"minecraft:thorns", "thorns", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "thorns", 0.1f, 0x0000000100002010ull},
    {"minecraft:thrown", "thrown", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.1f, 0x00000000a1000000ull},
    {"minecraft:trident", "trident", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.1f, 0x00000000a1000002ull},
    {"minecraft:unattributed_fireball", "onFire", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "burning", 0.1f, 0x0000000021100000ull},
    {"minecraft:wind_charge", "mob", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.1f, 0x00000000a1000002ull},
    {"minecraft:wither", "wither", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.0f, 0x0000000030003080ull},
    {"minecraft:wither_skull", "witherSkull", kDamageScalingWhenCausedByLivingNonPlayer, kDeathMessageDefault, "hurt", 0.1f, 0x0000000021000002ull},
};
inline constexpr int kDamageTypeCount = 51;
// clang-format on

} // namespace mc::world
