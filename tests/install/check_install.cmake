# SPDX-License-Identifier: Apache-2.0
#
# Installs a build tree into a scratch prefix and checks it the way a
# downstream project would use it:
#   - pkg-config (when present) resolves libdir and includedir to the
#     directories that were installed;
#   - a static install does not name a host-specific library path in its
#     exported targets;
#   - a project using find_package(mcp) configures, builds and runs.
# LIBDIR, INCLUDEDIR and BINDIR are the relative CMAKE_INSTALL_* dirs of the build.
#
#   cmake -DBUILD_DIR=... -DWORK_DIR=... -DCONFIG=... -DLIBDIR=... -DINCLUDEDIR=...
#         -DBINDIR=... -DSHARED=ON|OFF -DGENERATOR=... -DC_COMPILER=... -DCONSUMER_DIR=...
#         -P check_install.cmake
cmake_minimum_required(VERSION 3.25)

foreach(var BUILD_DIR WORK_DIR LIBDIR INCLUDEDIR BINDIR SHARED GENERATOR C_COMPILER CONSUMER_DIR)
  if(NOT DEFINED ${var})
    message(FATAL_ERROR "check_install: ${var} is not set")
  endif()
endforeach()

set(prefix "${WORK_DIR}/root")
file(REMOVE_RECURSE "${WORK_DIR}")

function(run)
  execute_process(COMMAND ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "check_install: '${ARGN}' failed (${rc}):\n${out}")
  endif()
endfunction()

set(config_args "")
if(CONFIG)
  set(config_args --config "${CONFIG}")
endif()
run("${CMAKE_COMMAND}" --install "${BUILD_DIR}" ${config_args} --prefix "${prefix}")
set(LIBDIR_FULL "${prefix}/${LIBDIR}")
set(INCLUDEDIR_FULL "${prefix}/${INCLUDEDIR}")

# ---- pkg-config -----------------------------------------------------------------
find_program(PKG_CONFIG NAMES pkg-config pkgconf)
if(PKG_CONFIG)
  # Like FindPkgConfig, drop one that does not run: Strawberry Perl puts an
  # extensionless Perl script named pkg-config on the Windows PATH.
  execute_process(COMMAND "${PKG_CONFIG}" --version RESULT_VARIABLE rc OUTPUT_QUIET ERROR_QUIET)
  if(NOT rc EQUAL 0)
    message(STATUS "check_install: skipping pkg-config: '${PKG_CONFIG}' does not run (${rc})")
    set(PKG_CONFIG "")
  endif()
endif()
if(PKG_CONFIG)
  set(ENV{PKG_CONFIG_PATH} "${LIBDIR_FULL}/pkgconfig")
  set(ENV{PKG_CONFIG_LIBDIR} "${LIBDIR_FULL}/pkgconfig")
  foreach(kind libdir includedir)
    execute_process(COMMAND "${PKG_CONFIG}" --variable=${kind} mcp
      RESULT_VARIABLE rc OUTPUT_VARIABLE got ERROR_VARIABLE err OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT rc EQUAL 0)
      file(GLOB pcs "${LIBDIR_FULL}/pkgconfig/*")
      message(FATAL_ERROR "check_install: '${PKG_CONFIG}' --variable=${kind} mcp failed (${rc})\n"
        "stdout: ${got}\nstderr: ${err}\nin ${LIBDIR_FULL}/pkgconfig: ${pcs}")
    endif()
    string(TOUPPER "${kind}" upper)
    if(NOT IS_DIRECTORY "${got}")
      message(FATAL_ERROR "check_install: pkg-config ${kind} '${got}' does not exist")
    endif()
    file(REAL_PATH "${got}" got_real)
    file(REAL_PATH "${${upper}_FULL}" want_real)
    if(NOT got_real STREQUAL want_real)
      message(FATAL_ERROR "check_install: pkg-config ${kind} is '${got}', not '${${upper}_FULL}'")
    endif()
  endforeach()
  if(NOT EXISTS "${INCLUDEDIR_FULL}/mcp/mcp.h")
    message(FATAL_ERROR "check_install: mcp/mcp.h is not in ${INCLUDEDIR_FULL}")
  endif()
endif()

# ---- Exported targets of a static install ----------------------------------------
if(NOT SHARED)
  file(GLOB targets "${LIBDIR_FULL}/cmake/mcp/mcpTargets*.cmake")
  foreach(f IN LISTS targets)
    file(STRINGS "${f}" lines REGEX "INTERFACE_LINK_LIBRARIES \"")
    foreach(line IN LISTS lines)
      string(REGEX REPLACE "^.*INTERFACE_LINK_LIBRARIES \"([^\"]*)\".*$" "\\1" libs "${line}")
      string(REPLACE "\\$<LINK_ONLY:" "" libs "${libs}")
      string(REPLACE ">" "" libs "${libs}")
      foreach(lib IN LISTS libs)
        # A full path to a system library (/usr/lib/.../libm.so) holds only on this host.
        if(IS_ABSOLUTE "${lib}")
          message(FATAL_ERROR "check_install: ${f} links the host path ${lib}")
        endif()
      endforeach()
    endforeach()
  endforeach()
endif()

# ---- A find_package consumer -----------------------------------------------------
set(cbuild "${WORK_DIR}/consumer")
run("${CMAKE_COMMAND}" -S "${CONSUMER_DIR}" -B "${cbuild}" -G "${GENERATOR}"
  "-DCMAKE_C_COMPILER=${C_COMPILER}" "-DCMAKE_BUILD_TYPE=${CONFIG}" "-DCMAKE_PREFIX_PATH=${prefix}")
run("${CMAKE_COMMAND}" --build "${cbuild}" ${config_args})
find_program(exe mcp_consumer PATHS "${cbuild}" "${cbuild}/${CONFIG}" NO_DEFAULT_PATH)
if(NOT exe)
  message(FATAL_ERROR "check_install: the consumer was not built")
endif()
if(WIN32)
  # Windows looks for a shared libmcp on the PATH: there is no rpath.
  cmake_path(NATIVE_PATH prefix NORMALIZE prefix_native)
  set(ENV{PATH} "${prefix_native}\\${BINDIR};$ENV{PATH}")
endif()
run("${exe}")
message(STATUS "check_install: ok (${prefix})")
