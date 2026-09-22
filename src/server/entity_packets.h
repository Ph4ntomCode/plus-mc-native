// SPDX-License-Identifier: GPL-3.0-or-later
//
// Clientbound entity packets emitted by the block-drop path (Milestone F).
// Kept in a header, not a .cpp, so the byte layout can be pinned by a unit test
// without a live client (mirrors the vanilla 26.2 codecs exactly).
#pragma once

#include <cstdint>
#include <utility>
#include <vector>

#include <string>

#include <algorithm>
#include <optional>

#include "net/byte_buffer.h"
#include "protocol/ids.h"
#include "protocol/lp_vec.h"
#include "world/item.h"
#include "world/world_light.h"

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

// Clientbound Add Entity (0x01). Velocity is the zero LpVec3 (a single 0x00
// byte), which is what vanilla sends for a spawn's first update; there is no
// entity physics yet, so the entity rests where it spawned.
inline std::vector<uint8_t> make_entity_spawn(int32_t eid, const uint8_t uuid[16],
                                              uint32_t entity_type_id, double x, double y,
                                              double z, double vx = 0.0, double vy = 0.0,
                                              double vz = 0.0) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlaySpawnEntityId));
  w.varint(static_cast<uint32_t>(eid));
  w.bytes(uuid, 16);
  w.varint(entity_type_id);
  w.f64(x);
  w.f64(y);
  w.f64(z);
  // ClientboundAddEntityPacket's velocity field is an LpVec3 (the packed
  // 3-short form), not three floats: `writeLpVec3` writes a single 0x00 byte
  // for a zero vector, which is what a stationary spawn sends.
  mc::protocol::write_lp_vec3(w, vx, vy, vz);
  w.u8(0); // xRot
  w.u8(0); // yRot
  w.u8(0); // yHeadRot
  w.varint(0);
  return std::move(w).take();
}

// Add Entity for a dropped item stack.
inline std::vector<uint8_t> make_item_entity_spawn(int32_t eid, const uint8_t uuid[16], double x,
                                                   double y, double z) {
  return make_entity_spawn(eid, uuid, mc::protocol::kItemEntityTypeId, x, y, z);
}

// ---- experience orbs (Phase 3 milestone E) ----------------------------------

// Index of ExperienceOrb.DATA_VALUE in synched-entity-data order. Entity defines
// the same 8 values ItemEntity follows, so the orb's value lands on 8 as well.
constexpr uint8_t kExperienceOrbValueIndex = 8;

// INT serializer id: EntityDataSerializers registration order is BYTE, INT,
// LONG, FLOAT, STRING, COMPONENT, OPTIONAL_COMPONENT, ITEM_STACK, ... (the same
// order that makes ITEM_STACK 7 above).
constexpr uint32_t kIntSerializerId = 1;

// Set Entity Data (0x63) carrying one orb's value.
inline std::vector<uint8_t> make_experience_orb_data(int32_t eid, int32_t value) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlaySetEntityDataId));
  w.varint(static_cast<uint32_t>(eid));
  w.u8(kExperienceOrbValueIndex);
  w.varint(kIntSerializerId);
  w.u32(static_cast<uint32_t>(value));
  w.u8(0xFF); // end of synched data
  return std::move(w).take();
}

// Add Entity for an experience orb, carrying the launch velocity ExperienceOrb's
// constructor gives it (the client integrates from there).
inline std::vector<uint8_t> make_experience_orb_spawn(int32_t eid, const uint8_t uuid[16], double x,
                                                     double y, double z, double vx = 0.0,
                                                     double vy = 0.0, double vz = 0.0) {
  return make_entity_spawn(eid, uuid, mc::protocol::kExperienceOrbEntityTypeId, x, y, z, vx, vy, vz);
}

// sync_entity_position (0x23, ClientboundEntityPositionSyncPacket): the
// authoritative position *and* velocity of one entity, which is how an orb's
// flight is kept in step with the client's own prediction:
//
//   varint entity id, then PositionMoveRotation (Vec3 position, Vec3 delta
//   movement, f32 yRot, f32 xRot — three f64 per Vec3, straight Vec3.STREAM_CODEC
//   and not an LpVec3), then a bool for `onGround`.
inline std::vector<uint8_t> make_entity_position_sync(int32_t eid, double x, double y, double z,
                                                      double vx, double vy, double vz, bool on_ground) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlayEntityTeleportId));
  w.varint(static_cast<uint32_t>(eid));
  w.f64(x);
  w.f64(y);
  w.f64(z);
  w.f64(vx);
  w.f64(vy);
  w.f64(vz);
  w.f32(0.0f); // yRot
  w.f32(0.0f); // xRot
  w.u8(on_ground ? 1 : 0);
  return std::move(w).take();
}

