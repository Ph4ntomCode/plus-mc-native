// SPDX-License-Identifier: GPL-3.0-or-later

#include "entity_store.h"

#include <cmath>
#include <utility>

#include "net/byte_buffer.h"
#include "protocol/lp_vec.h"

namespace mc::client {

using mc::net::Reader;

bool EntityStore::add(const Entity& entity) {
  const auto [slot, inserted] = entities_.insert_or_assign(entity.id, entity);
  (void)slot;
  return inserted;
}

bool EntityStore::remove(int id) {
  return entities_.erase(id) != 0;
}

bool EntityStore::sync_position(const EntitySync& sync) {
  const auto it = entities_.find(sync.id);
  if (it == entities_.end())
    return false;
  Entity& entity = it->second;
  entity.x = sync.x;
  entity.y = sync.y;
  entity.z = sync.z;
  entity.yaw = sync.yaw;
  entity.pitch = sync.pitch;
  return true;
}

std::vector<Entity> EntityStore::ordered() const {
  std::vector<Entity> out;
  out.reserve(entities_.size());
  for (const auto& [id, entity] : entities_) {
    (void)id;
    out.push_back(entity);
  }
  return out;
}

const Entity* EntityStore::nearest(double x, double y, double z, double limit,
                                   double* distance) const {
  const Entity* best = nullptr;
  double best_squared = limit * limit;
  for (const auto& [id, entity] : entities_) {
    (void)id;
    const double dx = entity.x - x;
    const double dy = entity.y - y;
    const double dz = entity.z - z;
    const double squared = dx * dx + dy * dy + dz * dz;
    if (squared <= best_squared) {
      best_squared = squared;
      best = &entity;
    }
  }
  if (best != nullptr && distance != nullptr)
    *distance = std::sqrt(best_squared);
  return best;
}

bool decode_add_entity(const std::vector<std::uint8_t>& body, Entity* out,
                       std::string* error) {
  Reader reader(body);
  std::vector<std::uint8_t> uuid;
  std::uint32_t id = 0;
  std::uint32_t type = 0;
  double x = 0, y = 0, z = 0;
  std::uint8_t pitch = 0, yaw = 0, head_yaw = 0;
  double vx = 0, vy = 0, vz = 0;
  if (!reader.varint(&id) || !reader.bytes(16, &uuid) || !reader.varint(&type) ||
      !reader.f64(&x) || !reader.f64(&y) || !reader.f64(&z) ||
      !mc::protocol::read_lp_vec3(reader, &vx, &vy, &vz) || !reader.u8(&pitch) ||
      !reader.u8(&yaw) || !reader.u8(&head_yaw)) {
    if (error != nullptr)
      *error = "Add Entity is truncated";
    return false;
  }
  // The spawn's velocity is not kept: the client draws where the syncs put the
  // entity, and never integrates an entity's motion of its own.
  (void)vx;
  (void)vy;
  (void)vz;
  // The three rotation bytes are xRot (pitch), yRot (yaw) and yHeadRot, in the
  // packet's order.
  out->id = static_cast<int>(id);
  out->type = static_cast<int>(type);
  out->x = x;
  out->y = y;
  out->z = z;
  out->yaw = angle_degrees(yaw);
  out->pitch = angle_degrees(pitch);
  // yHeadRot is a third angle: it belongs to the head, and this client has no
  // model to turn. Its byte is consumed so the layout stays exact.
  (void)head_yaw;
  return true;
}

bool decode_entity_sync(const std::vector<std::uint8_t>& body, EntitySync* out,
                        std::string* error) {
  Reader reader(body);
  std::uint32_t id = 0;
  std::uint32_t path = 0;
  double x = 0, y = 0, z = 0;
  float yaw = 0, pitch = 0;
  std::uint8_t on_ground = 0;
  if (!reader.varint(&id) || !reader.varint(&path)) {
    if (error != nullptr)
      *error = "Entity Position Sync is truncated";
    return false;
  }
  // PositionPath.Type.LINEAR is 0 and is the only kind this server's relay
  // emits. Another kind's payload is a different length, so stopping here is the
  // honest answer rather than reading its bytes as a position.
  if (path != 0) {
    if (error != nullptr)
      *error = "Entity Position Sync carried a path kind this client does not decode";
    return false;
  }
  if (!reader.f64(&x) || !reader.f64(&y) || !reader.f64(&z) || !reader.f32(&yaw) ||
      !reader.f32(&pitch) || !reader.u8(&on_ground)) {
    if (error != nullptr)
      *error = "Entity Position Sync is truncated";
    return false;
  }
  out->id = static_cast<int>(id);
  out->x = x;
  out->y = y;
  out->z = z;
  out->yaw = yaw;
  out->pitch = pitch;
  // The on-ground flag is read and dropped: the client does not predict an
  // entity's motion, so nothing here uses it.
  (void)on_ground;
  return true;
}

bool decode_remove_entities(const std::vector<std::uint8_t>& body,
                            std::vector<int>* ids, std::string* error) {
  Reader reader(body);
  std::uint32_t count = 0;
  if (!reader.varint(&count)) {
    if (error != nullptr)
      *error = "Remove Entities is truncated";
    return false;
  }
  // No reservation from an unvalidated count: every id still has to be read, and
  // a body cannot hold more ids than bytes.
  for (std::uint32_t i = 0; i < count; ++i) {
    std::uint32_t id = 0;
    if (!reader.varint(&id)) {
      if (error != nullptr)
        *error = "Remove Entities is truncated";
      return false;
    }
    ids->push_back(static_cast<int>(id));
  }
  return true;
}

} // namespace mc::client
