// SPDX-License-Identifier: GPL-3.0-or-later
//
// Phase 14C, the container-screen slice: open_screen, the window's content, a
// slot update against it, container_close and the screen drawn from that store.
// No window, no server, no cache — the packet bodies are built with the
// protocol's own writer, so a layout change fails here before it can fail
// against a server.
//
// The checks pin
//
//   * open_screen reads the container id before the menu id, and takes its title
//     from either form the server writes (a literal TAG_String, or a compound
//     whose `translate` names the menu);
//   * the content packet fills the window open_screen named — a chest is 27
//     slots then the player's 36 — and leaves the player menu alone;
//   * content for a window that is not open is dropped, and a slot update for
//     the open window applies while one outside its slots is refused;
//   * container_close clears the window it names and no other;
//   * the screen: the panel, the title, every slot frame, the chest's own grid
//     above the player's main rows and hotbar, an item's icon from the atlas,
//     and nothing at all once the window has closed.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "container_screen.h"
#include "inventory.h"
#include "net/byte_buffer.h"
#include "world/item.h"

namespace {

using mc::client::BlockAtlas;
using mc::client::ContainerScreenStats;
using mc::client::ContainerWindow;
using mc::client::container_screen_panel_origin;
using mc::client::container_screen_slot_at_frame;
using mc::client::draw_container_screen;
using mc::client::GuiTextures;
using mc::client::ItemStack;
using mc::client::PlayerInventory;
using mc::client::read_container_close;
using mc::client::read_container_content;
using mc::client::read_container_data;
using mc::client::read_container_slot;
using mc::client::read_open_screen;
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

// --- packet bodies ----------------------------------------------------------

// open_screen: [varint container id][varint menu type][text component].
std::vector<std::uint8_t> open_screen_literal(int window, int menu, const std::string& title) {
  Writer w;
  w.varint(static_cast<std::uint32_t>(window));
  w.varint(static_cast<std::uint32_t>(menu));
  w.u8(0x08); // TAG_String: the literal component
  w.u16(static_cast<std::uint16_t>(title.size()));
  w.bytes(reinterpret_cast<const std::uint8_t*>(title.data()), title.size());
  return std::move(w).take();
}

// An NBT string is a u16 length and its bytes; `named_string` is the writer's
// own helper for exactly this field, but it is private to the component writer,
// so the test writes the two fields itself.
void write_nbt_string(Writer& w, const std::string& text) {
  w.u16(static_cast<std::uint16_t>(text.size()));
  w.bytes(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
}

std::vector<std::uint8_t> open_screen_translate(int window, int menu, const std::string& key) {
  Writer w;
  w.varint(static_cast<std::uint32_t>(window));
  w.varint(static_cast<std::uint32_t>(menu));
  w.u8(0x0A); // TAG_Compound {translate: key}
  w.u8(0x08); // the key's own tag
  write_nbt_string(w, "translate");
  write_nbt_string(w, key);
  w.u8(0x00); // TAG_End
  return std::move(w).take();
}

struct Slot {
  int item = -1;
  int count = 0;
};

void write_stack(Writer& w, const Slot& slot) {
  if (slot.count <= 0) {
    w.varint(0);
    return;
  }
  w.varint(static_cast<std::uint32_t>(slot.count));
  w.varint(static_cast<std::uint32_t>(slot.item));
  w.varint(0); // added components
  w.varint(0); // removed components
}

std::vector<std::uint8_t> content_body(int window, int state, const std::vector<Slot>& slots,
                                       const Slot& carried = {}) {
  Writer w;
  w.varint(static_cast<std::uint32_t>(window));
  w.varint(static_cast<std::uint32_t>(state));
  w.varint(static_cast<std::uint32_t>(slots.size()));
  for (const Slot& slot : slots)
    write_stack(w, slot);
  write_stack(w, carried);
  return std::move(w).take();
}

// container_set_data: [varint window][i16 data slot][i16 value] — two shorts.
std::vector<std::uint8_t> data_body(int window, int data_slot, int value) {
  Writer w;
  w.varint(static_cast<std::uint32_t>(window));
  w.u16(static_cast<std::uint16_t>(static_cast<std::int16_t>(data_slot)));
  w.u16(static_cast<std::uint16_t>(static_cast<std::int16_t>(value)));
  return std::move(w).take();
}

std::vector<std::uint8_t> slot_body(int window, int state, int slot, const Slot& stack) {
  Writer w;
  w.varint(static_cast<std::uint32_t>(window));
  w.varint(static_cast<std::uint32_t>(state));
  w.u16(static_cast<std::uint16_t>(slot));
  write_stack(w, stack);
  return std::move(w).take();
}

// --- the screen's own atlas -------------------------------------------------

BlockAtlas make_atlas(const std::vector<std::string>& tiles) {
  BlockAtlas atlas;
  atlas.columns = static_cast<int>(tiles.size());
  atlas.rows = 1;
  atlas.image.width = static_cast<int>(tiles.size()) * BlockAtlas::kTileSize;
  atlas.image.height = BlockAtlas::kTileSize;
  atlas.image.rgba.assign(
      static_cast<std::size_t>(atlas.image.width) * BlockAtlas::kTileSize * 4, 0);
  for (int y = 0; y < BlockAtlas::kTileSize; ++y) {
    for (int x = 0; x < atlas.image.width; ++x) {
      const std::size_t i = (static_cast<std::size_t>(y) * atlas.image.width + x) * 4;
      atlas.image.rgba[i + 0] = 0x11;
      atlas.image.rgba[i + 1] = 0x22;
      atlas.image.rgba[i + 2] = 0x33;
      atlas.image.rgba[i + 3] = 0xFF;
    }
  }
  for (std::size_t tile = 0; tile < tiles.size(); ++tile) {
    atlas.tiles.push_back({std::string("assets/minecraft/textures/block/x.png") + tiles[tile],
                           tiles[tile]});
  }
  return atlas;
}

std::uint32_t pixel_at(const std::vector<std::uint32_t>& frame, int width, int x, int y) {
  return frame[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
               static_cast<std::size_t>(x)];
}

void test_open_screen() {
  std::string error;
  ContainerWindow window;
  check(read_open_screen(open_screen_literal(1, 2, "Chest"), &window, &error),
        "open_screen with a literal title decodes");
  check(window.window == 1 && window.menu_type == 2,
        "the container id comes before the menu id (window 1, menu 2)");
  check(window.title == "Chest", "a literal title is the screen's title");
  check(window.open() && window.slots.empty(), "a fresh window is open with no slots yet");

  ContainerWindow furnace;
  check(read_open_screen(open_screen_translate(4, 5, "container.furnace"), &furnace, &error),
        "open_screen with a translate title decodes");
  check(furnace.title == "Furnace",
        "a known translate key is rendered as its label, not left as the key");
  check(read_open_screen(open_screen_translate(5, 9, "some.unknown.key"), &furnace, &error),
        "an unknown translate key still decodes");
  check(furnace.title == "some.unknown.key",
        "an unknown translate key is shown as itself");

  window = ContainerWindow{};
  error.clear();
  check(!read_open_screen(std::vector<std::uint8_t>{0x01}, &window, &error),
        "a truncated open_screen is refused");
}

void test_container_close() {
  std::string error;
  ContainerWindow window;
  check(read_open_screen(open_screen_literal(7, 2, "Chest"), &window, &error),
        "a window opens before the close is tested");
  {
    Writer w;
    w.varint(3); // another window's id
    check(read_container_close(std::move(w).take(), &window, &error),
          "container_close for another window decodes");
    check(window.open() && window.window == 7,
          "another window's close does not end the open one");
  }
  {
    Writer w;
    w.varint(7);
    check(read_container_close(std::move(w).take(), &window, &error),
          "container_close for the open window decodes");
    check(!window.open() && window.title.empty() && window.slots.empty(),
          "the matching close clears the window");
  }
  error.clear();
  check(!read_container_close(std::vector<std::uint8_t>{}, &window, &error),
        "a truncated container_close is refused");
}

void test_content_and_slots() {
  const int stone = item("minecraft:stone");
  const int dirt = item("minecraft:dirt");
  check(stone >= 0 && dirt >= 0, "the item registry has stone and dirt");

  std::string error;
  ContainerWindow window;
  PlayerInventory inventory;
  check(read_open_screen(open_screen_literal(1, 2, "Chest"), &window, &error),
        "a chest window opens");

  // 27 chest slots then the player's 36 (27 main + 9 hotbar): 63 in all.
  std::vector<Slot> slots(63);
  slots[0] = Slot{stone, 3};
  slots[26] = Slot{dirt, 1};
  slots[27] = Slot{stone, 64}; // the player's main inventory first slot
  slots[54] = Slot{dirt, 2};   // the player's first hotbar slot
  check(read_container_content(content_body(1, 9, slots), &inventory, &error, &window),
        "the chest's content packet decodes");
  check(window.window == 1 && window.menu_type == 2 && window.title == "Chest",
        "the content packet keeps the window open_screen named");
  check(window.slots_reported == 63 && window.slots.size() == 63,
        "a chest window is 27 slots plus the player's 36");
  check(window.non_empty() == 4, "four of the window's slots hold a stack");
  check(window.slots[0].item == stone && window.slots[0].count == 3,
        "the chest's first slot is the stack the packet carried");
  check(window.slots[54].item == dirt && window.slots[54].count == 2,
        "the player's hotbar starts at slot 54 of a chest window");
  check(window.state_id == 9, "the window keeps the content packet's state id");
  check(inventory.non_empty() == 0,
        "a chest's content does not touch the player menu's slots");

  // The player menu's own content still goes to its own store, and does not
  // disturb the open window.
  {
    std::vector<Slot> menu(46);
    menu[36] = Slot{dirt, 12};
    check(read_container_content(content_body(0, 10, menu), &inventory, &error, &window),
          "the player menu's content decodes while a chest is open");
    check(inventory.hotbar(0).count == 12, "the player menu takes its own content");
    check(inventory.slots_reported == 46, "the player menu reports its own 46 slots");
    check(window.slots[0].count == 3, "the open chest is left as it was");
  }

  // A second window's content must not overwrite the player menu's reported slot
  // count: the inventory smoke treats a non-zero count as "the player menu has
  // arrived", so a chest's 63 would let it draw a menu that never came.
  {
    check(read_container_content(content_body(1, 14, slots), &inventory, &error, &window),
          "another content packet for the open chest decodes");
    check(inventory.slots_reported == 46,
          "a chest's content leaves the player menu's reported slot count at 46");
    check(inventory.state_id == 10,
          "a chest's content leaves the player menu's state id at 10");
    check(window.state_id == 14, "the chest keeps the state id of its own content");
    check(window.slots.size() == 63, "the chest takes its own content again");
  }

  // Content for a third window is decoded and dropped.
  {
    std::vector<Slot> other(2);
    other[0] = Slot{stone, 5};
    check(read_container_content(content_body(3, 11, other), &inventory, &error, &window),
          "content for a window that is not open decodes");
    check(window.slots.size() == 63 && window.slots[0].count == 3,
          "content for a window that is not open is dropped");
  }

  // A slot update for the open window applies; the state id moves with it.
  check(read_container_slot(slot_body(1, 12, 5, Slot{dirt, 7}), &inventory, &error, &window),
        "a slot update for the open window decodes");
  check(window.slots[5].item == dirt && window.slots[5].count == 7,
        "the slot update rewrites that window slot");
  check(window.state_id == 12 && window.updates == 1, "the update is counted with its state");
  check(inventory.state_id == 10,
        "a chest's slot update leaves the player menu's state id at 10");
  {
    error.clear();
    check(!read_container_slot(slot_body(1, 13, 63, Slot{stone, 1}), &inventory, &error,
                               &window),
          "a slot outside the open window is refused");
  }
}

// The serverbound click, parsed exactly as the server reads it: window, state,
// menu slot, button, click type, the changed-slot list, then the cursor.
void test_click_body() {
  const int stone = item("minecraft:stone");
  check(stone >= 0, "the item registry has stone for the click body");
  ItemStack carried;
  carried.item = stone;
  carried.count = 3;

  const std::vector<std::uint8_t> body = mc::client::write_container_click(
      1, 12, 57, 0, 0 /*PICKUP*/, carried, {{57, ItemStack{}}});
  mc::net::Reader reader(body);
  std::uint32_t window = 0, state = 0, click_type = 0, changed = 0;
  std::uint16_t slot = 0;
  std::uint8_t button = 0;
  check(reader.varint(&window) && reader.varint(&state) && reader.u16(&slot) &&
            reader.u8(&button) && reader.varint(&click_type) && reader.varint(&changed),
        "container_click parses in the server's own field order");
  check(window == 1 && state == 12, "the click names the open window and its state id");
  check(slot == 57 && button == 0 && click_type == 0,
        "the click names menu slot 57, the left button and PICKUP");
  check(changed == 1, "the click lists the one slot it predicts it changed");
  {
    std::uint16_t changed_slot = 0;
    std::uint8_t present = 0xFF;
    check(reader.u16(&changed_slot) && reader.u8(&present) && present == 0,
          "a predicted slot carries an empty hashed stack");
    check(changed_slot == 57, "the predicted slot is the one clicked");
  }
  {
    std::uint8_t present = 0;
    std::uint32_t item_id = 0, count = 0, added = 0, removed = 0;
    check(reader.u8(&present) && present == 1 && reader.varint(&item_id) &&
              reader.varint(&count) && reader.varint(&added) && reader.varint(&removed),
          "the cursor travels as a hashed stack");
    check(item_id == static_cast<std::uint32_t>(stone) && count == 3,
          "the cursor keeps its item and count");
    check(added == 0 && removed == 0, "this client sends no component hashes");
  }
  check(reader.position() == body.size(), "the body ends after the cursor and nothing else");

  // A click outside the window is menu slot -1, a short on the wire, and an
  // empty cursor is one byte.
  {
    const std::vector<std::uint8_t> outside =
        mc::client::write_container_click(4, 2, -1, 1, 1 /*QUICK_MOVE*/, ItemStack{}, {});
    mc::net::Reader r(outside);
    std::uint32_t w = 0, s = 0, t = 0, c = 0;
    std::uint16_t raw_slot = 0;
    std::uint8_t b = 0, present = 0xFF;
    check(r.varint(&w) && r.varint(&s) && r.u16(&raw_slot) && r.u8(&b) && r.varint(&t) &&
              r.varint(&c),
          "a click outside the window parses too");
    check(static_cast<std::int16_t>(raw_slot) == -1,
          "a click outside the window is menu slot -1");
    check(w == 4 && s == 2 && b == 1 && t == 1 && c == 0,
          "the outside click keeps its window, state, button and type");
    check(r.u8(&present) && present == 0 && r.position() == outside.size(),
          "an empty cursor is a single absent stack");
  }
}

// The drag and the gather, as the server reads them: QUICK_CRAFT packs the
// header into the button's low two bits and the kind above them, its start and
// end name no slot, and neither a drag click nor a gather predicts a slot.
void test_drag_and_gather_body() {
  const int stone = item("minecraft:stone");
  ItemStack carried;
  carried.item = stone;
  carried.count = 7;

  check(mc::client::drag_button(mc::client::kDragLeft, mc::client::kDragStart) == 0,
        "a left drag starts with button 0");
  check(mc::client::drag_button(mc::client::kDragLeft, mc::client::kDragSweep) == 1,
        "a left drag sweeps with button 1");
  check(mc::client::drag_button(mc::client::kDragRight, mc::client::kDragSweep) == 5,
        "a right drag names its kind above the header");
  check(mc::client::drag_button(mc::client::kDragMiddle, mc::client::kDragEnd) == 10,
        "a creative middle drag ends with button 10");

  // The drag's start: no slot on the wire, the left kind, nothing predicted.
  {
    const std::vector<std::uint8_t> body = mc::client::write_container_click(
        1, 4, -999,
        mc::client::drag_button(mc::client::kDragLeft, mc::client::kDragStart),
        5 /*QUICK_CRAFT*/, carried, {});
    mc::net::Reader r(body);
    std::uint32_t w = 0, s = 0, t = 0, changed = 0;
    std::uint16_t raw_slot = 0;
    std::uint8_t button = 0;
    check(r.varint(&w) && r.varint(&s) && r.u16(&raw_slot) && r.u8(&button) && r.varint(&t) &&
              r.varint(&changed),
          "a drag start parses in the server's field order");
    check(w == 1 && s == 4, "the drag names the open window and its state id");
    check(static_cast<std::int16_t>(raw_slot) == -999,
          "a drag start names no slot: -999, as vanilla sends it");
    check(button == 0 && t == 5, "a drag start is button 0 and QUICK_CRAFT");
    check(changed == 0, "a drag start predicts nothing");
    std::uint8_t present = 0;
    std::uint32_t item_id = 0, count = 0, added = 0, removed = 0;
    check(r.u8(&present) && present == 1 && r.varint(&item_id) && r.varint(&count) &&
              r.varint(&added) && r.varint(&removed),
          "the drag start carries the cursor");
    check(item_id == static_cast<std::uint32_t>(stone) && count == 7,
          "the drag start carries the stack it is about to place");
    check(r.position() == body.size(), "the drag start's body ends after the cursor");
  }

  // A sweep names the slot it swept and still predicts nothing.
  {
    const std::vector<std::uint8_t> body = mc::client::write_container_click(
        1, 4, 2, mc::client::drag_button(mc::client::kDragLeft, mc::client::kDragSweep),
        5 /*QUICK_CRAFT*/, carried, {});
    mc::net::Reader r(body);
    std::uint32_t w = 0, s = 0, t = 0, changed = 0;
    std::uint16_t slot = 0;
    std::uint8_t button = 0;
    check(r.varint(&w) && r.varint(&s) && r.u16(&slot) && r.u8(&button) && r.varint(&t) &&
              r.varint(&changed),
          "a drag sweep parses");
    check(slot == 2 && button == 1 && t == 5,
          "a sweep names its menu slot, button 1 and QUICK_CRAFT");
    check(changed == 0, "a sweep predicts nothing: the server's answer is the distribution");
  }

  // The gather: PICKUP_ALL on a slot, the left button, and the cursor whole.
  {
    const std::vector<std::uint8_t> body = mc::client::write_container_click(
        1, 9, 0, 0, 6 /*PICKUP_ALL*/, carried, {});
    mc::net::Reader r(body);
    std::uint32_t w = 0, s = 0, t = 0, changed = 0;
    std::uint16_t slot = 0;
    std::uint8_t button = 0;
    check(r.varint(&w) && r.varint(&s) && r.u16(&slot) && r.u8(&button) && r.varint(&t) &&
              r.varint(&changed),
          "a gather parses");
    check(slot == 0 && button == 0 && t == 6,
          "a gather names the clicked slot, the left button and PICKUP_ALL");
    check(changed == 0, "a gather predicts nothing: what it sweeps up is the server's answer");
    std::uint8_t present = 0;
    std::uint32_t item_id = 0, count = 0, added = 0, removed = 0;
    check(r.u8(&present) && present == 1 && r.varint(&item_id) && r.varint(&count) &&
              r.varint(&added) && r.varint(&removed),
          "the gather carries the cursor the server tops up");
    check(item_id == static_cast<std::uint32_t>(stone) && count == 7,
          "the gather's cursor is the stack it adds to");
    check(r.position() == body.size(), "the gather's body ends after the cursor");
  }
}

// The cursor packet (set_cursor_item): one clientbound ItemStack, no window id.
void test_cursor_item() {
  const int stone = item("minecraft:stone");
  std::string error;
  ContainerWindow window;
  check(read_open_screen(open_screen_literal(1, 2, "Chest"), &window, &error),
        "the cursor test opens a chest window");
  check(window.carried.empty(), "a fresh window has an empty cursor");

  {
    Writer w;
    write_stack(w, Slot{stone, 7});
    check(mc::client::read_cursor_item(std::move(w).take(), &window, &error),
          "a cursor packet decodes");
    check(window.carried.item == stone && window.carried.count == 7,
          "the cursor takes the stack the packet carried");
  }
  {
    Writer w;
    write_stack(w, Slot{});
    check(mc::client::read_cursor_item(std::move(w).take(), &window, &error),
          "an empty cursor packet decodes");
    check(window.carried.empty(), "an empty cursor packet clears the carried stack");
  }
  error.clear();
  check(!mc::client::read_cursor_item(std::vector<std::uint8_t>{}, &window, &error),
        "a truncated cursor packet is refused");

  // A second click's prediction: with the stack on the cursor and the slot
  // empty, PICKUP leaves the stack in the slot rather than on the cursor.
  {
    ItemStack carried;
    carried.item = stone;
    carried.count = 7;
    const std::vector<std::uint8_t> body = mc::client::write_container_click(
        1, 3, 57, 0, 0 /*PICKUP*/, carried, {{57, carried}});
    mc::net::Reader r(body);
    std::uint32_t w = 0, s = 0, t = 0, c = 0;
    std::uint16_t slot = 0;
    std::uint8_t button = 0;
    check(r.varint(&w) && r.varint(&s) && r.u16(&slot) && r.u8(&button) && r.varint(&t) &&
              r.varint(&c) && c == 1,
          "a second click's body parses");
    std::uint16_t changed_slot = 0;
    std::uint8_t present = 0;
    std::uint32_t item_id = 0, count = 0, added_count = 0, removed_count = 0;
    check(r.u16(&changed_slot) && r.u8(&present) && present == 1 && r.varint(&item_id) &&
              r.varint(&count) && r.varint(&added_count) && r.varint(&removed_count),
          "the predicted slot carries the stack the click leaves there");
    check(changed_slot == 57 && item_id == static_cast<std::uint32_t>(stone) && count == 7,
          "the prediction is the cursor's stone in slot 57");
    check(added_count == 0 && removed_count == 0,
          "the predicted stack carries no component hashes");
  }
}

void test_container_data() {
  std::string error;
  ContainerWindow window;
  PlayerInventory inventory;
  check(read_open_screen(open_screen_literal(1, 2, "Chest"), &window, &error),
        "the data test opens a chest window");
  const int values[] = {1600, 1600, 40, 200};
  for (int slot = 0; slot < 4; ++slot) {
    check(read_container_data(data_body(1, slot, values[slot]), &window, &error),
          "a data packet decodes");
    check(window.data[static_cast<std::size_t>(slot)] == values[slot],
          "the data slot keeps the value it was sent");
  }
  check(window.data.size() == 4, "four data slots make a four-slot band");

  // Another window's data, and data with no window open, are decoded and
  // dropped.
  check(read_container_data(data_body(3, 0, 5), &window, &error),
        "another window's data packet decodes");
  check(window.data[0] == 1600, "another window's data leaves the open window's band alone");

  error.clear();
  check(!read_container_data(data_body(1, -1, 5), &window, &error),
        "a negative data slot is refused");
  error.clear();
  check(!read_container_data(data_body(1, 99, 5), &window, &error),
        "a data slot past every menu is refused");
  error.clear();
  check(!read_container_data(std::vector<std::uint8_t>{0x01}, &window, &error),
        "a truncated data packet is refused");

  window.clear();
  check(window.data.empty(), "closing the window clears its data slots");
}

void test_furnace_band() {
  const int stone = item("minecraft:stone");
  const BlockAtlas atlas = make_atlas({"block/stone"});
  std::string error;
  ContainerWindow window;
  PlayerInventory inventory;
  // MenuType.FURNACE is 14 in the static registry order.
  check(read_open_screen(open_screen_literal(3, 14, "Furnace"), &window, &error),
        "a furnace window opens");
  std::vector<Slot> slots(39);
  slots[0] = Slot{stone, 3};
  slots[1] = Slot{stone, 1};
  check(read_container_content(content_body(3, 1, slots), &inventory, &error, &window),
        "the furnace's content fills its 39 slots");

  const int width = 640, height = 360;
  std::vector<std::uint32_t> frame(static_cast<std::size_t>(width) * height, 0);
  ContainerScreenStats stats;
  draw_container_screen(frame.data(), width, height, window, atlas, &stats);
  check(stats.data_slots == 0 && stats.flame_pixels == 0 && stats.progress_pixels == 0,
        "a furnace that has sent no data draws no band");

  // A lit furnace halfway through a smelt: 1600 of 1600 fuel ticks left is a full
  // flame; 100 of 200 cooking ticks is half the meter.
  read_container_data(data_body(3, 0, 1600), &window, &error);
  read_container_data(data_body(3, 1, 1600), &window, &error);
  read_container_data(data_body(3, 2, 100), &window, &error);
  read_container_data(data_body(3, 3, 200), &window, &error);
  std::fill(frame.begin(), frame.end(), 0u);
  draw_container_screen(frame.data(), width, height, window, atlas, &stats);
  check(stats.data_slots == 4, "the furnace's four data slots are reported");
  check(stats.flame_pixels == 18 * 8, "a full flame fills the flame meter");
  check(stats.progress_pixels == 50 * 8, "half a smelt fills half the cooking meter");
  int track = 0;
  for (const std::uint32_t pixel : frame) {
    if (pixel == 0xFF5A5A5Au)
      ++track;
  }
  check(track > 0, "the meters keep their track visible around the fill");

  // An unlit furnace reports a total but no fuel left: the track alone.
  read_container_data(data_body(3, 0, 0), &window, &error);
  std::fill(frame.begin(), frame.end(), 0u);
  draw_container_screen(frame.data(), width, height, window, atlas, &stats);
  check(stats.flame_pixels == 0 && stats.progress_pixels == 50 * 8,
        "an unlit furnace draws no flame but keeps the cooking meter");

  // A chest has no band even if something sent it four data slots.
  ContainerWindow chest;
  check(read_open_screen(open_screen_literal(4, 2, "Chest"), &chest, &error),
        "a chest window opens next to the furnace");
  std::vector<Slot> chest_slots(63);
  check(read_container_content(content_body(4, 1, chest_slots), &inventory, &error, &chest),
        "the chest's content fills it");
  read_container_data(data_body(4, 0, 1), &chest, &error);
  read_container_data(data_body(4, 1, 2), &chest, &error);
  read_container_data(data_body(4, 2, 3), &chest, &error);
  read_container_data(data_body(4, 3, 4), &chest, &error);
  std::fill(frame.begin(), frame.end(), 0u);
  draw_container_screen(frame.data(), width, height, chest, atlas, &stats);
  check(stats.data_slots == 0 && stats.flame_pixels == 0 && stats.progress_pixels == 0,
        "a chest draws no furnace band even with four data slots");
}

void test_real_hit_test() {
  const int stone = item("minecraft:stone");
  std::string error;
  ContainerWindow window;
  check(read_open_screen(open_screen_literal(2, 2, "Chest"), &window, &error),
        "the real hit-test opens a chest window");
  std::vector<Slot> slots(63);
  slots[0] = Slot{stone, 1};
  PlayerInventory inventory;
  check(read_container_content(content_body(2, 1, slots), &inventory, &error, &window),
        "the real hit-test fills the chest window");
  GuiTextures gui;
  gui.generic_54.width = 256;
  gui.generic_54.height = 256;
  gui.generic_54.rgba.assign(256u * 256u * 4u, 0xFFu);

  const int width = 640, height = 360;
  int panel_left = 0, panel_top = 0;
  check(container_screen_panel_origin(window, &gui, width, height, 1, &panel_left, &panel_top) &&
            panel_left == 232 && panel_top == 96,
        "the real chest panel origin is centred");
  check(container_screen_slot_at_frame(window, &gui, 232 + 8 + 1, 96 + 18 + 1, width, height,
                                       1) == 0,
        "the real hit-test finds chest slot 0");
  check(container_screen_slot_at_frame(window, &gui, 232 + 8 + 8 * 18 + 1, 96 + 18 + 1,
                                       width, height, 1) == 8,
        "the real hit-test finds chest slot 8");
  check(container_screen_slot_at_frame(window, &gui, 232 + 8 + 1, 96 + 85 + 1, width, height,
                                       1) == 27,
        "the real hit-test finds player main slot 27");
  check(container_screen_slot_at_frame(window, &gui, 232 + 8 + 1, 96 + 143 + 1, width, height,
                                       1) == 54,
        "the real hit-test finds hotbar slot 54");
  check(container_screen_slot_at_frame(window, &gui, 232 + 2, 96 + 8 + 1, width, height, 1) == -1,
        "the real hit-test misses the title band");

  // GUI scale 2 uses the same panel origin and logical slot grid.
  const int w2 = 854, h2 = 480;
  check(container_screen_panel_origin(window, &gui, w2, h2, 2, &panel_left, &panel_top) &&
            panel_left == 250 && panel_top == 72,
        "the real chest panel origin scales");
  check(container_screen_slot_at_frame(window, &gui, 250 + 8 * 2 + 1, 72 + 18 * 2 + 1, w2,
                                       h2, 2) == 0,
        "the real hit-test uses the scaled slot grid");
  window.clear();
  check(container_screen_slot_at_frame(window, &gui, 240, 114, width, height, 1) == -1,
        "the hit-test misses a closed window");
}

void test_screen() {
  const int stone = item("minecraft:stone");
  const int dirt = item("minecraft:dirt");
  const BlockAtlas atlas = make_atlas({"block/stone", "block/dirt"});

  std::string error;
  ContainerWindow window;
  check(read_open_screen(open_screen_literal(1, 2, "Chest"), &window, &error),
        "the screen test opens a chest window");
  std::vector<Slot> slots(63);
  slots[0] = Slot{stone, 3};
  slots[26] = Slot{dirt, 1};
  slots[27] = Slot{stone, 64};
  PlayerInventory inventory;
  check(read_container_content(content_body(1, 1, slots), &inventory, &error, &window),
        "the screen test fills the window");

  const int width = 640, height = 360;
  std::vector<std::uint32_t> frame(static_cast<std::size_t>(width) * height, 0);
  ContainerScreenStats stats;
  draw_container_screen(frame.data(), width, height, window, atlas, &stats);
  check(stats.drawn, "an open window draws a screen");
  check(stats.own_slots == 27 && stats.player_slots == 36,
        "the screen splits the window into its own 27 slots and the player's 36");
  check(stats.slots == 63, "every slot of the window gets a frame");
  check(stats.items == 3 && stats.icons == 3, "three stacks draw three atlas icons");
  check(stats.pixels > 0, "the screen writes pixels");
  check(stats.title == "Chest", "the screen reports the window's title");

  // The panel is 9 cells wide plus a pad each side, centred; a 63-slot window is
  // 3 rows, a gap, then 3 main rows and the hotbar.
  const int panel_w = 9 * 20 + 2 * 8;
  const int panel_h = 8 + 7 + 8 + (3 * 20 + 6 + 3 * 20 + 4 + 20) + 8;
  const int panel_x = (width - panel_w) / 2;
  const int panel_y = (height - panel_h) / 2;
  check(pixel_at(frame, width, panel_x, panel_y) == 0xFF555555u,
        "the panel's corner is its own border");
  check(pixel_at(frame, width, panel_x + 1, panel_y + 1) == 0xFFC6C6C6u,
        "inside the border the panel is its own fill");

  int title_pixels = 0;
  for (int y = panel_y + 8; y < panel_y + 8 + 7; ++y) {
    for (int x = panel_x + 8; x < panel_x + panel_w - 8; ++x) {
      if (pixel_at(frame, width, x, y) == 0xFF3F3F3Fu)
        ++title_pixels;
    }
  }
  check(title_pixels > 0, "the window's title is drawn in the panel's top band");

  const int left = panel_x + 8;
  const int body_top = panel_y + 8 + 7 + 8;
  check(pixel_at(frame, width, left, body_top) == 0xFF373737u,
        "the chest's first slot starts its own grid");
  check(pixel_at(frame, width, left + 2, body_top + 2) == 0xFF112233u,
        "a chest slot's stack draws its atlas icon");
  // The player's main rows start below the chest's three.
  const int player_top = body_top + 3 * 20 + 6;
  check(pixel_at(frame, width, left, player_top) == 0xFF373737u,
        "the player's main inventory follows the chest's grid");
  check(pixel_at(frame, width, left + 2, player_top + 2) == 0xFF112233u,
        "the player's first stack draws too");
  // The hotbar is one gap below the main rows.
  const int hotbar_top = player_top + 3 * 20 + 4;
  check(pixel_at(frame, width, left, hotbar_top) == 0xFF373737u,
        "the hotbar row is the last row of the screen");

  // Hit-testing shares the exact fallback panel geometry: chest slot 0, the
  // last chest slot, player main slot 27, the last hotbar slot 62, and no hit on
  // the panel background or the gap between the main rows and hotbar.
  int panel_left = 0, panel_top = 0;
  check(container_screen_panel_origin(window, nullptr, width, height, 1, &panel_left, &panel_top) &&
            panel_left == panel_x && panel_top == panel_y,
        "the screen helper reports the fallback panel origin");
  check(container_screen_slot_at_frame(window, nullptr, left + 1, body_top + 1, width, height, 1) == 0,
        "the hit-test finds the first chest slot");
  check(container_screen_slot_at_frame(window, nullptr, left + 8 * 20 + 1, body_top + 2 * 20 + 1,
                                       width, height, 1) == 26,
        "the hit-test finds the last chest slot");
  check(container_screen_slot_at_frame(window, nullptr, left + 1, player_top + 1, width, height, 1) ==
            27,
        "the hit-test finds the first player main slot");
  check(container_screen_slot_at_frame(window, nullptr, left + 8 * 20 + 1, hotbar_top + 1, width,
                                       height, 1) == 62,
        "the hit-test finds the last hotbar slot");
  check(container_screen_slot_at_frame(window, nullptr, panel_x + 1, panel_y + 1, width, height,
                                       1) == -1,
        "the hit-test misses the panel title band");
  check(container_screen_slot_at_frame(window, nullptr, left + 1, hotbar_top - 2, width, height,
                                       1) == -1,
        "the hit-test misses the gap above the hotbar");

  // A hovered slot gets a visible outline in the fallback and is reported.
  std::fill(frame.begin(), frame.end(), 0u);
  ContainerScreenStats hovered;
  draw_container_screen(frame.data(), width, height, window, atlas, &hovered,
                        nullptr, 1, {}, 27, -1, -1, nullptr);
  check(hovered.hovered_slot == 27, "the fallback screen reports its hovered slot");
  check(pixel_at(frame, width, left, player_top) == 0xFFFFFFFFu,
        "the fallback screen draws the hover outline");

  // A closed window draws nothing.
  window.clear();
  std::vector<std::uint32_t> blank(static_cast<std::size_t>(width) * height, 0);
  ContainerScreenStats none;
  draw_container_screen(blank.data(), width, height, window, atlas, &none);
  check(!none.drawn && none.slots == 0 && none.pixels == 0,
        "a closed window draws no screen");
}

void test_real_panels() {
  GuiTextures gui{};
  auto make_image = [](mc::client::Image& image, int width, int height) {
    image.width = width;
    image.height = height;
    image.rgba.assign(static_cast<std::size_t>(width) * height * 4, 0xFF);
  };
  make_image(gui.crafting_table, 176, 166);
  make_image(gui.anvil, 176, 166);
  make_image(gui.enchanting_table, 176, 166);
  make_image(gui.beacon, 230, 219);
  make_image(gui.loom, 176, 166);
  make_image(gui.cartography_table, 176, 166);
  make_image(gui.smithing, 176, 166);
  make_image(gui.stonecutter, 176, 166);
  make_image(gui.grindstone, 176, 166);
  make_image(gui.crafter, 176, 166);

  struct Case {
    int menu;
    int own;
    int slot;
    int x;
    int y;
    const char* name;
  };
  const Case cases[] = {
      {12, 10, 0, 124, 35, "crafting table"},
      {8, 3, 0, 27, 47, "anvil"},
      {13, 2, 0, 15, 47, "enchanting table"},
      {9, 1, 0, 136, 110, "beacon"},
      {18, 4, 0, 13, 26, "loom"},
      {23, 3, 0, 15, 15, "cartography table"},
      {21, 4, 0, 8, 48, "smithing table"},
      {24, 2, 0, 20, 33, "stonecutter"},
      {15, 3, 0, 49, 19, "grindstone"},
      {7, 10, 9, 134, 35, "crafter"},
  };
  const int width = 320;
  const int height = 240;
  const int scale = 2;
  for (const Case& c : cases) {
    ContainerWindow window;
    window.window = 1;
    window.menu_type = c.menu;
    window.slots.assign(static_cast<std::size_t>(c.own + 36), ItemStack{});
    int left = 0, top = 0;
    check(container_screen_panel_origin(window, &gui, width, height, scale, &left, &top),
          (std::string("real ") + c.name + " panel origin").c_str());
    const int mouse_x = left + (c.x + 8) * scale;
    const int mouse_y = top + (c.y + 8) * scale;
    check(container_screen_slot_at_frame(window, &gui, mouse_x, mouse_y, width, height, scale) ==
              c.slot,
          (std::string("real ") + c.name + " slot hit-test at GUI scale 2").c_str());
  }
}

} // namespace

int main() {
  test_open_screen();
  test_container_close();
  test_content_and_slots();
  test_click_body();
  test_drag_and_gather_body();
  test_cursor_item();
  test_container_data();
  test_furnace_band();
  test_real_hit_test();
  test_screen();
  test_real_panels();
  if (failures != 0) {
    std::printf("client container: %d check(s) failed\n", failures);
    return 1;
  }
  std::printf("client container: all checks passed\n");
  return 0;
}
