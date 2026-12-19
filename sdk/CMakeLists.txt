cmake_minimum_required(VERSION 3.24)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  project(plusmc_sdk VERSION 0.1.0 LANGUAGES C CXX)
endif()
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
get_filename_component(PLUSMC_SDK_SOURCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
add_library(plusmc-sdk INTERFACE)
add_library(plusmc::sdk ALIAS plusmc-sdk)
set_target_properties(plusmc-sdk PROPERTIES EXPORT_NAME sdk)
target_include_directories(plusmc-sdk INTERFACE
  $<BUILD_INTERFACE:${PLUSMC_SDK_SOURCE_ROOT}/src>
  $<BUILD_INTERFACE:${PLUSMC_SDK_SOURCE_ROOT}/sdk/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_compile_features(plusmc-sdk INTERFACE cxx_std_20)
install(TARGETS plusmc-sdk EXPORT plusmc-sdk-targets COMPONENT native-sdk)
install(FILES
  ${PLUSMC_SDK_SOURCE_ROOT}/src/pluginapi/plugin.h
  ${PLUSMC_SDK_SOURCE_ROOT}/src/pluginapi/plugin.hpp
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/pluginapi COMPONENT native-sdk)
install(FILES
  ${PLUSMC_SDK_SOURCE_ROOT}/sdk/include/plusmc/client.hpp
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/plusmc COMPONENT native-sdk)
install(FILES
  ${PLUSMC_SDK_SOURCE_ROOT}/sdk/include/plusmc/generated/client_abi.h
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/plusmc/generated COMPONENT native-sdk)
install(EXPORT plusmc-sdk-targets NAMESPACE plusmc::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/plusmc COMPONENT native-sdk)
configure_package_config_file(${CMAKE_CURRENT_SOURCE_DIR}/plusmc-config.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/plusmc-config.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/plusmc)
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/plusmc-config-version.cmake
  VERSION 0.1.0 COMPATIBILITY SameMajorVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/plusmc-config.cmake
  ${CMAKE_CURRENT_BINARY_DIR}/plusmc-config-version.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/plusmc COMPONENT native-sdk)
install(DIRECTORY template/ DESTINATION ${CMAKE_INSTALL_DATADIR}/plusmc/template
  COMPONENT native-sdk)
# Canonical Rust ABI definitions and the header-only Rust SDK sources are part
# of the installed SDK. The relative path keeps `sdk/rust/plusmc/src` able to
# include `sdk/abi/client_abi.rs` unchanged after installation.
install(DIRECTORY ${PLUSMC_SDK_SOURCE_ROOT}/sdk/abi/
  DESTINATION ${CMAKE_INSTALL_DATADIR}/plusmc/abi COMPONENT native-sdk)
install(DIRECTORY ${PLUSMC_SDK_SOURCE_ROOT}/sdk/rust/
  DESTINATION ${CMAKE_INSTALL_DATADIR}/plusmc/rust COMPONENT native-sdk
  PATTERN "target" EXCLUDE
  PATTERN "*.pyc" EXCLUDE
  PATTERN ".DS_Store" EXCLUDE)
install(FILES ${PLUSMC_SDK_SOURCE_ROOT}/docs/NATIVE_SDK_AUTHORING.md
  DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/plusmc COMPONENT native-sdk)
install(FILES ${PLUSMC_SDK_SOURCE_ROOT}/LICENSE.PLUGIN-API
  DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/plusmc COMPONENT native-sdk)