// set_entity_motion (0x65, ClientboundSetEntityMotionPacket): [varint id][LpVec3
// movement]. A single 0x00 byte for a stopped entity.
inline std::vector<uint8_t> make_set_entity_motion(int32_t eid, double vx, double vy, double vz) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlaySetEntityMotionId));
  w.varint(static_cast<uint32_t>(eid));
  mc::protocol::write_lp_vec3(w, vx, vy, vz);
  return std::move(w).take();
}

// take_item_entity (0x7c, ClientboundTakeItemEntityPacket): the pickup
// animation for one entity, taken by one player: three varints — the entity
// picked up, the player that took it, and the amount (always 1 for an orb,
// because ExperienceOrb.playerTouch calls `take(this, 1)`).
inline std::vector<uint8_t> make_take_item_entity(int32_t item_eid, int32_t player_eid,
                                                  int32_t amount) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlayTakeItemEntityId));
  w.varint(static_cast<uint32_t>(item_eid));
  w.varint(static_cast<uint32_t>(player_eid));
  w.varint(static_cast<uint32_t>(amount));
  return std::move(w).take();
}

// remove_entities (0x4d): [varint count][varint id]... for entities the session
// spawns itself (an orb that expires or is merged away).
inline std::vector<uint8_t> make_remove_entity_ids(const std::vector<int32_t>& ids) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlayRemoveEntitiesId));
  w.varint(static_cast<uint32_t>(ids.size()));
  for (int32_t id : ids)
    w.varint(static_cast<uint32_t>(id));
  return std::move(w).take();
}

// ---- mobs (Phase 3 milestone I) ---------------------------------------------

// Index of LivingEntity.DATA_HEALTH in synched-entity-data order: Entity
// defines 8 values, then LivingEntity's own `defineId` order is
// DATA_LIVING_ENTITY_FLAGS (0), DATA_HEALTH (1), DATA_EFFECT_PARTICLES,
// DATA_EFFECT_AMBIENCE_ID, DATA_ARROW_COUNT_ID, DATA_STINGER_COUNT_ID,
// SLEEPING_POS_ID — so health is the second one, at 8 + 1.
constexpr uint8_t kLivingEntityHealthIndex = 9;
// BYTE serializer id, and FLOAT's: EntityDataSerializers registers BYTE, INT,
// LONG, FLOAT, ... in that order.
constexpr uint32_t kByteSerializerId = 0;
constexpr uint32_t kFloatSerializerId = 3;

// Mth.packDegrees: an angle in degrees as the byte Add Entity carries.
inline uint8_t pack_degrees(float degrees) {
  return static_cast<uint8_t>(static_cast<int8_t>(static_cast<int>(degrees * 256.0f / 360.0f)));
}

// Add Entity for a mob, with the rotation the client needs to draw it facing the
// right way (Entity.setYRot / setXRot / setYHeadRot all travel as packed
// degrees). The velocity is an LpVec3 like the item and orb spawns.
inline std::vector<uint8_t> make_mob_spawn(int32_t eid, const uint8_t uuid[16],
                                           uint32_t entity_type_id, double x, double y, double z,
                                           float yaw, float pitch, float head_yaw,
                                           double vx = 0.0, double vy = 0.0, double vz = 0.0) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlaySpawnEntityId));
  w.varint(static_cast<uint32_t>(eid));
  w.bytes(uuid, 16);
  w.varint(entity_type_id);
  w.f64(x);
  w.f64(y);
  w.f64(z);
  mc::protocol::write_lp_vec3(w, vx, vy, vz);
  w.u8(pack_degrees(pitch));
  w.u8(pack_degrees(yaw));
  w.u8(pack_degrees(head_yaw));
  w.varint(0); // data (unused for these entities)
  return std::move(w).take();
}

