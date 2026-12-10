# SPDX-License-Identifier: Apache-2.0
add_executable(hello_stdio_server hello_stdio_server/main.c)
target_link_libraries(hello_stdio_server PRIVATE mcp::mcp)
mcp_target_warnings(hello_stdio_server)

add_executable(everything_server everything_server/main.c)
find_package(Threads REQUIRED) # the Tasks fixtures finish their work on worker threads
target_link_libraries(everything_server PRIVATE mcp::mcp Threads::Threads)
mcp_target_warnings(everything_server)

add_executable(everything_client everything_client/main.c)
target_link_libraries(everything_client PRIVATE mcp::mcp)
if(MCP_HAS_HTTP_CLIENT)
  target_link_libraries(everything_client PRIVATE CURL::libcurl) # the headless authorization
endif()
mcp_target_warnings(everything_client)
