# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.25)

project(kamak
  VERSION 0.1.0
  DESCRIPTION "C implementation of the Model Context Protocol"
  HOMEPAGE_URL "https://github.com/aoreshkov/libkamak"
  LANGUAGES C)

set(KAMAK_IS_TOP_LEVEL ${PROJECT_IS_TOP_LEVEL})

# ---- Options ---------------------------------------------------------------
option(KAMAK_BUILD_TESTS "Build unit tests" ${KAMAK_IS_TOP_LEVEL})
option(KAMAK_BUILD_FUZZERS "Build fuzz targets" OFF)
option(KAMAK_BUILD_EXAMPLES "Build example programs" ${KAMAK_IS_TOP_LEVEL})
option(KAMAK_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
option(KAMAK_ENABLE_HARDENING "Enable compiler/linker hardening flags" ON)
option(KAMAK_ENABLE_COVERAGE "Instrument for coverage (GCC/Clang)" OFF)
option(KAMAK_INSTALL "Generate install rules" ${KAMAK_IS_TOP_LEVEL})
set(KAMAK_SANITIZE "" CACHE STRING "Semicolon list of sanitizers: address;undefined | thread | memory")
set(KAMAK_FUZZ_ENGINE "standalone" CACHE STRING "Fuzz driver: libfuzzer (Clang) or standalone (replay files)")
set_property(CACHE KAMAK_FUZZ_ENGINE PROPERTY STRINGS libfuzzer standalone)
set(KAMAK_WITH_CURL "AUTO" CACHE STRING "Streamable HTTP client on libcurl: AUTO, ON or OFF")
set_property(CACHE KAMAK_WITH_CURL PROPERTY STRINGS AUTO ON OFF)
option(KAMAK_USE_SYSTEM_YYJSON "Build the JSON backend against an installed yyjson instead of the bundled copy" OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")
include(KamakCompilerFlags)
include(GNUInstallDirs)

# ---- Library ---------------------------------------------------------------
if(BUILD_SHARED_LIBS)
  set(KAMAK_SHARED 1)
else()
  set(KAMAK_SHARED 0)
endif()

# ---- Optional dependencies ---------------------------------------------------
set(KAMAK_HAS_HTTP_CLIENT 0)
if(NOT KAMAK_WITH_CURL STREQUAL "OFF")
  if(KAMAK_WITH_CURL STREQUAL "ON")
    find_package(CURL 7.68 REQUIRED)
  else()
    find_package(CURL 7.68 QUIET)
  endif()
  if(CURL_FOUND)
    set(KAMAK_HAS_HTTP_CLIENT 1)
  endif()
endif()
message(STATUS "libkamak: Streamable HTTP client (libcurl): ${KAMAK_HAS_HTTP_CLIENT}")

# yyjson: bundled (third_party/yyjson, compiled with internal linkage) or installed.
# The oldest supported release is also checked by src/core/json_yyjson.c.
set(KAMAK_YYJSON_MIN_VERSION_HEX "0x000A00")
set(KAMAK_YYJSON_MIN_VERSION "0.10.0")
if(KAMAK_USE_SYSTEM_YYJSON)
  include(KamakFindYyjson)
  if(NOT TARGET yyjson::yyjson)
    message(FATAL_ERROR "KAMAK_USE_SYSTEM_YYJSON is ON, but yyjson was found neither as a CMake "
      "package nor through pkg-config. Set CMAKE_PREFIX_PATH (or PKG_CONFIG_PATH) to its prefix.")
  endif()
  include(CheckCSourceCompiles)
  include(CMakePushCheckState)
  cmake_push_check_state(RESET)
  set(CMAKE_REQUIRED_LIBRARIES yyjson::yyjson)
  set(CMAKE_REQUIRED_QUIET ON)
  unset(KAMAK_YYJSON_USABLE CACHE) # check again on every configure: the prefix may change
  check_c_source_compiles("
#include <yyjson.h>
#if !defined(YYJSON_VERSION_HEX) || YYJSON_VERSION_HEX < ${KAMAK_YYJSON_MIN_VERSION_HEX}
#  error yyjson is too old
#endif
int main(void) { return yyjson_version() != 0 ? 0 : 1; }" KAMAK_YYJSON_USABLE)
  cmake_pop_check_state()
  if(NOT KAMAK_YYJSON_USABLE)
    message(FATAL_ERROR "KAMAK_USE_SYSTEM_YYJSON is ON, but the yyjson found cannot be used: it "
      "must be ${KAMAK_YYJSON_MIN_VERSION} or later, and a program must compile and link against it.")
  endif()
endif()
if(KAMAK_USE_SYSTEM_YYJSON)
  message(STATUS "libkamak: JSON backend: installed yyjson")
else()
  message(STATUS "libkamak: JSON backend: bundled yyjson")
endif()

set(KAMAK_GENERATED_INCLUDE_DIR "${PROJECT_BINARY_DIR}/include")
configure_file(include/kamak/config.h.in "${KAMAK_GENERATED_INCLUDE_DIR}/kamak/config.h" @ONLY)

add_subdirectory(src)

# ---- Examples, tests, fuzzers ------------------------------------------------
if(KAMAK_BUILD_EXAMPLES)
  add_subdirectory(examples)
endif()

if(KAMAK_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

if(KAMAK_BUILD_FUZZERS)
  if(NOT KAMAK_BUILD_TESTS)
    enable_testing()
  endif()
  add_subdirectory(fuzz)
endif()

# ---- Install / package -----------------------------------------------------
if(KAMAK_INSTALL)
  include(KamakInstall)
endif()
