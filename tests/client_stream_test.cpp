// SPDX-License-Identifier: GPL-3.0-or-later
//
// Phase 14B step 5: the streaming world's two pure halves. No window, no
// server and no SDL — a synthetic store and two solid columns are enough to pin
//
//   * the chunk store: insert/replace, the mesher's column order, the world-cell
//     lookup, and prune (the only thing that removes a column, because the
//     server never sends a forget packet for one it dropped);
//   * incremental meshing: a column's border faces change when its neighbour
//     arrives or leaves, a dirty mark rebuilds exactly those columns, and the
//     cached mesh equals a from-scratch mesh of the same store — including a
//     deliberate negative case, where a missed dirty mark is caught.
//
// The registry ids are the real block-state table's, the same ones the wire
// carries.

#include <cstdint>
#include <cstdio>
#include <utility>
#include <vector>

#include "chunk_mesh.h"
#include "chunk_store.h"
#include "world/registry.h"

namespace {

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

// A column of solid stone in one section at world y 0..15. Every face inside it
// is culled, so the only quads are the ones on its six column/section borders —
// which is exactly what the neighbour tests count.
mc::client::DecodedChunk solid_column(int cx, int cz) {
  mc::client::DecodedChunk chunk;
  chunk.x = cx;
  chunk.z = cz;
  chunk.min_section_y = 0;
  mc::client::DecodedSection section;
  section.y = 0;
  section.palette = {state_id("minecraft:stone")};
  section.cells.assign(mc::client::kCellsPerSection, 0);
  section.block_count = mc::client::kCellsPerSection;
  chunk.sections.push_back(section);
  return chunk;
}

mc::client::BlockAtlas test_atlas() {
  mc::client::BlockAtlas atlas;
  // The mesher only asks for tile names; a real atlas carries the images.
  for (const char* name : {"block/stone", "block/dirt", "block/grass_block_top",
                           "block/grass_block_side", "block/grass_block",
                           "block/oak_log", "block/oak_log_top", "block/water_still"})
    atlas.tiles.push_back(mc::client::AtlasTile{"", name});
  return atlas;
}

// True when the quad's four corners all lie on the world plane x == plane.
bool on_x_plane(const mc::client::MeshQuad& quad, float plane) {
  for (int i = 0; i < 4; ++i)
    if (quad.corner[i][0] != plane)
      return false;
  return true;
}

void check_store() {
  mc::client::ChunkStore store;
  check(store.insert(solid_column(1, 0)), "a new column reports itself as new");
  check(store.insert(solid_column(0, 2)), "a second column inserts");
  check(!store.insert(solid_column(1, 0)), "resending a column replaces, not inserts");
  check(store.size() == 2, "the store holds two columns after a resend");
  check(store.keys().size() == 2 && store.keys()[0] == std::make_pair(0, 2) &&
            store.keys()[1] == std::make_pair(1, 0),
        "columns come out in x-then-z order regardless of insertion order");
  const std::int32_t stone = state_id("minecraft:stone");
  // Column (1, 0) holds world cells x 16..31; (0, 2) is the other held column.
  check(store.id_at(19, 5, 4) == stone, "a held cell resolves to its palette id");
  check(store.id_at(3, 5, 4) == -1, "a cell in a column that is not held is air");
  check(store.id_at(19, 16, 4) == -1, "a cell above the held section is air");

  const auto dropped = store.prune(1, 0, 0);
  check(dropped.size() == 1 && dropped[0] == std::make_pair(0, 2),
        "prune drops exactly the out-of-radius column, in column order");
  check(store.size() == 1 && store.find(0, 2) == nullptr && store.find(1, 0) != nullptr,
        "prune leaves the centre column held");
  check(store.prune(1, 0, 0).empty(), "a second prune of the same radius drops nothing");

  // A section the server sends as one palette entry has no cell buffer, and a
  // block update into it (a block placed in open air) is the first thing that
  // needs one. The store materialises it instead of dropping the update.
  mc::client::DecodedChunk sky = solid_column(4, 0);
  sky.sections[0].palette = {0};
  sky.sections[0].cells.clear();
  sky.sections[0].block_count = 0;
  store.insert(std::move(sky));
  check(store.id_at(4 * 16 + 3, 5, 3) == 0, "a uniform section reads as its one palette id");
  check(store.set_state(4 * 16 + 3, 5, 3, stone),
        "a block update into a uniform section materialises its cells");
  check(store.id_at(4 * 16 + 3, 5, 3) == stone, "the materialised cell holds the new state");
  check(store.id_at(4 * 16 + 4, 5, 3) == 0, "the rest of the section stays at its old id");
  store.clear();
  check(store.empty() && store.keys().empty(), "clear empties the store and its order");
}

void check_meshing() {
  const mc::client::BlockAtlas atlas = test_atlas();
  mc::client::ChunkStore store;
  store.insert(solid_column(0, 0));

  mc::client::StreamingMesh mesh(atlas);
  std::vector<std::pair<int, int>> dirty{{0, 0}};
  check(mesh.update(store, &dirty) == 1, "one column is meshed");
  check(dirty.empty(), "the dirty list is consumed");
  check(mesh.quads() == 6 * 256, "a lone solid column draws its six borders (6 x 256 faces)");
  check(mesh.matches_rebuild(store), "the first column matches a from-scratch mesh");

  // Insert the east neighbour. The seam's 256 faces on each side must vanish,
  // and the column that was already meshed must be the one that changed.
  store.insert(solid_column(1, 0));
  dirty = {{1, 0}, {0, 0}};
  check(mesh.update(store, &dirty) == 2, "the arrival remeshes both sides of the seam");
  check(mesh.quads() == 2 * 5 * 256,
        "a shared seam is culled on both columns (5 x 256 each)");
  bool seam_drawn = false;
  for (const auto* batch : mesh.batches())
    for (const auto& quad : *batch)
      seam_drawn = seam_drawn || on_x_plane(quad, 16.0f);
  check(!seam_drawn, "no quad is left on the shared x = 16 plane");
  check(mesh.matches_rebuild(store), "the incremental mesh equals a full rebuild");

  // A budget of one column per update leaves the rest for the next frame.
  store.insert(solid_column(-1, 0));
  dirty = {{-1, 0}, {0, 0}};
  check(mesh.update(store, &dirty, 1) == 1, "a one-column budget meshes one column");
  check(dirty.size() == 1, "the unmeshed column stays dirty");
  check(!mesh.matches_rebuild(store), "an unmeshed arrival is visible as a missing column");
  check(mesh.update(store, &dirty, 1) == 1 && dirty.empty(), "the next update finishes it");
  check(mesh.matches_rebuild(store), "the budgeted mesh equals a full rebuild");

  // A missed dirty mark is caught by the rebuild comparison: inserting a third
  // column without invalidating its neighbour leaves a stale open seam.
  store.insert(solid_column(1, -1));
  dirty = {{1, -1}};
  mesh.update(store, &dirty);
  check(!mesh.matches_rebuild(store),
        "a column meshed without its changed neighbour differs from a full rebuild");
  dirty = {{1, -1}, {1, 0}, {0, 0}};
  mesh.update(store, &dirty);
  check(mesh.matches_rebuild(store), "remeshing the neighbours restores the invariant");

  // Prune is the only removal path, and the mesh follows it.
  const auto dropped = store.prune(0, 0, 0);
  check(dropped.size() == 3, "pruning to radius 0 drops the three neighbours");
  dirty.clear();
  mesh.update(store, &dirty);
  check(mesh.columns() == 1 && mesh.quads() == 6 * 256,
        "the pruned columns' quads are gone and the centre draws its borders again");
  check(mesh.matches_rebuild(store), "the post-prune mesh equals a full rebuild");
}

// A column with one row of stone under fifteen rows of air, so the stone's top
// face looks into a cell whose light the packet actually carries. `sky` fills
// the section's sky-light array with the given nibble.
void check_light_and_texture() {
  const mc::client::BlockAtlas atlas = test_atlas();
  const auto column = [](std::uint8_t sky) {
    mc::client::DecodedChunk chunk;
    chunk.x = 0;
    chunk.z = 0;
    chunk.min_section_y = 0;
    mc::client::DecodedSection section;
    section.y = 0;
    section.palette = {state_id("minecraft:stone"), state_id("minecraft:air")};
    section.cells.assign(mc::client::kCellsPerSection, 1);
    for (int cz = 0; cz < 16; ++cz)
      for (int cx = 0; cx < 16; ++cx)
        section.cells[static_cast<std::size_t>(cz * 16 + cx)] = 0; // cy = 0: stone
    section.sky_light.assign(2048, static_cast<std::uint8_t>(sky | (sky << 4)));
    chunk.sections.push_back(section);
    return chunk;
  };

  // Sky 15 above the stone: the top face is open ground and bakes full.
  {
    mc::client::ChunkStore store;
    store.insert(column(15));
    mc::client::StreamingMesh mesh(atlas);
    std::vector<std::pair<int, int>> dirty{{0, 0}};
    mesh.update(store, &dirty);
    bool saw_top = false;
    for (const auto* batch : mesh.batches()) {
      for (const auto& quad : *batch) {
        if (quad.face != 0)
          continue;
        saw_top = true;
        check(quad.light == 15, "a top face reads the open sky's light (15)");
        check(quad.shade == 255, "a full-sky top face bakes to full brightness");
        check(quad.tile == atlas.index_of("block/stone"), "a stone face uses block/stone");
      }
    }
    check(saw_top, "the stone's top face was drawn");
  }

  // Sky 0 above the stone: the same face is in the dark, and the ramp keeps 15%.
  {
    mc::client::ChunkStore store;
    store.insert(column(0));
    mc::client::StreamingMesh mesh(atlas);
    std::vector<std::pair<int, int>> dirty{{0, 0}};
    mesh.update(store, &dirty);
    bool saw_top = false;
    for (const auto* batch : mesh.batches()) {
      for (const auto& quad : *batch) {
        if (quad.face != 0)
          continue;
        saw_top = true;
        check(quad.light == 0, "a covered face reads the packet's dark cell (0)");
        check(quad.shade == 38, "light 0 on a top face bakes 0.15 x 255");
      }
    }
    check(saw_top, "the dark stone's top face was drawn");
  }
}

} // namespace

int main() {
  check_store();
  check_meshing();
  check_light_and_texture();
  if (failures != 0) {
    std::fprintf(stderr, "client stream: %d check(s) failed\n", failures);
    return 1;
  }
  std::printf("client stream: all checks passed\n");
  std::printf("  store: insert/replace, column order, cell lookup, prune\n");
  std::printf("  mesh: per-column rebuild, seam culling on arrival and unload, budget\n");
  std::printf("  light: sky/void faces bake to the vanilla shade, block/stone tile\n");
  return 0;
}
