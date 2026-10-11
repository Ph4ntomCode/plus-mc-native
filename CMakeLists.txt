cmake_minimum_required(VERSION 3.24)

project(plusmc
  VERSION 0.1.0
  DESCRIPTION "PlusMC — a fast, vanilla-faithful Minecraft server in C++"
  LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# ---------------------------------------------------------------------------
# Phase 0 tool: vanilla-data (downloads + extracts Mojang's vanilla data)
# ---------------------------------------------------------------------------
find_package(ZLIB REQUIRED)
find_package(CURL QUIET)

add_executable(plusmc-vanilla-data
  tools/vanilla-data/src/main.cpp)

target_include_directories(plusmc-vanilla-data PRIVATE tools/vanilla-data/src)
target_link_libraries(plusmc-vanilla-data PRIVATE ZLIB::ZLIB)

if(CURL_FOUND)
  target_link_libraries(plusmc-vanilla-data PRIVATE CURL::libcurl)
  target_compile_definitions(plusmc-vanilla-data PRIVATE HAVE_LIBCURL=1)
  message(STATUS "vanilla-data: using libcurl for downloads")
else()
  message(STATUS "vanilla-data: libcurl not found — falling back to the 'curl' CLI")
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(plusmc-vanilla-data PRIVATE -Wall -Wextra)
endif()

# ---------------------------------------------------------------------------
# Engine (Phase 1)
# ---------------------------------------------------------------------------
add_subdirectory(src)

# ---------------------------------------------------------------------------
# Tool: biome map — render the worldgen biome stage over a large area (needs
# the engine, so it is defined after the core library above)
# ---------------------------------------------------------------------------
add_executable(plusmc-biome-map tools/biome_map.cpp)
target_link_libraries(plusmc-biome-map PRIVATE plusmc-core)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(plusmc-biome-map PRIVATE -Wall -Wextra)
endif()

# ---------------------------------------------------------------------------
# Fuzz targets (opt-in; need the protocol core built above)
# ---------------------------------------------------------------------------
option(PLUSMC_BUILD_FUZZERS "Build protocol fuzz targets" OFF)
if(PLUSMC_BUILD_FUZZERS)
  add_subdirectory(fuzz)
endif()

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
include(CTest)
if(BUILD_TESTING)
  # Milestone A: NBT parser against the committed flat-world chunk fixture.
  add_executable(plusmc-nbt-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/nbt_fixture_test.cpp)
  target_link_libraries(plusmc-nbt-test PRIVATE plusmc-core)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(plusmc-nbt-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME nbt-fixture
    COMMAND plusmc-nbt-test
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/r.0.0.mca)
  # Milestone A: the chunk encoder reproduces the captured vanilla body for
  # the same chunk byte-for-byte (fixture region dir + reference hex).
  add_executable(plusmc-encode-test
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/encode_fixture_test.cpp)
  target_link_libraries(plusmc-encode-test PRIVATE plusmc-core)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(plusmc-encode-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME encode-fixture
    COMMAND plusmc-encode-test
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/chunk000_0_0_body.hex)
  # Milestone-A.5: a real overworld chunk (5- and 6-bit paletted containers,
  # fluids, multi-biome sections) also reproduces its captured vanilla body
  # byte-for-byte; see tests/encode_ow3_test.cpp.
  add_executable(plusmc-encode-ow3-test
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/encode_ow3_test.cpp)
  target_link_libraries(plusmc-encode-ow3-test PRIVATE plusmc-core)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(plusmc-encode-ow3-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME encode-ow3
    COMMAND plusmc-encode-ow3-test
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/ow3_chunk_n2m1_body.hex)
  # Milestone B: global/direct palette mode — 257 distinct block states in
  # one section, encoded at 15 bits with no palette list.
  add_executable(plusmc-encode-global-test
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/encode_global_test.cpp)
  target_link_libraries(plusmc-encode-global-test PRIVATE plusmc-core)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(plusmc-encode-global-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME encode-global
    COMMAND plusmc-encode-global-test)
  # Milestone F: block-drop resolution (tool gate, property rules, chance
  # pools) against the generated loot table.
  add_executable(plusmc-loot-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/loot_test.cpp)
  target_link_libraries(plusmc-loot-test PRIVATE plusmc-core)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(plusmc-loot-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME loot
    COMMAND plusmc-loot-test)
  # Milestone F: the drop path's Add Entity / Set Entity Data bytes, pinned
  # against the vanilla 26.2 codecs (no "present" byte before the item id).
  add_executable(plusmc-inventory-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/inventory_test.cpp)
  target_link_libraries(plusmc-inventory-test PRIVATE plusmc-core)
  if(NOT MSVC)
    target_compile_options(plusmc-inventory-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME inventory
    COMMAND plusmc-inventory-test)
  # Milestone C: the container block-entity NBT codec and the chunk round-trip
  # that carries it to disk and back.
  add_executable(plusmc-container-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/container_test.cpp)
  target_link_libraries(plusmc-container-test PRIVATE plusmc-core)
  if(NOT MSVC)
    target_compile_options(plusmc-container-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME container
    COMMAND plusmc-container-test)

  # Milestone D: the crafting recipe engine over the generated table.
  add_executable(plusmc-recipe-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/recipe_test.cpp)
  target_link_libraries(plusmc-recipe-test PRIVATE plusmc-core)
  if(NOT MSVC)
    target_compile_options(plusmc-recipe-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME recipe
    COMMAND plusmc-recipe-test)

  # Milestone D2: armor trims — the generated trim registries, the
  # smithing_trim matcher and the minecraft:trim component on the wire.
  add_executable(plusmc-trim-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/trim_test.cpp)
  target_link_libraries(plusmc-trim-test PRIVATE plusmc-core)
  if(NOT MSVC)
    target_compile_options(plusmc-trim-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME trim
    COMMAND plusmc-trim-test)

  # Milestone D2: the recipe book — the display list over the whole table, the
  # update_recipes / recipe_book_add / settings / ghost bodies, and place_recipe.
  add_executable(plusmc-recipe-book-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/recipe_book_test.cpp)
  target_link_libraries(plusmc-recipe-book-test PRIVATE plusmc-core)
  if(NOT MSVC)
    target_compile_options(plusmc-recipe-book-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME recipe-book
    COMMAND plusmc-recipe-book-test)

  # Milestone E: the furnace family — the fuel table, cooking recipe lookup,
  # the smelting tick, the block entity's timers and the experience owed.
  add_executable(plusmc-cooking-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/cooking_test.cpp)
  target_link_libraries(plusmc-cooking-test PRIVATE plusmc-core)
  if(NOT MSVC)
    target_compile_options(plusmc-cooking-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME cooking
    COMMAND plusmc-cooking-test)

  # Milestone E follow-up: experience orbs as entities — the value ladder, the
  # launch, gravity/drag/landing, the pull, merging, the lifetime and pickup.
  add_executable(plusmc-xp-orb-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/xp_orb_test.cpp)
  target_link_libraries(plusmc-xp-orb-test PRIVATE plusmc-core)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(plusmc-xp-orb-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME xp-orb
    COMMAND plusmc-xp-orb-test)

  # Phase 4 follow-up: dropped items as real server entities — the launch, the
  # box and the generous pickup area (Player.aiStep's inflate(1.0, 0.5, 1.0)),
  # the merge rule, gravity/drag, the move gate, the bounce, the 6000-tick
  # lifetime and the pickup report (world/item_entity.{h,cpp}).
  add_executable(plusmc-item-entity-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/item_entity_test.cpp)
  target_link_libraries(plusmc-item-entity-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-item-entity-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME item_entity
    COMMAND plusmc-item-entity-test)

  # Milestone I: the ground pathfinder — walkability, detours, step up/down,
  # partial paths and the bounded search.
  add_executable(plusmc-pathfinding-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/pathfinding_test.cpp)
  target_link_libraries(plusmc-pathfinding-test PRIVATE plusmc-core)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(plusmc-pathfinding-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME pathfinding
    COMMAND plusmc-pathfinding-test)

  # Milestone I: mobs — the stat table, the physics, the AI (target scan,
  # chase, melee), the external hurt path, the loot table and the packets.
  add_executable(plusmc-mob-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/mob_test.cpp)
  target_link_libraries(plusmc-mob-test PRIVATE plusmc-core)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(plusmc-mob-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME mob
    COMMAND plusmc-mob-test)

  # The serverbound packet audit: the interaction ranges every positional
  # handler validates against (the block sphere, the box-vs-centre measurement
  # and the cursor tolerance).
  add_executable(plusmc-effect-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/effect_test.cpp)
  target_link_libraries(plusmc-effect-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-effect-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME effect
    COMMAND plusmc-effect-test)

  # The milestone G follow-up: `minecraft:consumable`'s on_consume_effects list
  # — the generated table, the probability gate, applying/removing/clearing and
  # LivingEntity.randomTeleport's landing search.
  add_executable(plusmc-consume-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/consume_test.cpp)
  target_link_libraries(plusmc-consume-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-consume-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME consume
    COMMAND plusmc-consume-test)

  add_executable(plusmc-use-components-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/use_components_test.cpp)
  target_link_libraries(plusmc-use-components-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-use-components-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME use-components
    COMMAND plusmc-use-components-test)

  # The milestone G follow-up: drinking a potion — the generated
  # minecraft:potion table, the minecraft:potion_contents component (both
  # wire directions) and PotionContents.applyToLivingEntity's instant/lasting
  # split, plus /give's item[potion_contents={...}] argument form.
  add_executable(plusmc-potion-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/potion_test.cpp)
  target_link_libraries(plusmc-potion-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-potion-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME potion
    COMMAND plusmc-potion-test)

  # The milestone G follow-up: thrown potions — `ThrowablePotionItem.use`'s
  # launch, `ThrowableProjectile.tick`'s gravity/drag/clip, the three impact
  # branches (a water bottle, a splash potion's 4 x 2 x 4 falloff, a lingering
  # potion's cloud) and `AreaEffectCloud.serverTick`.
  add_executable(plusmc-potion-projectile-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/potion_projectile_test.cpp)
  target_link_libraries(plusmc-potion-projectile-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-potion-projectile-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME potion-projectile
    COMMAND plusmc-potion-projectile-test)

  # The milestone G follow-up: fire — the generated flammability table, the
  # placement/survival rules, the water bottle's douse, the burning countdown
  # and `BaseFireBlock.entityInside`'s box walk.
  add_executable(plusmc-fire-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/fire_test.cpp)
  target_link_libraries(plusmc-fire-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-fire-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME fire
    COMMAND plusmc-fire-test)

  # Phase 4 milestone D: fluid state heights, vanilla water/lava drop-off,
  # downward and lateral spreading, waterlogging and the fluid tick queue.
  add_executable(plusmc-fluid-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/fluid_test.cpp)
  target_link_libraries(plusmc-fluid-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-fluid-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME fluid
    COMMAND plusmc-fluid-test)

  # Phase 4 milestone E seed: deterministic redstone attenuation and bounded
  # connected-component recomputation.
  add_executable(plusmc-redstone-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/redstone_test.cpp)
  target_link_libraries(plusmc-redstone-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-redstone-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME redstone
    COMMAND plusmc-redstone-test)

  # Phase 4 milestone F: piston movement, sticky pulls, and the twelve-block
  # push limit over pure world callbacks.
  add_executable(plusmc-piston-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/piston_test.cpp)
  target_link_libraries(plusmc-piston-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-piston-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME piston
    COMMAND plusmc-piston-test)

  # Phase 4 milestone G core: attack charge/critical/sweep/knockback formulas
  # and shield damage gating.
  add_executable(plusmc-combat-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/combat_test.cpp)
  target_link_libraries(plusmc-combat-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-combat-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME combat
    COMMAND plusmc-combat-test)

  # Phase 4 milestone H core: the bow's charge curve, the arrow's launch, its
  # tick order (move, then drag, then gravity), the bury and the 1200-tick
  # despawn, the damage/Power/critical/pierce/Punch rules, and the three thrown
  # items (world/projectile.{h,cpp}).
  add_executable(plusmc-projectile-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/projectile_test.cpp)
  target_link_libraries(plusmc-projectile-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-projectile-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME projectile
    COMMAND plusmc-projectile-test)

  # TNT: the generated blast-resistance table, the explosion ray-cast, the
  # visibility sample, the damage and knockback, and the primed entity's own
  # fall and fuse (world/tnt.{h,cpp}).
  add_executable(plusmc-tnt-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/tnt_test.cpp)
  target_link_libraries(plusmc-tnt-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS)
    target_compile_options(plusmc-tnt-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME tnt
    COMMAND plusmc-tnt-test)

  # Phase 4 milestone L: villager trading — the generated trade table, the
  # offer arithmetic (modified cost, uses, demand, special prices), the
  # without-duplicates pick and the villager's xp/level bookkeeping
  # (world/trade.{h,cpp}).
  add_executable(plusmc-trade-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/trade_test.cpp)
  target_link_libraries(plusmc-trade-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-trade-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME trade
    COMMAND plusmc-trade-test)

  # Phase 4 milestone M: statistics and the scoreboard — the two registry
  # orders (the nine stat types, the 77 custom stats), the criterion names,
  # and the scoreboard's objectives/scores/display slots/teams with their
  # change log (world/stats.{h,cpp}, world/scoreboard.{h,cpp}).
  add_executable(plusmc-stats-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/stats_test.cpp)
  target_link_libraries(plusmc-stats-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-stats-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME stats
    COMMAND plusmc-stats-test)

  add_executable(plusmc-scoreboard-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/scoreboard_test.cpp)
  target_link_libraries(plusmc-scoreboard-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-scoreboard-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME scoreboard
    COMMAND plusmc-scoreboard-test)

  # ...and the milestone's packets: the award-stats, objective, score, reset,
  # display-slot and team builders pinned byte-for-byte against the 26.2
  # codecs (server/scoreboard_packets.h).
  add_executable(plusmc-scoreboard-packets-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/scoreboard_packets_test.cpp)
  target_link_libraries(plusmc-scoreboard-packets-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-scoreboard-packets-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME scoreboard-packets
    COMMAND plusmc-scoreboard-packets-test)

  # Milestone N: the advancement registry, the progress/requirements model, the
  # trigger events, the visibility walk and the flush (world/advancement.h).
  add_executable(plusmc-advancement-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/advancement_test.cpp)
  target_link_libraries(plusmc-advancement-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-advancement-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME advancement
    COMMAND plusmc-advancement-test)

  # ...and the milestone's packets: update_advancements and
  # select_advancements_tab pinned byte-for-byte against the 26.2 codecs
  # (server/advancement_packets.h).
  add_executable(plusmc-advancement-packets-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/advancement_packets_test.cpp)
  target_link_libraries(plusmc-advancement-packets-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-advancement-packets-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME advancement-packets
    COMMAND plusmc-advancement-packets-test)

  # ...and the store's save codec: the progress rows and known recipes
  # round-tripping through the file's NBT, the reload a fresh model adopts, and
  # the rows a reader must skip (world/advancement_save.{h,cpp}).
  add_executable(plusmc-advancement-save-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/advancement_save_test.cpp)
  target_link_libraries(plusmc-advancement-save-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-advancement-save-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME advancement-save
    COMMAND plusmc-advancement-save-test)

  # Milestone J: the random-tick pass — the generated randomly-ticking table,
  # the crop's growth speed and light gate, the leaf's distance and decay, the
  # per-section tick count and the pass's own sampling (world/random_tick.h,
  # world/crop.h, world/leaves.h).
  add_executable(plusmc-random-tick-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/random_tick_test.cpp)
  target_link_libraries(plusmc-random-tick-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-random-tick-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME random_tick
    COMMAND plusmc-random-tick-test)

  # Phase 4 milestone C: natural spawning — the generated biome spawn lists and
  # their renormalization, `SpawnState`'s caps and charges, the light/placement/
  # distance gates, the pass over a dark and a lit platform, and
  # `Mob.checkDespawn`.
  add_executable(plusmc-mob-spawn-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/mob_spawn_test.cpp)
  target_link_libraries(plusmc-mob-spawn-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-mob-spawn-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME mob_spawn
    COMMAND plusmc-mob-spawn-test)

  # Phase 4: the mob population's save codec — entity ids and the animal state
  # that references them (`Mate`, `Parent`, the love clocks) round-tripping
  # through the file's NBT, the id counter never falling behind its own rows,
  # a villager's rebuilt offers, and the rows a reader must skip
  # (world/mob_save.{h,cpp}).
  add_executable(plusmc-mob-save-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/mob_save_test.cpp)
  target_link_libraries(plusmc-mob-save-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-mob-save-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME mob_save
    COMMAND plusmc-mob-save-test)

  # Milestone H: weather — the generated biome climate table, the rain/thunder
  # cycle and its levels, `Level.precipitationAt`, the cauldron's
  # `handlePrecipitation` and `tickChunk`'s one-in-48 sample.
  add_executable(plusmc-weather-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/weather_test.cpp)
  target_link_libraries(plusmc-weather-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-weather-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME weather
    COMMAND plusmc-weather-test)

  # The milestone G follow-up: brewing a potion in world — the generated
  # brewing table (PotionBrewing.addVanillaMixes), its lookups and `mix`, the
  # brewing stand's 400-tick serverTick, the `has_bottle_0..2` bits, the
  # ingredient's crafting remainder and the block entity's NBT round-trip.
  add_executable(plusmc-brewing-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/brewing_test.cpp)
  target_link_libraries(plusmc-brewing-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-brewing-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME brewing
    COMMAND plusmc-brewing-test)

  add_executable(plusmc-enchantment-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/enchant_test.cpp)
  target_link_libraries(plusmc-enchantment-test PRIVATE plusmc-core)
  if(WARNINGS_AS_ERRORS OR PLUSMC_WERROR)
    target_compile_options(plusmc-enchantment-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME enchant
    COMMAND plusmc-enchantment-test)

  add_executable(plusmc-interaction-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/interaction_test.cpp)
  target_link_libraries(plusmc-interaction-test PRIVATE plusmc-core)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(plusmc-interaction-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME interaction
    COMMAND plusmc-interaction-test)

  # Phase 4 milestone A: the light engine — the occluding/emitting tables, the
  # nibble packing, skylight and its column search, block light's propagation,
  # and the strongest check available: whether it reproduces the light a real
  # vanilla chunk carries on disk.
  add_executable(plusmc-light-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/light_test.cpp)
  target_link_libraries(plusmc-light-test PRIVATE plusmc-core)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(plusmc-light-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME light
    COMMAND plusmc-light-test
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures)

  # Phase 4 milestone K: the overworld world generator against a real vanilla
  # dump — the seed stack, all 63 noise parameter sets, `base_3d_noise`, the
  # router's splines, `getInterpolatedNoiseValue`, and two whole noise-stage
  # chunks byte-for-byte (16 x 16 x 384 cells each). The fixtures come from
  # tools/gen_worldgen_dump.py, which boots the server jar's own registries.
  add_executable(plusmc-worldgen-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/worldgen_test.cpp)
  target_link_libraries(plusmc-worldgen-test PRIVATE plusmc-core)
  if(NOT MSVC)
    target_compile_options(plusmc-worldgen-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME worldgen
    COMMAND plusmc-worldgen-test
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/worldgen)

  # Phase 4 milestone K's feature stage: the carried worldgen registries
  # (configured/placed features, carvers, structures, structure sets and the
  # full living-entity registry) and the ore decoration pass that consumes the
  # feature registry. Needs no fixtures — the generator is compiled in.
  add_executable(plusmc-worldgen-feature-test
                 ${CMAKE_CURRENT_SOURCE_DIR}/tests/worldgen_feature_test.cpp)
  target_link_libraries(plusmc-worldgen-feature-test PRIVATE plusmc-core)
  if(NOT MSVC)
    target_compile_options(plusmc-worldgen-feature-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME worldgen-feature
    COMMAND plusmc-worldgen-feature-test)

  # Phase 4 milestone B: the engine's bridge to a living world — the light
  # section index a packet uses, which writes mark which chunks, what a relight
  # of a real overworld column costs and reports, and the clock-and-weather sky
  # darken the random-tick pass's light gate reads.
  add_executable(plusmc-world-light-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/world_light_test.cpp)
  target_link_libraries(plusmc-world-light-test PRIVATE plusmc-core)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(plusmc-world-light-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME world_light
    COMMAND plusmc-world-light-test
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures)

  # The world stores' height reads, on both backends: a write is visible to the
  # very next height question through the const interface (the read that used to
  # bind a stale overload and answer a file-backed world's pre-write height), a
  # live `modify_chunk` reference, the raw arrays of the copy `load_chunk` hands
  # the wire encoder, and a column read back from disk after a flush.
  add_executable(plusmc-heightmap-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/heightmap_test.cpp)
  target_link_libraries(plusmc-heightmap-test PRIVATE plusmc-core)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(plusmc-heightmap-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME heightmap
    COMMAND plusmc-heightmap-test
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures)

  # Milestone F: the survival layer — damage types, armour, the damage
  # pipeline, hunger, air, fall damage, eating and the packets they raise.
  add_executable(plusmc-survival-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/survival_test.cpp)
  target_link_libraries(plusmc-survival-test PRIVATE plusmc-core)
  if(NOT MSVC)
    target_compile_options(plusmc-survival-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME survival
    COMMAND plusmc-survival-test)

  add_executable(plusmc-item-table-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/item_table_test.cpp)
  target_include_directories(plusmc-item-table-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  if(NOT MSVC)
    target_compile_options(plusmc-item-table-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME item-table
    COMMAND plusmc-item-table-test)

  add_executable(plusmc-component-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/component_test.cpp)
  target_link_libraries(plusmc-component-test PRIVATE plusmc-core)
  if(NOT MSVC)
    target_compile_options(plusmc-component-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME component
    COMMAND plusmc-component-test)

  add_executable(plusmc-drop-packet-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/drop_packet_test.cpp)
  target_link_libraries(plusmc-drop-packet-test PRIVATE plusmc-core)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(plusmc-drop-packet-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME drop-packet
    COMMAND plusmc-drop-packet-test)

  # Phase-1 follow-up: the generated packet-id tables — table shape, every
  # clientbound constant resolved back to its canonical name and id, and the
  # hand-written serverbound dispatch table cross-checked id for id against
  # vanilla's own 776 registration order.
  add_executable(plusmc-protocol-ids-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/protocol_ids_test.cpp)
  target_link_libraries(plusmc-protocol-ids-test PRIVATE plusmc-core)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(plusmc-protocol-ids-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME protocol-ids
    COMMAND plusmc-protocol-ids-test)

  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    # The wire client's transcript layer (tests/wire_client.py): record a run's
    # packets to a file, replay them without a server. No binary, no fixtures.
    add_test(NAME transcript
      COMMAND ${Python3_EXECUTABLE}
              ${CMAKE_CURRENT_SOURCE_DIR}/tests/transcript_test.py)
    add_test(NAME vanilla-data-smoke
      COMMAND ${Python3_EXECUTABLE}
              ${CMAKE_CURRENT_SOURCE_DIR}/tests/vanilla_data_smoke.py
              $<TARGET_FILE:plusmc-vanilla-data>)
    if(TARGET plusmc)
      add_test(NAME status-ping
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/status_ping_test.py
                $<TARGET_FILE:plusmc>)
      # Login Plugin Request/Response needs no client-config assets.
      add_test(NAME login-plugin
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/login_plugin_test.py
                $<TARGET_FILE:plusmc>)
      # The full-join test needs extracted vanilla client-config assets
      # (generated by tools/vanilla-data + a vanilla capture; not committed).
      file(GLOB _client_config_tags
        "${CMAKE_CURRENT_SOURCE_DIR}/data/vanilla/*/clientconfig/tags.bin")
      if(_client_config_tags)
        add_test(NAME join
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/join_test.py
                  $<TARGET_FILE:plusmc>)
        add_test(NAME join-online
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/online_join_test.py
                  $<TARGET_FILE:plusmc>)
        # Phase-2 milestone A: real chunks stream from an Anvil world; the
        # streamed chunk (0,0) is byte-identical to the vanilla capture.
        add_test(NAME world-join
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/world_join_test.py
                  $<TARGET_FILE:plusmc>
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures)
        # Phase-4 milestone K integration: --worldgen streams the built-in
        # generator's overworld; the streamed chunks (0,0) and (-1,-1) are
        # cell-for-cell the vanilla noise-stage dumps, with their heightmaps,
        # biomes and light.
        add_test(NAME worldgen-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/worldgen_wire_test.py
                  $<TARGET_FILE:plusmc>
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures)
        # Phase 4's Tier-C ledger: measures how many of the 26.2 pack's biome,
        # worldgen-feature/carver/structure, enchantment, advancement and mob
        # registries this engine actually carries (docs/PLAN.md §3.1's "Tier C
        # >= 90% measured"). It reads the pack and the generated tables, so it
        # needs no server and opens no socket; `--check` asserts the ledger is
        # well-formed, and the run prints the item- and category-weighted
        # numbers into the log. It deliberately does not assert the 90%
        # threshold — that is the phase gate, and the ledger is what says how
        # far away it is.
        add_test(NAME tier-coverage
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tools/tier_c_coverage.py
                  --check --repo ${CMAKE_CURRENT_SOURCE_DIR})
        # Phase 4 milestone C: `NaturalSpawner` over the wire — a flat plains
        # chunk spawns nothing in daylight, monsters at midnight, and nothing at
        # all inside the player's own 24 blocks.
        add_test(NAME spawn-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/spawn_wire_test.py
                  $<TARGET_FILE:plusmc>
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures)
        # Join/leave churn + concurrent movement (registry broadcast safety;
        # the interesting run is under ASan).
        add_test(NAME join-churn
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/churn_test.py
                  $<TARGET_FILE:plusmc> 4)
        # Milestone C: block place/break with creative-mode inventory.
        add_test(NAME block-interact
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/block_interact_test.py
                  $<TARGET_FILE:plusmc>)
        # Phase 3 milestone C: block containers — open a chest, move items in
        # with container_click, and reopen it after a server restart.
        add_test(NAME container-gui
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/container_gui_test.py
                  $<TARGET_FILE:plusmc>)
        # Phase 3 milestone C: default chest state, double-chest pairing, and
        # splitting a pair on break.
        add_test(NAME double-chest
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/double_chest_test.py
                  $<TARGET_FILE:plusmc>)
        # Phase 3 milestone D: crafting — the 3x3 table, the player's 2x2, the
        # derived result slot, consumption and the shift-click repeat loop.
        add_test(NAME craft
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/craft_test.py
                  $<TARGET_FILE:plusmc>)
        # Phase 3 milestone D2: the recipe book — the join push
        # (update_recipes / recipe_book_settings / recipe_book_add) decodes the
        # way the client reads it, and place_recipe fills the grid from a display
        # id out of that push.
        add_test(NAME recipe-book-join
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/recipe_book_test.py
                  $<TARGET_FILE:plusmc>)
        # Milestone D: the stonecutter menu — opening it, picking a recipe over
        # container_button_click, taking the result and the selection reset.
        add_test(NAME stonecutter
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/stonecutter_test.py
                  $<TARGET_FILE:plusmc>)
        # Milestone E: the furnace cooks over the real wire protocol — lit
        # block state, flame/progress data slots, output and the experience.
        add_test(NAME furnace
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/furnace_test.py
                  $<TARGET_FILE:plusmc>)
        # Milestone F: survival over the wire — the join health push, armour
        # and its attribute modifiers, /damage and /kill, the death sequence,
        # respawning with the dropped inventory, and hunger/eating.
        add_test(NAME health
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/health_test.py
                  $<TARGET_FILE:plusmc>)
        # The milestone F follow-up, and the thing a survival world is
        # unplayable without: a broken block's drop is a *real entity* over the
        # wire — it falls and rests on the floor, two drops merge into one
        # stack (the survivor's Set Entity Data goes to 2 and the absorbed one
        # is despawned), nothing is collected from three blocks away, and
        # walking into the drop sends take_item_entity and puts the stack in
        # the player's own menu.
        add_test(NAME item-pickup-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/item_pickup_test.py
                  $<TARGET_FILE:plusmc>)
        # Milestone G: status effects and enchantment protection over the wire —
        # update_mob_effect/remove_mob_effect and their flags, the effect's own
        # attribute modifiers, /effect and /enchant, Resistance and Protection
        # turning a real hit aside, and the effect set ending with the player.
        add_test(NAME effects
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/effects_test.py
                  $<TARGET_FILE:plusmc>)
        # The milestone G follow-up: minecraft:consumable's on_consume_effects
        # over the wire — a golden apple granting Absorption and Regeneration
        # (with the absorption points eating a real hit), a milk bucket clearing
        # everything, a honey bottle removing poison alone, a chorus fruit hop
        # and a silent ominous bottle.
        add_test(NAME consume-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/consume_test.py
                  $<TARGET_FILE:plusmc>)

        # Fluid resumption: a block removed beside settled fluid schedules the
        # fluid ticks that can now flow into the opening (the shared
        # block-removal neighbour fan-out), and nothing flows while the wall
        # stands. Complements consume-wire above: that one runs the fluid tick,
        # this one proves a break can start it.
        add_test(NAME fluid-resume-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/fluid_resume_test.py
                  $<TARGET_FILE:plusmc>)
        # The live redstone graph: a redstone block beside a wire run settles it
        # through the command's own neighbour pass, the run reads the vanilla
        # 15, 14, 13 ... ladder one wire per step, a lamp beside the first wire
        # lights while one past the fifteenth step stays dark, and cutting the
        # source relaxes the run back. The bug it pins fed a wire's own power
        # back in as its neighbour's source, so every run read 15.
        add_test(NAME redstone-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/redstone_wire_test.py
                  $<TARGET_FILE:plusmc>)
        # The drain direction of the same fan-out: cutting off a stream's
        # source retracts the downstream cells, in cascade order.
        add_test(NAME fluid-retract-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/fluid_retract_test.py
                  $<TARGET_FILE:plusmc>)
        # The explosion half: a blast that opens a cell beside a pool owes it
        # a scheduled tick, and the water fills the crater.
        add_test(NAME explosion-fluid-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/explosion_fluid_test.py
                  $<TARGET_FILE:plusmc>)
        # The milestone G follow-up: drinking a potion — the potion_contents
        # component over the wire (given, decoded off the menu, and supplied by a
        # creative client), instant vs lasting effects, the glass bottle, and the
        # argument form's refusals.
        add_test(NAME potion-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/potion_test.py
                  $<TARGET_FILE:plusmc>)
        # Milestone G follow-up: brewing over the wire — the brewing stand menu
        # (41 slots, two data slots), three real brews (water bottles to awkward,
        # gunpowder to splash, dragon's breath to lingering), the has_bottle
        # block states, the level_event sound, the dropped crafting remainder
        # and the one-item cap on a bottle slot.
        add_test(NAME brewing-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/brewing_test.py
                  $<TARGET_FILE:plusmc>)
        # The milestone G follow-up: a thrown potion over the wire — the throw's
        # spawn packet, the bottle consumed, the flight, the break's level event,
        # the splash's falloff on the thrower and on a mob, and the lingering
        # cloud that keeps applying at a quarter duration.
        add_test(NAME thrown-potion-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/thrown_potion_test.py
                  $<TARGET_FILE:plusmc>)
        # The milestone G follow-up: fire over the real wire protocol —
        # flint and steel lighting real fire (and wearing out, not consumed),
        # the player catching fire and burning, and a thrown water bottle
        # dousing the block and extinguishing the player.
        add_test(NAME fire-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/fire_test.py
                  $<TARGET_FILE:plusmc>)
        # The milestone G follow-up: the per-chunk block-tick loop — a real fire
        # that spreads into a flammable neighbour and burns the hay it was lit on
        # down, observed through nothing but the block updates the loop sends.
        add_test(NAME fire-spread-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/fire_spread_test.py
                  $<TARGET_FILE:plusmc>)
        # Milestone H: weather over the real wire protocol — /weather rain and
        # clear and the four game events, a player joining into a storm, the
        # rain putting a burning player out, a lit fire rained out, and a
        # cauldron filling.
        add_test(NAME weather-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/weather_test.py
                  $<TARGET_FILE:plusmc>)
        # The TNT follow-up over the real wire protocol — a fire priming a TNT
        # block, flint and steel priming one, the fuse counting down as
        # set_entity_data, the discard and the blast (block destruction, the
        # damage and knockback on a player in the blast) and two adjacent TNT
        # blocks chaining with a short fuse.
        add_test(NAME tnt-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/tnt_wire_test.py
                  $<TARGET_FILE:plusmc>)
        # Milestone H: arrows and thrown items over the real wire protocol —
        # the bow's draw on the session clock and the 0.1 power gate, the
        # charge curve's two ends, the arrow's move-before-drag tick order, the
        # `minecraft:arrow` damage event and the armour step behind it, the
        # three throwables' fixed 1.5, and the ender pearl's teleport and 5.0.
        add_test(NAME projectile-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/projectile_wire_test.py
                  $<TARGET_FILE:plusmc>)
        # Milestone J: the per-chunk random-tick pass over the real wire
        # protocol — a wheat crop growing through every age to maturity on
        # hydrated farmland (with a mature crop as the control), a lone
        # non-persistent leaf decaying, and a persistent leaf's distance
        # relaxing to a log placed beside it and back when the log goes.
        add_test(NAME random-tick-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/random_tick_wire_test.py
                  $<TARGET_FILE:plusmc>)
        # Milestone I: mobs over the real wire protocol — /summon, a hostile
        # mob chasing and hitting the player, the player killing it for loot
        # and collected orbs, and /mobs reporting the population.
        add_test(NAME mobs
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/mobs_test.py
                  $<TARGET_FILE:plusmc>)
        # Milestone I, roster half: every mob the generated table carries is
        # summoned over the real wire protocol and must arrive with the row's own
        # entity-type id, ring position and max_health — then despawn on /mobs
        # kill, so the whole 90-row table is exercised one entity at a time.
        add_test(NAME mob-roster
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/mob_roster_test.py
                  $<TARGET_FILE:plusmc>)
        # Milestone I, breeding half: the right-click on an animal over the real
        # wire protocol — the range and food gates, setInLove and its heart
        # event, the held stack really shrinking, a birth (Add Entity + the
        # child's DATA_BABY_ID bit, the parents' orbs and heart burst), the
        # parents' 6000-tick cooldown refusing the next feeding, a baby fed up
        # and grown out of the bit by the natural tick, and — the follow-up — the
        # newborn watched for a long window against two parents at different
        # distances: the one the child is not with killed with real sword swings,
        # the survivor held still by a stone in its own head cell, and a fresh
        # adult summoned seven and a half blocks past it (the test is about a
        # minute and a half).
        add_test(NAME breeding-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/breeding_test.py
                  $<TARGET_FILE:plusmc>)
        # Phase 4 persistence: the mob population across a restart — two held
        # cows fed into love and paired (seen through /mobs list), a shutdown
        # that writes mobs.dat, a second boot on the same world dir that shows
        # the same entity ids, the same still-running love clocks and the same
        # reciprocal mate links, and a fresh summon that takes a brand-new id.
        add_test(NAME mob-persistence-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/mob_persistence_test.py
                  $<TARGET_FILE:plusmc>)
        # Phase 4 milestone L: villager trading on the wire — a summoned
        # villager's synched data, the merchant window's offers, a trade's
        # payment and reward, and the xp/level-up that follows.
        add_test(NAME villager-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/villager_test.py
                  $<TARGET_FILE:plusmc>)
        # Phase 4 milestone M: the scoreboard and the statistics screen over
        # the real protocol — an objective and its scores appear on a client
        # only once a display slot shows them, the six by-value criteria move
        # on the player tick, and mining/placing/a Q-drop move the item stats.
        add_test(NAME scoreboard-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/scoreboard_wire_test.py
                  $<TARGET_FILE:plusmc>)
        # Phase 4 milestone N: advancements over the real protocol — a fresh
        # join is told nothing, the TICK trigger's one recipe helper arrives as
        # display-less nodes behind a reset, `/give cobblestone` reveals the
        # story branch with its DisplayInfo decoded field by field, the
        # already-visible root's completion is a progress-only flush, the
        # challenge's reward reaches totalExperience, and `seen_advancements`
        # drives `select_advancements_tab`.
        add_test(NAME advancement-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/advancement_wire_test.py
                  $<TARGET_FILE:plusmc>)
        # Phase 4 milestone N's persistence: the store across a restart — the
        # tick row and the story branch earned on the wire, an autosave and a
        # shutdown that write <world>/advancements.dat, a disconnect whose
        # progress has to outlive the session, and a second boot that hands each
        # player back exactly their own rows with their own instants.
        add_test(NAME advancement-persistence-wire
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/advancement_persistence_test.py
                  $<TARGET_FILE:plusmc>)
        # ...and the order that store (and the mob population beside it) has to
        # be read in: `load_mob_population` and `load_advancement_state` both
        # document that they must run before the listener starts, and a server
        # that opened the listener first served joins whose adoption found an
        # empty store — a rejoining player's restored rows were then missing for
        # the whole session. There is no client in this one: it reads the
        # server's own log up to the port line, which is the only place that
        # order is visible (the window closes long before a client could
        # connect) — booting twice, against an unreadable `mobs.dat` and
        # `advancements.dat` and then against a real store with a row and one
        # mob, so the loads that fail *and* the loads that succeed are both
        # pinned to the near side of the listener.
        add_test(NAME startup-order
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/startup_order_test.py
                  $<TARGET_FILE:plusmc>)
        # Milestone D: commands /gamemode /tp /give /time (chat + chat_command paths).
        add_test(NAME commands
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/commands_test.py
                  $<TARGET_FILE:plusmc>)
        # Milestone E: persistence — place → save → reload byte-verified.
        add_test(NAME persistence
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/persistence_test.py
                  $<TARGET_FILE:plusmc>)
        # Milestone F: server.properties/eula/whitelist/ops + day-night cycle.
        add_test(NAME hosting
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/hosting_test.py
                  $<TARGET_FILE:plusmc>)
        # Milestone H — the Tier-A gate (docs/PLAN.md §3.1). Not another
        # per-feature test: one session walks the whole Tier-A list in order
        # (join/spawn, movement, chat, blocks, day cycle, drops, inventories,
        # containers, crafting, furnaces, XP, death/respawn, commands), so a
        # regression that only appears when two features meet fails here. It is
        # labelled `tier-a` so CI can require it as a single, named gate.
        add_test(NAME tier-a-gate
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/tier_a_gate_test.py
                  $<TARGET_FILE:plusmc>)
        set_tests_properties(tier-a-gate PROPERTIES LABELS "tier-a")
        # Phase 4's gate: the Tier-B list (docs/PLAN.md §3.1) walked in one
        # session — the tier-a-gate twin for mechanics depth. Labelled `tier-b`
        # so CI can require it as one named gate. It deliberately does not walk
        # "raid/boss basics": this engine has neither a raid nor a boss fight
        # (docs/PHASE4.md classifies those as product gaps), and the test's own
        # docstring says so rather than pretending. The Tier-C ledger
        # (`tier-coverage`) is what measures the rest of the content surface.
        add_test(NAME tier-b-gate
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/tier_b_gate_test.py
                  $<TARGET_FILE:plusmc>)
        set_tests_properties(tier-b-gate PROPERTIES LABELS "tier-b")
        # The suite's long, load-sensitive wire tests: `tier-a-gate` and
        # `join-online` drive one long (or reconnecting) socket session, and
        # `breeding-wire` watches a mob's *world*-clock walk for most of a
        # minute — a clock no test can turn into packets. Run against the other
        # three servers of a packed slice, any of them can be starved past its
        # own poll deadlines and pass when re-run alone (`docs/PHASE4.md`, "Run
        # with `-j4` the two socket-heavy tests … can lose packets to machine
        # load"; and the loaded `-j4` runs behind this change). Their waits
        # already poll to a deadline, so the missing piece is not a longer wait
        # but not sharing four cores with three other servers. `RUN_SERIAL`
        # gives each of these the machine to itself while ctest still runs the
        # other ~93 tests in parallel, so the gate as a whole stays a `-j4` gate.
        set_tests_properties(join-online tier-a-gate tier-b-gate breeding-wire
                             PROPERTIES RUN_SERIAL TRUE)

        # The load-stability proof (docs/PHASE3.md): every socket test at once,
        # three times, with each run's log kept and each test's printed steps
        # compared between repeats. Deliberately NOT `add_test`: it is minutes
        # long and is meant to be asked on purpose, not on every gate.
        #
        #   cmake --build build --target load-stability
        #
        # The target takes no arguments, because Ninja does not forward `--`
        # extras to a custom command. Anything else the harness does — more
        # repeats, a `--filter` to hammer one suspicious test — is the script
        # called directly, which is how the docs quote its runs:
        #   python3 tests/load_stability.py build --repeats 6 --filter '^mobs$'
        add_custom_target(load-stability
          COMMAND ${Python3_EXECUTABLE}
                  ${CMAKE_CURRENT_SOURCE_DIR}/tests/load_stability.py
                  ${CMAKE_BINARY_DIR} --repeats 3
          WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
          USES_TERMINAL)
      endif()
    endif()
  else()
    message(STATUS "Python3 not found — skipping Python-based tests")
  endif()
endif()
