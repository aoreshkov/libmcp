# SPDX-License-Identifier: Apache-2.0
add_executable(hello_stdio_server hello_stdio_server/main.c)
target_link_libraries(hello_stdio_server PRIVATE kamak::kamak)
kamak_target_warnings(hello_stdio_server)

add_executable(everything_server everything_server/main.c)
find_package(Threads REQUIRED) # the Tasks fixtures finish their work on worker threads
target_link_libraries(everything_server PRIVATE kamak::kamak Threads::Threads)
kamak_target_warnings(everything_server)

add_executable(everything_client everything_client/main.c)
target_link_libraries(everything_client PRIVATE kamak::kamak)
if(KAMAK_HAS_HTTP_CLIENT)
  target_link_libraries(everything_client PRIVATE CURL::libcurl) # the headless authorization
endif()
kamak_target_warnings(everything_client)

add_executable(stdio_client stdio_client/main.c)
target_link_libraries(stdio_client PRIVATE kamak::kamak)
kamak_target_warnings(stdio_client)

add_executable(tasks tasks/main.c)
target_link_libraries(tasks PRIVATE kamak::kamak Threads::Threads)
kamak_target_warnings(tasks)

add_executable(subscriptions subscriptions/main.c)
target_link_libraries(subscriptions PRIVATE kamak::kamak)
kamak_target_warnings(subscriptions)

add_executable(http_server http_server/main.c)
target_link_libraries(http_server PRIVATE kamak::kamak)
if(CMAKE_C_COMPILER_ID STREQUAL "MSVC")
  target_compile_options(http_server PRIVATE /experimental:c11atomics) # <stdatomic.h>
endif()
kamak_target_warnings(http_server)

add_executable(http_client http_client/main.c) # reports KAMAK_ERR_UNSUPPORTED without libcurl
target_link_libraries(http_client PRIVATE kamak::kamak)
kamak_target_warnings(http_client)

