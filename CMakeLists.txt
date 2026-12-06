# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.16)

file(READ "${CMAKE_CURRENT_SOURCE_DIR}/include/takx/version.hpp" TAKX_VERSION_HPP_CONTENT)
string(REGEX MATCH "#define[ \t]+TAKX_VERSION_MAJOR[ \t]+([0-9]+)" _ "${TAKX_VERSION_HPP_CONTENT}")
set(TAKX_VER_MAJOR "${CMAKE_MATCH_1}")
string(REGEX MATCH "#define[ \t]+TAKX_VERSION_MINOR[ \t]+([0-9]+)" _ "${TAKX_VERSION_HPP_CONTENT}")
set(TAKX_VER_MINOR "${CMAKE_MATCH_1}")
string(REGEX MATCH "#define[ \t]+TAKX_VERSION_PATCH[ \t]+([0-9]+)" _ "${TAKX_VERSION_HPP_CONTENT}")
set(TAKX_VER_PATCH "${CMAKE_MATCH_1}")

project(takx_audio_codec
        VERSION "${TAKX_VER_MAJOR}.${TAKX_VER_MINOR}.${TAKX_VER_PATCH}"
        DESCRIPTION "TAK-X lossless/hybrid audio codec with TAK 2.3.3 compatibility and multi-format transcoder"
        LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(TAKX_BUILD_TESTS "Register CTest verification suites" ON)
option(TAKX_BUILD_EXAMPLES "Build C++20 library consumer example" ON)

find_package(Threads REQUIRED)

if(MSVC)
    add_compile_options(/W4 /Zc:__cplusplus /EHsc)
else()
    add_compile_options(-Wall -Wextra -Wpedantic)
    if(ENABLE_SANITIZERS)
        add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -O1 -g)
        add_link_options(-fsanitize=address,undefined)
    endif()
endif()

set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# --- TAK 2.3.3 Compatibility Core (Decoder — LGPL-2.1-or-later) ---
add_library(takdec_core STATIC
    src/tak_compat/tak_decoder.cpp
    src/tak_compat/tak_decoder_entropy.cpp
    src/tak_compat/tak_decoder_subframe.cpp
    src/tak_compat/tak_decoder_decorrelate.cpp
    src/tak_compat/tak_crc.cpp)

