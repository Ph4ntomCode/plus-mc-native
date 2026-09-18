// SPDX-License-Identifier: GPL-3.0-or-later
//
// Unit tests for fire (Phase 3 milestone G follow-up):
//   * the generated flammability table: `FireBlock.getIgniteOdds` by name, the
//     175 rows in sorted order (so the binary search is sound), and
//     `FireBlock.canBurn`'s waterlogged refusal;
//   * `minecraft:fire` / `minecraft:soul_fire` as names, and `Level.isEmptyBlock`;
//   * `BaseFireBlock.getState` / `FireBlock.getStateForPlacement`: soul fire over
//     a soul-fire base block, the default age-0 state over something burnable or
//     sturdy, and the five connection properties when the block below does
//     neither;
//   * `FireBlock.canSurvive` and `BaseFireBlock.canBePlacedAt`;
//   * `AbstractThrownPotion.onHitBlock`'s douse: `Direction`'s six steps,
//     `fire_douse_positions`' six positions in vanilla's order, and `dowseFire`'s
//     three branches (destroy a fire, unlight a campfire, unlight a candle);
//   * `CampfireBlock.canLight` / `CandleBlock.canLight` / `CandleCakeBlock
//     .canLight` and the `lit=true` they set;
//   * `Entity.remainingFireTicks`: the signed countdown, `getFireImmuneTicks`'s
//     20 for a player and 0 for everything else, `baseTick`'s 1.0 damage every
//     20 ticks (suppressed in lava, cleared when fire-immune),
//     `applyEffectsFromBlocks`' reset, `clearFire`/`extinguishFire`, and
//     `BaseFireBlock.fireIgnite`'s one-tick bump below zero against a player's
//     `nextInt(1, 3)` above it;
//   * `BaseFireBlock.entityInside`: the box walk with its 1e-7 pull-in, the
//     per-block damage (1.0 fire, 2.0 soul fire) and the last block winning.
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "world/chunk.h"
#include "world/container.h"
#include "world/fire.h"
#include "world/fire_table.h"

using namespace mc::world;

static int failures = 0;

#define CHECK(cond)                                                                                \
  do {                                                                                             \
    if (!(cond)) {                                                                                 \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                         \
      ++failures;                                                                                  \
    }                                                                                              \
  } while (0)

