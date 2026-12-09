# SPDX-License-Identifier: Apache-2.0
include_guard(GLOBAL)
include(CMakePackageConfigHelpers)

install(TARGETS mcp
  EXPORT mcpTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
  INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

install(DIRECTORY "${PROJECT_SOURCE_DIR}/include/mcp"
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
  FILES_MATCHING PATTERN "*.h")
install(FILES "${MCP_GENERATED_INCLUDE_DIR}/mcp/config.h"
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/mcp)

set(MCP_CMAKE_DIR ${CMAKE_INSTALL_LIBDIR}/cmake/mcp)
install(EXPORT mcpTargets NAMESPACE mcp:: DESTINATION ${MCP_CMAKE_DIR})

if(MCP_HAS_HTTP_CLIENT AND NOT BUILD_SHARED_LIBS)
  set(MCP_CONFIG_NEEDS_CURL 1)
else()
  set(MCP_CONFIG_NEEDS_CURL 0)
endif()
configure_package_config_file(
  "${PROJECT_SOURCE_DIR}/cmake/mcpConfig.cmake.in"
  "${PROJECT_BINARY_DIR}/mcpConfig.cmake"
  INSTALL_DESTINATION ${MCP_CMAKE_DIR})
if(PROJECT_VERSION_MAJOR EQUAL 0)
  set(_compat SameMinorVersion)
else()
  set(_compat SameMajorVersion)
endif()
write_basic_package_version_file(
  "${PROJECT_BINARY_DIR}/mcpConfigVersion.cmake"
  COMPATIBILITY ${_compat})
install(FILES
  "${PROJECT_BINARY_DIR}/mcpConfig.cmake"
  "${PROJECT_BINARY_DIR}/mcpConfigVersion.cmake"
  DESTINATION ${MCP_CMAKE_DIR})

if(WIN32)
  set(MCP_PC_LIBS_PRIVATE "-lbcrypt -lws2_32 -lshell32 -lole32")
else()
  set(MCP_PC_LIBS_PRIVATE "-lm -pthread")
endif()
if(MCP_HAS_HTTP_CLIENT)
  set(MCP_PC_REQUIRES_PRIVATE "libcurl")
else()
  set(MCP_PC_REQUIRES_PRIVATE "")
endif()
# The .pc file finds the prefix from its own directory, so the install can be
# moved. Climb as many levels as CMAKE_INSTALL_LIBDIR/pkgconfig has (lib/pkgconfig
# is two, the multiarch lib/x86_64-linux-gnu/pkgconfig three). An absolute libdir
# or includedir cannot be moved: it is written as it is.
if(IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}")
  set(MCP_PC_PREFIX "${CMAKE_INSTALL_PREFIX}")
  set(MCP_PC_LIBDIR "${CMAKE_INSTALL_LIBDIR}")
else()
  file(RELATIVE_PATH _mcp_pc_up "${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_LIBDIR}/pkgconfig"
    "${CMAKE_INSTALL_PREFIX}")
  string(REGEX REPLACE "/$" "" _mcp_pc_up "${_mcp_pc_up}")
  set(MCP_PC_PREFIX "\${pcfiledir}/${_mcp_pc_up}")
  set(MCP_PC_LIBDIR "\${prefix}/${CMAKE_INSTALL_LIBDIR}")
endif()
if(IS_ABSOLUTE "${CMAKE_INSTALL_INCLUDEDIR}")
  set(MCP_PC_INCLUDEDIR "${CMAKE_INSTALL_INCLUDEDIR}")
else()
  set(MCP_PC_INCLUDEDIR "\${prefix}/${CMAKE_INSTALL_INCLUDEDIR}")
endif()
configure_file("${PROJECT_SOURCE_DIR}/cmake/mcp.pc.in" "${PROJECT_BINARY_DIR}/mcp.pc" @ONLY)
install(FILES "${PROJECT_BINARY_DIR}/mcp.pc" DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)

install(FILES "${PROJECT_SOURCE_DIR}/LICENSE" "${PROJECT_SOURCE_DIR}/NOTICE"
  DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/mcp)
