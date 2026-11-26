// SPDX-License-Identifier: GPL-3.0-or-later
//
// Phase 14C, the inventory slice: the clientbound ItemStack, the two packets
// that carry the player menu, and the hotbar HUD drawn from it. No window, no
// server, no SDL, no cache — the packet bodies are built with the protocol's own
// writer, so a layout change fails here before it can fail against a server.
//
// The checks pin
//
//   * an empty stack is `count 0` and nothing else, and a plain stack is count,
//     item, two zero component counts;
//   * every component codec the 26.3 item registry can write consumes exactly
//     its own bytes — a clientbound patch value carries no length, so one missed
//     field shifts every following slot. A stack carrying all eleven is followed
//     by a plain one, which has to decode correctly for the first to have been
//     walked right;
//   * a component id this build has no decoder for is refused rather than
//     guessed at, and a truncated body of any kind is refused;
//   * container_set_content applies the 46-slot player menu, and a content packet
//     for another window is decoded and dropped;
//   * container_set_slot replaces one menu slot, and a slot outside the player
//     menu is refused;
//   * the HUD: nine slot frames, the selected slot's white edge, an item's icon
//     sampled from the atlas tile, a stack count drawn, and an empty slot left
//     empty.

#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "hotbar.h"
#include "inventory.h"
#include "net/byte_buffer.h"
#include "world/item.h"