// Set Entity Data carrying one living entity's health. Vanilla sends it at
// spawn because the synched default is 1.0 and a mob's real health is not, and
// again on every change (LivingEntity.setHealth -> SynchedEntityData.set); the
// client uses it for the damage/heal particles it draws on the mob.
inline std::vector<uint8_t> make_mob_health(int32_t eid, float health) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlaySetEntityDataId));
  w.varint(static_cast<uint32_t>(eid));
  w.u8(kLivingEntityHealthIndex);
  w.varint(kFloatSerializerId);
  w.f32(health);
  w.u8(0xFF); // end of synched data
  return std::move(w).take();
}

// Index of `Entity.DATA_SHARED_FLAGS_ID` in synched-entity-data order: it is the
// *first* accessor Entity defines, so 0.
constexpr uint8_t kSharedFlagsIndex = 0;
// `Entity.FLAG_ONFIRE`, the bit the client draws a burning entity's flames from.
constexpr uint8_t kSharedFlagOnFire = 0x01;

// Set Entity Data carrying the shared flags of any entity — for fire, the
// on-fire bit. `Entity.setSharedFlagOnFire` writes it through
// `SynchedEntityData.set`, so vanilla only sends this when the value *changes*;
// the caller is the one that remembers what it last sent.
inline std::vector<uint8_t> make_shared_flags(int32_t eid, bool on_fire) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlaySetEntityDataId));
  w.varint(static_cast<uint32_t>(eid));
  w.u8(kSharedFlagsIndex);
  w.varint(kByteSerializerId);
  w.u8(on_fire ? kSharedFlagOnFire : 0x00);
  w.u8(0xFF); // end of synched data
  return std::move(w).take();
}

// ---- primed TNT (Phase 3 follow-up) -----------------------------------------
//
// A primed TNT block is a `PrimedTnt` entity: the client draws the TNT block
// out of its synched data and counts the fuse down itself, so the two values
// vanilla syncs are the fuse and the block state.

// Index of `PrimedTnt.DATA_FUSE_ID` and `PrimedTnt.DATA_BLOCK_STATE_ID`.
// PrimedTnt extends Entity (whose own eight values end at 7) and declares the
// fuse before the block state, so they land on 8 and 9 — the same slot
// ItemEntity's stack and a throwable's stack occupy, which is why the index
// alone means nothing without the entity it belongs to.
constexpr uint8_t kPrimedTntFuseIndex = 8;
constexpr uint8_t kPrimedTntBlockStateIndex = 9;

// BLOCK_STATE's serializer id: EntityDataSerializers registers BYTE, INT, LONG,
// FLOAT, STRING, COMPONENT, OPTIONAL_COMPONENT, ITEM_STACK, BLOCK_STATE, ... in
// that order, so the block state is the ninth (8) — one past ITEM_STACK's 7.
constexpr uint32_t kBlockStateSerializerId = 8;

// Add Entity for a primed TNT. Vanilla's constructor gives it the launch the
// client integrates from (`Vec3(-sin(rot) * 0.02, 0.2, -cos(rot) * 0.02)`) and
// no rotation of its own, so this writes a zero yaw and pitch around the
// velocity make_mob_spawn's layout already carries.
inline std::vector<uint8_t> make_primed_tnt_spawn(int32_t eid, const uint8_t uuid[16], double x,
                                                  double y, double z, double vx, double vy,
                                                  double vz) {
  return make_mob_spawn(eid, uuid, mc::protocol::kPrimedTntEntityTypeId, x, y, z, 0.0f, 0.0f,
                        0.0f, vx, vy, vz);
}

// Set Entity Data carrying a primed TNT's fuse and its block state, which is
// how `PrimedTnt.setFuse` and its `defineSynchedData` default travel. Both
// entries ride one packet because vanilla's initial sync sends the non-default
// values together (`ServerEntity.sendPairingData`); a later fuse change is sent
// on its own, which is what the caller's second call to this builder is for.
inline std::vector<uint8_t> make_primed_tnt_data(int32_t eid, int32_t fuse, int32_t block_state_id,
                                                 bool with_block_state = true) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlaySetEntityDataId));
  w.varint(static_cast<uint32_t>(eid));
  w.u8(kPrimedTntFuseIndex);
  w.varint(kIntSerializerId);
  w.varint(static_cast<uint32_t>(fuse));
  if (with_block_state) {
    w.u8(kPrimedTntBlockStateIndex);
    w.varint(kBlockStateSerializerId);
    w.varint(static_cast<uint32_t>(block_state_id));
  }
  w.u8(0xFF); // end of synched data
  return std::move(w).take();
}

