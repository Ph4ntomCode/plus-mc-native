// SPDX-License-Identifier: GPL-3.0-or-later
//
// Clientbound packet IDs for protocol 776 (Minecraft 26.2), the canonical
// version, plus the connection-state enum.
//
// Serverbound packet ids are NOT here: they live in the data-driven packet
// table (protocol/packet_table.h/.cpp) so session dispatch keys off canonical
// packet *names*, not per-version numeric ids (T0 codec architecture,
// docs/PLAN.md §6.1). The clientbound ids below are used by the send paths;
// they will move into data tables too when the codecs are generated.
//
// All ids are derived from the minecraft.wiki "Java Edition protocol/Packets"
// tables for 776 (table position == packet id) and cross-validated against a
// byte-level capture of a real vanilla 26.2 join.
#pragma once

namespace mc::protocol {

// Connection states (wire semantics).
enum class State : int {
  Handshake = 0,
  Status = 1,
  Login = 2,
  Configuration = 3,
  Play = 4,
};

// --- Status (clientbound) ---
constexpr int kStatusResponseId = 0x00;
constexpr int kStatusPongId = 0x01;

// --- Login (clientbound) ---
constexpr int kLoginDisconnectId = 0x00;
constexpr int kLoginEncryptionRequestId = 0x01; // encryption_begin (server)
constexpr int kLoginSuccessId = 0x02;
constexpr int kLoginSetCompressionId = 0x03;
constexpr int kLoginPluginRequestId = 0x04; // login plugin request (server)

// --- Configuration (clientbound) ---
constexpr int kConfigPluginMessageId = 0x01; // custom_payload
constexpr int kConfigFinishId = 0x03;        // Finish Configuration
constexpr int kConfigRegistryDataId = 0x07;
constexpr int kConfigFeatureFlagsId = 0x0c;
constexpr int kConfigTagsId = 0x0d;         // Update Tags
constexpr int kConfigKnownPacksCbId = 0x0e; // "select_known_packs" (server -> client)

// --- Play (clientbound) ---
constexpr int kPlayBundleDelimiterId = 0x00;
constexpr int kPlayAnimateId = 0x02;          // animate (clientbound arm swing)
constexpr int kPlayBlockChangedAckId = 0x04;  // sequence acknowledgment
constexpr int kPlayBlockDestructionId = 0x05; // block break animation (progress)
constexpr int kPlayBlockUpdateId = 0x08;      // single block change
constexpr int kPlaySpawnEntityId = 0x01;      // spawn_entity / Add Entity
constexpr int kPlaySetEntityDataId = 0x63;    // set_entity_data (sync entity metadata)
// --- Play (clientbound), experience orbs (Phase 3 milestone E follow-up) ---
// Position in the same ordered clientbound template as the ids above (141
// entries, 0x00 is the bundle delimiter). Both sit exactly where vanilla
// registers them: CLIENTBOUND_SET_ENTITY_MOTION is the entry between
// set_entity_link and set_equipment, CLIENTBOUND_TAKE_ITEM_ENTITY between
// tab_list and teleport_entity.
constexpr int kPlaySetEntityMotionId = 0x65;  // set_entity_motion (LpVec3)
constexpr int kPlayTakeItemEntityId = 0x7c;   // take_item_entity (pickup animation)
// --- Play (clientbound), window/menu protocol ---
// Ids verified against the vanilla 26.2 protocol registration order
// (GameProtocols.CLIENTBOUND_TEMPLATE): every value below sits exactly where
// vanilla registers it, cross-checked against the constants above.
constexpr int kPlayContainerCloseId = 0x11;      // container_close
constexpr int kPlayContainerSetContentId = 0x12; // container_set_content
constexpr int kPlayContainerSetDataId = 0x13;    // container_set_data
constexpr int kPlayContainerSetSlotId = 0x14;    // container_set_slot
constexpr int kPlayOpenScreenId = 0x3b;          // open_screen
// Recipe book (Phase 3 milestone D2). Ids from the full ordered clientbound
// template (GameProtocols.CLIENTBOUND_TEMPLATE, 141 entries 0x00..0x8c):
// place_ghost_recipe 0x3f, recipe_book_add 0x4a, recipe_book_remove 0x4b,
// recipe_book_settings 0x4c, update_recipes 0x85.
constexpr int kPlayPlaceGhostRecipeId = 0x3f;   // place_ghost_recipe
constexpr int kPlayRecipeBookAddId = 0x4a;      // recipe_book_add
constexpr int kPlayRecipeBookSettingsId = 0x4c; // recipe_book_settings
constexpr int kPlayUpdateRecipesId = 0x85;      // update_recipes
constexpr int kPlaySetCursorItemId = 0x60;       // set_cursor_item
// set_experience 0x67 (Player XP bar; milestone E), computed from the same
// ordered clientbound template as the recipe book's ids (0x00 is the bundle
// delimiter packet, which is what shifts every entry by one).
constexpr int kPlaySetExperienceId = 0x67;       // set_experience
constexpr int kPlayEntityTeleportId = 0x23;      // sync_entity_position (ClientboundEntityPositionSyncPacket)
constexpr int kPlayChunkBatchStartId = 0x0c;
constexpr int kPlayChunkBatchFinishedId = 0x0b;
constexpr int kPlayGameEventId = 0x26;
// level_event (ClientboundLevelEventPacket): the block-animation packet that
// carries the brewing stand's brew sound and particles. 0x2e is its protocol id
// in the 26.2 data generator's packets report.
constexpr int kPlayLevelEventId = 0x2e;
// LevelEvent.BREWING_STAND_BREW: what BrewingStandBlockEntity.doBrew raises.
constexpr int kLevelEventBrewingStandBrew = 1035;
// ClientboundGameEventPacket reason ids. The packet body is [u8 reason][f32
// param] (ClientboundGameEventPacket.write). LEVEL_CHUNKS_LOAD_START is what
// releases the client's "Loading terrain" screen: ClientPacketListener
// .handleGameEvent calls LevelLoadTracker.loadingPacketsReceived() for it and
// for nothing else, moving the tracker out of WaitingForServer. That state has
// no tick() transition, so without this packet the client can never reach
// ClientLevelReady and sits on the loading screen until its 30 s join timeout
// drops the connection.
constexpr int kGameEventChangeGameMode = 3;
constexpr int kGameEventLevelChunksLoadStart = 13;
// The weather's four reasons, in vanilla's numbering: the two flips carry 0.0
// and the two level changes carry the new level (0..1). `advanceWeatherCycle`
// sends them level-wide, and `PlayerList.sendLevelInfo` sends the three rain
// ones at join when it is already raining.
constexpr int kGameEventStartRaining = 1;
constexpr int kGameEventStopRaining = 2;
constexpr int kGameEventRainLevelChange = 7;
constexpr int kGameEventThunderLevelChange = 8;
constexpr int kPlayJoinGameId = 0x31; // "login" (play)
constexpr int kPlayKeepAliveCbId = 0x2c;
constexpr int kPlayChunkDataId = 0x2d; // level_chunk_with_light
constexpr int kPlayLightUpdateId = 0x30; // light_update
constexpr int kPlayPlayerAbilitiesId = 0x40;
constexpr int kPlayPlayerChatId = 0x41; // player_chat (signed chat display)
constexpr int kPlayPlayerInfoRemoveId = 0x45;
constexpr int kPlayPlayerInfoUpdateId = 0x46;
constexpr int kPlayRemoveEntitiesId = 0x4d;
constexpr int kPlayPlayerPositionId = 0x48; // synchronize player position
constexpr int kPlaySystemChatId = 0x79;
constexpr int kPlaySetDefaultSpawnId = 0x61;     // set_default_spawn_position
constexpr int kPlaySetCenterChunkId = 0x5e;      // set_chunk_cache_center
constexpr int kPlaySetChunkCacheRadiusId = 0x5f; // set_chunk_cache_radius (view distance)
constexpr int kPlayRelEntityMoveId = 0x35;       // entity_move (rel; per live capture)
constexpr int kPlayEntityMoveLookId = 0x36;
constexpr int kPlayEntityLookId = 0x38;
constexpr int kPlaySetHeldSlotId = 0x69;
constexpr int kPlaySetTimeId = 0x71;    // set_time
constexpr int kPlayUpdateTagsId = 0x86; // update_tags (play; 0x86 in 26.2 reports)
constexpr int kPlayDisconnectId = 0x20; // disconnect (play)

// Play (serverbound) ids deliberately live only in protocol/packet_table.cpp:
// dispatch keys off canonical packet names, and a second copy here drifts from
// the table (the removed kSbContainer* constants had, and disagreed on names).

// The player inventory menu always uses container id 0 (InventoryMenu has the
// reserved id 0; no server-opened container ever reuses it).
constexpr int kPlayerContainerId = 0;

// Index of minecraft:player in the 776 minecraft:entity_type registry (the
// Add Entity type varint). Observed on the wire from a real vanilla 26.2
// server spawning a player. Client-baked registry, so it is not part of the
// synchronized config registries.
constexpr uint32_t kPlayerEntityTypeId = 156;

// Index of minecraft:item in the same registry (the Add Entity type varint
// for a dropped item stack). From the 26.2 server's registries report.
constexpr uint32_t kItemEntityTypeId = 71;

// Index of minecraft:experience_orb in the same registry (milestone E's XP
// orbs). Also from the 26.2 registries report, which agrees with the observed
// wire ids for item (71) and player (156).
constexpr uint32_t kExperienceOrbEntityTypeId = 49;

// Index of minecraft:area_effect_cloud, minecraft:splash_potion and
// minecraft:lingering_potion in the same registry (the throwable potions and the
// cloud a lingering one leaves). Same source as the three above.
constexpr uint32_t kAreaEffectCloudEntityTypeId = 3;
constexpr uint32_t kSplashPotionEntityTypeId = 105;
constexpr uint32_t kLingeringPotionEntityTypeId = 106;

// Index of minecraft:tnt in the same registry (the entity a primed TNT block
// becomes). Cross-checked rather than quoted: the tail of the registry is
// alphabetical from `tnt` to `zombified_piglin`, and that run holds exactly 18
// entries before `zombie` — which this server pins at 151 above — so
// `tnt = 151 - 18 = 133` for any 26.x registry that does not add an entity
// whose name sorts between them.
constexpr uint32_t kPrimedTntEntityTypeId = 133;
constexpr int kPlayPingCbId = 0x3d; // ping
constexpr int kPlayPongCbId = 0x3e; // pong_response

// --- Play (clientbound), survival / combat (Phase 3 milestone F) ---
// Same derivation as the ids above: position in the ordered clientbound
// template (141 entries, 0x00 is the bundle delimiter packet).
constexpr int kPlayChangeDifficultyId = 0x0a;   // change_difficulty
constexpr int kPlayDamageEventId = 0x19;        // damage_event
constexpr int kPlayEntityEventId = 0x22;        // entity_event
constexpr int kPlayHurtAnimationId = 0x2a;      // hurt_animation
constexpr int kPlayPlayerCombatKillId = 0x44;   // player_combat_kill
constexpr int kPlayRespawnId = 0x52;            // respawn
constexpr int kPlaySetEquipmentId = 0x66;       // set_equipment
constexpr int kPlaySetHealthId = 0x68;          // set_health
constexpr int kPlayUpdateAttributesId = 0x83;   // update_attributes
// --- Play (clientbound), status effects (Phase 3 milestone G) ---
// Same derivation as the ids above (position in the ordered clientbound
// template). remove_mob_effect sits between remove_entities (0x4d) and
// respawn (0x52); update_mob_effect is the entry just before update_recipes
// (0x85).
constexpr int kPlayRemoveMobEffectId = 0x4e;    // remove_mob_effect
constexpr int kPlayUpdateMobEffectId = 0x84;    // update_mob_effect

// --- Play (clientbound), item cooldowns (Phase 3 milestone G follow-up) ---
// Same derivation as the ids above: CLIENTBOUND_COOLDOWN is the 23rd entry of
// the ordered clientbound template (0x00 is the bundle delimiter packet), the
// one between CLIENTBOUND_COOKIE_REQUEST (0x15) and
// CLIENTBOUND_CUSTOM_CHAT_COMPLETIONS (0x17).
//
// The server sends it from ServerItemCooldowns: the full duration when a
// cooldown starts, and a duration of 0 the tick the range runs out.
constexpr int kPlayCooldownId = 0x16; // cooldown (the wiki's set_cooldown)

// ClientboundUpdateMobEffectPacket's flag bits.
constexpr uint8_t kMobEffectFlagAmbient = 1;
constexpr uint8_t kMobEffectFlagVisible = 2;
constexpr uint8_t kMobEffectFlagShowIcon = 4;
constexpr uint8_t kMobEffectFlagBlend = 8;

// EntityEvent ids that matter here (EntityEvent: the byte of entity_event).
constexpr uint8_t kEntityEventHurt = 2;
constexpr uint8_t kEntityEventDeath = 3;
// LivingEntity.randomTeleport's own event on a successful teleport (the client
// bursts portal particles): broadcastEntityEvent(this, (byte)46).
constexpr uint8_t kEntityEventTeleportParticles = 46;
constexpr uint8_t kEntityEventDrownParticles = 67; // "air bubbles" burst

// ClientboundRespawnPacket.dataToKeep bits.
constexpr uint8_t kRespawnKeepAttributeModifiers = 1;
constexpr uint8_t kRespawnKeepEntityData = 2;
constexpr uint8_t kRespawnKeepAllData = 3;

} // namespace mc::protocol
