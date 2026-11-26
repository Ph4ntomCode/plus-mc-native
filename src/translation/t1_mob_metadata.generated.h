// SPDX-License-Identifier: GPL-3.0-or-later
// clang-format off
//
// 1.21.11 synched-entity-data ids for the translated mob path. Generated
// by tools/gen_t1_mob_metadata.py from the release's own obfuscated server
// jar and Mojang's server mappings for the same release; do not hand-edit.
//
// Since 1.20.5 a synched value has no literal index: the index is its
// position in the Builder.define calls of Entity.defineSynchedData, then
// LivingEntity's, Mob's, AgeableMob's, AbstractVillager's and Villager's
// (one builder is threaded down the hierarchy), and the serializer id
// is the position of the serializer in EntityDataSerializers' static
// initializer. Both are read out of the bytecode, not remembered.
//
#pragma once

#include <cstdint>

namespace mc::translation::t1 {

// net.minecraft.world.entity.Entity appends 8 values:
//    0 DATA_SHARED_FLAGS_ID
//    1 DATA_AIR_SUPPLY_ID
//    2 DATA_CUSTOM_NAME_VISIBLE
//    3 DATA_CUSTOM_NAME
//    4 DATA_SILENT
//    5 DATA_NO_GRAVITY
//    6 DATA_POSE
//    7 DATA_TICKS_FROZEN

// net.minecraft.world.entity.LivingEntity appends 7 values:
//    8 DATA_LIVING_ENTITY_FLAGS
//    9 DATA_EFFECT_PARTICLES
//   10 DATA_EFFECT_AMBIENCE_ID
//   11 DATA_ARROW_COUNT_ID
//   12 DATA_STINGER_COUNT_ID
//   13 DATA_HEALTH_ID
//   14 SLEEPING_POS_ID

// net.minecraft.world.entity.Mob appends 1 values:
//   15 DATA_MOB_FLAGS_ID

// net.minecraft.world.entity.AgeableMob appends 1 values:
//   16 DATA_BABY_ID

// net.minecraft.world.entity.npc.villager.AbstractVillager appends 1 values:
//   17 DATA_UNHAPPY_COUNTER

// net.minecraft.world.entity.npc.villager.Villager appends 1 values:
//   18 DATA_VILLAGER_DATA

inline constexpr uint32_t kSerializerByteId = 0;
inline constexpr uint32_t kSerializerIntId = 1;
inline constexpr uint32_t kSerializerFloatId = 3;
inline constexpr uint32_t kSerializerBooleanId = 8;
inline constexpr uint32_t kSerializerVillagerDataId = 18;
inline constexpr uint32_t kSerializerParticlesId = 17;

inline constexpr uint8_t kSharedFlagsIndex = 0;
inline constexpr uint8_t kMobFlagsIndex = 15;
inline constexpr uint8_t kHealthIndex = 13;
inline constexpr uint8_t kBabyIndex = 16;
inline constexpr uint8_t kVillagerDataIndex = 18;
inline constexpr uint8_t kEffectParticlesIndex = 9;
inline constexpr uint8_t kEffectAmbienceIndex = 10;

} // namespace mc::translation::t1