#define CHECK_EQ(a, b)                                                                             \
  do {                                                                                             \
    const long long va = static_cast<long long>(a), vb = static_cast<long long>(b);                \
    if (va != vb) {                                                                                \
      std::fprintf(stderr, "FAIL %s:%d: %s == %lld, want %lld\n", __FILE__, __LINE__, #a, va, vb);  \
      ++failures;                                                                                  \
    }                                                                                              \
  } while (0)

#define CHECK_STR(a, b)                                                                            \
  do {                                                                                             \
    const std::string va = (a), vb = (b);                                                          \
    if (va != vb) {                                                                                \
      std::fprintf(stderr, "FAIL %s:%d: %s == \"%s\", want \"%s\"\n", __FILE__, __LINE__, #a,      \
                   va.c_str(), vb.c_str());                                                        \
      ++failures;                                                                                  \
    }                                                                                              \
  } while (0)

namespace {

BlockStateKey block(std::string name, std::string props = {}) {
  return BlockStateKey{std::move(name), std::move(props)};
}

// A FireWorld over a sparse cell map, with `is_sturdy` true for any cell holding
// a block other than air — this server has no collision shapes, so that is the
// same predicate the server passes (see world/fire.h).
struct Cell {
  BlockStateKey state;
  int x, y, z;
};

struct TestWorld {
  std::vector<Cell> cells;

  void put(const char* name, int x, int y, int z, const char* props = "") {
    cells.push_back(Cell{block(name, props), x, y, z});
  }

  FireWorld make() const {
    FireWorld world;
    const auto* cells_ptr = &cells;
    world.get_block = [cells_ptr](int x, int y, int z) {
      for (const Cell& cell : *cells_ptr)
        if (cell.x == x && cell.y == y && cell.z == z)
          return cell.state;
      return block("minecraft:air");
    };
    world.is_sturdy = [cells_ptr](int x, int y, int z) {
      for (const Cell& cell : *cells_ptr)
        if (cell.x == x && cell.y == y && cell.z == z)
          return cell.state.name != "minecraft:air";
      return false;
    };
    return world;
  }
};

void test_names() {
  CHECK(fire_is_soul_base(block("minecraft:soul_sand")));
  CHECK(fire_is_soul_base(block("minecraft:soul_soil")));
  CHECK(!fire_is_soul_base(block("minecraft:sand")));
  CHECK(fire_is_fire(block("minecraft:fire")));
  CHECK(fire_is_fire(block("minecraft:soul_fire")));
  CHECK(!fire_is_fire(block("minecraft:campfire")));
  CHECK(fire_is_air(block("minecraft:air")));
  CHECK(fire_is_air(block("minecraft:cave_air")));
  CHECK(fire_is_air(block("minecraft:void_air")));
  CHECK(!fire_is_air(block("minecraft:stone")));
}

void test_flammability_table() {
  CHECK_EQ(std::size(kFireFlammability), 175u);
  // Sorted by name, which is what makes the binary search valid.
  for (size_t i = 1; i < std::size(kFireFlammability); ++i)
    CHECK(std::string_view(kFireFlammability[i - 1].name) <
          std::string_view(kFireFlammability[i].name));
  // `FireBlock.bootStrap`'s own numbers for a few well-known blocks.
  CHECK_EQ(fire_ignite_odds("minecraft:oak_planks"), 5);
  CHECK_EQ(fire_ignite_odds("minecraft:oak_leaves"), 30);
  CHECK_EQ(fire_ignite_odds("minecraft:allium"), 60);
  CHECK_EQ(fire_ignite_odds("minecraft:coal_block"), 5);
  // Not in the table at all, and a prefix that must not match.
  CHECK_EQ(fire_ignite_odds("minecraft:stone"), 0);
  CHECK_EQ(fire_ignite_odds("minecraft:oak"), 0);
  CHECK_EQ(fire_ignite_odds(""), 0);
  // The burn odds the table carries for the spread that is not modelled.
  CHECK(kFireFlammability[0].burn_odds >= 0);

  CHECK(fire_block_can_burn(block("minecraft:oak_planks")));
  CHECK(fire_block_can_burn(block("minecraft:oak_planks", "waterlogged=false")));
  // `getIgniteOdds` is 0 for a waterlogged state, whatever its block says.
  CHECK(!fire_block_can_burn(block("minecraft:oak_planks", "waterlogged=true")));
  CHECK(!fire_block_can_burn(block("minecraft:stone")));
}

void test_placement_state() {
  // Soul fire over a soul-fire base block, whatever the rest of the world says.
  {
    TestWorld w;
    w.put("minecraft:soul_sand", 0, 63, 0);
    const BlockStateKey state = fire_placement_state(w.make(), 0, 64, 0);
    CHECK(state.name == "minecraft:soul_fire");
    CHECK(state.properties.empty());
  }
  // Something burnable below: the default age-0 state with no faces connected,
  // even though nothing around it burns.
  {
    TestWorld w;
    w.put("minecraft:oak_planks", 0, 63, 0);
    const BlockStateKey state = fire_placement_state(w.make(), 0, 64, 0);
    CHECK(state.name == "minecraft:fire");
    CHECK_STR(block_property(state.properties, "age"), "0");
    for (const char* face : {"up", "north", "south", "west", "east"})
      CHECK_STR(block_property(state.properties, face), "false");
  }
  // A sturdy (non-flammable) floor does the same: `canBurn || isSturdy`.
  {
    TestWorld w;
    w.put("minecraft:stone", 0, 63, 0);
    const BlockStateKey state = fire_placement_state(w.make(), 0, 64, 0);
    CHECK(state.name == "minecraft:fire");
    CHECK_STR(block_property(state.properties, "up"), "false");
  }
  // Neither: the five connection properties answer whether that neighbour burns.
  {
    TestWorld w;
    w.put("minecraft:oak_planks", 1, 64, 0);  // east
    w.put("minecraft:oak_planks", 0, 64, 1);  // south
    w.put("minecraft:oak_planks", 0, 65, 0);  // up
    const BlockStateKey state = fire_placement_state(w.make(), 0, 64, 0);
    CHECK(state.name == "minecraft:fire");
    CHECK_STR(block_property(state.properties, "up"), "true");
    CHECK_STR(block_property(state.properties, "east"), "true");
    CHECK_STR(block_property(state.properties, "south"), "true");
    CHECK_STR(block_property(state.properties, "north"), "false");
    CHECK_STR(block_property(state.properties, "west"), "false");
  }
}

void test_survival_and_placement_check() {
  {
    TestWorld w;
    w.put("minecraft:stone", 0, 63, 0);
    CHECK(fire_can_survive(w.make(), 0, 64, 0));
  }
  {
    // Nothing below, but a burning neighbour is enough (`isValidFireLocation`).
    TestWorld w;
    w.put("minecraft:oak_planks", -1, 64, 0);
    CHECK(fire_can_survive(w.make(), 0, 64, 0));
  }
  {
    // Soul fire only wants its base block below.
    TestWorld w;
    w.put("minecraft:soul_soil", 0, 63, 0);
    CHECK(fire_can_survive(w.make(), 0, 64, 0));
  }
  {
    TestWorld w;
    CHECK(!fire_can_survive(w.make(), 0, 64, 0));
    // ...and an empty FireWorld (no get_block at all) can survive nowhere.
    CHECK(!fire_can_survive(FireWorld{}, 0, 64, 0));
  }
  {
    TestWorld w;
    w.put("minecraft:stone", 0, 63, 0);
    const FireWorld world = w.make();
    CHECK(fire_can_be_placed_at(world, 0, 64, 0)); // air above, survives
    w.put("minecraft:oak_planks", 0, 64, 0);       // now occupied
    const FireWorld occupied = w.make();
    CHECK(!fire_can_be_placed_at(occupied, 0, 64, 0));
    CHECK(!fire_can_be_placed_at(FireWorld{}, 0, 64, 0));
  }
}

void test_douse_geometry() {
  // `Direction`'s ordinals as the wire numbers them.
  static const int kExpected[6][3] = {{0, -1, 0}, {0, 1, 0}, {0, 0, -1},
                                      {0, 0, 1},  {-1, 0, 0}, {1, 0, 0}};
  for (int face = 0; face < 6; ++face) {
    int dx = 99, dy = 99, dz = 99;
    block_face_step(face, &dx, &dy, &dz);
    CHECK_EQ(dx, kExpected[face][0]);
    CHECK_EQ(dy, kExpected[face][1]);
    CHECK_EQ(dz, kExpected[face][2]);
  }
  // A bottle that broke on the *up* face of (10, 64, 20): the cell it was in is
  // (10, 65, 20), the block it hit is (10, 64, 20), then that cell's four
  // horizontals in `Direction.Plane.HORIZONTAL`'s own order (north, east,
  // south, west).
  const std::vector<FireBlockPos> positions = fire_douse_positions(10, 64, 20, 1);
  CHECK_EQ(positions.size(), 6u);
  const int expected[6][3] = {{10, 65, 20}, {10, 64, 20}, {10, 65, 19},
                              {11, 65, 20}, {10, 65, 21}, {9, 65, 20}};
  for (size_t i = 0; i < positions.size(); ++i) {
    CHECK_EQ(positions[i].x, expected[i][0]);
    CHECK_EQ(positions[i].y, expected[i][1]);
    CHECK_EQ(positions[i].z, expected[i][2]);
  }
  // A sideways hit: face 3 is south (+z), so the cell the bottle was in is the
  // one *past* the block it hit.
  const std::vector<FireBlockPos> south = fire_douse_positions(0, 5, 0, 3);
  CHECK_EQ(south[0].x, 0);
  CHECK_EQ(south[0].y, 5);
  CHECK_EQ(south[0].z, 1);
}

void test_douse_kinds() {
  // `dowseFire`'s order of tests: fire, then a lit campfire, then a lit candle.
  CHECK(fire_douse_kind(block("minecraft:fire")) == DouseKind::kFire);
  CHECK(fire_douse_kind(block("minecraft:soul_fire")) == DouseKind::kFire);
  CHECK(fire_douse_kind(block("minecraft:campfire", "facing=north,lit=true")) ==
        DouseKind::kCampfire);
  CHECK(fire_douse_kind(block("minecraft:soul_campfire", "lit=true")) == DouseKind::kCampfire);
  // An unlit campfire is *not* a douse: `CampfireBlock.isLitCampfire`.
  CHECK(fire_douse_kind(block("minecraft:campfire", "facing=north,lit=false")) ==
        DouseKind::kNone);
  CHECK(fire_douse_kind(block("minecraft:candle", "candles=1,lit=true")) == DouseKind::kCandle);
  CHECK(fire_douse_kind(block("minecraft:white_candle_cake", "lit=true")) == DouseKind::kCandle);
  CHECK(fire_douse_kind(block("minecraft:candle", "candles=1,lit=false")) == DouseKind::kNone);
  CHECK(fire_douse_kind(block("minecraft:stone")) == DouseKind::kNone);
  // A *cake* named `_candle_cake` but unlit is nothing, and a plain cake is not
  // a candle at all.
  CHECK(fire_douse_kind(block("minecraft:white_candle_cake", "lit=false")) == DouseKind::kNone);
  CHECK(fire_douse_kind(block("minecraft:cake", "bites=0")) == DouseKind::kNone);

  // `state.setValue(LIT, false)` keeps every other property.
  const BlockStateKey doused =
      fire_doused_state(block("minecraft:campfire",
                              "facing=north,lit=true,signal_fire=false,waterlogged=false"));
  CHECK(doused.name == "minecraft:campfire");
  CHECK_STR(block_property(doused.properties, "lit"), "false");
  CHECK_STR(block_property(doused.properties, "facing"), "north");
  CHECK_STR(block_property(doused.properties, "signal_fire"), "false");
  CHECK_STR(block_property(doused.properties, "waterlogged"), "false");
}

void test_can_light() {
  CHECK(fire_can_light(block("minecraft:campfire", "facing=north,lit=false,waterlogged=false")));
  // A waterlogged campfire cannot be lit (CampfireBlock.canLight).
  CHECK(!fire_can_light(block("minecraft:campfire", "facing=north,lit=false,waterlogged=true")));
  CHECK(!fire_can_light(block("minecraft:campfire", "facing=north,lit=true,waterlogged=false")));
  CHECK(fire_can_light(block("minecraft:candle", "candles=3,lit=false,waterlogged=false")));
  CHECK(!fire_can_light(block("minecraft:candle", "candles=3,lit=false,waterlogged=true")));
  CHECK(fire_can_light(block("minecraft:white_candle_cake", "lit=false")));
  CHECK(!fire_can_light(block("minecraft:white_candle_cake", "lit=true")));
  CHECK(!fire_can_light(block("minecraft:stone")));

  const BlockStateKey lit = fire_lit_state(block("minecraft:campfire", "facing=west,lit=false"));
  CHECK_STR(block_property(lit.properties, "lit"), "true");
  CHECK_STR(block_property(lit.properties, "facing"), "west");
}

void test_burning_countdown() {
  Burning b;
  CHECK_EQ(b.remaining_ticks, 0);
  CHECK(!b.on_fire());
  b.ignite_seconds(kFireSecondsOnFire);
  CHECK_EQ(b.remaining_ticks, 160);
  CHECK(b.on_fire());
  // `igniteForTicks` only ever raises.
  b.ignite_ticks(40);
  CHECK_EQ(b.remaining_ticks, 160);
  b.ignite_ticks(400);
  CHECK_EQ(b.remaining_ticks, 400);

  // `baseTick`: 400 % 20 == 0, so this tick is the 1.0 `on_fire` one.
  CHECK(b.tick(false));
  CHECK_EQ(b.remaining_ticks, 399);
  CHECK(!b.tick(false));
  CHECK_EQ(b.remaining_ticks, 398);
  // In lava the countdown still falls; only the damage is suppressed.
  {
    Burning lava;
    lava.ignite_ticks(20);
    CHECK(!lava.tick(false, /*in_lava=*/true));
    CHECK_EQ(lava.remaining_ticks, 19);
  }
  // A fire-immune entity clears instead of counting down.
  {
    Burning immune;
    immune.ignite_ticks(100);
    CHECK(!immune.tick(/*fire_immune=*/true));
    CHECK_EQ(immune.remaining_ticks, 0);
  }

  // `clearFire` keeps a negative countdown; a positive one goes to zero.
  {
    Burning clearing;
    clearing.remaining_ticks = -7;
    clearing.clear();
    CHECK_EQ(clearing.remaining_ticks, -7);
    clearing.remaining_ticks = 7;
    clearing.clear();
    CHECK_EQ(clearing.remaining_ticks, 0);
  }

  // A player idles at `-getFireImmuneTicks()`; a mob at 0.
  {
    Burning player = player_burning();
    CHECK_EQ(player.immune_ticks, kPlayerFireImmuneTicks);
    CHECK_EQ(player.remaining_ticks, 0);
    player.reset_if_not_burning(false);
    CHECK_EQ(player.remaining_ticks, -20);
    // ...unless this tick's block pass ignited it.
    player.reset_if_not_burning(true);
    CHECK_EQ(player.remaining_ticks, -20);
  }
  {
    Burning mob;
    CHECK_EQ(mob.immune_ticks, 0);
    mob.reset_if_not_burning(false);
    CHECK_EQ(mob.remaining_ticks, 0);
  }
}

void test_fire_ignite() {
  // A player standing in fire: the first tick only nudges the countdown from
  // -20 to -19, and it takes all twenty of them to reach zero and catch.
  {
    Burning b = player_burning();
    b.reset_if_not_burning(false);
    for (int i = 0; i < 19; ++i) {
      CHECK(fire_ignite(b, /*fire_immune=*/false, /*is_player=*/true, 1));
      CHECK_EQ(b.remaining_ticks, -20 + (i + 1));
      CHECK(!b.on_fire());
    }
    CHECK(fire_ignite(b, false, true, 1));
    CHECK_EQ(b.remaining_ticks, 160);
    CHECK(b.on_fire());
  }
  // A player *already* at or above zero has `nextInt(1, 3)` added: the draw's
  // value moves the countdown, then the eight-second ignite lands either way.
  {
    Burning b = player_burning();
    b.remaining_ticks = 0;
    CHECK(fire_ignite(b, false, true, 2));
    CHECK_EQ(b.remaining_ticks, 160);
  }
  // A mob has no grace period: idling at 0, the first tick catches and ignites
  // for the full eight seconds.
  {
    Burning b;
    CHECK(fire_ignite(b, /*fire_immune=*/false, /*is_player=*/false, 0));
    CHECK_EQ(b.remaining_ticks, 160);
  }
  // A fire-immune entity is untouched and reports no ignition.
  {
    Burning b;
    b.remaining_ticks = -5;
    CHECK(!fire_ignite(b, /*fire_immune=*/true, true, 2));
    CHECK_EQ(b.remaining_ticks, -5);
  }
}

void test_entity_inside() {
  {
    TestWorld w;
    w.put("minecraft:fire", 0, 64, 0, "age=0");
    const FireWorld world = w.make();
    float damage = -1.0f;
    // A player's box standing in the cell.
    CHECK(fire_entity_inside(world, -0.3, 64.0, -0.3, 0.3, 65.8, 0.3, &damage));
    CHECK_EQ(damage, 1.0f);
    // Soul fire is worth 2.0.
    TestWorld soul;
    soul.put("minecraft:soul_fire", 0, 64, 0);
    float soul_damage = -1.0f;
    CHECK(fire_entity_inside(soul.make(), -0.3, 64.0, -0.3, 0.3, 65.8, 0.3, &soul_damage));
    CHECK_EQ(soul_damage, 2.0f);
    // The "last block wins" rule: a box spanning fire then soul fire reports 2.0.
    TestWorld both;
    both.put("minecraft:fire", 0, 63, 0);
    both.put("minecraft:soul_fire", 0, 64, 0);
    float top = -1.0f;
    CHECK(fire_entity_inside(both.make(), -0.3, 63.0, -0.3, 0.3, 65.0, 0.3, &top));
    CHECK_EQ(top, 2.0f);
  }
  {
    // A box resting *exactly* on the fire cell's boundary does not reach into
    // it: `BlockPos.containing(box.max - 1.0E-7)`.
    TestWorld w;
    w.put("minecraft:fire", 0, 64, 0);
    float damage = 0.0f;
    CHECK(!fire_entity_inside(w.make(), -0.3, 63.0, -0.3, 0.3, 64.0, 0.3, &damage));
    // ...and a box one cell over never sees it.
    CHECK(!fire_entity_inside(w.make(), -0.3, 64.0, 5.0, 0.3, 65.8, 5.6, &damage));
  }
  {
    // An empty FireWorld has no blocks at all.
    float damage = 0.0f;
    CHECK(!fire_entity_inside(FireWorld{}, -0.3, 64.0, -0.3, 0.3, 65.8, 0.3, &damage));
    // A non-fire block is not fire.
    TestWorld w;
    w.put("minecraft:stone", 0, 64, 0);
    CHECK(!fire_entity_inside(w.make(), -0.3, 64.0, -0.3, 0.3, 65.8, 0.3, &damage));
  }
}

// A `with_property` sanity check, since `fire_doused_state` and `fire_lit_state`
// are built on it and a key-sorted result is what makes the state look up.
void test_property_helper() {
  const std::string props = with_property("facing=north,lit=true", "lit", "false");
  CHECK_STR(block_property(props, "lit"), "false");
  CHECK_STR(block_property(props, "facing"), "north");
}

} // namespace

int main() {
  test_names();
  test_flammability_table();
  test_placement_state();
  test_survival_and_placement_check();
  test_douse_geometry();
  test_douse_kinds();
  test_can_light();
  test_burning_countdown();
  test_fire_ignite();
  test_entity_inside();
  test_property_helper();
  if (failures != 0) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  std::printf("fire: all checks passed\n");
  return 0;
}
