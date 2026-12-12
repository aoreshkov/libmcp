# SPDX-License-Identifier: Apache-2.0
#
# Regenerates src/core/monocypher_prefix.h after a Monocypher update:
#
#   cmake -P scripts/gen_monocypher_prefix.cmake
cmake_minimum_required(VERSION 3.25)

get_filename_component(_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
file(READ "${_root}/third_party/monocypher/monocypher.h" _header)
# List separators would split the text; no crypto_* name contains them.
string(REPLACE ";" " " _header "${_header}")
string(REPLACE "[" " " _header "${_header}")
string(REPLACE "]" " " _header "${_header}")

# Whole identifiers that start with crypto_.
string(REGEX MATCHALL "[^A-Za-z0-9_]crypto_[a-z0-9_]+" _hits " ${_header}")
set(_names "")
foreach(hit IN LISTS _hits)
  string(REGEX MATCH "crypto_[a-z0-9_]+" name "${hit}")
  list(APPEND _names "${name}")
endforeach()
list(REMOVE_DUPLICATES _names)
list(SORT _names)

set(_width 0)
foreach(name IN LISTS _names)
  string(LENGTH "${name}" len)
  if(len GREATER _width)
    set(_width ${len})
  endif()
endforeach()

set(_defines "")
foreach(name IN LISTS _names)
  string(LENGTH "${name}" len)
  math(EXPR pad "${_width} - ${len}")
  string(REPEAT " " ${pad} spaces)
  string(APPEND _defines "#define ${name}${spaces} kamak__${name}\n")
endforeach()

file(WRITE "${_root}/src/core/monocypher_prefix.h" "\
/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Renames every Monocypher symbol to kamak__crypto_*, so a static libkamak never
 * clashes with an application's own copy of Monocypher. Generated from
 * third_party/monocypher/monocypher.h by scripts/gen_monocypher_prefix.cmake.
 */
#ifndef KAMAK_MONOCYPHER_PREFIX_H
#define KAMAK_MONOCYPHER_PREFIX_H

/* clang-format off */

${_defines}
/* clang-format on */

#endif /* KAMAK_MONOCYPHER_PREFIX_H */
")