target_include_directories(takdec_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(takdec_core PRIVATE Threads::Threads)

# --- TAK 2.3.3 Compatibility Core (Encoder + Psychoacoustics — LGPL-2.1-or-later) ---
add_library(takenc_core STATIC
    src/tak_compat/tak_encoder.cpp
    src/tak_compat/tak_encoder_wav.cpp
    src/tak_compat/tak_encoder_filter.cpp
    src/tak_compat/tak_encoder_subframe.cpp
    src/tak_compat/tak_encoder_bitstream.cpp
    src/tak_compat/tak_encoder_entropy.cpp
    src/tak_compat/tak_encoder_decorrelate.cpp
    src/tak_compat/tak_encoder_psycho.cpp
    src/tak_compat/tak_encoder_md5.cpp
    src/tak_compat/ape_tag.cpp
    src/tak_compat/tak_crc.cpp)

target_include_directories(takenc_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(takenc_core PRIVATE Threads::Threads)

# --- TAK-X Core Codec (MIT) ---
add_library(takx_core STATIC
    src/takx/takx_lpc.cpp
    src/takx/takx_nlms.cpp
    src/takx/takx_subframe.cpp
    src/takx/takx_decorrelate.cpp
    src/takx/takx_float.cpp
    src/takx/takx_predictor.cpp
    src/takx/takx_codec.cpp)

target_include_directories(takx_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(takx_core PRIVATE takenc_core Threads::Threads)

# --- Multi-Format Audio Transcoder Core (Native C++20 + Safe FFmpeg Bridge — MIT) ---
add_library(tak_io STATIC
    src/io/pcm_containers.cpp
    src/io/native_qoa.cpp
    src/io/native_flac.cpp
    src/io/ffmpeg_bridge.cpp
    src/io/audio_transcoder.cpp)

target_include_directories(tak_io PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(tak_io PRIVATE takenc_core)

# --- Unified CLI Executable ---
add_executable(takc
    src/cli/takc.cpp
    src/cli/takc_compat_decode.cpp
    src/cli/takc_compat_encode.cpp
    src/cli/takc_takx.cpp)
target_link_libraries(takc PRIVATE takdec_core takx_core tak_io takenc_core)
target_include_directories(takc PRIVATE src/cli)

# --- C++20 Library Consumer Example ---
if(TAKX_BUILD_EXAMPLES)
    add_executable(takx_library_example examples/library_example.cpp)
    target_link_libraries(takx_library_example PRIVATE takx_core tak_io)
endif()

# --- Install Rules ---
include(GNUInstallDirs)
install(TARGETS takc takx_core tak_io takdec_core takenc_core
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

# --- CTest Integration ---
if(TAKX_BUILD_TESTS)
    include(CTest)
    if(BUILD_TESTING)
        add_executable(takx_unit_tests
            tests/unit/main.cpp
            tests/unit/test_rans.cpp
            tests/unit/test_predictors.cpp
            tests/unit/test_bitstream.cpp
            tests/unit/test_headers_and_seek.cpp)
        target_include_directories(takx_unit_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/takx)
        target_link_libraries(takx_unit_tests PRIVATE takx_core takdec_core takenc_core tak_io)
        add_test(NAME cpp_unit_tests COMMAND takx_unit_tests)

        add_test(NAME cli_version COMMAND takc -version)
        add_test(NAME cli_formats COMMAND takc --formats)
        if(TAKX_BUILD_EXAMPLES)
            add_test(NAME library_example COMMAND takx_library_example)
        endif()
        find_package(Python3 COMPONENTS Interpreter QUIET)
        if(Python3_FOUND)
            set(TAKX_CTEST_WORKDIR "${CMAKE_CURRENT_BINARY_DIR}/ctest_work")
            file(MAKE_DIRECTORY "${TAKX_CTEST_WORKDIR}")

            add_test(NAME conformance_vectors
                     COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_conformance.py)
            set_tests_properties(conformance_vectors PROPERTIES
                ENVIRONMENT "TAKC_BIN=$<TARGET_FILE:takc>")

            add_test(NAME decorrelation_fixtures
                     COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_decorrelation_fixtures.py)
            set_tests_properties(decorrelation_fixtures PROPERTIES
                ENVIRONMENT "TAKC_BIN=$<TARGET_FILE:takc>")

            add_test(NAME takx_codec_suite
                     COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_takx.py)
            set_tests_properties(takx_codec_suite PROPERTIES
                ENVIRONMENT "TAKC_BIN=$<TARGET_FILE:takc>")

            add_test(NAME multiformat_cli_suite
                     COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_multiformat.py)
            set_tests_properties(multiformat_cli_suite PROPERTIES
                ENVIRONMENT "TAKC_BIN=$<TARGET_FILE:takc>")

            add_test(NAME loud_stereo_suite
                     COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_loud_stereo.py)
            set_tests_properties(loud_stereo_suite PROPERTIES
                WORKING_DIRECTORY "${TAKX_CTEST_WORKDIR}"
                ENVIRONMENT "TAKC_BIN=$<TARGET_FILE:takc>")

            if(ENABLE_SANITIZERS)
                add_test(NAME sanitizer_fuzz_suite
                         COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_sanitizers.py $<TARGET_FILE:takc>)
            endif()

            find_program(FFMPEG_EXECUTABLE ffmpeg)
            if(FFMPEG_EXECUTABLE)
                add_test(NAME generate_test_wavs
                         COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/generate_test_wavs.py)
                set_tests_properties(generate_test_wavs PROPERTIES
                    WORKING_DIRECTORY "${TAKX_CTEST_WORKDIR}"
                    FIXTURES_SETUP tak_test_wavs)

                add_test(NAME roundtrip_suite
                         COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_roundtrip.py)
                set_tests_properties(roundtrip_suite PROPERTIES
                    WORKING_DIRECTORY "${TAKX_CTEST_WORKDIR}"
                    FIXTURES_REQUIRED tak_test_wavs
                    ENVIRONMENT "TAKC_BIN=$<TARGET_FILE:takc>")

                set(TAKC_REFERENCE_EXE "$ENV{TAKC_EXE}" CACHE FILEPATH
                    "Optional path to Reference Takc.exe to enable reference compatibility suites in CTest")
                if(TAKC_REFERENCE_EXE AND EXISTS "${TAKC_REFERENCE_EXE}")
                    add_test(NAME decoder_matrix_suite
                             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_decoder_matrix.py)
                    set_tests_properties(decoder_matrix_suite PROPERTIES
                        WORKING_DIRECTORY "${TAKX_CTEST_WORKDIR}"
                        FIXTURES_REQUIRED tak_test_wavs
                        ENVIRONMENT "TAKC_BIN=$<TARGET_FILE:takc>;TAKC_EXE=${TAKC_REFERENCE_EXE}")

                    add_test(NAME encoder_matrix_suite
                             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_encoder_matrix.py)
                    set_tests_properties(encoder_matrix_suite PROPERTIES
                        WORKING_DIRECTORY "${TAKX_CTEST_WORKDIR}"
                        FIXTURES_REQUIRED tak_test_wavs
                        ENVIRONMENT "TAKC_BIN=$<TARGET_FILE:takc>;TAKC_EXE=${TAKC_REFERENCE_EXE}")
                endif()
            endif()
        endif()
    endif()
endif()
