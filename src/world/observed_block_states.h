// SPDX-License-Identifier: GPL-3.0-or-later
//
// Block states observed in a live vanilla 26.2 capture (146 states) and their exact clientbound network ids,
// mapped by /Users/zaid/other projects/plus-mc/tools/map_states.py via cell-level alignment of the disk chunk
// palette (names) against the clientbound palette (ids) of the same
// chunks: both storages are decoded per 4096-cell position, so only
// save/send-identical sections contribute. Regenerate, don't hand-edit.
//
#pragma once

#include <cstdint>
#include <utility>

namespace mc::world {
// {name, canonical sorted properties string} -> network state id.
inline const std::pair<const char*, const char*> kObservedBlockStates[] = {
    {"minecraft:air", ""},  // 0
    {"minecraft:stone", ""},  // 1
    {"minecraft:granite", ""},  // 2
    {"minecraft:diorite", ""},  // 4
    {"minecraft:andesite", ""},  // 6
    {"minecraft:grass_block", "snowy=false"},  // 9
    {"minecraft:dirt", ""},  // 10
    {"minecraft:bedrock", ""},  // 85
    {"minecraft:water", "level=0"},  // 86
    {"minecraft:water", "level=1"},  // 87
    {"minecraft:water", "level=8"},  // 94
    {"minecraft:lava", "level=0"},  // 102
    {"minecraft:lava", "level=2"},  // 104
    {"minecraft:lava", "level=4"},  // 106
    {"minecraft:lava", "level=6"},  // 108
    {"minecraft:lava", "level=8"},  // 110
    {"minecraft:sand", ""},  // 118
    {"minecraft:gravel", ""},  // 124
    {"minecraft:gold_ore", ""},  // 129
    {"minecraft:deepslate_gold_ore", ""},  // 130
    {"minecraft:iron_ore", ""},  // 131
    {"minecraft:deepslate_iron_ore", ""},  // 132
    {"minecraft:coal_ore", ""},  // 133
    {"minecraft:oak_log", "axis=x"},  // 136
    {"minecraft:oak_log", "axis=y"},  // 137
    {"minecraft:oak_log", "axis=z"},  // 138
    {"minecraft:birch_log", "axis=y"},  // 143
    {"minecraft:dark_oak_log", "axis=y"},  // 155
    {"minecraft:oak_leaves", "distance=1,persistent=false,waterlogged=false"},  // 255
    {"minecraft:oak_leaves", "distance=2,persistent=false,waterlogged=false"},  // 259
    {"minecraft:oak_leaves", "distance=3,persistent=false,waterlogged=false"},  // 263
    {"minecraft:oak_leaves", "distance=4,persistent=false,waterlogged=false"},  // 267
    {"minecraft:oak_leaves", "distance=5,persistent=false,waterlogged=false"},  // 271
    {"minecraft:oak_leaves", "distance=6,persistent=false,waterlogged=false"},  // 275
    {"minecraft:birch_leaves", "distance=1,persistent=false,waterlogged=false"},  // 311
    {"minecraft:birch_leaves", "distance=2,persistent=false,waterlogged=false"},  // 315
    {"minecraft:birch_leaves", "distance=3,persistent=false,waterlogged=false"},  // 319
    {"minecraft:birch_leaves", "distance=4,persistent=false,waterlogged=false"},  // 323
    {"minecraft:dark_oak_leaves", "distance=1,persistent=false,waterlogged=false"},  // 423
    {"minecraft:dark_oak_leaves", "distance=2,persistent=false,waterlogged=false"},  // 427
    {"minecraft:dark_oak_leaves", "distance=3,persistent=false,waterlogged=false"},  // 431
    {"minecraft:dark_oak_leaves", "distance=4,persistent=false,waterlogged=false"},  // 435
    {"minecraft:dark_oak_leaves", "distance=5,persistent=false,waterlogged=false"},  // 439
    {"minecraft:lapis_ore", ""},  // 563
    {"minecraft:deepslate_lapis_ore", ""},  // 564
    {"minecraft:short_grass", ""},  // 2248
    {"minecraft:deepslate_diamond_ore", ""},  // 5308
    {"minecraft:redstone_ore", "lit=false"},  // 6882
    {"minecraft:deepslate_redstone_ore", "lit=false"},  // 6884
    {"minecraft:clay", ""},  // 6946
    {"minecraft:red_mushroom_block", "down=false,east=true,north=true,south=false,up=true,west=false"},  // 7867
    {"minecraft:red_mushroom_block", "down=false,east=true,north=true,south=false,up=false,west=false"},  // 7869
    {"minecraft:red_mushroom_block", "down=false,east=true,north=false,south=true,up=true,west=false"},  // 7871
    {"minecraft:red_mushroom_block", "down=false,east=true,north=false,south=true,up=false,west=false"},  // 7873
    {"minecraft:red_mushroom_block", "down=false,east=true,north=false,south=false,up=true,west=false"},  // 7875
    {"minecraft:red_mushroom_block", "down=false,east=true,north=false,south=false,up=false,west=false"},  // 7877
    {"minecraft:red_mushroom_block", "down=false,east=false,north=true,south=false,up=true,west=true"},  // 7882
    {"minecraft:red_mushroom_block", "down=false,east=false,north=true,south=false,up=true,west=false"},  // 7883
    {"minecraft:red_mushroom_block", "down=false,east=false,north=true,south=false,up=false,west=true"},  // 7884
    {"minecraft:red_mushroom_block", "down=false,east=false,north=true,south=false,up=false,west=false"},  // 7885
    {"minecraft:red_mushroom_block", "down=false,east=false,north=false,south=true,up=true,west=true"},  // 7886
    {"minecraft:red_mushroom_block", "down=false,east=false,north=false,south=true,up=true,west=false"},  // 7887
    {"minecraft:red_mushroom_block", "down=false,east=false,north=false,south=true,up=false,west=true"},  // 7888
    {"minecraft:red_mushroom_block", "down=false,east=false,north=false,south=true,up=false,west=false"},  // 7889
    {"minecraft:red_mushroom_block", "down=false,east=false,north=false,south=false,up=true,west=true"},  // 7890
    {"minecraft:red_mushroom_block", "down=false,east=false,north=false,south=false,up=true,west=false"},  // 7891
    {"minecraft:red_mushroom_block", "down=false,east=false,north=false,south=false,up=false,west=true"},  // 7892
    {"minecraft:mushroom_stem", "down=false,east=true,north=true,south=true,up=false,west=true"},  // 7928
    {"minecraft:vine", "east=true,north=false,south=false,up=false,west=false"},  // 8373
    {"minecraft:vine", "east=false,north=true,south=false,up=false,west=false"},  // 8381
    {"minecraft:vine", "east=false,north=false,south=true,up=false,west=false"},  // 8385
    {"minecraft:vine", "east=false,north=false,south=false,up=true,west=false"},  // 8387
    {"minecraft:glow_lichen", "down=true,east=false,north=false,south=false,up=false,waterlogged=false,west=false"},  // 8453
    {"minecraft:glow_lichen", "down=false,east=true,north=true,south=false,up=false,waterlogged=false,west=false"},  // 8469
    {"minecraft:glow_lichen", "down=false,east=false,north=true,south=false,up=true,waterlogged=false,west=false"},  // 8497
    {"minecraft:glow_lichen", "down=false,east=false,north=false,south=true,up=false,waterlogged=true,west=false"},  // 8507
    {"minecraft:glow_lichen", "down=false,east=false,north=false,south=true,up=false,waterlogged=false,west=false"},  // 8509
    {"minecraft:glow_lichen", "down=false,east=false,north=false,south=false,up=true,waterlogged=true,west=true"},  // 8510
    {"minecraft:glow_lichen", "down=false,east=false,north=false,south=false,up=true,waterlogged=true,west=false"},  // 8511
    {"minecraft:glow_lichen", "down=false,east=false,north=false,south=false,up=false,waterlogged=true,west=true"},  // 8514
    {"minecraft:glow_lichen", "down=false,east=false,north=false,south=false,up=false,waterlogged=false,west=true"},  // 8516
    {"minecraft:peony", "half=upper"},  // 12921
    {"minecraft:peony", "half=lower"},  // 12922
    {"minecraft:tall_grass", "half=upper"},  // 12923
    {"minecraft:tall_grass", "half=lower"},  // 12924
    {"minecraft:amethyst_block", ""},  // 23402
    {"minecraft:budding_amethyst", ""},  // 23403
    {"minecraft:amethyst_cluster", "facing=north,waterlogged=false"},  // 23405
    {"minecraft:large_amethyst_bud", "facing=down,waterlogged=false"},  // 23427
    {"minecraft:medium_amethyst_bud", "facing=south,waterlogged=false"},  // 23433
    {"minecraft:small_amethyst_bud", "facing=north,waterlogged=false"},  // 23441
    {"minecraft:tuff", ""},  // 23452
    {"minecraft:calcite", ""},  // 27160
    {"minecraft:copper_ore", ""},  // 27790
    {"minecraft:deepslate_copper_ore", ""},  // 27791
    {"minecraft:cave_vines", "age=23,berries=true"},  // 30295
    {"minecraft:cave_vines", "age=23,berries=false"},  // 30296
    {"minecraft:cave_vines", "age=24,berries=true"},  // 30297
    {"minecraft:cave_vines", "age=24,berries=false"},  // 30298
    {"minecraft:cave_vines", "age=25,berries=true"},  // 30299
    {"minecraft:cave_vines", "age=25,berries=false"},  // 30300
    {"minecraft:cave_vines_plant", "berries=true"},  // 30301
    {"minecraft:cave_vines_plant", "berries=false"},  // 30302
    {"minecraft:spore_blossom", ""},  // 30303
    {"minecraft:azalea", ""},  // 30304
    {"minecraft:flowering_azalea", ""},  // 30305
    {"minecraft:moss_carpet", ""},  // 30306
    {"minecraft:leaf_litter", "facing=north,segment_amount=1"},  // 30339
    {"minecraft:leaf_litter", "facing=north,segment_amount=2"},  // 30340
    {"minecraft:leaf_litter", "facing=north,segment_amount=3"},  // 30341
    {"minecraft:leaf_litter", "facing=north,segment_amount=4"},  // 30342
    {"minecraft:leaf_litter", "facing=south,segment_amount=1"},  // 30343
    {"minecraft:leaf_litter", "facing=south,segment_amount=2"},  // 30344
    {"minecraft:leaf_litter", "facing=south,segment_amount=3"},  // 30345
    {"minecraft:leaf_litter", "facing=south,segment_amount=4"},  // 30346
    {"minecraft:leaf_litter", "facing=west,segment_amount=1"},  // 30347
    {"minecraft:leaf_litter", "facing=west,segment_amount=2"},  // 30348
    {"minecraft:leaf_litter", "facing=west,segment_amount=3"},  // 30349
    {"minecraft:leaf_litter", "facing=west,segment_amount=4"},  // 30350
    {"minecraft:leaf_litter", "facing=east,segment_amount=1"},  // 30351
    {"minecraft:leaf_litter", "facing=east,segment_amount=2"},  // 30352
    {"minecraft:leaf_litter", "facing=east,segment_amount=3"},  // 30353
    {"minecraft:leaf_litter", "facing=east,segment_amount=4"},  // 30354
    {"minecraft:moss_block", ""},  // 30355
    {"minecraft:big_dripleaf", "facing=north,tilt=none,waterlogged=true"},  // 30356
    {"minecraft:big_dripleaf", "facing=north,tilt=none,waterlogged=false"},  // 30357
    {"minecraft:big_dripleaf", "facing=south,tilt=none,waterlogged=true"},  // 30364
    {"minecraft:big_dripleaf", "facing=south,tilt=none,waterlogged=false"},  // 30365
    {"minecraft:big_dripleaf", "facing=west,tilt=none,waterlogged=true"},  // 30372
    {"minecraft:big_dripleaf", "facing=west,tilt=none,waterlogged=false"},  // 30373
    {"minecraft:big_dripleaf", "facing=east,tilt=none,waterlogged=false"},  // 30381
    {"minecraft:big_dripleaf_stem", "facing=north,waterlogged=true"},  // 30388
    {"minecraft:big_dripleaf_stem", "facing=south,waterlogged=true"},  // 30390
    {"minecraft:big_dripleaf_stem", "facing=south,waterlogged=false"},  // 30391
    {"minecraft:big_dripleaf_stem", "facing=west,waterlogged=true"},  // 30392
    {"minecraft:big_dripleaf_stem", "facing=west,waterlogged=false"},  // 30393
    {"minecraft:big_dripleaf_stem", "facing=east,waterlogged=true"},  // 30394
    {"minecraft:big_dripleaf_stem", "facing=east,waterlogged=false"},  // 30395
    {"minecraft:small_dripleaf", "facing=north,half=upper,waterlogged=false"},  // 30397
    {"minecraft:small_dripleaf", "facing=north,half=lower,waterlogged=true"},  // 30398
    {"minecraft:small_dripleaf", "facing=west,half=upper,waterlogged=false"},  // 30405
    {"minecraft:small_dripleaf", "facing=west,half=lower,waterlogged=true"},  // 30406
    {"minecraft:small_dripleaf", "facing=east,half=upper,waterlogged=false"},  // 30409
    {"minecraft:small_dripleaf", "facing=east,half=lower,waterlogged=true"},  // 30410
    {"minecraft:deepslate", "axis=y"},  // 30417
    {"minecraft:smooth_basalt", ""},  // 32069
};
inline const int32_t kObservedBlockStateIds[] = {
    0,
    1,
    2,
    4,
    6,
    9,
    10,
    85,
    86,
    87,
    94,
    102,
    104,
    106,
    108,
    110,
    118,
    124,
    129,
    130,
    131,
    132,
    133,
    136,
    137,
    138,
    143,
    155,
    255,
    259,
    263,
    267,
    271,
    275,
    311,
    315,
    319,
    323,
    423,
    427,
    431,
    435,
    439,
    563,
    564,
    2248,
    5308,
    6882,
    6884,
    6946,
    7867,
    7869,
    7871,
    7873,
    7875,
    7877,
    7882,
    7883,
    7884,
    7885,
    7886,
    7887,
    7888,
    7889,
    7890,
    7891,
    7892,
    7928,
    8373,
    8381,
    8385,
    8387,
    8453,
    8469,
    8497,
    8507,
    8509,
    8510,
    8511,
    8514,
    8516,
    12921,
    12922,
    12923,
    12924,
    23402,
    23403,
    23405,
    23427,
    23433,
    23441,
    23452,
    27160,
    27790,
    27791,
    30295,
    30296,
    30297,
    30298,
    30299,
    30300,
    30301,
    30302,
    30303,
    30304,
    30305,
    30306,
    30339,
    30340,
    30341,
    30342,
    30343,
    30344,
    30345,
    30346,
    30347,
    30348,
    30349,
    30350,
    30351,
    30352,
    30353,
    30354,
    30355,
    30356,
    30357,
    30364,
    30365,
    30372,
    30373,
    30381,
    30388,
    30390,
    30391,
    30392,
    30393,
    30394,
    30395,
    30397,
    30398,
    30405,
    30406,
    30409,
    30410,
    30417,
    32069,
};
inline constexpr int kObservedBlockStateCount = 146;

} // namespace mc::world