namespace {

using mc::client::BlockAtlas;
using mc::client::draw_hotbar;
using mc::client::hotbar_tile_for;
using mc::client::HotbarStats;
using mc::client::ItemStack;
using mc::client::PlayerInventory;
using mc::client::read_container_content;
using mc::client::read_container_slot;
using mc::client::read_item_stack;
using mc::net::Reader;
using mc::net::Writer;

int failures = 0;

void check(bool ok, const std::string& what) {
  std::printf("%s %s\n", ok ? "OK  " : "FAIL", what.c_str());
  if (!ok)
    ++failures;
}

int item(const char* name) {
  const auto id = mc::world::ItemRegistry::instance().id_of(name);
  return id ? *id : -1;
}

// --- component values, in their stream-codec field order ---------------------

std::vector<std::uint8_t> varint_value(std::uint32_t value) {
  Writer w;
  w.varint(value);
  return std::move(w).take();
}

std::vector<std::uint8_t> bool_value(bool value) {
  Writer w;
  w.u8(value ? 1 : 0);
  return std::move(w).take();
}

std::vector<std::uint8_t> damage_value(std::uint32_t damage) {
  return varint_value(damage);
}

std::vector<std::uint8_t> enchantments_value() {
  Writer w;
  w.varint(2); // entries
  w.varint(5); // enchantment holder (sharpness, say)
  w.varint(3); // level
  w.varint(9);
  w.varint(1);
  return std::move(w).take();
}

std::vector<std::uint8_t> custom_name_value(const std::string& text) {
  Writer w;
  w.u8(0x0A);   // TAG_Compound
  w.string(""); // network NBT's root name
  w.u8(0x08);   // TAG_String
  w.string("text");
  w.string(text);
  w.u8(0x00); // TAG_End
  return std::move(w).take();
}

std::vector<std::uint8_t> custom_model_data_value() {
  Writer w;
  for (int list = 0; list < 4; ++list) {
    w.varint(0); // four empty lists: floats, flags, strings, colours
  }
  return std::move(w).take();
}

std::vector<std::uint8_t> food_value() {
  Writer w;
  w.varint(6); // nutrition
  w.f32(0.6f); // saturation
  w.u8(0);     // can_always_eat
  return std::move(w).take();
}

std::vector<std::uint8_t> tool_value() {
  Writer w;
  w.varint(0); // no mining rules
  w.f32(1.0f); // default_mining_speed
  w.varint(1); // damage_per_block
  w.u8(0);     // can_destroy_blocks_in_creative
  return std::move(w).take();
}

std::vector<std::uint8_t> equippable_value() {
  Writer w;
  w.varint(2); // slot (chest)
  w.varint(3); // equip sound holder (id + 1)
  w.u8(0);     // no asset id
  w.u8(0);     // no camera overlay
  w.u8(0);     // no allowed-entities holder set
  for (int flag = 0; flag < 5; ++flag)
    w.u8(1);
  w.varint(0); // shearing sound: a direct Holder<SoundEvent>
  w.string("minecraft:item.armor.equip_generic");
  w.u8(0); // ... with no fixed range
  return std::move(w).take();
}

std::vector<std::uint8_t> potion_contents_value() {
  Writer w;
  w.u8(1);     // has potion
  w.varint(7); // potion id
  w.u8(1);     // has display colour
  w.u32(0x00FF00FFu);
  w.varint(2); // two custom effects
  for (int effect = 0; effect < 2; ++effect) {
    w.varint(static_cast<std::uint32_t>(effect + 1)); // effect id
    w.varint(2);                                      // amplifier
    w.varint(200);                                    // duration
    w.u8(1);                                          // ambient
    w.u8(1);                                          // show particles
    w.u8(1);                                          // show icon
    w.u8(effect == 0 ? 1 : 0);                        // the first has one hidden layer
    if (effect == 0) {
      w.varint(0);
      w.varint(40);
      w.u8(0);
      w.u8(0);
      w.u8(0);
      w.u8(0); // and no further layer
    }
  }
  w.u8(1);                // has custom name
  w.string("A Cure-All"); // the display name
  return std::move(w).take();
}

std::vector<std::uint8_t> trim_value() {
  Writer w;
  w.varint(4); // material holder (id + 1)
  w.varint(6); // pattern holder
  return std::move(w).take();
}

void write_stack(Writer& w, int count, int item_id,
                 const std::vector<std::pair<int, std::vector<std::uint8_t>>>& components = {}) {
  w.varint(static_cast<std::uint32_t>(count));
  if (count <= 0)
    return;
  w.varint(static_cast<std::uint32_t>(item_id));
  w.varint(static_cast<std::uint32_t>(components.size()));
  w.varint(0); // removed
  for (const auto& [id, value] : components) {
    w.varint(static_cast<std::uint32_t>(id));
    w.bytes(value);
  }
}

bool decode_one(const std::vector<std::uint8_t>& body, ItemStack* out, std::string* error) {
  Reader reader(body);
  return read_item_stack(reader, out, error);
}

// --- the HUD's own atlas -----------------------------------------------------

BlockAtlas make_atlas(const std::string& tile_name) {
  BlockAtlas atlas;
  atlas.columns = 1;
  atlas.rows = 1;
  atlas.image.width = BlockAtlas::kTileSize;
  atlas.image.height = BlockAtlas::kTileSize;
  atlas.image.rgba.assign(
      static_cast<std::size_t>(BlockAtlas::kTileSize) * BlockAtlas::kTileSize * 4, 0);
  for (int y = 0; y < BlockAtlas::kTileSize; ++y) {
    for (int x = 0; x < BlockAtlas::kTileSize; ++x) {
      const std::size_t i = (static_cast<std::size_t>(y) * BlockAtlas::kTileSize + x) * 4;
      atlas.image.rgba[i + 0] = 0x11;
      atlas.image.rgba[i + 1] = 0x22;
      atlas.image.rgba[i + 2] = 0x33;
      atlas.image.rgba[i + 3] = 0xFF;
    }
  }
  atlas.tiles.push_back({std::string("assets/minecraft/textures/block/x.png"), tile_name});
  return atlas;
}

std::uint32_t pixel_at(const std::vector<std::uint32_t>& frame, int width, int x, int y) {
  return frame[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
               static_cast<std::size_t>(x)];
}

void test_item_stacks() {
  std::string error;
  ItemStack stack;
  {
    Writer w;
    w.varint(0);
    check(decode_one(std::move(w).take(), &stack, &error) && stack.empty(),
          "an empty stack is count 0 and nothing else");
  }
  const int stone = item("minecraft:stone");
  check(stone >= 0, "the item registry has minecraft:stone");
  {
    Writer w;
    write_stack(w, 64, stone);
    stack = ItemStack{};
    check(decode_one(std::move(w).take(), &stack, &error), "a plain stack decodes");
    check(stack.item == stone && stack.count == 64, "a plain stack keeps its item and count");
  }
  // Every component the 26.3 registry can write, then a second stack after it:
  // the second one decoding is what proves the first consumed exactly its bytes.
  {
    std::vector<std::pair<int, std::vector<std::uint8_t>>> components = {
        {1, varint_value(1)},                // max_stack_size
        {2, varint_value(1200)},             // max_damage
        {3, damage_value(100)},              // damage
        {6, custom_name_value("Excalibur")}, // custom_name (network NBT)
        {13, enchantments_value()},          // enchantments
        {17, custom_model_data_value()},     // custom_model_data
        {21, bool_value(true)},              // enchantment_glint_override
        {23, food_value()},                  // food
        {28, tool_value()},                  // tool
        {32, equippable_value()},            // equippable
        {53, potion_contents_value()},       // potion_contents
        {58, trim_value()},                  // trim
    };
    Writer w;
    write_stack(w, 1, stone, components);
    write_stack(w, 3, stone);
    std::vector<std::uint8_t> body = std::move(w).take();
    Reader reader(body);
    ItemStack first, second;
    const bool ok_first = read_item_stack(reader, &first, &error);
    const bool ok_second = read_item_stack(reader, &second, &error);
    check(ok_first && first.count == 1, "a stack with all twelve components decodes");
    check(ok_second && second.count == 3 && second.item == stone,
          "the stack after twelve components still decodes (every codec consumed its bytes)");
    check(reader.at_end(), "the reader ends exactly after the two stacks");
  }
  {
    // A component this build has no decoder for is refused by name.
    Writer w;
    write_stack(w, 1, stone, {{999, varint_value(1)}});
    stack = ItemStack{};
    error.clear();
    const bool ok = decode_one(std::move(w).take(), &stack, &error);
    check(!ok && error.find("999") != std::string::npos,
          "an unknown component id is refused and named");
  }
  {
    // A truncated component value: the damage varint is cut in half.
    Writer w;
    w.varint(1);
    w.varint(static_cast<std::uint32_t>(stone));
    w.varint(1);
    w.varint(0);
    w.varint(3);
    std::vector<std::uint8_t> body = std::move(w).take();
    stack = ItemStack{};
    error.clear();
    check(!decode_one(body, &stack, &error), "a truncated component is refused");
  }
  {
    Writer w;
    w.varint(1);
    std::vector<std::uint8_t> body = std::move(w).take(); // no item id
    stack = ItemStack{};
    error.clear();
    check(!decode_one(body, &stack, &error), "a stack with no item id is refused");
  }
}

void test_container_packets() {
  std::string error;
  const int stone = item("minecraft:stone");
  const int dirt = item("minecraft:dirt");

  // 46 slots, the hotbar filled at 36 and 37, everything else empty.
  Writer content;
  content.varint(0);  // window 0: the player menu
  content.varint(11); // state id
  content.varint(46);
  for (int slot = 0; slot < 46; ++slot) {
    if (slot == 36)
      write_stack(content, 64, stone);
    else if (slot == 37)
      write_stack(content, 12, dirt);
    else
      write_stack(content, 0, 0);
  }
  write_stack(content, 5, dirt); // carried
  PlayerInventory inventory;
  check(read_container_content(std::move(content).take(), &inventory, &error),
        "container_set_content decodes the player menu");
  check(inventory.window == 0 && inventory.slots_reported == 46,
        "the menu is window 0 with 46 slots");
  check(inventory.slots[36].item == stone && inventory.slots[36].count == 64,
        "menu slot 36 (hotbar 0) is the stack the packet carried");
  check(inventory.hotbar(0).count == 64 && inventory.hotbar(1).count == 12,
        "the hotbar view points at menu slots 36..44");
  check(inventory.carried.count == 5 && inventory.non_empty() == 2,
        "the carried stack is kept and only two slots are filled");
  check(inventory.held().count == 64, "the held stack is the selected hotbar slot");

  // Another window's content is decoded and dropped.
  {
    Writer other;
    other.varint(9);
    other.varint(3);
    other.varint(1);
    write_stack(other, 1, stone);
    write_stack(other, 0, 0);
    PlayerInventory chest;
    check(read_container_content(std::move(other).take(), &chest, &error),
          "a content packet for another window decodes");
    check(chest.window == 9 && chest.non_empty() == 0,
          "another window's content does not touch the player menu");
  }

  // One slot update for menu slot 36.
  {
    Writer slot;
    slot.varint(0);
    slot.varint(12);
    slot.u16(36);
    write_stack(slot, 7, dirt);
    check(read_container_slot(std::move(slot).take(), &inventory, &error),
          "container_set_slot decodes");
    check(inventory.slots[36].item == dirt && inventory.slots[36].count == 7,
          "the slot update replaces that menu slot");
    check(inventory.updates == 1, "the applied update is counted");
  }
  // A slot outside the player menu is refused.
  {
    Writer slot;
    slot.varint(0);
    slot.varint(13);
    slot.u16(90);
    write_stack(slot, 1, stone);
    error.clear();
    check(!read_container_slot(std::move(slot).take(), &inventory, &error),
          "a slot outside the player menu is refused");
  }
  // A content packet claiming more slots than a menu has is refused.
  {
    Writer huge;
    huge.varint(0);
    huge.varint(1);
    huge.varint(4000);
    error.clear();
    check(!read_container_content(std::move(huge).take(), &inventory, &error),
          "a content packet with an impossible slot count is refused");
  }
}

void test_hotbar() {
  const int stone = item("minecraft:stone");
  const BlockAtlas atlas = make_atlas("block/stone");
  check(hotbar_tile_for(atlas, "minecraft:stone") == 0,
        "stone's icon is the cache's block/stone tile");
  check(hotbar_tile_for(make_atlas("block/grass_block_top"), "minecraft:grass_block") == 0,
        "a block whose model draws a top face finds it as the item icon");
  check(hotbar_tile_for(atlas, "minecraft:stick") == -1,
        "an item the cache has no block texture for has no tile");

  PlayerInventory inventory;
  inventory.slots[36] = ItemStack{stone, 64};
  inventory.slots[38] = ItemStack{stone, 1};
  inventory.held_slot = 0;

  const int width = 200, height = 100;
  std::vector<std::uint32_t> frame(static_cast<std::size_t>(width) * height, 0);
  HotbarStats stats;
  draw_hotbar(frame.data(), width, height, inventory, atlas, &stats);
  check(stats.slots == 9, "the HUD draws nine slot frames");
  check(stats.items == 2, "two slots hold a stack");
  check(stats.icons == 2, "both stacks draw their block texture");
  check(stats.pixels > 0, "the HUD writes pixels");
  check(stats.held_item == "minecraft:stone", "the HUD reports the held item's name");

  // The row is centred and sits four pixels above the bottom: a 9*20 row in a
  // 200-wide frame starts at x = 10 and the cells are 20 pixels tall.
  const int left = (width - 9 * 20) / 2;
  const int top = height - 20 - 4;
  check(pixel_at(frame, width, left, top) == 0xFFFFFFFFu, "the selected slot's edge is white");
  check(pixel_at(frame, width, left + 1 * 20, top) == 0xFF242424u,
        "an unselected slot's edge is the dark frame");
  check(pixel_at(frame, width, left + 2, top + 2) == 0xFF112233u,
        "slot 0's icon is the atlas tile's pixel");
  // The count ("64") is drawn in the slot's bottom-right corner: white glyph
  // pixels exist there and nowhere else in that cell's row.
  int count_pixels = 0;
  for (int y = top + 10; y < top + 20; ++y) {
    for (int x = left + 10; x < left + 19; ++x) {
      if (pixel_at(frame, width, x, y) == 0xFFFFFFFFu && y != top)
        ++count_pixels;
    }
  }
  check(count_pixels > 0, "a stack's count is drawn in its slot");
  // An empty selected slot reports no item, not a made-up one.
  inventory.held_slot = 4;
  HotbarStats vacant;
  draw_hotbar(frame.data(), width, height, inventory, atlas, &vacant);
  check(vacant.held_item.empty(), "an empty held slot reports no held item name");

  // An empty inventory still draws the nine frames, with no icons.
  PlayerInventory empty;
  std::vector<std::uint32_t> blank(static_cast<std::size_t>(width) * height, 0);
  HotbarStats empty_stats;
  draw_hotbar(blank.data(), width, height, empty, atlas, &empty_stats);
  check(empty_stats.slots == 9 && empty_stats.items == 0 && empty_stats.icons == 0,
        "an empty inventory draws nine empty slots");

  // A frame too short for the HUD draws nothing rather than clipping into
  // negative rows.
  std::vector<std::uint32_t> tiny(10 * 10, 0);
  HotbarStats tiny_stats;
  draw_hotbar(tiny.data(), 10, 10, inventory, atlas, &tiny_stats);
  check(tiny_stats.slots == 0 && tiny_stats.pixels == 0,
        "a frame shorter than the hotbar draws no slots");
}

} // namespace

int main() {
  test_item_stacks();
  test_container_packets();
  test_hotbar();
  if (failures != 0) {
    std::printf("client inventory: %d check(s) failed\n", failures);
    return 1;
  }
  std::printf("client inventory: all checks passed\n");
  return 0;
}
