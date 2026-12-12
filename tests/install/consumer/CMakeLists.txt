# SPDX-License-Identifier: Apache-2.0
# A downstream project that uses an installed libkamak through find_package.
cmake_minimum_required(VERSION 3.25)
project(kamak_consumer C)
find_package(kamak REQUIRED CONFIG)
add_executable(kamak_consumer main.c)
target_link_libraries(kamak_consumer PRIVATE kamak::kamak)