// ---- thrown potions and their clouds (Phase 3 milestone G follow-up) --------
//
// A thrown potion is an `AbstractThrownPotion` (its Add Entity type is
// splash_potion or lingering_potion) whose synched item stack is the bottle, so
// the client draws the right colour; a lingering potion leaves an
// `AreaEffectCloud`, whose radius, waiting flag and particle are all synched
// data.

// Index of ThrowableItemProjectile.DATA_ITEM_STACK. A throwable item projectile
// extends Entity (eight values: flags, air supply, custom name, name visible,
// silent, no gravity, pose, frozen ticks) exactly as ItemEntity does, so its
// first accessor is 8 as well — the *same* index, a different entity.
constexpr uint8_t kThrowableItemStackIndex = 8;

// Add Entity for a thrown potion. `Projectile.shoot` sets the entity's rotation
// to the direction of flight (yRot from x/z, xRot from y against the horizontal
// distance), and that is what the client orients the bottle with — the layout is
// the one make_mob_spawn writes, so it delegates rather than repeating it.
inline std::vector<uint8_t> make_potion_spawn(int32_t eid, const uint8_t uuid[16],
                                             uint32_t entity_type_id, double x, double y, double z,
                                             float yaw, float pitch, double vx, double vy,
                                             double vz) {
  return make_mob_spawn(eid, uuid, entity_type_id, x, y, z, yaw, pitch, yaw, vx, vy, vz);
}

// Set Entity Data carrying one throwable projectile's item stack. The stack is
// the thrown bottle *with its components* — the `potion_contents` is what the
// client tints the bottle and its trail with — so this writes the real stack
// rather than the count-and-item pair make_item_entity_data uses.
inline std::vector<uint8_t> make_throwable_item_data(int32_t eid,
                                                     const mc::world::ItemStack& stack) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlaySetEntityDataId));
  w.varint(static_cast<uint32_t>(eid));
  w.u8(kThrowableItemStackIndex);
  w.varint(kItemStackSerializerId);
  mc::world::write_item_stack(w, stack);
  w.u8(0xFF); // end of synched data
  return std::move(w).take();
}

// Index of AreaEffectCloud's three accessors. Entity defines the same eight
// values, so the cloud's own defineId order — DATA_RADIUS, DATA_WAITING,
// DATA_PARTICLE — starts at 8.
constexpr uint8_t kAreaEffectCloudRadiusIndex = 8;
constexpr uint8_t kAreaEffectCloudWaitingIndex = 9;
constexpr uint8_t kAreaEffectCloudParticleIndex = 10;

// BOOLEAN and PARTICLE serializer ids. EntityDataSerializers registers BYTE,
// INT, LONG, FLOAT, STRING, COMPONENT, OPTIONAL_COMPONENT, ITEM_STACK (7),
// BOOLEAN (8), ROTATIONS, BLOCK_POS, OPTIONAL_BLOCK_POS, DIRECTION,
// OPTIONAL_LIVING_ENTITY_REFERENCE, BLOCK_STATE, OPTIONAL_BLOCK_STATE, PARTICLE
// (16) — so the two the cloud needs are 8 and 16, not the neighbours of the
// ITEM_STACK id above.
constexpr uint32_t kBooleanSerializerId = 8;
constexpr uint32_t kParticleSerializerId = 16;
// minecraft:entity_effect in the minecraft:particle_type registry, the type
// `ColorParticleOption.create(ParticleTypes.ENTITY_EFFECT, color)` names; its
// stream codec is one INT (the ARGB colour), not a nested particle.
constexpr uint32_t kEntityEffectParticleId = 28;

// Add Entity for an area effect cloud. Its dimensions come from its radius, so
// the box is whatever the synched-data packet below says; the spawn itself is a
// plain zero-velocity one.
inline std::vector<uint8_t> make_cloud_spawn(int32_t eid, const uint8_t uuid[16], double x,
                                             double y, double z) {
  return make_entity_spawn(eid, uuid, mc::protocol::kAreaEffectCloudEntityTypeId, x, y, z);
}

