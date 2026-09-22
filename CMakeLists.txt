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
