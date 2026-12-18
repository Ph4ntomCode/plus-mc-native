cmake_minimum_required(VERSION 3.24)
project(cpp_hud VERSION 1.0.0 LANGUAGES CXX)

find_package(plusmc 0.1 CONFIG REQUIRED)

add_library(cpp-hud MODULE cpp_hud.cpp)
target_link_libraries(cpp-hud PRIVATE plusmc::sdk)
set_target_properties(cpp-hud PROPERTIES PREFIX "" OUTPUT_NAME "cpp-hud")
target_compile_features(cpp-hud PRIVATE cxx_std_20)
if(MSVC)
  target_compile_options(cpp-hud PRIVATE /W4 /EHsc)
else()
  target_compile_options(cpp-hud PRIVATE -Wall -Wextra -Wpedantic)
endif()

install(TARGETS cpp-hud
  LIBRARY DESTINATION cpp-hud
  RUNTIME DESTINATION cpp-hud)
install(FILES +mc-client.toml DESTINATION cpp-hud)
