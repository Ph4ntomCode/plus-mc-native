// SPDX-License-Identifier: GPL-3.0-or-later
//
// Unit tests for the container layer (Phase 3 milestone C):
//   * the block -> container spec table (menu ids and slot counts),
//   * the block-entity item codec (ContainerHelper / ItemStackWithSlot layout),
//   * the chunk round-trip that carries block entities to disk and back.
#include <cstdio>
#include <string>
#include <vector>

#include "world/anvil.h"
#include "world/chunk.h"
#include "world/container.h"
#include "world/item.h"
#include "world/nbt.h"

using namespace mc::world;

static int failures = 0;

#define CHECK(cond)                                                                                \
  do {                                                                                             \
    if (!(cond)) {                                                                                 \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                         \
      ++failures;                                                                                  \
    }                                                                                              \
  } while (0)

namespace {

int32_t item_id(const char* name) {
  auto id = ItemRegistry::instance().id_of(name);
  return id ? *id : -1;
}

// Finds the "Items" list entry for `slot`, or nullptr.
const nbt::Value* items_entry(const nbt::Value& be, int slot) {
  const nbt::Value* items = nbt::child(be, "Items");
  if (items == nullptr || items->type != nbt::Tag::List)
    return nullptr;
  for (const nbt::Value& entry : items->items) {
    const nbt::Value* s = nbt::child(entry, "Slot");
    if (s != nullptr && nbt::as_int(*s) == slot)
      return &entry;
  }
  return nullptr;
}

void test_specs() {
  auto chest = container_spec_for_block("minecraft:chest");
  CHECK(chest.has_value());
  CHECK(chest->slots == 27);
  CHECK(chest->menu_id == 2); // MenuType.generic_9x3

  auto hopper = container_spec_for_block("minecraft:hopper");
  CHECK(hopper.has_value());
  CHECK(hopper->slots == 5);
  CHECK(hopper->menu_id == 16);

  auto shulker = container_spec_for_block("minecraft:purple_shulker_box");
  CHECK(shulker.has_value());
  CHECK(shulker->slots == 27);
  CHECK(shulker->menu_id == 20);

  auto furnace = container_spec_for_block("minecraft:furnace");
  CHECK(furnace.has_value());
  CHECK(furnace->slots == 3);
  CHECK(furnace->menu_id == 14);

  CHECK(!container_spec_for_block("minecraft:stone").has_value());
  CHECK(!container_spec_for_block("minecraft:air").has_value());
  CHECK(!container_spec_for_block("").has_value());
}

void test_item_codec() {
  const int32_t stone = item_id("minecraft:stone");
  const int32_t pickaxe = item_id("minecraft:diamond_pickaxe");
  CHECK(stone > 0);
  CHECK(pickaxe > 0);

  std::vector<ItemStack> items(27);
  items[3] = ItemStack::of_id(stone, 64);
  items[8] = ItemStack::of_id(pickaxe, 1);
  items[8].damage = 1561 - 3; // a nearly broken pickaxe

  const nbt::Value be =
      make_container_block_entity("minecraft:chest", BlockPosKey{-31, 81, 0}, items);

  // Vanilla's field names, verbatim: id/x/y/z + the Items list.
  CHECK(nbt::child(be, "id") != nullptr);
  CHECK(nbt::child(be, "x") != nullptr);
  CHECK(nbt::child(be, "y") != nullptr);
  CHECK(nbt::child(be, "z") != nullptr);
  CHECK(block_entity_at_pos(be, -31, 81, 0));
  CHECK(!block_entity_at_pos(be, -31, 81, 1));
  CHECK(!block_entity_at_pos(be, 0, 0, 0));

  // Only the two occupied slots are written, and each entry carries Slot/id.
  const nbt::Value* items_list = nbt::child(be, "Items");
  CHECK(items_list != nullptr && items_list->type == nbt::Tag::List);
  CHECK(items_list->items.size() == 2);
  const nbt::Value* e3 = items_entry(be, 3);
  CHECK(e3 != nullptr);
  if (e3 != nullptr) {
    auto n = nbt::as_string(*nbt::child(*e3, "id"));
    CHECK(n.has_value() && *n == "minecraft:stone");
    auto c = nbt::as_int(*nbt::child(*e3, "count"));
    CHECK(c.has_value() && *c == 64);
    CHECK(nbt::child(*e3, "components") == nullptr); // fresh item: no patch
  }
  const nbt::Value* e8 = items_entry(be, 8);
  CHECK(e8 != nullptr);
  if (e8 != nullptr) {
    auto n = nbt::as_string(*nbt::child(*e8, "id"));
    CHECK(n.has_value() && *n == "minecraft:diamond_pickaxe");
    const nbt::Value* comps = nbt::child(*e8, "components");
    CHECK(comps != nullptr && comps->type == nbt::Tag::Compound);
    if (comps != nullptr) {
      auto d = nbt::as_int(*nbt::child(*comps, "minecraft:damage"));
      CHECK(d.has_value() && *d == 1561 - 3);
    }
  }

  // Decoding gets the same stacks back, in the same slots.
  const std::vector<ItemStack> back = read_block_entity_items(be, 27);
  CHECK(back.size() == 27);
  CHECK(back[3].item == stone && back[3].count == 64);
  CHECK(back[8].item == pickaxe && back[8].count == 1);
  CHECK(back[8].damage == 1561 - 3);
  for (int i = 0; i < 27; ++i)
    if (i != 3 && i != 8)
      CHECK(back[static_cast<size_t>(i)].empty());
}

void test_codec_robustness() {
  using namespace nbt;
  // An out-of-range slot and an unknown item are skipped, not fatal.
  Value bad = make_compound({
      {"Slot", make_byte(static_cast<int8_t>(99))},
      {"id", make_string("minecraft:stone")},
  });
  Value unknown = make_compound({
      {"Slot", make_byte(2)},
      {"id", make_string("minecraft:does_not_exist")},
  });
  Value good = make_compound({
      {"Slot", make_byte(1)},
      {"id", make_string("minecraft:stone")},
      {"count", make_int(7)},
  });
  Value be = make_compound({
      {"id", make_string("minecraft:chest")},
      {"x", make_int(0)},
      {"y", make_int(0)},
      {"z", make_int(0)},
      {"Items", make_list(Tag::Compound, {bad, unknown, good})},
  });
  const std::vector<ItemStack> items = read_block_entity_items(be, 27);
  CHECK(items.size() == 27);
  CHECK(items[1].item == item_id("minecraft:stone") && items[1].count == 7);
  // count missing -> 1, matching the codec's default.
  Value no_count = make_compound({
      {"id", make_string("minecraft:chest")},
      {"x", make_int(0)},
      {"y", make_int(0)},
      {"z", make_int(0)},
      {"Items",
       make_list(Tag::Compound, {make_compound({{"Slot", make_byte(0)},
                                                {"id", make_string("minecraft:stone")}})})},
  });
  const std::vector<ItemStack> one = read_block_entity_items(no_count, 27);
  CHECK(one[0].count == 1);

  // Unknown fields (sign text, ...) survive a rewrite: only Items is touched.
  Value sign = make_compound({
      {"id", make_string("minecraft:chest")},
      {"x", make_int(1)},
      {"y", make_int(2)},
      {"z", make_int(3)},
      {"CustomName", make_string("keep me")},
  });
  std::vector<ItemStack> two(27);
  two[0] = ItemStack::of_id(item_id("minecraft:stone"), 2);
  write_block_entity_items(&sign, two);
  auto name = nbt::as_string(*nbt::child(sign, "CustomName"));
  CHECK(name.has_value() && *name == "keep me");
  const std::vector<ItemStack> reread = read_block_entity_items(sign, 27);
  CHECK(reread[0].count == 2);

  // An empty container keeps an empty Items list (vanilla writes it either way).
  write_block_entity_items(&sign, std::vector<ItemStack>(27));
  const nbt::Value* list = nbt::child(sign, "Items");
  CHECK(list != nullptr && list->type == nbt::Tag::List && list->items.empty());
}

void test_chunk_round_trip() {
  Chunk chunk;
  chunk.x = -2;
  chunk.z = 0;
  chunk.min_section_y = kOverworldMinSectionY;
  chunk.sections.resize(static_cast<size_t>(kOverworldSectionCount));
  for (int i = 0; i < kOverworldSectionCount; ++i) {
    Section& s = chunk.sections[static_cast<size_t>(i)];
    s.y = chunk.min_section_y + i;
    s.has_blocks = true;
    s.block_palette = {{"minecraft:air", ""}};
    s.block_cells.assign(kBlockCellsPerSection, 0);
    s.has_biomes = true;
    s.biome_palette = {"minecraft:plains"};
    s.biome_cells.assign(kBiomeCellsPerSection, 0);
  }
  // A container record plus an unmodelled one that must survive verbatim.
  std::vector<ItemStack> items(27);
  items[0] = ItemStack::of_id(item_id("minecraft:stone"), 12);
  chunk.block_entities.push_back(
      make_container_block_entity("minecraft:chest", BlockPosKey{1, 70, 2}, items));
  chunk.block_entities.push_back(nbt::make_compound({
      {"id", nbt::make_string("minecraft:sign")},
      {"x", nbt::make_int(3)},
      {"y", nbt::make_int(71)},
      {"z", nbt::make_int(4)},
      {"Text1", nbt::make_string("{\"text\":\"hi\"}")},
  }));

  const std::vector<uint8_t> bytes = nbt::serialize(serialize_chunk_nbt(chunk, 4903), "");
  auto root = nbt::parse(bytes.data(), bytes.size());
  CHECK(root.has_value());
  if (!root) {
    std::fprintf(stderr, "chunk NBT did not parse back\n");
    return;
  }
  Chunk back;
  CHECK(parse_chunk_nbt(*root, kOverworldMinSectionY, kOverworldSectionCount, &back));
  CHECK(back.x == -2 && back.z == 0);
  CHECK(back.block_entities.size() == 2);
  if (back.block_entities.size() == 2) {
    CHECK(block_entity_at_pos(back.block_entities[0], 1, 70, 2));
    const std::vector<ItemStack> got = read_block_entity_items(back.block_entities[0], 27);
    CHECK(got[0].item == item_id("minecraft:stone") && got[0].count == 12);
    // The sign's text survived: we only ever read/write the Items field.
    auto text = nbt::as_string(*nbt::child(back.block_entities[1], "Text1"));
    CHECK(text.has_value() && *text == "{\"text\":\"hi\"}");
    CHECK(block_entity_at_pos(back.block_entities[1], 3, 71, 4));
  }

  // A chunk with no block entities still writes an (empty) list, so vanilla
  // never sees a missing field.
  Chunk bare = back;
  bare.block_entities.clear();
  const std::vector<uint8_t> bare_bytes = nbt::serialize(serialize_chunk_nbt(bare, 4903), "");
  auto bare_root = nbt::parse(bare_bytes.data(), bare_bytes.size());
  CHECK(bare_root.has_value());
  if (bare_root) {
    const nbt::Value* bes = nbt::child(*bare_root, "block_entities");
    CHECK(bes != nullptr && bes->type == nbt::Tag::List && bes->items.empty());
  }
}

} // namespace

int main() {
  test_specs();
  test_item_codec();
  test_codec_robustness();
  test_chunk_round_trip();
  if (failures != 0) {
    std::fprintf(stderr, "%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("container: all checks passed\n");
  return 0;
}
