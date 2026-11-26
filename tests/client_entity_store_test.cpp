// SPDX-License-Identifier: GPL-3.0-or-later
//
// Phase 14C, the entities slice: the entity store and the three packets that fill
// it. No window, no server, no SDL — the packet bodies are the exact bytes the
// server writes (its `make_legacy_entity_spawn` / `make_legacy_entity_position_sync`
// layouts, which every protocol on this server receives), so a layout change
// fails here before it can fail against a real server.
//
// The checks pin
//
//   * Add Entity: id, type, the three doubles and the three angle bytes, and that
//     the 16-byte uuid between the id and the type is skipped by length, not by
//     guessing;
//   * the store: a spawn is new once and a re-pair is not a second spawn, a sync
//     moves an entry and keeps its type, a remove takes it away and an unknown id
//     is refused rather than invented;
//   * Entity Position Sync and Remove Entities decode, including the multi-id
//     form, and a truncated body of either is refused with an error and leaves
//     the store alone;
//   * nearest/count_of_type, which is what the frame and the smoke report;
//   * the cost of applying a sync, because it runs for every tracked entity every
//     tick the server sends one.

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "entity_store.h"
#include "net/byte_buffer.h"
#include "protocol/lp_vec.h"

namespace {

using mc::client::Entity;
using mc::client::EntityStore;
using mc::client::EntitySync;
using mc::net::Writer;

int failures = 0;

void check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", message);
    ++failures;
  }
}

std::vector<std::uint8_t> add_entity_body(int id, int type, double x, double y, double z,
                                          std::uint8_t yaw_byte, std::uint8_t pitch_byte,
                                          std::uint8_t head_byte) {
  Writer w;
  w.varint(static_cast<std::uint32_t>(id));
  const std::uint8_t uuid[16] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
                                 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xF0, 0x01};
  w.bytes(uuid, 16);
  w.varint(static_cast<std::uint32_t>(type));
  w.f64(x);
  w.f64(y);
  w.f64(z);
  // The packet's velocity is an LpVec3, and the zero vector is one 0x00 byte.
  mc::protocol::write_lp_vec3(w, 0.0, 0.0, 0.0);
  w.u8(pitch_byte);
  w.u8(yaw_byte);
  w.u8(head_byte);
  w.varint(0); // no synched data in the spawn itself
  return std::move(w).take();
}

std::vector<std::uint8_t> entity_sync_body(int id, double x, double y, double z, float yaw,
                                           float pitch, bool on_ground) {
  Writer w;
  w.varint(static_cast<std::uint32_t>(id));
  w.varint(0); // PositionPath.Type.LINEAR: the payload is the end position
  w.f64(x);
  w.f64(y);
  w.f64(z);
  w.f32(yaw);
  w.f32(pitch);
  w.u8(on_ground ? 1 : 0);
  return std::move(w).take();
}

std::vector<std::uint8_t> remove_entities_body(const std::vector<int>& ids) {
  Writer w;
  w.varint(static_cast<std::uint32_t>(ids.size()));
  for (int id : ids)
    w.varint(static_cast<std::uint32_t>(id));
  return std::move(w).take();
}

void check_add_entity() {
  const auto body = add_entity_body(42, 101, 1.5, -59.0, -3.25, 64, 128, 192);
  Entity entity;
  std::string error;
  check(mc::client::decode_add_entity(body, &entity, &error), "Add Entity decodes");
  check(error.empty(), "a whole Add Entity reports no error");
  check(entity.id == 42, "Add Entity: the id");
  check(entity.type == 101, "Add Entity: the type (a pig in 777's numbering)");
  check(entity.x == 1.5 && entity.y == -59.0 && entity.z == -3.25,
        "Add Entity: the three doubles");
  // One byte per turn: 64 is a quarter turn, 128 a half, 192 three quarters.
  // The three rotation bytes are xRot, yRot and yHeadRot; the third is consumed
  // (the head is not this slice's) and the body still ends where it should.
  check(entity.yaw == 90.0f, "Add Entity: the yaw byte is degrees");
  check(entity.pitch == 180.0f, "Add Entity: the pitch byte");

  // A body cut inside the uuid is refused, not read as a different layout.
  std::vector<std::uint8_t> broken(body.begin(), body.begin() + 8);
  Entity from_broken;
  std::string broken_error;
  check(!mc::client::decode_add_entity(broken, &from_broken, &broken_error),
        "a truncated Add Entity is refused");
  check(!broken_error.empty(), "a truncated Add Entity says why");
}

