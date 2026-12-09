# SPDX-License-Identifier: Apache-2.0
# A downstream project that uses an installed libmcp through find_package.
cmake_minimum_required(VERSION 3.25)
project(mcp_consumer C)
find_package(mcp REQUIRED CONFIG)
add_executable(mcp_consumer main.c)
target_link_libraries(mcp_consumer PRIVATE mcp::mcp)