// Set Entity Data for one cloud: its radius, whether it is still waiting out its
// warm-up, and the colour particle the client draws it with (`updateParticle`
// runs on every setPotionContents, so vanilla always sends all three together at
// least once). The entries are in ascending index order, which is the order
// SynchedEntityData packs them in.
inline std::vector<uint8_t> make_cloud_data(int32_t eid, float radius, bool waiting,
                                            uint32_t color) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlaySetEntityDataId));
  w.varint(static_cast<uint32_t>(eid));
  w.u8(kAreaEffectCloudRadiusIndex);
  w.varint(kFloatSerializerId);
  w.f32(radius);
  w.u8(kAreaEffectCloudWaitingIndex);
  w.varint(kBooleanSerializerId);
  w.u8(waiting ? 1 : 0);
  w.u8(kAreaEffectCloudParticleIndex);
  w.varint(kParticleSerializerId);
  w.varint(kEntityEffectParticleId);
  w.u32(color);
  w.u8(0xFF); // end of synched data
  return std::move(w).take();
}

// ---- health, damage and death (Phase 3 milestone F) -------------------------

// set_health (0x68): [f32 health][varint food][f32 saturation]. There is no
// entity id — the packet always describes the receiving player. Note the food
// field is a *varint* while health and saturation are floats.
inline std::vector<uint8_t> make_set_health(float health, int32_t food, float saturation) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlaySetHealthId));
  w.f32(health);
  w.varint(static_cast<uint32_t>(food));
  w.f32(saturation);
  return std::move(w).take();
}

// update_mob_effect (0x84), the packet that puts an icon in the client's effect
// list:
//
//   varint entity id
//   varint effect id                 (holderRegistry -> minecraft:mob_effect)
//   varint amplifier
//   varint duration in ticks         (-1 for infinite)
//   u8     flags
//
// The flags are ClientboundUpdateMobEffectPacket's own bits
// (ambient|visible|show_icon|blend). `blend` is the one that is *not* read off
// the instance: vanilla passes true from ServerPlayer.onEffectAdded and false
// from onEffectUpdated and from the join sync (PlayerList.sendActiveEffects),
// which is what makes a fresh effect blend in but a refreshed one not.
inline std::vector<uint8_t> make_update_mob_effect(int32_t eid, int32_t effect_id,
                                                   int32_t amplifier, int32_t duration,
                                                   bool ambient, bool visible,
                                                   bool show_icon, bool blend) {
  uint8_t flags = 0;
  if (ambient)
    flags |= mc::protocol::kMobEffectFlagAmbient;
  if (visible)
    flags |= mc::protocol::kMobEffectFlagVisible;
  if (show_icon)
    flags |= mc::protocol::kMobEffectFlagShowIcon;
  if (blend)
    flags |= mc::protocol::kMobEffectFlagBlend;
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlayUpdateMobEffectId));
  w.varint(static_cast<uint32_t>(eid));
  w.varint(static_cast<uint32_t>(effect_id));
  w.varint(static_cast<uint32_t>(amplifier));
  w.varint(static_cast<uint32_t>(duration));
  w.u8(flags);
  return std::move(w).take();
}

// remove_mob_effect (0x4e): [varint entity id][varint effect id]. It clears the
// client's icon, which is why it has to be sent when an effect expires — the
// server's own expiry is invisible to the client otherwise.
inline std::vector<uint8_t> make_remove_mob_effect(int32_t eid, int32_t effect_id) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlayRemoveMobEffectId));
  w.varint(static_cast<uint32_t>(eid));
  w.varint(static_cast<uint32_t>(effect_id));
  return std::move(w).take();
}

// cooldown (0x16), the packet that draws the item's cooldown sweep over the
// hotbar icon:
//
//   string cooldown group      (Identifier.STREAM_CODEC: a UTF-8 string)
//   varint duration in ticks
//
// ServerItemCooldowns sends it twice per cooldown: once when it starts, carrying
// the full duration `UseCooldown.ticks()` asked for, and once when the range
// runs out, carrying 0 — the duration is never the remaining time.
inline std::vector<uint8_t> make_cooldown(const std::string& group, int32_t duration) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlayCooldownId));
  w.string(group);
  w.varint(static_cast<uint32_t>(duration));
  return std::move(w).take();
}

