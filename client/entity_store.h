// SPDX-License-Identifier: GPL-3.0-or-later
//
// Other entities, as the client keeps them (Phase 14C, the entities slice).
//
// The server's tracked-entity relay sends three shapes for a mob or an item:
// Add Entity (the pairing burst, which is also the re-pair after a visibility
// gap), Entity Position Sync (the authoritative position, sent on the ticks the
// entity moved and its `EntityType.updateInterval` is due — every tick for the
// pre-rate arm, every third for most mobs, every twentieth for a drop), and
// Remove Entities (when the relationship ends). The client keeps the result in
// one small map and draws an entity where its last sync put it.
//
// It decodes nothing else, deliberately: Set Entity Data's body is ignored (a
// packet is framed, so skipping a body cannot misalign the stream), and the
// relative-move packets are not part of this server's relay at all — `session.cpp`
// sends `entity_position_sync` for every tracked entity — so a decoder for them
// would be code nothing ever exercises.
//
// The decoding lives here rather than in the session so the test can feed it the
// exact bytes the server writes, with no socket and no play state.

#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace mc::client {

// One tracked entity as the client holds it: what Add Entity carries, kept
// current by Entity Position Sync.
struct Entity {
  int id = 0;
  // The network entity-type id, in the target's own numbering (777's): 101 is a
  // pig. Never a client-side registry index.
  int type = 0;
  // Feet position in block space — the same origin the player's
  // synchronise-position packet uses, so a billboard drawn from these stands on
  // the ground the entity stands on.
  double x = 0, y = 0, z = 0;
  // Degrees, vanilla's convention (yaw 0 faces +Z). A billboard does not use
  // them; they are kept because the sync carries them and the header rotation a
  // model would need is its own packet, not this one.
  float yaw = 0, pitch = 0;
};

// A position sync's own fields: the packet does not repeat the entity's type, so
// the store merges these into the entry the spawn created.
struct EntitySync {
  int id = 0;
  double x = 0, y = 0, z = 0;
  float yaw = 0, pitch = 0;
};

// The wire's angles are one byte per turn.
inline float angle_degrees(std::uint8_t byte) {
  return static_cast<float>(byte) * (360.0f / 256.0f);
}

// The entity set, keyed by id and ordered by it, so a frame and a report are
// both deterministic. Small by construction: the server only pairs this client
// with the entities it tracks, so this holds the mobs and items around the
// player, not the world's population.
class EntityStore {
public:
  // True when `entity.id` was new (a spawn). A second Add Entity for an id the
  // store already holds is the server re-pairing after a visibility gap: it
  // replaces the entry and is not a second spawn.
  bool add(const Entity& entity);
  bool remove(int id);
  // True when the id was held; the type the spawn carried is kept.
  bool sync_position(const EntitySync& sync);
  std::size_t size() const { return entities_.size(); }
  bool empty() const { return entities_.empty(); }
  std::vector<Entity> ordered() const;
  // The closest entity within `limit` blocks of (x, y, z); nullptr when none.
  const Entity* nearest(double x, double y, double z, double limit, double* distance) const;

private:
  std::map<int, Entity> entities_;
};

// --- decoding -----------------------------------------------------------------
//
// The canonical 777 layouts, as `src/server/entity_packets.h` writes them for a
// client on this protocol. Add Entity (`make_entity_spawn`):
//
//   [id VarInt][uuid 16][type VarInt][x f64][y f64][z f64][velocity LpVec3]
//   [xRot u8][yRot u8][yHeadRot u8][data VarInt]
//
// where the velocity is an LpVec3 — one 0x00 byte for the stationary spawn this
// server sends, four bytes for a drop's launch velocity — so it is decoded by
// the protocol's own reader rather than counted as a fixed byte.
//
// Entity Position Sync (`make_entity_position_sync`), which 26.3 rewrote from a
// fixed position/delta/rotation struct into a `PositionPath` dispatch:
//
//   [id VarInt][path type VarInt][x f64][y f64][z f64]
//   [yRot f32][xRot f32][on ground u8]
//
// Every tracking update this server emits is LINEAR (path type 0), whose payload
// is the end position. A body carrying another path kind is refused rather than
// guessed at: its payload length is not this decoder's to assume.
//
// Remove Entities is [count VarInt][id VarInt] * count.
//
// Each returns false with `error` on a truncated body. An id the store does not
// hold is not an error: the relay can remove an entity the client never paired
// with, which vanilla clients ignore the same way.
bool decode_add_entity(const std::vector<std::uint8_t>& body, Entity* out,
                       std::string* error);
bool decode_entity_sync(const std::vector<std::uint8_t>& body, EntitySync* out,
                        std::string* error);
bool decode_remove_entities(const std::vector<std::uint8_t>& body,
                            std::vector<int>* ids, std::string* error);

} // namespace mc::client
