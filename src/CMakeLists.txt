# +MC engine (Phase 1).
# The include root is this directory, so engine code uses e.g.
#   #include "core/log.h"     #include "net/tcp_server.h"
add_library(plusmc-core STATIC
  net/byte_buffer.cpp
  net/tcp_server.cpp
  protocol/framing.cpp
  server/client_config.cpp
  server/session.cpp
  server/status.cpp)

target_include_directories(plusmc-core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)
target_link_libraries(plusmc-core PUBLIC Threads::Threads ZLIB::ZLIB)

add_executable(plusmc main.cpp)
target_link_libraries(plusmc PRIVATE plusmc-core)

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(plusmc-core PRIVATE -Wall -Wextra)
  target_compile_options(plusmc PRIVATE -Wall -Wextra)
endif()