// damage_event (0x19), which is what plays the hurt sound and the red flash:
//
//   varint entity id
//   varint damage type id            (holderRegistry -> minecraft:damage_type)
//   varint causing entity id + 1     (0 means "no causing entity")
//   varint direct entity id + 1
//   bool   has source position, then 3 doubles when set
//
// The +1 encoding is the packet's own: `writeOptionalEntityId` writes id + 1 so
// that -1 ("none") becomes 0 and the field stays a single byte.
inline std::vector<uint8_t> make_damage_event(int32_t eid, int32_t damage_type_id,
                                              int32_t causing_id, int32_t direct_id,
                                              bool has_position = false, double x = 0.0,
                                              double y = 0.0, double z = 0.0) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlayDamageEventId));
  w.varint(static_cast<uint32_t>(eid));
  w.varint(static_cast<uint32_t>(damage_type_id));
  w.varint(static_cast<uint32_t>(causing_id + 1));
  w.varint(static_cast<uint32_t>(direct_id + 1));
  w.u8(has_position ? 1 : 0);
  if (has_position) {
    w.f64(x);
    w.f64(y);
    w.f64(z);
  }
  return std::move(w).take();
}

// hurt_animation (0x2a): [varint entity id][f32 yaw]. The yaw is
// LivingEntity.getHurtDir, which is the direction the hit pushed from — and 0
// for a player, since ServerPlayer.getHurtDir is only ever set by
// indicateDamage.
inline std::vector<uint8_t> make_hurt_animation(int32_t eid, float yaw = 0.0f) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlayHurtAnimationId));
  w.varint(static_cast<uint32_t>(eid));
  w.f32(yaw);
  return std::move(w).take();
}

// entity_event (0x22): [i32 entity id][u8 event id]. The id is a *fixed* 4-byte
// int here, not a varint — the one packet in this family that is not
// varint-prefixed, which is why it gets its own note.
inline std::vector<uint8_t> make_entity_event(int32_t eid, uint8_t event_id) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlayEntityEventId));
  w.u32(static_cast<uint32_t>(eid));
  w.u8(event_id);
  return std::move(w).take();
}

// update_attributes (0x83): [varint entity id][varint count] then, per entry,
// [varint attribute id][f64 base value][varint modifier count] followed by the
// modifiers. One modifier is [string id][f64 amount][varint operation] — the
// operation is a *varint* of the Operation ordinal (add_value 0,
// add_multiplied_base 1, add_multiplied_total 2), not a byte.
//
// Armour is the one attribute this server sends modifiers for: vanilla models
// each equipped piece as a modifier on `minecraft:armor`
// (LivingEntity.detectEquipmentUpdates), and the client draws its armour bar
// from that attribute, so the number has to be pushed as well as used.
struct AttributeModifierValue {
  std::string id; // "minecraft:armor.chestplate"
  double amount = 0.0;
  uint8_t operation = 0; // Operation.ADD_VALUE
};
struct AttributeValue {
  int32_t id;
  double base;
  std::vector<AttributeModifierValue> modifiers;
};

inline std::vector<uint8_t> make_update_attributes(int32_t eid,
                                                   const std::vector<AttributeValue>& values) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlayUpdateAttributesId));
  w.varint(static_cast<uint32_t>(eid));
  w.varint(static_cast<uint32_t>(values.size()));
  for (const AttributeValue& value : values) {
    w.varint(static_cast<uint32_t>(value.id));
    w.f64(value.base);
    w.varint(static_cast<uint32_t>(value.modifiers.size()));
    for (const AttributeModifierValue& modifier : value.modifiers) {
      w.string(modifier.id);
      w.f64(modifier.amount);
      w.varint(modifier.operation);
    }
  }
  return std::move(w).take();
}

// player_combat_kill (0x44): [varint player id][component]. This is the packet
// that puts the client on the death screen (ClientPacketListener
// .handlePlayerCombatKill -> DeathScreen), so a death that skips it leaves the
// player alive-looking with zero health.
inline std::vector<uint8_t> make_player_combat_kill(int32_t eid, const std::string& key,
                                                    const std::vector<std::string>& args) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlayPlayerCombatKillId));
  w.varint(static_cast<uint32_t>(eid));
  w.component_translate(key, args);
  return std::move(w).take();
}

// change_difficulty (0x0a): [u8 difficulty][bool locked]. The client draws its
// difficulty from this, and the server's FoodData rules read the same value.
inline std::vector<uint8_t> make_change_difficulty(uint8_t difficulty, bool locked) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlayChangeDifficultyId));
  w.u8(difficulty);
  w.u8(locked ? 1 : 0);
  return std::move(w).take();
}

// set_equipment (0x66): [varint entity id] then one entry per slot,
// [u8 slot id | 0x80 when another entry follows][ItemStack]. The continuation
// bit is what makes the list self-terminating; the slot ids are EquipmentSlot
// ordinals (mainhand 0, offhand 1, feet 2, legs 3, chest 4, head 5).
struct EquipmentEntry {
  uint8_t slot;
  mc::world::ItemStack stack;
};

