# SPDX-License-Identifier: Apache-2.0
#
# Installs a build tree into a scratch prefix and checks it the way a
# downstream project would use it:
#   - pkg-config (when present) resolves libdir and includedir to the
#     directories that were installed;
#   - a static install does not name a host-specific library path in its
#     exported targets;
#   - a project using find_package(kamak) configures, builds and runs;
#   - so does a program compiled with the flags pkg-config gives (GNU-like
#     compilers), linked with all of a static library.
# LIBDIR, INCLUDEDIR and BINDIR are the relative CMAKE_INSTALL_* dirs of the build.
#
#   cmake -DBUILD_DIR=... -DWORK_DIR=... -DCONFIG=... -DLIBDIR=... -DINCLUDEDIR=...
#         -DBINDIR=... -DSHARED=ON|OFF -DGENERATOR=... -DC_COMPILER=... -DGNU_LIKE=ON|OFF
#         -DCONSUMER_DIR=... [-DPREFIX_PATH=...]
#         -P check_install.cmake
cmake_minimum_required(VERSION 3.25)

foreach(var BUILD_DIR WORK_DIR LIBDIR INCLUDEDIR BINDIR SHARED GENERATOR C_COMPILER GNU_LIKE CONSUMER_DIR)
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
  set(saved_libdir "$ENV{PKG_CONFIG_LIBDIR}")
  set(saved_path "$ENV{PKG_CONFIG_PATH}")
  set(ENV{PKG_CONFIG_PATH} "${LIBDIR_FULL}/pkgconfig")
  set(ENV{PKG_CONFIG_LIBDIR} "${LIBDIR_FULL}/pkgconfig")
  foreach(kind libdir includedir)
    execute_process(COMMAND "${PKG_CONFIG}" --variable=${kind} kamak
      RESULT_VARIABLE rc OUTPUT_VARIABLE got ERROR_VARIABLE err OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT rc EQUAL 0)
      file(GLOB pcs "${LIBDIR_FULL}/pkgconfig/*")
      message(FATAL_ERROR "check_install: '${PKG_CONFIG}' --variable=${kind} kamak failed (${rc})\n"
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
  if(NOT EXISTS "${INCLUDEDIR_FULL}/kamak/kamak.h")
    message(FATAL_ERROR "check_install: kamak/kamak.h is not in ${INCLUDEDIR_FULL}")
  endif()
  # Back to the caller's search path: a find_package consumer of a static install
  # may need it for a dependency found through pkg-config (an installed yyjson).
  if(saved_libdir)
    set(ENV{PKG_CONFIG_LIBDIR} "${saved_libdir}")
  else()
    unset(ENV{PKG_CONFIG_LIBDIR})
  endif()
  if(saved_path)
    set(ENV{PKG_CONFIG_PATH} "${saved_path}")
  else()
    unset(ENV{PKG_CONFIG_PATH})
  endif()
endif()

# ---- Exported targets of a static install ----------------------------------------
if(NOT SHARED)
  file(GLOB targets "${LIBDIR_FULL}/cmake/kamak/kamakTargets*.cmake")
  if(NOT targets)
    message(FATAL_ERROR "check_install: no kamakTargets*.cmake in ${LIBDIR_FULL}/cmake/kamak")
  endif()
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
# The build's own CMAKE_PREFIX_PATH (separated by '|' here) is searched after the
# install, for the dependencies of a static library found there, such as an
# installed yyjson.
if(PREFIX_PATH)
  string(REPLACE "|" ";" paths "${PREFIX_PATH}")
  cmake_path(CONVERT "${paths}" TO_NATIVE_PATH_LIST paths)
  set(ENV{CMAKE_PREFIX_PATH} "${paths}")
endif()
run("${CMAKE_COMMAND}" -S "${CONSUMER_DIR}" -B "${cbuild}" -G "${GENERATOR}"
  "-DCMAKE_C_COMPILER=${C_COMPILER}" "-DCMAKE_BUILD_TYPE=${CONFIG}" "-DCMAKE_PREFIX_PATH=${prefix}")
run("${CMAKE_COMMAND}" --build "${cbuild}" ${config_args})
find_program(exe kamak_consumer PATHS "${cbuild}" "${cbuild}/${CONFIG}" NO_DEFAULT_PATH)
if(NOT exe)
  message(FATAL_ERROR "check_install: the consumer was not built")
endif()
if(WIN32)
  # Windows looks for a shared libkamak on the PATH: there is no rpath.
  cmake_path(NATIVE_PATH prefix NORMALIZE prefix_native)
  set(ENV{PATH} "${prefix_native}\\${BINDIR};$ENV{PATH}")
endif()
run("${exe}")

# ---- A pkg-config consumer -------------------------------------------------------
# The flags kamak.pc gives, for a program that links all of libkamak: the lists of
# private libraries in it are kept by hand. `pkg-config --static` would also ask
# for the private libraries of libcurl, whose development files are often not
# installed, so the static flags are put together here, with a shared libcurl.
function(pkg_config out)
  execute_process(COMMAND "${PKG_CONFIG}" ${ARGN}
    RESULT_VARIABLE rc OUTPUT_VARIABLE got ERROR_VARIABLE err OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "check_install: '${PKG_CONFIG} ${ARGN}' failed (${rc}):\n${err}")
  endif()
  set(${out} "${got}" PARENT_SCOPE)
endfunction()

if(PKG_CONFIG AND GNU_LIKE)
  if(saved_path)
    cmake_path(CONVERT "${saved_path}" TO_CMAKE_PATH_LIST paths)
    cmake_path(CONVERT "${LIBDIR_FULL}/pkgconfig;${paths}" TO_NATIVE_PATH_LIST paths)
    set(ENV{PKG_CONFIG_PATH} "${paths}")
  else()
    cmake_path(CONVERT "${LIBDIR_FULL}/pkgconfig" TO_NATIVE_PATH_LIST paths)
    set(ENV{PKG_CONFIG_PATH} "${paths}")
  endif()

  set(missing "")
  pkg_config(requires --print-requires-private kamak)
  string(REGEX MATCHALL "[^\r\n]+" requires "${requires}")
  foreach(req IN LISTS requires)
    execute_process(COMMAND "${PKG_CONFIG}" --exists "${req}" RESULT_VARIABLE rc)
    if(NOT rc EQUAL 0)
      list(APPEND missing "${req}")
    endif()
  endforeach()
  if(missing)
    message(STATUS "check_install: skipping the pkg-config consumer: no ${missing}.pc")
  else()
    pkg_config(cflags --cflags kamak)
    pkg_config(libs --libs kamak)
    set(whole "")
    if(SHARED)
      if(NOT WIN32)
        set(whole "-Wl,-rpath,${LIBDIR_FULL}")
      endif()
    else()
      file(STRINGS "${LIBDIR_FULL}/pkgconfig/kamak.pc" private REGEX "^Libs\\.private:")
      string(REGEX REPLACE "^Libs\\.private:" "" private "${private}")
      string(APPEND libs " ${private}")
      foreach(req IN LISTS requires)
        pkg_config(req_libs --libs "${req}")
        string(APPEND libs " ${req_libs}")
      endforeach()
      if(APPLE)
        set(whole "-Wl,-force_load,${LIBDIR_FULL}/libkamak.a")
      else()
        set(whole -Wl,--whole-archive "${LIBDIR_FULL}/libkamak.a" -Wl,--no-whole-archive)
      endif()
    endif()
    separate_arguments(env_flags UNIX_COMMAND "$ENV{CFLAGS} $ENV{LDFLAGS}") # e.g. -m32
    separate_arguments(cflags UNIX_COMMAND "${cflags}")
    separate_arguments(libs UNIX_COMMAND "${libs}")
    set(exe "${WORK_DIR}/pc_consumer.exe") # the suffix does no harm elsewhere
    run("${C_COMPILER}" ${env_flags} ${cflags} "${CONSUMER_DIR}/main.c" -o "${exe}" ${whole} ${libs})
    run("${exe}")
  endif()
endif()
message(STATUS "check_install: ok (${prefix})")
