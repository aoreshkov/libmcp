# SPDX-License-Identifier: Apache-2.0
#
# Finds an installed yyjson and provides it as the target yyjson::yyjson:
# through yyjson's CMake package (installed by yyjson's own build) or, failing
# that, through pkg-config. Used by the build when KAMAK_USE_SYSTEM_YYJSON is
# ON, and by kamakConfig.cmake for a static libkamak built that way.
#
# yyjson installs no package version file, so the version is checked by the
# caller, from YYJSON_VERSION_HEX in yyjson.h.
if(NOT TARGET yyjson::yyjson)
  find_package(yyjson CONFIG QUIET)
endif()
if(NOT TARGET yyjson::yyjson)
  find_package(PkgConfig QUIET)
  if(PKG_CONFIG_FOUND)
    pkg_check_modules(KAMAK_YYJSON QUIET IMPORTED_TARGET yyjson)
    if(TARGET PkgConfig::KAMAK_YYJSON)
      add_library(yyjson::yyjson INTERFACE IMPORTED)
      set_target_properties(yyjson::yyjson PROPERTIES
        INTERFACE_LINK_LIBRARIES PkgConfig::KAMAK_YYJSON)
    endif()
  endif()
endif()
