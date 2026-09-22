# +MC engine (Phase 1).
# The include root is this directory, so engine code uses e.g.
#   #include "core/log.h"     #include "net/tcp_server.h"
add_library(plusmc-core STATIC
  net/byte_buffer.cpp
  net/cipher_stream.cpp
  net/tcp_server.cpp
  protocol/framing.cpp
  protocol/packet_table.cpp
  server/client_config.cpp
  server/commands.cpp
  server/hosting.cpp
  server/online_auth.cpp
  server/session.cpp
  server/status.cpp
  server/void_chunk.cpp
  world/anvil.cpp
  world/brewing.cpp
  world/chunk.cpp
  world/block_items.cpp
  world/block_tags.cpp
  world/consume.cpp
  world/container.cpp
  world/cooking.cpp
  world/crop.cpp
  world/damage.cpp
  world/effect.cpp
  world/enchantment.cpp
  world/experience_orb.cpp
  world/fire.cpp
  world/fluid.cpp
  world/leaves.cpp
  world/light.cpp
  world/world_light.cpp
  world/mob.cpp
  world/mob_spawn.cpp
  world/random_tick.cpp
  world/redstone.cpp
  world/pathfinding.cpp
  world/survival.cpp
  world/use_components.cpp
  world/weather.cpp
  world/tnt.cpp
  world/inventory.cpp
  world/item.cpp
  world/loot.cpp
  world/memory_world.cpp
  world/nbt.cpp
  world/potion.cpp
  world/potion_projectile.cpp
  world/recipe.cpp
  world/recipe_book.cpp
  world/registry.cpp)

target_include_directories(plusmc-core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)
find_package(OpenSSL REQUIRED)
target_link_libraries(plusmc-core PUBLIC Threads::Threads ZLIB::ZLIB OpenSSL::SSL OpenSSL::Crypto)

add_executable(plusmc main.cpp)
target_link_libraries(plusmc PRIVATE plusmc-core)

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(plusmc-core PRIVATE -Wall -Wextra)
  target_compile_options(plusmc PRIVATE -Wall -Wextra)
endif()
