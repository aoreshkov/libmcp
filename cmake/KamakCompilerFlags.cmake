# SPDX-License-Identifier: Apache-2.0
# Warning, hardening, sanitizer and coverage configuration.
include_guard(GLOBAL)
include(CheckCCompilerFlag)
include(CheckLinkerFlag)
include(CheckPIESupported)

set(CMAKE_POSITION_INDEPENDENT_CODE ON)
check_pie_supported(OUTPUT_VARIABLE _kamak_pie_msg LANGUAGES C)

set(KAMAK_IS_GNU_LIKE OFF)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  set(KAMAK_IS_GNU_LIKE ON)
endif()

# ---- Warnings (applied per target with kamak_target_warnings) -----------------
set(KAMAK_WARNING_FLAGS "")
if(MSVC)
  list(APPEND KAMAK_WARNING_FLAGS /W4 /permissive- /utf-8)
  if(KAMAK_WARNINGS_AS_ERRORS)
    list(APPEND KAMAK_WARNING_FLAGS /WX)
  endif()
elseif(KAMAK_IS_GNU_LIKE)
  list(APPEND KAMAK_WARNING_FLAGS
    -Wall -Wextra -Wpedantic
    -Wconversion -Wsign-conversion
    -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wold-style-definition
    -Wcast-qual -Wcast-align -Wpointer-arith -Wwrite-strings
    -Wvla -Wformat=2 -Wimplicit-fallthrough -Wundef
    -Wnull-dereference -Wdouble-promotion -Wredundant-decls)
  if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
    list(APPEND KAMAK_WARNING_FLAGS -Wlogical-op -Wduplicated-cond -Wduplicated-branches)
  else()
    list(APPEND KAMAK_WARNING_FLAGS -Wcomma -Wassign-enum)
  endif()
  if(KAMAK_WARNINGS_AS_ERRORS)
    list(APPEND KAMAK_WARNING_FLAGS -Werror)
  endif()
endif()

function(kamak_target_warnings target)
  target_compile_options(${target} PRIVATE ${KAMAK_WARNING_FLAGS})
  if(MSVC)
    # Standard C functions the Microsoft CRT marks deprecated (getenv, strncpy, ...) are
    # used on purpose; /sdl would turn those C4996 warnings into errors.
    target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
  endif()
endfunction()

# ---- Sanitizers, coverage, fuzzing (global so tests and deps match) -----------
set(_kamak_sanitizing OFF)
if(KAMAK_SANITIZE)
  if(NOT KAMAK_IS_GNU_LIKE)
    message(FATAL_ERROR "KAMAK_SANITIZE requires GCC or Clang")
  endif()
  list(JOIN KAMAK_SANITIZE "," _kamak_san)
  add_compile_options(-fsanitize=${_kamak_san} -fno-omit-frame-pointer -fno-sanitize-recover=all)
  add_link_options(-fsanitize=${_kamak_san})
  if("memory" IN_LIST KAMAK_SANITIZE)
    add_compile_options(-fsanitize-memory-track-origins=2)
  endif()
  set(_kamak_sanitizing ON)
endif()

if(KAMAK_BUILD_FUZZERS AND KAMAK_FUZZ_ENGINE STREQUAL "libfuzzer")
  if(NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "KAMAK_FUZZ_ENGINE=libfuzzer requires Clang")
  endif()
  add_compile_options(-fsanitize=fuzzer-no-link)
  set(_kamak_sanitizing ON)
endif()

if(KAMAK_ENABLE_COVERAGE)
  if(CMAKE_C_COMPILER_ID MATCHES "Clang")
    add_compile_options(-fprofile-instr-generate -fcoverage-mapping)
    add_link_options(-fprofile-instr-generate)
  elseif(CMAKE_C_COMPILER_ID STREQUAL "GNU")
    # Atomic counters: the HTTP server tests run handlers on worker threads.
    add_compile_options(--coverage -fprofile-update=atomic)
    add_link_options(--coverage)
  endif()
endif()

# ---- Hardening (OpenSSF Compiler Options Hardening Guide) -------------------
set(KAMAK_HARDENING_COMPILE "")
set(KAMAK_HARDENING_LINK "")
if(KAMAK_ENABLE_HARDENING)
  if(MSVC)
    list(APPEND KAMAK_HARDENING_COMPILE /guard:cf /sdl)
    list(APPEND KAMAK_HARDENING_LINK /guard:cf /DYNAMICBASE /NXCOMPAT)
  elseif(KAMAK_IS_GNU_LIKE)
    if(NOT _kamak_sanitizing)
      # _FORTIFY_SOURCE needs optimisation and conflicts with some sanitizers.
      list(APPEND KAMAK_HARDENING_COMPILE
        "$<$<NOT:$<CONFIG:Debug>>:-U_FORTIFY_SOURCE>"
        "$<$<NOT:$<CONFIG:Debug>>:-D_FORTIFY_SOURCE=3>")
    endif()
    # -Werror: Apple clang accepts some flags it ignores (-fstack-clash-protection on arm64)
    # with only an "unused argument" warning, which CMake does not treat as a failure.
    set(_kamak_saved_required_flags "${CMAKE_REQUIRED_FLAGS}")
    string(APPEND CMAKE_REQUIRED_FLAGS " -Werror")
    set(_kamak_hardening_flags -fstack-protector-strong -fstack-clash-protection
      -ftrivial-auto-var-init=zero -fcf-protection=full -mbranch-protection=standard
      -fno-delete-null-pointer-checks -fno-strict-overflow -fno-strict-aliasing)
    if(_kamak_sanitizing)
      # Zero-filled locals would hide the uninitialised reads MemorySanitizer looks for.
      list(REMOVE_ITEM _kamak_hardening_flags -ftrivial-auto-var-init=zero)
    endif()
    foreach(flag IN LISTS _kamak_hardening_flags)
      string(MAKE_C_IDENTIFIER "KAMAK_HAS${flag}" _var)
      check_c_compiler_flag(${flag} ${_var})
      if(${_var})
        list(APPEND KAMAK_HARDENING_COMPILE ${flag})
      endif()
    endforeach()
    set(CMAKE_REQUIRED_FLAGS "${_kamak_saved_required_flags}")
    if(NOT APPLE AND NOT WIN32)
      foreach(flag -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack)
        string(MAKE_C_IDENTIFIER "KAMAK_HAS${flag}" _var)
        check_linker_flag(C ${flag} ${_var})
        if(${_var})
          list(APPEND KAMAK_HARDENING_LINK ${flag})
        endif()
      endforeach()
    endif()
  endif()
endif()

function(kamak_target_hardening target)
  target_compile_options(${target} PRIVATE ${KAMAK_HARDENING_COMPILE})
  get_target_property(_type ${target} TYPE)
  if(NOT _type STREQUAL "OBJECT_LIBRARY" AND NOT _type STREQUAL "STATIC_LIBRARY")
    target_link_options(${target} PRIVATE ${KAMAK_HARDENING_LINK})
  endif()
endfunction()
