// SPDX-License-Identifier: GPL-3.0-or-later
#include "world/enchantment.h"
#include "world/inventory_save.h"
#include "world/trim.h"
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
using namespace mc::world;
namespace nbt = mc::world::nbt;
static int failures = 0;
#define CHECK(x)                                                                                   \
  do {                                                                                             \
    if (!(x)) {                                                                                    \
      std::fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x);                                         \
      ++failures;                                                                                  \
    }                                                                                              \
  } while (0)
static std::string bytes(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
int main() {
  InventoryState state;
  PlayerInventoryState player{"00000000-0000-0000-0000-000000000001", std::vector<ItemStack>(41)};
  player.slots[0] = ItemStack::of_id(*ItemRegistry::instance().id_of("minecraft:diamond_sword"), 1);
  player.slots[0].damage = 7;
  auto plain = player.slots[0];
  player.slots[0].variant_id = "frost:blade";
  player.slots[0].variant_label = "Glacier Edge";
  CHECK(!plain.same_item(player.slots[0]));
  auto cleared = player.slots[0];
  cleared.clear();
  CHECK(cleared.variant_id.empty() && cleared.variant_label.empty());
  player.slots[0].set_enchantment(enchantment_id_of(*enchantment_by_name("minecraft:sharpness")),
                                  10);
  player.slots[0].set_enchantment(enchantment_id_of(*enchantment_by_name("minecraft:unbreaking")),
                                  3);
  player.slots[0].raw_components = {{5, {0x08, 0, 0, 0, 4, 'N', 'a', 'm', 'e'}}};
  player.slots[40] = ItemStack::of_id(*ItemRegistry::instance().id_of("minecraft:potion"), 1);
  player.slots[40].potion_contents = StackPotionContents{};
  player.slots[40].potion_contents->custom_color = 0x123456;
  player.slots[40].potion_contents->custom_name = "native retained bottle";
  player.slots[39] =
      ItemStack::of_id(*ItemRegistry::instance().id_of("minecraft:diamond_helmet"), 1);
  player.slots[39].trim = StackArmorTrim{trim_material_for_name("minecraft:gold"),
                                         trim_pattern_for_name("minecraft:ward")};
  state.players.push_back(player);
  auto encoded = inventory_state_to_nbt(state);
  auto serialized = nbt::serialize(encoded);
  auto parsed = nbt::parse(serialized.data(), serialized.size());
  InventoryState decoded;
  CHECK(parsed && inventory_state_from_nbt(*parsed, &decoded));
  CHECK(decoded.players.size() == 1 && decoded.players[0].slots.size() == 41);
  if (decoded.players.size() == 1)
    for (size_t i = 0; i < 41; ++i) {
      CHECK(decoded.players[0].slots[i].count == player.slots[i].count);
      CHECK(decoded.players[0].slots[i].same_item(player.slots[i]));
    }
  auto malformed = encoded;
  auto& items = malformed.fields[1].second.items[0].fields[1].second.items;
  items.push_back(items[0]);
  CHECK(!inventory_state_from_nbt(malformed, &decoded));
  CHECK(decoded.players.size() == 1 && decoded.players[0].slots[0].damage == 7);
  malformed = encoded;
  malformed.fields[1].second.items[0].fields[1].second.items[0].fields[1].second =
      nbt::make_string("minecraft:missing");
  CHECK(!inventory_state_from_nbt(malformed, &decoded));
  malformed = encoded;
  malformed.fields[1].second.items.push_back(malformed.fields[1].second.items[0]);
  CHECK(!inventory_state_from_nbt(malformed, &decoded));
  const auto dir = std::filesystem::temp_directory_path() /
                   ("plusmc-inventory-unit-" +
                    std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(dir);
  CHECK(write_inventory_state(dir, state));
  const auto before = bytes(dir / kInventoryStateFileName);
  CHECK(!before.empty());
  CHECK(read_inventory_state(dir, &decoded));
  CHECK(decoded.players[0].slots[0].same_item(player.slots[0]));
  state.players[0].slots[0].damage = 9;
  const auto sentinel = dir / "unrelated";
  {
    std::ofstream out(sentinel);
    out << "preserve this file";
  }
  std::error_code symlink_ec;
  std::filesystem::create_symlink(sentinel, dir / "inventory.dat.tmp", symlink_ec);
  CHECK(write_inventory_state(dir, state));
  CHECK(bytes(sentinel) == "preserve this file");
  CHECK(read_inventory_state(dir, &decoded) && decoded.players[0].slots[0].damage == 9);
  if (!symlink_ec)
    std::filesystem::remove(dir / "inventory.dat.tmp");
  state.players[0].slots[0].damage = 7;
  CHECK(write_inventory_state(dir, state));
  CHECK(read_inventory_state(dir, &decoded) && decoded.players[0].slots[0].damage == 7);
  std::filesystem::rename(dir / kInventoryStateFileName, dir / "previous");
  std::filesystem::create_directory(dir / kInventoryStateFileName);
  CHECK(!write_inventory_state(dir, state));
  CHECK(bytes(dir / "previous") == before);
  std::filesystem::remove(dir / kInventoryStateFileName);
  std::filesystem::rename(dir / "previous", dir / kInventoryStateFileName);
  state.players[0].slots[0].enchantments[0].level = 256;
  CHECK(!write_inventory_state(dir, state));
  CHECK(bytes(dir / kInventoryStateFileName) == before);
  {
    std::ofstream out(dir / kInventoryStateFileName, std::ios::binary | std::ios::trunc);
    out << "corrupt";
  }
  CHECK(!read_inventory_state(dir, &decoded));
  CHECK(decoded.players.size() == 1 && decoded.players[0].slots[0].damage == 7);
  {
    std::ofstream out(dir / kInventoryStateFileName, std::ios::binary | std::ios::trunc);
    out.seekp(17 * 1024 * 1024);
    out.put('x');
  }
  CHECK(!read_inventory_state(dir, &decoded));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directory(dir);
  state.players[0].slots[0].enchantments[0].level = 10;
  symlink_ec.clear();
  std::filesystem::create_symlink(dir / "missing", dir / kInventoryStateFileName, symlink_ec);
  if (!symlink_ec) {
    CHECK(!read_inventory_state(dir, &decoded));
    CHECK(!write_inventory_state(dir, state));
    CHECK(std::filesystem::is_symlink(dir / kInventoryStateFileName));
  }
  std::filesystem::remove_all(dir);
  CHECK(read_inventory_state(dir, &decoded) && decoded.players.empty());
  return failures ? 1 : 0;
}
