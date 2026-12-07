# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
# Standalone consumer project verifying `find_package(takx CONFIG REQUIRED)` against an installed prefix.
cmake_minimum_required(VERSION 3.16)
project(takx_find_package_consumer LANGUAGES CXX)

find_package(takx CONFIG REQUIRED)

add_executable(consumer_example "${CMAKE_CURRENT_SOURCE_DIR}/../library_example.cpp")
target_link_libraries(consumer_example PRIVATE takx::takx_core takx::tak_io)
