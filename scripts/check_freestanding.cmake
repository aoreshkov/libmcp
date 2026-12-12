# SPDX-License-Identifier: Apache-2.0
#
# Keeps the portable core free of OS and hosted-libc dependencies.
#
#   cmake -DROOT=src -P scripts/check_freestanding.cmake
#
# Every C source and header under ROOT may include only the headers in
# _allowed (plus project headers in quotes), and may not call the allocator,
# stdio or the hosted part of string.h directly, except:
#   - files named platform_*.c / platform_*.h (the platform layer),
#   - files in _exempt (replaceable backends that wrap third-party code), and
#   - files in _hosted_paths (the transport drivers, the OAuth client, which
#     makes its own HTTP requests, and its loopback redirect helper). They are
#     listed one by one: the core parsers that live under transport/
#     (http_parser, sse) are checked like the rest of the core.
#
# Together with the kamak_freestanding_check CMake target (-ffreestanding), this
# keeps a future freestanding/RTOS port possible.
cmake_minimum_required(VERSION 3.25)

if(NOT DEFINED ROOT)
  set(ROOT "src")
endif()
# A relative ROOT would glob nothing below and pass: resolve it first.
get_filename_component(ROOT "${ROOT}" ABSOLUTE)

set(_allowed
  float.h limits.h stdalign.h stdarg.h stdbool.h stdckdint.h stddef.h stdint.h
  string.h # the mem*/str* functions a freestanding C23 library has
  intrin.h) # MSVC compiler intrinsics (atomics), no OS calls
set(_exempt
  core/json_yyjson.c) # JSON backend: includes yyjson.c, math.h, stdio.h, stdlib.h
set(_hosted_paths
  # Transports drive the engine with OS I/O by design.
  transport/http.c
  transport/http_client.c
  transport/http_server.c
  transport/memory.c
  transport/sock.h
  transport/stdio.c
  transport/stdio_client.c
  transport/sys.h
  auth/loopback.c # the loopback redirect listener and the browser launcher
  auth/oauth_client.c) # discovery, registration and token requests on libcurl
# The second line: string.h functions that allocate, or use a locale or global
# state. A name comes after the longer ones that start with it.
set(_forbidden "malloc|calloc|realloc|free|printf|fprintf|abort|exit"
  "strdupa|strdup|strndupa|strndup|strcoll_l|strcoll|strxfrm_l|strxfrm|strtok_r|strtok_s|strtok"
  "strerror_r|strerror_s|strerror_l|strerror|strsignal|strcasecmp|strncasecmp|_strdup")
list(JOIN _forbidden "|" _forbidden)

# Removes /* */ and // comments, scanning left to right like a C lexer would
# (string literals are not special-cased).
function(_strip_comments text out)
  set(result "")
  while(TRUE)
    string(FIND "${text}" "/*" block)
    string(FIND "${text}" "//" line)
    if(block EQUAL -1 AND line EQUAL -1)
      break()
    endif()
    if(line EQUAL -1 OR (NOT block EQUAL -1 AND block LESS line))
      string(SUBSTRING "${text}" 0 ${block} head)
      math(EXPR after "${block} + 2")
      string(SUBSTRING "${text}" ${after} -1 text)
      string(FIND "${text}" "*/" close)
      if(close EQUAL -1)
        set(text "") # unterminated comment: drop the rest
      else()
        math(EXPR after "${close} + 2")
        string(SUBSTRING "${text}" ${after} -1 text)
      endif()
      string(APPEND result "${head} ")
    else()
      string(SUBSTRING "${text}" 0 ${line} head)
      string(SUBSTRING "${text}" ${line} -1 text)
      string(FIND "${text}" "\n" nl)
      if(nl EQUAL -1)
        set(text "")
      else()
        string(SUBSTRING "${text}" ${nl} -1 text)
      endif()
      string(APPEND result "${head}")
    endif()
  endwhile()
  string(APPEND result "${text}")
  set(${out} "${result}" PARENT_SCOPE)
endfunction()

function(_count_newlines text out)
  string(REGEX REPLACE "[^\n]" "" nl "${text}")
  string(LENGTH "${nl}" n)
  set(${out} ${n} PARENT_SCOPE)
endfunction()

file(GLOB_RECURSE _files RELATIVE "${ROOT}" "${ROOT}/*.c" "${ROOT}/*.h")
list(SORT _files)
if(NOT _files)
  message(FATAL_ERROR "FAILED: no C sources under ${ROOT}")
endif()

set(_bad "")
foreach(rel IN LISTS _files)
  get_filename_component(name "${rel}" NAME)
  if(name MATCHES "^platform_" OR rel IN_LIST _exempt)
    continue()
  endif()
  if(rel IN_LIST _hosted_paths)
    continue()
  endif()

  file(READ "${ROOT}/${rel}" text)
  # List separators would split the text: mask them (they never occur in the
  # matches below, and line numbers only count newlines).
  string(REPLACE ";" " " text "${text}")
  string(REPLACE "[" " " text "${text}")
  string(REPLACE "]" " " text "${text}")

  # #include <...> lines, with their line numbers.
  set(rest "\n${text}")
  set(base 0)
  string(REGEX MATCHALL "\n[ \t]*#[ \t]*include[ \t]*<[^>\n]+>" includes "${rest}")
  foreach(m IN LISTS includes)
    string(FIND "${rest}" "${m}" pos)
    string(SUBSTRING "${rest}" 0 ${pos} before)
    _count_newlines("${before}" n)
    math(EXPR lineno "${base} + ${n} + 1")
    string(LENGTH "${m}" len)
    math(EXPR after "${pos} + ${len}")
    string(SUBSTRING "${rest}" ${after} -1 rest)
    set(base ${lineno})
    string(REGEX REPLACE ".*<([^>]+)>$" "\\1" header "${m}")
    if(NOT header IN_LIST _allowed)
      list(APPEND _bad "${rel}:${lineno}: #include <${header}> is not allowed in portable code")
    endif()
  endforeach()

  # Direct calls of _forbidden functions. Calls through a struct member (a->free(...))
  # are allowed: "->_" turns the name into a longer identifier.
  _strip_comments("${text}" code)
  string(REPLACE "->" "->_" code "${code}")
  string(REGEX MATCHALL "[^A-Za-z0-9_](${_forbidden})[ \t\r\n]*\\(" calls " ${code}")
  foreach(c IN LISTS calls)
    string(REGEX MATCH "(${_forbidden})" fn "${c}")
    list(APPEND _bad "${rel}: direct call to ${fn}() (use kamak_allocator, the platform layer or core/str.c)")
  endforeach()
endforeach()

if(_bad)
  foreach(b IN LISTS _bad)
    message(NOTICE "${b}")
  endforeach()
  message(FATAL_ERROR "FAILED: freestanding check of ${ROOT}")
endif()
message(STATUS "OK: freestanding check of ${ROOT}")
