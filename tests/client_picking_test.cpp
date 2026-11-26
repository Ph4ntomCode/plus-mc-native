// SPDX-License-Identifier: GPL-3.0-or-later
//
// Phase 14C, block interaction: the crosshair's pick and the cell writes a block
// update applies. No window, no server and no SDL — a synthetic store is enough
// to pin
//
//   * the pick: the face the ray enters through (the wire's Direction ordinal a
//     dig/place packet carries), the block-local cursor a placement needs, the
//     reach limit and a ray that crosses a chunk seam;
//   * the store's write path: a cell changes, the same state twice is a no-op, a
//     state the palette does not carry is appended, and a cell in a column the
//     client does not hold is refused;
//   * the placement cell: clicked block plus the face's normal.
//
// The registry ids are the real block-state table's, the same ones the wire
// carries. The last check measures the pick's cost, because it runs on every
// click.

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "chunk_store.h"
#include "picking.h"
#include "world/registry.h"

namespace {

using mc::client::BlockPick;
using mc::client::ChunkStore;

int failures = 0;

void check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", message);
    ++failures;
  }
}

std::int32_t state_id(const char* name) {
  const auto id = mc::world::full_block_states().lookup(mc::world::BlockStateKey{name, ""});
  if (!id) {
    std::fprintf(stderr, "FAIL: the block-state table has no %s\n", name);
    ++failures;
    return 0;
  }
  return *id;
}

// A column at (cx, cz) with one section at world y 0..15, air everywhere except
// `stone`, which holds world cells.
mc::client::DecodedChunk column(int cx, int cz,
                                const std::vector<std::array<int, 3>>& stone) {
  mc::client::DecodedChunk chunk;
  chunk.x = cx;
  chunk.z = cz;
  chunk.min_section_y = 0;
  mc::client::DecodedSection section;
  section.y = 0;
  section.palette = {state_id("minecraft:air"), state_id("minecraft:stone")};
  section.cells.assign(mc::client::kCellsPerSection, 0);
  for (const auto& cell : stone) {
    const int lx = cell[0] & 15;
    const int ly = cell[1] & 15;
    const int lz = cell[2] & 15;
    section.cells[static_cast<std::size_t>((ly * 16 + lz) * 16 + lx)] = 1;
  }
  section.block_count = static_cast<int>(stone.size());
  chunk.sections.push_back(section);
  return chunk;
}

void check_pick() {
  ChunkStore store;
  // A floor block under the eye, a wall three and a half blocks to the south, a
  // block in the next column to the east, and one far away for the reach test.
  store.insert(column(0, 0, {{8, 4, 8}, {8, 4, 12}}));
  store.insert(column(1, 0, {{16, 4, 8}}));
  store.insert(column(0, 1, {{10, 4, 14}}));

  // Straight down from the eye at feet + 1.62.
  BlockPick down = mc::client::pick_block(store, 8.5, 5.62, 8.5, 0.0f, 90.0f);
  check(down.hit, "a ray straight down finds the block under the eye");
  check(down.x == 8 && down.y == 4 && down.z == 8, "the pick names the block below");
  check(down.face == 1, "entering from above is the UP face (1)");
  check(down.distance > 0.6 && down.distance < 0.63, "the distance is the 0.62 to the top face");
  check(down.cursor[0] > 0.49 && down.cursor[0] < 0.51, "the cursor keeps the x it entered at");
  check(down.cursor[1] > 0.99 && down.cursor[1] <= 1.0, "the cursor sits on the top face");

  // Looking south at the wall: yaw 0 is +Z.
  BlockPick south = mc::client::pick_block(store, 8.5, 4.5, 8.5, 0.0f, 0.0f);
  check(south.hit && south.x == 8 && south.y == 4 && south.z == 12,
        "a level ray at yaw 0 reaches the block to the +Z");
  check(south.face == 2, "entering from the north side is the NORTH face (2)");
  check(south.cursor[2] < 0.001, "the cursor sits on the face the ray crossed");

  // Looking east at the block in the next column: yaw -90 is +X.
  BlockPick east = mc::client::pick_block(store, 8.5, 4.5, 8.5, -90.0f, 0.0f, 10.0);
  check(east.hit && east.x == 16 && east.z == 8, "a pick crosses a chunk seam");
  check(east.face == 4, "entering from the west side is the WEST face (4)");

  // Looking up: nothing above the eye.
  const BlockPick up = mc::client::pick_block(store, 8.5, 5.62, 8.5, 0.0f, -90.0f);
  check(!up.hit, "a ray into the sky finds nothing");

  // Reach: the block at (10, 4, 30) is 21.5 blocks south, in its own lane so the
  // near wall cannot answer for it, and in the next column along z so it is a
  // real cell rather than a local coordinate wrapped into 0..15.
  const BlockPick far = mc::client::pick_block(store, 10.5, 4.5, 8.5, 0.0f, 0.0f, 5.5);
  check(!far.hit, "a block past the reach is not picked");
  const BlockPick reached = mc::client::pick_block(store, 10.5, 4.5, 8.5, 0.0f, 0.0f, 30.0);
  check(reached.hit && reached.z == 30, "the same ray reaches it with a longer reach");

  // The placement cell is the clicked block plus the face's normal.
  const int expected[6][3] = {{8, 3, 8}, {8, 5, 8}, {8, 4, 7}, {8, 4, 9}, {7, 4, 8}, {9, 4, 8}};
  for (int face = 0; face < 6; ++face) {
    BlockPick pick;
    pick.hit = true;
    pick.x = 8;
    pick.y = 4;
    pick.z = 8;
    pick.face = face;
    int x = 0, y = 0, z = 0;
    check(mc::client::placement_cell(pick, &x, &y, &z), "every face has a placement cell");
    check(x == expected[face][0] && y == expected[face][1] && z == expected[face][2],
          "the placement cell is the clicked block plus the face normal");
  }
}

