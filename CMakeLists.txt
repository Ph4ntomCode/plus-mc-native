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
  add_executable(plusmc-interaction-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/interaction_test.cpp)
  target_link_libraries(plusmc-interaction-test PRIVATE plusmc-core)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(plusmc-interaction-test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME interaction
    COMMAND plusmc-interaction-test)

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
      endif()
    endif()
  else()
    message(STATUS "Python3 not found — skipping Python-based tests")
  endif()
endif()
