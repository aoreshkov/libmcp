# SPDX-License-Identifier: Apache-2.0
#
# Runs an example as a smoke test: it must exit with 0, print something that
# matches EXPECT, and nothing a sanitizer reports (a child process's report
# does not change the example's own exit code).
#
#   cmake -DEXPECT=REGEX -P run_example.cmake -- PROGRAM [ARGS...]
cmake_minimum_required(VERSION 3.25)

set(command "")
set(after FALSE)
math(EXPR last "${CMAKE_ARGC} - 1")
foreach(i RANGE ${last})
  if(after)
    list(APPEND command "${CMAKE_ARGV${i}}")
  elseif(CMAKE_ARGV${i} STREQUAL "--")
    set(after TRUE)
  endif()
endforeach()
if(NOT EXPECT OR NOT command)
  message(FATAL_ERROR "usage: cmake -DEXPECT=REGEX -P run_example.cmake -- PROGRAM [ARGS...]")
endif()

# Ends before CTest's own timeout, which would leave the example running.
execute_process(COMMAND ${command}
  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 60)
message("${out}${err}")
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "FAILED: exit code ${rc}")
endif()
if(NOT out MATCHES "${EXPECT}")
  message(FATAL_ERROR "FAILED: the output does not match '${EXPECT}'")
endif()
if(err MATCHES "(Address|Leak|Memory|Thread)Sanitizer|runtime error:")
  message(FATAL_ERROR "FAILED: a sanitizer reported an error")
endif()