void check_store() {
  EntityStore store;
  check(store.empty(), "a new store holds nothing");

  Entity pig;
  pig.id = 7;
  pig.type = 101;
  pig.x = 10.0;
  pig.y = -60.0;
  pig.z = 10.0;
  check(store.add(pig), "the first Add Entity for an id is a spawn");
  check(store.size() == 1, "the spawn was kept");
  check(!store.add(pig), "a re-pair for the same id is not a second spawn");
  check(store.size() == 1, "the re-pair replaced rather than duplicated");

  // The sync carries the position but not the type: the store keeps the type.
  EntitySync sync;
  sync.id = 7;
  sync.x = 11.0;
  sync.y = -59.5;
  sync.z = 12.0;
  sync.yaw = 45.0f;
  sync.pitch = 0.0f;
  check(store.sync_position(sync), "a sync for a held id applies");
  const std::vector<Entity> after_sync = store.ordered();
  const Entity& moved = after_sync.at(0);
  check(after_sync.size() == 1, "the entity is still the only one held after the sync");
  check(moved.x == 11.0 && moved.y == -59.5 && moved.z == 12.0,
        "the sync moved the entity");
  check(moved.type == 101, "the sync kept the spawn's type");
  check(moved.yaw == 45.0f, "the sync set the yaw");

  EntitySync unknown;
  unknown.id = 999;
  check(!store.sync_position(unknown), "a sync for an unknown id is refused");

  // Nearest is bounded by its limit and reports the distance it used.
  Entity second;
  second.id = 8;
  second.type = 101;
  second.x = 11.5;
  second.y = -59.5;
  second.z = 12.0;
  check(store.add(second), "a second entity is a second spawn");
  double distance = -1.0;
  // Straight above 7 (half a block up) versus diagonally from 8 (0.71 blocks),
  // so the answer is 7 and the distance it reports is the one it compared with.
  const Entity* close = store.nearest(11.0, -59.0, 12.0, 4.0, &distance);
  check(close != nullptr && close->id == 7, "nearest picks the closer entity");
  check(distance > 0.49 && distance < 0.51, "nearest reports the distance it used");
  check(store.nearest(0.0, 150.0, 0.0, 4.0, &distance) == nullptr,
        "nearest refuses an entity beyond its limit");

  const std::vector<Entity> ordered = store.ordered();
  check(ordered.size() == 2 && ordered[0].id == 7 && ordered[1].id == 8,
        "ordered is by id, and holds both types it was given");
  check(ordered[0].type == 101 && ordered[1].type == 101, "ordered kept each type");

  check(store.remove(7), "removing a held entity reports it");
  check(!store.remove(7), "removing it twice reports nothing");
  check(store.size() == 1, "one entity is left");
}

void check_remove_entities() {
  const auto body = remove_entities_body({4, 9, 132});
  std::vector<int> ids;
  std::string error;
  check(mc::client::decode_remove_entities(body, &ids, &error),
        "Remove Entities decodes");
  check(ids.size() == 3 && ids[0] == 4 && ids[1] == 9 && ids[2] == 132,
        "Remove Entities carries every id");

  // A body whose count promises more ids than the bytes hold is refused: the
  // count is never trusted for a reservation or a loop that reads past the body.
  const std::vector<std::uint8_t> lying{std::uint8_t{0x05}, std::uint8_t{0x01}};
  std::vector<int> none;
  std::string lying_error;
  check(!mc::client::decode_remove_entities(lying, &none, &lying_error),
        "a Remove Entities that promises more ids than it holds is refused");
  check(!lying_error.empty(), "a truncated Remove Entities says why");

  EntityStore store;
  Entity entity;
  entity.id = 4;
  store.add(entity);
  std::vector<int> removed;
  for (int id : ids)
    if (store.remove(id))
      removed.push_back(id);
  check(removed.size() == 1 && removed[0] == 4,
        "only the id the store held counts as a removal");
  check(store.empty(), "the removed entity is gone");
}

void check_sync_decode_and_cost() {
  const auto body = entity_sync_body(42, -1.25, 63.0, 7.75, 12.5f, -3.0f, true);
  EntitySync sync;
  std::string error;
  check(mc::client::decode_entity_sync(body, &sync, &error), "Entity Position Sync decodes");
  check(sync.id == 42, "sync: the id");
  check(sync.x == -1.25 && sync.y == 63.0 && sync.z == 7.75, "sync: the position");
  check(sync.yaw == 12.5f && sync.pitch == -3.0f, "sync: the angles");

  std::vector<std::uint8_t> broken(body.begin(), body.end() - 1);
  EntitySync unused;
  std::string broken_error;
  check(!mc::client::decode_entity_sync(broken, &unused, &broken_error),
        "a truncated sync is refused");

  // A path kind that is not LINEAR carries a payload of a different length: the
  // decoder refuses it rather than reading those bytes as a position.
  Writer other;
  other.varint(42);
  other.varint(1);
  other.f64(0.0);
  const auto other_body = std::move(other).take();
  EntitySync from_other;
  std::string other_error;
  check(!mc::client::decode_entity_sync(other_body, &from_other, &other_error),
        "a non-LINEAR position path is refused");
  check(!other_error.empty(), "a non-LINEAR position path says why");

  // The per-tick cost: one sync per tracked entity per update, so the apply must
  // stay far inside a frame even with a crowded scene.
  EntityStore store;
  for (int i = 0; i < 64; ++i) {
    Entity entity;
    entity.id = i;
    entity.type = 101;
    store.add(entity);
  }
  EntitySync tick;
  const int kApplies = 200000;
  bool every_apply_hit = true;
  const auto started = std::chrono::steady_clock::now();
  for (int i = 0; i < kApplies; ++i) {
    tick.id = i % 64;
    tick.x = static_cast<double>(i % 97);
    every_apply_hit = store.sync_position(tick) && every_apply_hit;
  }
  check(every_apply_hit, "every apply in the loop hit a held id");
  const double us = std::chrono::duration<double, std::micro>(
                        std::chrono::steady_clock::now() - started)
                        .count() /
                    static_cast<double>(kApplies);
  std::printf("apply: %.3f us per position sync over %d applies\n", us, kApplies);
  check(us < 5.0, "applying a sync stays far under a frame's budget");
}

} // namespace

int main() {
  check_add_entity();
  check_store();
  check_remove_entities();
  check_sync_decode_and_cost();
  if (failures != 0) {
    std::fprintf(stderr, "client entities: %d check(s) failed\n", failures);
    return 1;
  }
  std::printf("client entities: all checks passed\n");
  std::printf("  add: id, type, doubles, angle bytes, the uuid skipped by length\n");
  std::printf("  store: spawn, re-pair, sync, remove, nearest, order\n");
  std::printf("  remove: the multi-id form, and a count that outruns its body\n");
  std::printf("  truncation: a cut Add Entity and sync are refused with an error\n");
  return 0;
}
