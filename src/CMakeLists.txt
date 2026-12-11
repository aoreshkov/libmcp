# SPDX-License-Identifier: Apache-2.0

# Portable core: must compile freestanding (no OS calls). See scripts/check_freestanding.cmake.
set(MCP_CORE_SOURCES
  auth/rs.c
  core/alloc.c
  core/arena.c
  core/base64.c
  core/buf.c
  core/crypto_monocypher.c
  core/sha256.c
  core/sort.c
  core/status.c
  core/str.c
  core/uritemplate.c
  core/utf8.c
  core/version.c
  jsonrpc/jsonrpc.c
  protocol/protocol.c
  protocol/xheader.c
  client/cache.c
  client/client.c
  client/tools.c
  server/call.c
  server/dispatch.c
  server/subs.c
  server/registry.c
  server/session.c
  server/state.c
  server/tasks.c
  transport/http_parser.c
  transport/sse.c)

# Platform layer: hosted-only code (allocator default, later sockets/processes).
set(MCP_PLATFORM_SOURCES
  core/platform_alloc_libc.c
  core/platform_os.c)

# Transports: hosted drivers around the sans-I/O engine.
set(MCP_TRANSPORT_SOURCES
  auth/loopback.c
  auth/oauth_client.c # a stub without libcurl, like the HTTP client
  transport/http.c
  transport/http_server.c
  transport/memory.c
  transport/stdio.c
  transport/stdio_client.c
  transport/http_client.c) # a stub returning MCP_ERR_UNSUPPORTED without libcurl

# Replaceable JSON backend (vendored yyjson, compiled with internal linkage).
set(MCP_BACKEND_SOURCES
  core/json_yyjson.c)

add_library(mcp_objects OBJECT ${MCP_CORE_SOURCES} ${MCP_PLATFORM_SOURCES} ${MCP_TRANSPORT_SOURCES}
  ${MCP_BACKEND_SOURCES})
target_include_directories(mcp_objects
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
    "$<BUILD_INTERFACE:${MCP_GENERATED_INCLUDE_DIR}>"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/auth"
    "${CMAKE_CURRENT_SOURCE_DIR}/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/jsonrpc"
    "${CMAKE_CURRENT_SOURCE_DIR}/protocol"
    "${CMAKE_CURRENT_SOURCE_DIR}/client"
    "${CMAKE_CURRENT_SOURCE_DIR}/server"
    "${CMAKE_CURRENT_SOURCE_DIR}/transport")
# Vendored sources are only visible to the translation unit that wraps them.
set_source_files_properties(core/crypto_monocypher.c PROPERTIES
  INCLUDE_DIRECTORIES "${PROJECT_SOURCE_DIR}/third_party/monocypher")
# yyjson.h is only visible to the backend translation unit.
set_source_files_properties(core/json_yyjson.c PROPERTIES
  INCLUDE_DIRECTORIES "${PROJECT_SOURCE_DIR}/third_party/yyjson")
target_compile_definitions(mcp_objects PRIVATE MCP_BUILDING_LIBRARY)
# pipe2(O_CLOEXEC) closes the window in which a spawn on another thread could
# inherit the stdio client's pipes. glibc and the BSDs hide it under the
# feature macros stdio_client.c uses, so that file then declares it itself.
if(NOT WIN32)
  include(CheckSymbolExists)
  set(CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE)
  check_symbol_exists(pipe2 "unistd.h" MCP_HAVE_PIPE2)
  set(CMAKE_REQUIRED_DEFINITIONS -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE=1)
  check_symbol_exists(pipe2 "unistd.h" MCP_PIPE2_DECLARED)
  # The stdio client's cwd option needs posix_spawn_file_actions_addchdir_np
  # (glibc 2.29, musl 1.1.24, FreeBSD 13.1, macOS 10.15), which the same
  # feature macros may hide.
  set(CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE)
  check_symbol_exists(posix_spawn_file_actions_addchdir_np "spawn.h" MCP_HAVE_SPAWN_CHDIR)
  set(CMAKE_REQUIRED_DEFINITIONS -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE=1 -D_DARWIN_C_SOURCE)
  check_symbol_exists(posix_spawn_file_actions_addchdir_np "spawn.h" MCP_SPAWN_CHDIR_DECLARED)
  unset(CMAKE_REQUIRED_DEFINITIONS)
  if(MCP_HAVE_SPAWN_CHDIR)
    set_property(SOURCE transport/stdio_client.c APPEND PROPERTY COMPILE_DEFINITIONS MCP_HAVE_SPAWN_CHDIR=1)
    if(NOT MCP_SPAWN_CHDIR_DECLARED)
      set_property(SOURCE transport/stdio_client.c APPEND PROPERTY COMPILE_DEFINITIONS MCP_DECLARE_SPAWN_CHDIR=1)
    endif()
  endif()
  if(MCP_HAVE_PIPE2)
    set_property(SOURCE transport/stdio_client.c APPEND PROPERTY COMPILE_DEFINITIONS MCP_HAVE_PIPE2=1)
    if(NOT MCP_PIPE2_DECLARED)
      set_property(SOURCE transport/stdio_client.c APPEND PROPERTY COMPILE_DEFINITIONS MCP_DECLARE_PIPE2=1)
    endif()
  endif()
  # accept4(SOCK_CLOEXEC) does the same for accepted sockets (sock.h).
  set(CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE)
  check_symbol_exists(accept4 "sys/socket.h" MCP_HAVE_ACCEPT4)
  set(CMAKE_REQUIRED_DEFINITIONS -D_POSIX_C_SOURCE=200809L)
  check_symbol_exists(accept4 "sys/socket.h" MCP_ACCEPT4_DECLARED)
  unset(CMAKE_REQUIRED_DEFINITIONS)
  if(MCP_HAVE_ACCEPT4)
    foreach(_mcp_src transport/http_server.c auth/loopback.c)
      set_property(SOURCE ${_mcp_src} APPEND PROPERTY COMPILE_DEFINITIONS MCP_HAVE_ACCEPT4=1)
      if(NOT MCP_ACCEPT4_DECLARED)
        set_property(SOURCE ${_mcp_src} APPEND PROPERTY COMPILE_DEFINITIONS MCP_DECLARE_ACCEPT4=1)
      endif()
    endforeach()
  endif()
