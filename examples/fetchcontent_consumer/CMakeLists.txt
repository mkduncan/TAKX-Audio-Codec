# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
# Standalone consumer project verifying FetchContent consumption and top-level option gating.
cmake_minimum_required(VERSION 3.16)
project(takx_fetchcontent_consumer LANGUAGES CXX)

include(FetchContent)

set(TAKX_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../.." CACHE PATH "Path to TAKX-Audio-Codec source tree")
FetchContent_Declare(
    takx_audio_codec
    SOURCE_DIR "${TAKX_SOURCE_DIR}"
)
FetchContent_MakeAvailable(takx_audio_codec)

if(TAKX_BUILD_TESTS OR TAKX_BUILD_EXAMPLES OR TAKX_BUILD_CLI OR TAKX_INSTALL)
    message(FATAL_ERROR
        "Expected TAKX_BUILD_TESTS/EXAMPLES/CLI/INSTALL to default OFF when consumed via FetchContent")
endif()

add_executable(consumer_example "${CMAKE_CURRENT_SOURCE_DIR}/../library_example.cpp")
target_link_libraries(consumer_example PRIVATE takx::takx_core takx::tak_io)