// EquipmentSlot ordinals, named so callers stop counting them by hand.
constexpr uint8_t kEquipmentMainHand = 0;
constexpr uint8_t kEquipmentOffHand = 1;
constexpr uint8_t kEquipmentFeet = 2;
constexpr uint8_t kEquipmentLegs = 3;
constexpr uint8_t kEquipmentChest = 4;
constexpr uint8_t kEquipmentHead = 5;

inline std::vector<uint8_t> make_set_equipment(int32_t eid,
                                               const std::vector<EquipmentEntry>& entries) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlaySetEquipmentId));
  w.varint(static_cast<uint32_t>(eid));
  for (size_t i = 0; i < entries.size(); ++i) {
    const bool more = i + 1 != entries.size();
    w.u8(static_cast<uint8_t>(entries[i].slot | (more ? 0x80 : 0x00)));
    mc::world::write_item_stack(w, entries[i].stack);
  }
  return std::move(w).take();
}

// BlockPos.asLong: 26 bits of x, 12 of y, 26 of z, in that order. The default
// spawn position and a death location both carry a block position this way.
inline uint64_t pack_block_pos(int32_t x, int32_t y, int32_t z) {
  return (static_cast<uint64_t>(x & 0x3FFFFFF) << 38) |
         (static_cast<uint64_t>(z & 0x3FFFFFF) << 12) | static_cast<uint64_t>(y & 0xFFF);
}

// level_event (0x2e), which is how a brewing stand tells the client to play its
// brew sound and the bubble particles (BrewingStandBlockEntity.doBrew's
// `level.levelEvent(1035, pos, 0)`):
//
//   i32 event id
//   BlockPos position    (a *packed long*, not three ints — ClientboundLevelEvent
//                         Packet.write calls FriendlyByteBuf.writeBlockPos)
//   i32 event data
//   bool global event
//
// The event id and the data are both fixed 4-byte ints; the data is 0 for every
// brewing sound, and `global` is false so only players close enough hear it.
inline std::vector<uint8_t> make_level_event(int32_t event, int32_t x, int32_t y, int32_t z,
                                             int32_t data, bool global = false) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlayLevelEventId));
  w.u32(static_cast<uint32_t>(event));
  w.u64(pack_block_pos(x, y, z));
  w.u32(static_cast<uint32_t>(data));
  w.u8(global ? 1 : 0);
  return std::move(w).take();
}

// CommonPlayerSpawnInfo — the tail of Login and the whole body of Respawn. Both
// writers go through here so the join and the respawn cannot drift apart.
//
//   varint dimension type id, string dimension name, i64 hashed seed,
//   u8 game mode, u8 previous game mode (0xFF = none), bool is debug,
//   bool is flat, optional death location (dimension + packed xyz),
//   varint portal cooldown, varint sea level
struct CommonSpawnInfo {
  uint32_t dimension_type_id = 0;
  std::string dimension = "minecraft:overworld";
  int64_t hashed_seed = 0;
  uint8_t game_mode = 0;
  int32_t previous_game_mode = -1;
  bool is_debug = false;
  bool is_flat = true;
  bool has_death_location = false;
  int32_t death_x = 0, death_y = 0, death_z = 0;
  int32_t portal_cooldown = 0;
  int32_t sea_level = 63;
};

inline void write_common_spawn_info(mc::net::Writer& w, const CommonSpawnInfo& info) {
  w.varint(info.dimension_type_id);
  w.string(info.dimension);
  w.i64(info.hashed_seed);
  w.u8(info.game_mode);
  w.u8(static_cast<uint8_t>(info.previous_game_mode < 0 ? 0xFF : info.previous_game_mode));
  w.u8(info.is_debug ? 1 : 0);
  w.u8(info.is_flat ? 1 : 0);
  w.u8(info.has_death_location ? 1 : 0);
  if (info.has_death_location) {
    w.string(info.dimension);
    w.u64(pack_block_pos(info.death_x, info.death_y, info.death_z));
  }
  w.varint(static_cast<uint32_t>(info.portal_cooldown));
  w.varint(static_cast<uint32_t>(info.sea_level));
}

