// SPDX-License-Identifier: GPL-3.0-or-later
// The engine-side validation behind the ABI's inventory and entity-damage
// writes. Every error code that can be decided without a live player or entity
// is pinned here: the output struct, the slot range, the count range, the item
// lookup, the entity id and the damage amount. The live half — armour/offhand
// and open-menu mapping, a non-living entity and the invulnerability window —
// is tests/plugin_test.py D4b/D5b/D7.
#include "server/session.h"

#include <climits>
#include <cstdio>
#include <limits>
#include <string>

namespace {
int failures = 0;

void check(bool ok, const char* what) {
  if (ok)
    return;
  ++failures;
  std::printf("FAIL: %s\n", what);
}

void expect_inventory(mc::server::InventoryResult got, mc::server::InventoryResult want,
                      const char* what) {
  if (got == want)
    return;
  ++failures;
  std::printf("FAIL: %s (got %d, want %d)\n", what, static_cast<int>(got),
              static_cast<int>(want));
}

void expect_entity(mc::server::EntityResult got, mc::server::EntityResult want, const char* what) {
  if (got == want)
    return;
  ++failures;
  std::printf("FAIL: %s (got %d, want %d)\n", what, static_cast<int>(got),
              static_cast<int>(want));
}
} // namespace

int main() {
  using mc::server::EntityResult;
  using mc::server::InventoryResult;
  using mc::server::PluginItem;

  const std::string nobody = "NoSuchPlayer";
  PluginItem item{};

  // ---- inventory_get ------------------------------------------------------
  // The output struct and the slot are validated before the player lookup, so
  // these answers do not need a live player.
  expect_inventory(mc::server::plugin_inventory_get(nobody, 0, nullptr),
                   InventoryResult::OutOfRange, "get: null output");
  for (int slot : {-1, 41, INT_MIN, INT_MAX})
    expect_inventory(mc::server::plugin_inventory_get(nobody, slot, &item),
                     InventoryResult::OutOfRange, "get: slot outside 0..40");
  // Every player-inventory slot is accepted; with no player it answers -1
  // rather than -2, which is the difference between "bad slot" and "no such
  // player".
  for (int slot = 0; slot < 41; ++slot)
    expect_inventory(mc::server::plugin_inventory_get(nobody, slot, &item),
                     InventoryResult::NoPlayer, "get: valid slot without a player");

  // ---- inventory_set ------------------------------------------------------
  for (int slot : {-1, 41, INT_MIN, INT_MAX})
    expect_inventory(mc::server::plugin_inventory_set(nobody, slot, "minecraft:stone", 1),
                     InventoryResult::OutOfRange, "set: slot outside 0..40");
  for (int count : {-1, INT_MIN})
    expect_inventory(mc::server::plugin_inventory_set(nobody, 0, "minecraft:stone", count),
                     InventoryResult::OutOfRange, "set: negative count");
  expect_inventory(mc::server::plugin_inventory_set(nobody, 0, "minecraft:no_such_item", 1),
                   InventoryResult::UnknownItem, "set: unknown item");
  expect_inventory(mc::server::plugin_inventory_set(nobody, 0, "minecraft:air", 1),
                   InventoryResult::UnknownItem, "set: air is not a real stack");
  expect_inventory(mc::server::plugin_inventory_set(nobody, 0, "minecraft:stone", 65),
                   InventoryResult::OutOfRange, "set: stone above 64");
  expect_inventory(mc::server::plugin_inventory_set(nobody, 0, "minecraft:stone", 64),
                   InventoryResult::NoPlayer, "set: stone at 64");
  expect_inventory(mc::server::plugin_inventory_set(nobody, 0, "minecraft:stone", 0),
                   InventoryResult::NoPlayer, "set: count 0 clears");
  expect_inventory(mc::server::plugin_inventory_set(nobody, 0, "minecraft:no_such_item", 0),
                   InventoryResult::NoPlayer, "set: count 0 ignores the item name");
  expect_inventory(mc::server::plugin_inventory_set(nobody, 0, "minecraft:ender_pearl", 16),
                   InventoryResult::NoPlayer, "set: ender pearl at its own cap");
  expect_inventory(mc::server::plugin_inventory_set(nobody, 0, "minecraft:ender_pearl", 17),
                   InventoryResult::OutOfRange, "set: ender pearl above 16");
  expect_inventory(mc::server::plugin_inventory_set(nobody, 0, "minecraft:diamond_pickaxe", 1),
                   InventoryResult::NoPlayer, "set: unstackable tool at 1");
  expect_inventory(mc::server::plugin_inventory_set(nobody, 0, "minecraft:diamond_pickaxe", 2),
                   InventoryResult::OutOfRange, "set: unstackable tool at 2");
  for (int slot = 0; slot < 41; ++slot)
    expect_inventory(mc::server::plugin_inventory_set(nobody, slot, "minecraft:stone", 1),
                     InventoryResult::NoPlayer, "set: valid slot without a player");

  // ---- entity_damage ------------------------------------------------------
  for (int id : {0, -1, INT_MIN})
    expect_entity(mc::server::plugin_entity_damage(id, 1.0f), EntityResult::Invalid,
                  "damage: non-positive entity id");
  const float nan = std::numeric_limits<float>::quiet_NaN();
  const float inf = std::numeric_limits<float>::infinity();
  for (float amount : {0.0f, -0.0f, -1.0f, std::numeric_limits<float>::lowest(), nan, inf, -inf})
    expect_entity(mc::server::plugin_entity_damage(1, amount), EntityResult::Invalid,
                  "damage: non-positive or non-finite amount");
  // A positive finite amount passes validation and then finds no entity. The
  // smallest positive float and the largest finite float are both accepted
  // inputs; only the registry lookup fails.
  expect_entity(mc::server::plugin_entity_damage(1, std::numeric_limits<float>::denorm_min()),
                EntityResult::NotFound, "damage: smallest positive amount");
  expect_entity(mc::server::plugin_entity_damage(1, std::numeric_limits<float>::max()),
                EntityResult::NotFound, "damage: largest finite amount");
  expect_entity(mc::server::plugin_entity_damage(999999, 1.0f), EntityResult::NotFound,
                "damage: unknown entity");
  expect_entity(mc::server::plugin_entity_damage(INT_MAX, 1.0f), EntityResult::NotFound,
                "damage: maximum entity id");

  if (failures == 0) {
    std::printf("PASS: inventory slots 0..40 and -1/41, counts 0/1/64/65, "
                "unknown and air items, and entity damage id/amount validation\n");
    return 0;
  }
  std::printf("%d plugin write contract check(s) failed\n", failures);
  return 1;
}
