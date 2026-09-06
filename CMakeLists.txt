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
# Tests
# ---------------------------------------------------------------------------
include(CTest)
if(BUILD_TESTING)
  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    add_test(NAME vanilla-data-smoke
      COMMAND ${Python3_EXECUTABLE}
              ${CMAKE_CURRENT_SOURCE_DIR}/tests/vanilla_data_smoke.py
              $<TARGET_FILE:plusmc-vanilla-data>)
  else()
    message(STATUS "Python3 not found — skipping the vanilla-data smoke test")
  endif()
endif()
