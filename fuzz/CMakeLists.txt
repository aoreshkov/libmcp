# SPDX-License-Identifier: Apache-2.0
# Fuzz targets. With KAMAK_FUZZ_ENGINE=libfuzzer (Clang) they are real libFuzzer
# binaries; otherwise they link a replay driver and run over the seed corpus in CTest.

set(KAMAK_FUZZ_TARGETS fuzz_json fuzz_text fuzz_server fuzz_uritemplate fuzz_http
  fuzz_sse fuzz_client fuzz_oauth fuzz_stdio)

file(GLOB _spec_examples "${PROJECT_SOURCE_DIR}/spec/2026-07-28/examples/*/*.json")
file(GLOB _json_seeds "${CMAKE_CURRENT_SOURCE_DIR}/corpus/json/*")
file(GLOB _text_seeds "${CMAKE_CURRENT_SOURCE_DIR}/corpus/text/*")
set(fuzz_json_SEEDS ${_json_seeds} ${_spec_examples})
set(fuzz_text_SEEDS ${_text_seeds} ${_json_seeds})
file(GLOB fuzz_server_SEEDS "${CMAKE_CURRENT_SOURCE_DIR}/corpus/server/*")
file(GLOB fuzz_uritemplate_SEEDS "${CMAKE_CURRENT_SOURCE_DIR}/corpus/uritemplate/*")
file(GLOB fuzz_http_SEEDS "${CMAKE_CURRENT_SOURCE_DIR}/corpus/http/*")
file(GLOB fuzz_sse_SEEDS "${CMAKE_CURRENT_SOURCE_DIR}/corpus/sse/*")
file(GLOB fuzz_client_SEEDS "${CMAKE_CURRENT_SOURCE_DIR}/corpus/client/*")
file(GLOB fuzz_oauth_SEEDS "${CMAKE_CURRENT_SOURCE_DIR}/corpus/oauth/*")
file(GLOB fuzz_stdio_SEEDS "${CMAKE_CURRENT_SOURCE_DIR}/corpus/stdio/*")

foreach(t IN LISTS KAMAK_FUZZ_TARGETS)
  if(KAMAK_FUZZ_ENGINE STREQUAL "libfuzzer")
    add_executable(${t} ${t}.c)
    target_link_options(${t} PRIVATE -fsanitize=fuzzer)
  else()
    add_executable(${t} ${t}.c standalone_main.c)
  endif()
  target_link_libraries(${t} PRIVATE kamak_testlib)
  target_include_directories(${t} PRIVATE "${PROJECT_SOURCE_DIR}/src/core"
    "${PROJECT_SOURCE_DIR}/src/transport" "${PROJECT_SOURCE_DIR}/src/protocol"
    "${PROJECT_SOURCE_DIR}/src/client" "${PROJECT_SOURCE_DIR}/src/jsonrpc")
  kamak_target_warnings(${t})
  if(MSVC)
    target_compile_definitions(${t} PRIVATE _CRT_SECURE_NO_WARNINGS)
  endif()
  if(KAMAK_FUZZ_ENGINE STREQUAL "libfuzzer")
    add_test(NAME ${t}_seeds COMMAND ${t} -runs=0 ${${t}_SEEDS})
  else()
    add_test(NAME ${t}_seeds COMMAND ${t} ${${t}_SEEDS})
  endif()
endforeach()

if(NOT KAMAK_FUZZ_ENGINE STREQUAL "libfuzzer")
  # The replay driver must fail on an input it cannot read (here a directory),
  # not replay it as empty.
  add_test(NAME fuzz_replay_unreadable COMMAND fuzz_json "${CMAKE_CURRENT_SOURCE_DIR}/corpus")
  set_tests_properties(fuzz_replay_unreadable PROPERTIES
    PASS_REGULAR_EXPRESSION "cannot (read|open) ")
endif()
