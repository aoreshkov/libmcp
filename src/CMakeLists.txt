# SPDX-License-Identifier: Apache-2.0

# Portable core: must compile freestanding (no OS calls). See scripts/check_freestanding.cmake.
set(KAMAK_CORE_SOURCES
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
set(KAMAK_PLATFORM_SOURCES
  core/platform_alloc_libc.c
  core/platform_os.c)

# Transports: hosted drivers around the sans-I/O engine.
set(KAMAK_TRANSPORT_SOURCES
  auth/loopback.c
  auth/oauth_client.c # a stub without libcurl, like the HTTP client
  transport/http.c
  transport/http_server.c
  transport/memory.c
  transport/stdio.c
  transport/stdio_client.c
  transport/http_client.c) # a stub returning KAMAK_ERR_UNSUPPORTED without libcurl

# Replaceable JSON backend: the bundled yyjson, compiled into it with internal
# linkage, or an installed yyjson (KAMAK_USE_SYSTEM_YYJSON).
set(KAMAK_BACKEND_SOURCES
  core/json_yyjson.c)

add_library(kamak_objects OBJECT ${KAMAK_CORE_SOURCES} ${KAMAK_PLATFORM_SOURCES} ${KAMAK_TRANSPORT_SOURCES}
  ${KAMAK_BACKEND_SOURCES})
target_include_directories(kamak_objects
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
    "$<BUILD_INTERFACE:${KAMAK_GENERATED_INCLUDE_DIR}>"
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
if(KAMAK_USE_SYSTEM_YYJSON)
  set_source_files_properties(core/json_yyjson.c PROPERTIES COMPILE_DEFINITIONS KAMAK_SYSTEM_YYJSON=1)
  target_link_libraries(kamak_objects PRIVATE yyjson::yyjson) # include directories only
else()
  # The bundled yyjson.h is only visible to the backend translation unit.
  set_source_files_properties(core/json_yyjson.c PROPERTIES
    INCLUDE_DIRECTORIES "${PROJECT_SOURCE_DIR}/third_party/yyjson")
endif()
target_compile_definitions(kamak_objects PRIVATE KAMAK_BUILDING_LIBRARY)
# pipe2(O_CLOEXEC) closes the window in which a spawn on another thread could
# inherit the stdio client's pipes. glibc and the BSDs hide it under the
# feature macros stdio_client.c uses, so that file then declares it itself.
if(NOT WIN32)
  include(CheckSymbolExists)
  set(CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE)
  check_symbol_exists(pipe2 "unistd.h" KAMAK_HAVE_PIPE2)
  set(CMAKE_REQUIRED_DEFINITIONS -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE=1)
  check_symbol_exists(pipe2 "unistd.h" KAMAK_PIPE2_DECLARED)
  # The stdio client's cwd option needs posix_spawn_file_actions_addchdir_np
  # (glibc 2.29, musl 1.1.24, FreeBSD 13.1, macOS 10.15), which the same
  # feature macros may hide.
  set(CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE)
  check_symbol_exists(posix_spawn_file_actions_addchdir_np "spawn.h" KAMAK_HAVE_SPAWN_CHDIR)
  set(CMAKE_REQUIRED_DEFINITIONS -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE=1 -D_DARWIN_C_SOURCE)
  check_symbol_exists(posix_spawn_file_actions_addchdir_np "spawn.h" KAMAK_SPAWN_CHDIR_DECLARED)
  unset(CMAKE_REQUIRED_DEFINITIONS)
  if(KAMAK_HAVE_SPAWN_CHDIR)
    set_property(SOURCE transport/stdio_client.c APPEND PROPERTY COMPILE_DEFINITIONS KAMAK_HAVE_SPAWN_CHDIR=1)
    if(NOT KAMAK_SPAWN_CHDIR_DECLARED)
      set_property(SOURCE transport/stdio_client.c APPEND PROPERTY COMPILE_DEFINITIONS KAMAK_DECLARE_SPAWN_CHDIR=1)
    endif()
  endif()
  if(KAMAK_HAVE_PIPE2)
    set_property(SOURCE transport/stdio_client.c APPEND PROPERTY COMPILE_DEFINITIONS KAMAK_HAVE_PIPE2=1)
    if(NOT KAMAK_PIPE2_DECLARED)
      set_property(SOURCE transport/stdio_client.c APPEND PROPERTY COMPILE_DEFINITIONS KAMAK_DECLARE_PIPE2=1)
    endif()
  endif()
  # accept4(SOCK_CLOEXEC) does the same for accepted sockets (sock.h).
  set(CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE)
  check_symbol_exists(accept4 "sys/socket.h" KAMAK_HAVE_ACCEPT4)
  set(CMAKE_REQUIRED_DEFINITIONS -D_POSIX_C_SOURCE=200809L)
  check_symbol_exists(accept4 "sys/socket.h" KAMAK_ACCEPT4_DECLARED)
  unset(CMAKE_REQUIRED_DEFINITIONS)
  if(KAMAK_HAVE_ACCEPT4)
    foreach(_kamak_src transport/http_server.c auth/loopback.c)
      set_property(SOURCE ${_kamak_src} APPEND PROPERTY COMPILE_DEFINITIONS KAMAK_HAVE_ACCEPT4=1)
      if(NOT KAMAK_ACCEPT4_DECLARED)
        set_property(SOURCE ${_kamak_src} APPEND PROPERTY COMPILE_DEFINITIONS KAMAK_DECLARE_ACCEPT4=1)
      endif()
    endforeach()
  endif()
endif()
set_target_properties(kamak_objects PROPERTIES POSITION_INDEPENDENT_CODE ON)
kamak_target_warnings(kamak_objects)
kamak_target_hardening(kamak_objects)
if(KAMAK_HAS_HTTP_CLIENT)
  target_link_libraries(kamak_objects PRIVATE CURL::libcurl) # include directories only
endif()

# ---- The installed library (static or shared per BUILD_SHARED_LIBS) ----------
add_library(kamak $<TARGET_OBJECTS:kamak_objects>)
add_library(kamak::kamak ALIAS kamak)
target_include_directories(kamak PUBLIC
  "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  "$<BUILD_INTERFACE:${KAMAK_GENERATED_INCLUDE_DIR}>"
  "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
target_compile_features(kamak PUBLIC c_std_11)
if(PROJECT_VERSION_MAJOR EQUAL 0)
  set(_kamak_soversion "0.${PROJECT_VERSION_MINOR}") # 0.x: every minor may break ABI
else()
  set(_kamak_soversion "${PROJECT_VERSION_MAJOR}")
endif()
set_target_properties(kamak PROPERTIES
  OUTPUT_NAME kamak
  VERSION ${PROJECT_VERSION}
  SOVERSION ${_kamak_soversion}
  C_VISIBILITY_PRESET hidden)
if(NOT MSVC)
  # Try to link it: find_library misses the libm of a gcc -m32 build on Debian
  # and Ubuntu. Link it by name: a full path would be written into the exported
  # targets of a static install.
  include(CheckCSourceCompiles)
  include(CMakePushCheckState)
  cmake_push_check_state()
  list(APPEND CMAKE_REQUIRED_LIBRARIES m)
  check_c_source_compiles("int main(void) { return 0; }" KAMAK_HAVE_LIBM)
  cmake_pop_check_state()
  if(KAMAK_HAVE_LIBM)
    target_link_libraries(kamak PRIVATE m)
  endif()
endif()
find_package(Threads REQUIRED)
target_link_libraries(kamak PRIVATE Threads::Threads)
if(KAMAK_HAS_HTTP_CLIENT)
  target_link_libraries(kamak PRIVATE CURL::libcurl)
endif()
if(KAMAK_USE_SYSTEM_YYJSON)
  target_link_libraries(kamak PRIVATE yyjson::yyjson)
endif()
if(WIN32)
  target_link_libraries(kamak PRIVATE bcrypt ws2_32 shell32 ole32) # random, sockets, browser
endif()
kamak_target_hardening(kamak)

# ---- Static library exposing internals to unit tests ------------------------
if(KAMAK_BUILD_TESTS OR KAMAK_BUILD_FUZZERS)
  add_library(kamak_testlib STATIC $<TARGET_OBJECTS:kamak_objects>)
  target_include_directories(kamak_testlib PUBLIC
    "${PROJECT_SOURCE_DIR}/include"
    "${KAMAK_GENERATED_INCLUDE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/auth"
    "${CMAKE_CURRENT_SOURCE_DIR}/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/jsonrpc"
    "${CMAKE_CURRENT_SOURCE_DIR}/protocol"
    "${CMAKE_CURRENT_SOURCE_DIR}/client"
    "${CMAKE_CURRENT_SOURCE_DIR}/server"
    "${CMAKE_CURRENT_SOURCE_DIR}/transport")
  target_compile_definitions(kamak_testlib PUBLIC KAMAK_LINK_INTERNAL)
  target_link_libraries(kamak_testlib PUBLIC Threads::Threads)
  if(KAMAK_HAS_HTTP_CLIENT)
    target_link_libraries(kamak_testlib PUBLIC CURL::libcurl)
  endif()
  if(KAMAK_USE_SYSTEM_YYJSON)
    target_link_libraries(kamak_testlib PUBLIC yyjson::yyjson)
  endif()
  if(WIN32)
    target_link_libraries(kamak_testlib PUBLIC bcrypt ws2_32 shell32 ole32)
  endif()
  if(KAMAK_HAVE_LIBM)
    target_link_libraries(kamak_testlib PUBLIC m)
  endif()
endif()

# ---- Freestanding check: the portable core must build with -ffreestanding ----
if(KAMAK_IS_GNU_LIKE AND NOT MSVC) # clang-cl does not take -ffreestanding
  add_library(kamak_freestanding_check OBJECT ${KAMAK_CORE_SOURCES})
  target_include_directories(kamak_freestanding_check PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${KAMAK_GENERATED_INCLUDE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/auth"
    "${CMAKE_CURRENT_SOURCE_DIR}/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/jsonrpc"
    "${CMAKE_CURRENT_SOURCE_DIR}/protocol"
    "${CMAKE_CURRENT_SOURCE_DIR}/client"
    "${CMAKE_CURRENT_SOURCE_DIR}/server"
    "${CMAKE_CURRENT_SOURCE_DIR}/transport")
  target_compile_options(kamak_freestanding_check PRIVATE -ffreestanding)
  # Like the library itself, so KAMAK_API is not dllimport in a shared MinGW build.
  target_compile_definitions(kamak_freestanding_check PRIVATE KAMAK_BUILDING_LIBRARY)
  kamak_target_warnings(kamak_freestanding_check)
endif()
