# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.25)

project(mcp
  VERSION 0.1.0
  DESCRIPTION "C implementation of the Model Context Protocol"
  HOMEPAGE_URL "https://github.com/aoreshkov/libmcp"
  LANGUAGES C)

set(MCP_IS_TOP_LEVEL ${PROJECT_IS_TOP_LEVEL})

# ---- Options ---------------------------------------------------------------
option(MCP_BUILD_TESTS "Build unit tests" ${MCP_IS_TOP_LEVEL})
option(MCP_BUILD_FUZZERS "Build fuzz targets" OFF)
option(MCP_BUILD_EXAMPLES "Build example programs" ${MCP_IS_TOP_LEVEL})
option(MCP_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
option(MCP_ENABLE_HARDENING "Enable compiler/linker hardening flags" ON)
option(MCP_ENABLE_COVERAGE "Instrument for coverage (GCC/Clang)" OFF)
option(MCP_INSTALL "Generate install rules" ${MCP_IS_TOP_LEVEL})
set(MCP_SANITIZE "" CACHE STRING "Semicolon list of sanitizers: address;undefined | thread | memory")
set(MCP_FUZZ_ENGINE "standalone" CACHE STRING "Fuzz driver: libfuzzer (Clang) or standalone (replay files)")
set_property(CACHE MCP_FUZZ_ENGINE PROPERTY STRINGS libfuzzer standalone)
set(MCP_WITH_CURL "AUTO" CACHE STRING "Streamable HTTP client on libcurl: AUTO, ON or OFF")
set_property(CACHE MCP_WITH_CURL PROPERTY STRINGS AUTO ON OFF)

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
include(McpCompilerFlags)
include(GNUInstallDirs)

# ---- Library ---------------------------------------------------------------
if(BUILD_SHARED_LIBS)
  set(MCP_SHARED 1)
else()
  set(MCP_SHARED 0)
endif()

# ---- Optional dependencies ---------------------------------------------------
set(MCP_HAS_HTTP_CLIENT 0)
if(NOT MCP_WITH_CURL STREQUAL "OFF")
  if(MCP_WITH_CURL STREQUAL "ON")
    find_package(CURL 7.68 REQUIRED)
  else()
    find_package(CURL 7.68 QUIET)
  endif()
  if(CURL_FOUND)
    set(MCP_HAS_HTTP_CLIENT 1)
  endif()
endif()
message(STATUS "libmcp: Streamable HTTP client (libcurl): ${MCP_HAS_HTTP_CLIENT}")

set(MCP_GENERATED_INCLUDE_DIR "${PROJECT_BINARY_DIR}/include")
configure_file(include/mcp/config.h.in "${MCP_GENERATED_INCLUDE_DIR}/mcp/config.h" @ONLY)

add_subdirectory(src)

# ---- Examples, tests, fuzzers ------------------------------------------------
if(MCP_BUILD_EXAMPLES)
  add_subdirectory(examples)
endif()

if(MCP_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

if(MCP_BUILD_FUZZERS)
  if(NOT MCP_BUILD_TESTS)
    enable_testing()
  endif()
  add_subdirectory(fuzz)
endif()

# ---- Install / package -----------------------------------------------------
if(MCP_INSTALL)
  include(McpInstall)
endif()