endif()
set_target_properties(mcp_objects PROPERTIES POSITION_INDEPENDENT_CODE ON)
mcp_target_warnings(mcp_objects)
mcp_target_hardening(mcp_objects)
if(MCP_HAS_HTTP_CLIENT)
  target_link_libraries(mcp_objects PRIVATE CURL::libcurl) # include directories only
endif()

# ---- The installed library (static or shared per BUILD_SHARED_LIBS) ----------
add_library(mcp $<TARGET_OBJECTS:mcp_objects>)
add_library(mcp::mcp ALIAS mcp)
target_include_directories(mcp PUBLIC
  "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  "$<BUILD_INTERFACE:${MCP_GENERATED_INCLUDE_DIR}>"
  "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
target_compile_features(mcp PUBLIC c_std_11)
if(PROJECT_VERSION_MAJOR EQUAL 0)
  set(_mcp_soversion "0.${PROJECT_VERSION_MINOR}") # 0.x: every minor may break ABI
else()
  set(_mcp_soversion "${PROJECT_VERSION_MAJOR}")
endif()
set_target_properties(mcp PROPERTIES
  OUTPUT_NAME mcp
  VERSION ${PROJECT_VERSION}
  SOVERSION ${_mcp_soversion}
  C_VISIBILITY_PRESET hidden)
if(NOT MSVC)
  # Try to link it: find_library misses the libm of a gcc -m32 build on Debian
  # and Ubuntu. Link it by name: a full path would be written into the exported
  # targets of a static install.
  include(CheckCSourceCompiles)
  include(CMakePushCheckState)
  cmake_push_check_state()
  list(APPEND CMAKE_REQUIRED_LIBRARIES m)
  check_c_source_compiles("int main(void) { return 0; }" MCP_HAVE_LIBM)
  cmake_pop_check_state()
  if(MCP_HAVE_LIBM)
    target_link_libraries(mcp PRIVATE m)
  endif()
endif()
find_package(Threads REQUIRED)
target_link_libraries(mcp PRIVATE Threads::Threads)
if(MCP_HAS_HTTP_CLIENT)
  target_link_libraries(mcp PRIVATE CURL::libcurl)
endif()
if(WIN32)
  target_link_libraries(mcp PRIVATE bcrypt ws2_32 shell32 ole32) # random, sockets, browser
endif()
mcp_target_hardening(mcp)

# ---- Static library exposing internals to unit tests ------------------------
if(MCP_BUILD_TESTS OR MCP_BUILD_FUZZERS)
  add_library(mcp_testlib STATIC $<TARGET_OBJECTS:mcp_objects>)
  target_include_directories(mcp_testlib PUBLIC
    "${PROJECT_SOURCE_DIR}/include"
    "${MCP_GENERATED_INCLUDE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/auth"
    "${CMAKE_CURRENT_SOURCE_DIR}/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/jsonrpc"
    "${CMAKE_CURRENT_SOURCE_DIR}/protocol"
    "${CMAKE_CURRENT_SOURCE_DIR}/client"
    "${CMAKE_CURRENT_SOURCE_DIR}/server"
    "${CMAKE_CURRENT_SOURCE_DIR}/transport")
  target_compile_definitions(mcp_testlib PUBLIC MCP_LINK_INTERNAL)
  target_link_libraries(mcp_testlib PUBLIC Threads::Threads)
  if(MCP_HAS_HTTP_CLIENT)
    target_link_libraries(mcp_testlib PUBLIC CURL::libcurl)
  endif()
  if(WIN32)
    target_link_libraries(mcp_testlib PUBLIC bcrypt ws2_32 shell32 ole32)
  endif()
  if(MCP_HAVE_LIBM)
    target_link_libraries(mcp_testlib PUBLIC m)
  endif()
endif()

# ---- Freestanding check: the portable core must build with -ffreestanding ----
if(MCP_IS_GNU_LIKE AND NOT MSVC) # clang-cl does not take -ffreestanding
  add_library(mcp_freestanding_check OBJECT ${MCP_CORE_SOURCES})
  target_include_directories(mcp_freestanding_check PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${MCP_GENERATED_INCLUDE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/auth"
    "${CMAKE_CURRENT_SOURCE_DIR}/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/jsonrpc"
    "${CMAKE_CURRENT_SOURCE_DIR}/protocol"
    "${CMAKE_CURRENT_SOURCE_DIR}/client"
    "${CMAKE_CURRENT_SOURCE_DIR}/server"
    "${CMAKE_CURRENT_SOURCE_DIR}/transport")
  target_compile_options(mcp_freestanding_check PRIVATE -ffreestanding)
  # Like the library itself, so MCP_API is not dllimport in a shared MinGW build.
  target_compile_definitions(mcp_freestanding_check PRIVATE MCP_BUILDING_LIBRARY)
  mcp_target_warnings(mcp_freestanding_check)
endif()
