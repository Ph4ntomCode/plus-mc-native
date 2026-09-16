// SPDX-License-Identifier: GPL-3.0-or-later
//
// 26.2 entity drops, flattened from the vanilla entity loot tables
// (generated — do not hand-edit).  Regenerate with
// tools/gen_mob_loot.py <loot_table dir> <out>.
//
// One row is one loot pool, under the model documented in the
// generator: a healthy adult mob killed by a player, bare-handed,
// with no enchantments and not on fire.  `chance` is the pool's
// probability and `min_count`/`max_count` its `set_count` range (a
// non-positive roll drops nothing, which is how vanilla encodes
// "0 or 1 spider eye" as a uniform -1..1).  Up to four `item`
// candidates mean vanilla's *one of these* pool: the drop is chosen
// uniformly among them.
#pragma once

#include <cstdint>

namespace mc::world {

struct GeneratedMobDrop {
  const char* mob;
  const char* item;
  const char* item2;
  const char* item3;
  const char* item4;
  int8_t min_count;
  int8_t max_count;
  float chance;
  bool player_kill;
};

// clang-format off
inline constexpr GeneratedMobDrop kMobDrops[] = {
    {"minecraft:zombie", "minecraft:rotten_flesh", nullptr, nullptr, nullptr, 0, 2, 1.0f, false},
    {"minecraft:zombie", "minecraft:iron_ingot", "minecraft:carrot", "minecraft:potato", nullptr, 1, 1, 0.025f, true},
    {"minecraft:spider", "minecraft:string", nullptr, nullptr, nullptr, 0, 2, 1.0f, false},
    {"minecraft:spider", "minecraft:spider_eye", nullptr, nullptr, nullptr, -1, 1, 1.0f, true},
    {"minecraft:pig", "minecraft:porkchop", nullptr, nullptr, nullptr, 1, 3, 1.0f, false},
    {"minecraft:cow", "minecraft:leather", nullptr, nullptr, nullptr, 0, 2, 1.0f, false},
    {"minecraft:cow", "minecraft:beef", nullptr, nullptr, nullptr, 1, 3, 1.0f, false},
    {"minecraft:sheep", "minecraft:mutton", nullptr, nullptr, nullptr, 1, 2, 1.0f, false},
    {"minecraft:sheep", "minecraft:white_wool", nullptr, nullptr, nullptr, 1, 1, 1.0f, false},
    {"minecraft:chicken", "minecraft:feather", nullptr, nullptr, nullptr, 0, 2, 1.0f, false},
    {"minecraft:chicken", "minecraft:chicken", nullptr, nullptr, nullptr, 1, 1, 1.0f, false},
};
inline constexpr int kMobDropCount = 11;
// clang-format on

} // namespace mc::world
