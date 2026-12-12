# SPDX-License-Identifier: Apache-2.0
#
# Extracts the C code blocks of a guide chapter (docs/guide/*.md) into one C
# file, so that the build compiles every snippet the guide shows. Runs as a
# script, on the host, so cross builds can use it too:
#
#   cmake -DIN=<chapter.md> -DOUT=<out.c> -P KamakGuideSnippets.cmake
#
# A block starts with a line that is exactly "```c" and ends with a line that
# is exactly "```". The blocks of one chapter form one translation unit, in
# order, after kamak/kamak.h and a few standard headers; so a block holds only
# declarations and definitions, never bare statements. Each block is preceded
# by a #line directive, so that a compiler error names the chapter and line.
if(NOT IN OR NOT OUT)
  message(FATAL_ERROR "usage: cmake -DIN=<chapter.md> -DOUT=<out.c> -P ${CMAKE_CURRENT_LIST_FILE}")
endif()

file(READ "${IN}" text)
string(REPLACE "\r\n" "\n" text "${text}")
set(text "\n${text}") # every fence now follows a newline

set(out "/* Generated from ${IN} by cmake/KamakGuideSnippets.cmake; do not edit. */\n")
string(APPEND out "#include <stdbool.h>\n#include <stddef.h>\n#include <stdint.h>\n")
string(APPEND out "#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n\n")
string(APPEND out "#include \"kamak/kamak.h\"\n")

set(line 0)   # line number, in the chapter, of the last newline consumed
set(blocks 0)
while(TRUE)
  string(FIND "${text}" "\n```c\n" start)
  if(start EQUAL -1)
    break()
  endif()
  # Lines before the fence, and the fence itself.
  string(SUBSTRING "${text}" 0 ${start} before)
  string(REGEX MATCHALL "\n" nl "${before}")
  list(LENGTH nl n)
  math(EXPR line "${line} + ${n} + 1")
  math(EXPR body_start "${start} + 6") # past "\n```c\n"
  string(SUBSTRING "${text}" ${body_start} -1 text)
  string(FIND "${text}" "\n```\n" end)
  if(end EQUAL -1)
    string(FIND "${text}" "\n```" end_eof REVERSE)
    string(LENGTH "${text}" len)
    math(EXPR tail "${len} - 4")
    if(end_eof EQUAL -1 OR NOT end_eof EQUAL tail)
      message(FATAL_ERROR "${IN}:${line}: unterminated code block")
    endif()
    set(end ${end_eof})
  endif()
  string(SUBSTRING "${text}" 0 ${end} body)
  math(EXPR first "${line} + 1")
  string(APPEND out "\n#line ${first} \"${IN}\"\n${body}\n")
  math(EXPR blocks "${blocks} + 1")
  # Consume the body and the closing fence. The rest of the text then starts
  # with the newline that ends the closing fence's line, whose number is kept.
  string(REGEX MATCHALL "\n" nl "${body}")
  list(LENGTH nl n)
  math(EXPR line "${first} + ${n} + 1")
  math(EXPR rest "${end} + 4")
  string(SUBSTRING "${text}" ${rest} -1 text)
endwhile()

if(blocks EQUAL 0)
  string(APPEND out "typedef int kamak_guide_no_snippets; /* ISO C forbids an empty file */\n")
endif()
file(WRITE "${OUT}" "${out}")