// light_update (0x30): the sections of one chunk whose light moved.
//
//   varint chunk x, varint chunk z,
//   bitset skyYMask, bitset blockYMask, bitset emptySkyYMask, bitset emptyBlockYMask,
//   collection<byte[2048]> skyUpdates, collection<byte[2048]> blockUpdates
//
// `FriendlyByteBuf.writeBitSet` is a varint long count followed by the longs,
// big-endian, low word first — the same shape the chunk packet's masks use, and
// the reason `emit_mask` in world/chunk.cpp and this agree byte for byte. A
// bitset with nothing set writes a count of 0.
//
// Slot `i` is the light section at `first_section_y + i`, and only slots whose
// light actually moved are named: a section the client already has the right
// value for is left out of *both* masks, which is how vanilla's
// `skyChangedLightSectionFilter` works. An all-zero array goes in the empty mask
// instead of the update list — the client paints that as dark either way, and
// vanilla writes absent and empty identically.
inline void write_light_bitset(mc::net::Writer& w, const std::vector<uint64_t>& words) {
  size_t used = words.size();
  while (used > 0 && words[used - 1] == 0)
    --used;
  w.varint(static_cast<uint32_t>(used));
  for (size_t i = 0; i < used; ++i)
    w.i64(static_cast<int64_t>(words[i]));
}

inline std::vector<uint8_t> make_light_update(int cx, int cz, const mc::world::Chunk& chunk,
                                              const mc::world::LightChange& change) {
  std::vector<uint64_t> sky_real(change.sky_changed.size(), 0);
  std::vector<uint64_t> block_real(change.block_changed.size(), 0);
  std::vector<uint64_t> sky_empty(change.sky_changed.size(), 0);
  std::vector<uint64_t> block_empty(change.block_changed.size(), 0);
  std::vector<const std::vector<uint8_t>*> sky_arrays;
  std::vector<const std::vector<uint8_t>*> block_arrays;
  const auto all_zero = [](const std::vector<uint8_t>& data) {
    return std::all_of(data.begin(), data.end(), [](uint8_t b) { return b == 0; });
  };
  const auto take = [&](bool is_sky, int slot) {
    const int index = change.first_section_y + slot - chunk.min_section_y;
    const std::optional<std::vector<uint8_t>>* data = nullptr;
    if (index >= 0 && index < static_cast<int>(chunk.sections.size())) {
      const mc::world::Section& section = chunk.sections[static_cast<size_t>(index)];
      data = is_sky ? &section.sky_light : &section.block_light;
    }
    const bool empty = data == nullptr || !*data || all_zero(**data);
    std::vector<uint64_t>& mask = is_sky ? (empty ? sky_empty : sky_real)
                                         : (empty ? block_empty : block_real);
    mask[static_cast<size_t>(slot / 64)] |= (1ULL << (slot % 64));
    if (!empty)
      (is_sky ? sky_arrays : block_arrays).push_back(&**data);
  };
  for (int slot = 0; slot < change.slot_count; ++slot) {
    if (change.sky_at(slot))
      take(true, slot);
    if (change.block_at(slot))
      take(false, slot);
  }

  mc::net::Writer w;
  w.reserve(2048 * (sky_arrays.size() + block_arrays.size()) + 64);
  w.varint(static_cast<uint32_t>(mc::protocol::kPlayLightUpdateId));
  w.varint(static_cast<uint32_t>(cx));
  w.varint(static_cast<uint32_t>(cz));
  write_light_bitset(w, sky_real);
  write_light_bitset(w, block_real);
  write_light_bitset(w, sky_empty);
  write_light_bitset(w, block_empty);
  const auto write_arrays = [&](const std::vector<const std::vector<uint8_t>*>& arrays) {
    w.varint(static_cast<uint32_t>(arrays.size()));
    for (const std::vector<uint8_t>* data : arrays) {
      w.varint(static_cast<uint32_t>(data->size()));
      w.bytes(*data);
    }
  };
  write_arrays(sky_arrays);
  write_arrays(block_arrays);
  return std::move(w).take();
}

// respawn (0x52): the spawn info plus ClientboundRespawnPacket's dataToKeep
// bitmask (1 = attribute modifiers, 2 = entity data, 3 = both).
inline std::vector<uint8_t> make_respawn(const CommonSpawnInfo& info, uint8_t data_to_keep) {
  mc::net::Writer w;
  w.varint(static_cast<uint32_t>(mc::protocol::kPlayRespawnId));
  write_common_spawn_info(w, info);
  w.u8(data_to_keep);
  return std::move(w).take();
}

} // namespace mc::server
