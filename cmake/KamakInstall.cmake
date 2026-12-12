# SPDX-License-Identifier: Apache-2.0
include_guard(GLOBAL)
include(CMakePackageConfigHelpers)

install(TARGETS kamak
  EXPORT kamakTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
  INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

install(DIRECTORY "${PROJECT_SOURCE_DIR}/include/kamak"
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
  FILES_MATCHING PATTERN "*.h")
install(FILES "${KAMAK_GENERATED_INCLUDE_DIR}/kamak/config.h"
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/kamak)

set(KAMAK_CMAKE_DIR ${CMAKE_INSTALL_LIBDIR}/cmake/kamak)
install(EXPORT kamakTargets NAMESPACE kamak:: DESTINATION ${KAMAK_CMAKE_DIR})

if(KAMAK_HAS_HTTP_CLIENT AND NOT BUILD_SHARED_LIBS)
  set(KAMAK_CONFIG_NEEDS_CURL 1)
else()
  set(KAMAK_CONFIG_NEEDS_CURL 0)
endif()
if(KAMAK_USE_SYSTEM_YYJSON AND NOT BUILD_SHARED_LIBS)
  set(KAMAK_CONFIG_NEEDS_YYJSON 1)
  install(FILES "${PROJECT_SOURCE_DIR}/cmake/KamakFindYyjson.cmake" DESTINATION ${KAMAK_CMAKE_DIR})
else()
  set(KAMAK_CONFIG_NEEDS_YYJSON 0)
endif()
configure_package_config_file(
  "${PROJECT_SOURCE_DIR}/cmake/kamakConfig.cmake.in"
  "${PROJECT_BINARY_DIR}/kamakConfig.cmake"
  INSTALL_DESTINATION ${KAMAK_CMAKE_DIR})
if(PROJECT_VERSION_MAJOR EQUAL 0)
  set(_compat SameMinorVersion)
else()
  set(_compat SameMajorVersion)
endif()
write_basic_package_version_file(
  "${PROJECT_BINARY_DIR}/kamakConfigVersion.cmake"
  COMPATIBILITY ${_compat})
install(FILES
  "${PROJECT_BINARY_DIR}/kamakConfig.cmake"
  "${PROJECT_BINARY_DIR}/kamakConfigVersion.cmake"
  DESTINATION ${KAMAK_CMAKE_DIR})

if(WIN32)
  set(KAMAK_PC_LIBS_PRIVATE "-lbcrypt -lws2_32 -lshell32 -lole32")
else()
  set(KAMAK_PC_LIBS_PRIVATE "-lm -pthread")
endif()
set(_kamak_pc_requires "")
if(KAMAK_HAS_HTTP_CLIENT)
  list(APPEND _kamak_pc_requires "libcurl")
endif()
if(KAMAK_USE_SYSTEM_YYJSON)
  list(APPEND _kamak_pc_requires "yyjson >= ${KAMAK_YYJSON_MIN_VERSION}") # yyjson.pc: 0.9.0 and later
endif()
list(JOIN _kamak_pc_requires ", " KAMAK_PC_REQUIRES_PRIVATE)
# The .pc file finds the prefix from its own directory, so the install can be
# moved. Climb as many levels as CMAKE_INSTALL_LIBDIR/pkgconfig has (lib/pkgconfig
# is two, the multiarch lib/x86_64-linux-gnu/pkgconfig three). An absolute libdir
# or includedir cannot be moved: it is written as it is.
if(IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}")
  set(KAMAK_PC_PREFIX "${CMAKE_INSTALL_PREFIX}")
  set(KAMAK_PC_LIBDIR "${CMAKE_INSTALL_LIBDIR}")
else()
  file(RELATIVE_PATH _kamak_pc_up "${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_LIBDIR}/pkgconfig"
    "${CMAKE_INSTALL_PREFIX}")
  string(REGEX REPLACE "/$" "" _kamak_pc_up "${_kamak_pc_up}")
  set(KAMAK_PC_PREFIX "\${pcfiledir}/${_kamak_pc_up}")
  set(KAMAK_PC_LIBDIR "\${prefix}/${CMAKE_INSTALL_LIBDIR}")
endif()
if(IS_ABSOLUTE "${CMAKE_INSTALL_INCLUDEDIR}")
  set(KAMAK_PC_INCLUDEDIR "${CMAKE_INSTALL_INCLUDEDIR}")
else()
  set(KAMAK_PC_INCLUDEDIR "\${prefix}/${CMAKE_INSTALL_INCLUDEDIR}")
endif()
configure_file("${PROJECT_SOURCE_DIR}/cmake/kamak.pc.in" "${PROJECT_BINARY_DIR}/kamak.pc" @ONLY)
install(FILES "${PROJECT_BINARY_DIR}/kamak.pc" DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)

install(FILES "${PROJECT_SOURCE_DIR}/LICENSE" "${PROJECT_SOURCE_DIR}/NOTICE"
  DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/kamak)