void check_store_writes() {
  ChunkStore store;
  store.insert(column(0, 0, {{8, 4, 8}}));
  const std::int32_t air = 0;
  const std::int32_t stone = state_id("minecraft:stone");
  const std::int32_t dirt = state_id("minecraft:dirt");
  check(store.id_at(8, 4, 8) == stone, "the hand-built column starts as stone");

  check(store.set_state(8, 4, 8, air), "a block update changes the cell");
  check(store.id_at(8, 4, 8) == air, "the cell reads back as the new state");
  check(!store.set_state(8, 4, 8, air), "the same state twice is not a change");

  // A state the section's palette does not carry is appended, and the other
  // cells keep their own ids.
  check(store.set_state(9, 4, 8, dirt), "an unseen state can be written");
  check(store.id_at(9, 4, 8) == dirt, "the appended palette entry resolves");
  check(store.id_at(8, 4, 8) == air, "a neighbouring cell keeps its state");
  check(store.set_state(9, 4, 8, air) && store.id_at(9, 4, 8) == air,
        "the appended entry is reusable in both directions");

  // A cell the client cannot resolve is refused rather than invented.
  check(!store.set_state(100, 4, 8, stone), "a write outside the held column is refused");
  check(!store.set_state(8, 40, 8, stone), "a write outside the held section is refused");
  check(store.id_at(100, 4, 8) == -1, "the refused cell still reads as not held");
}

void check_pick_cost() {
  ChunkStore store;
  store.insert(column(0, 0, {{8, 4, 8}, {8, 4, 12}}));
  constexpr int kCasts = 20000;
  const auto start = std::chrono::steady_clock::now();
  int hits = 0;
  for (int i = 0; i < kCasts; ++i) {
    const double yaw = static_cast<double>(i % 360);
    if (mc::client::pick_block(store, 8.5, 4.5, 8.5, static_cast<float>(yaw), 0.0f).hit)
      ++hits;
  }
  const double us =
      std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start)
          .count() /
      kCasts;
  std::printf("picks: %.2f us per cast over %d casts (%d hit)\n", us, kCasts, hits);
  check(us < 50.0, "a pick stays far under a frame's budget");
}

} // namespace

int main() {
  check_pick();
  check_store_writes();
  check_pick_cost();
  if (failures != 0) {
    std::fprintf(stderr, "client picking: %d check(s) failed\n", failures);
    return 1;
  }
  std::printf("client picking: all checks passed\n");
  std::printf("  pick: faces, cursor, reach, a chunk seam, the sky\n");
  std::printf("  store: a cell write, a no-op, an appended palette entry, refused cells\n");
  std::printf("  placement: clicked block plus the face normal\n");
  return 0;
}
