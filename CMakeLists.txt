# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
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

if(NOT DEFINED PROJECT_IS_TOP_LEVEL)
    if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
        set(PROJECT_IS_TOP_LEVEL ON)
    else()
        set(PROJECT_IS_TOP_LEVEL OFF)
    endif()
endif()

option(ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(TAKX_WERROR "Treat compiler warnings as errors" OFF)
option(TAKX_BUILD_CLI "Build the takc command-line executable" ${PROJECT_IS_TOP_LEVEL})
option(TAKX_BUILD_TESTS "Register CTest verification suites" ${PROJECT_IS_TOP_LEVEL})
option(TAKX_BUILD_FUZZERS "Build libFuzzer fuzzing targets (requires Clang -fsanitize=fuzzer)" OFF)
option(TAKX_REQUIRE_PYTHON "Fail configure if Python3 is missing when TAKX_BUILD_TESTS=ON" OFF)
option(TAKX_BUILD_EXAMPLES "Build C++20 library consumer example" ${PROJECT_IS_TOP_LEVEL})
option(TAKX_INSTALL "Generate install and CMake package export rules" ${PROJECT_IS_TOP_LEVEL})

find_package(Threads REQUIRED)

if(PROJECT_IS_TOP_LEVEL)
    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
endif()

function(takx_apply_target_options target_name)
    target_compile_features(${target_name} PUBLIC cxx_std_20)
    set_target_properties(${target_name} PROPERTIES CXX_EXTENSIONS OFF)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE /W4 /Zc:__cplusplus /EHsc /fp:precise)
        if(TAKX_WERROR)
            target_compile_options(${target_name} PRIVATE /WX)
        endif()
    else()
        target_compile_options(${target_name} PRIVATE -Wall -Wextra -Wpedantic -ffp-contract=off)
        if(CMAKE_SIZEOF_VOID_P EQUAL 4 AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(i[3-6]86|x86|AMD64|x86_64)$")
            target_compile_options(${target_name} PRIVATE -msse2 -mfpmath=sse)
        endif()
        if(TAKX_WERROR)
            target_compile_options(${target_name} PRIVATE -Werror)
        endif()
        if(ENABLE_SANITIZERS)
            if(TAKX_BUILD_FUZZERS)
                target_compile_options(${target_name} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -O2 -g)
            else()
                target_compile_options(${target_name} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -O1 -g)
            endif()
            target_link_options(${target_name} PUBLIC -fsanitize=address,undefined)
        endif()
        if(TAKX_BUILD_FUZZERS AND NOT target_name MATCHES "^fuzz_")
            target_compile_options(${target_name} PRIVATE -fsanitize=fuzzer-no-link)
            target_link_options(${target_name} PUBLIC -fsanitize=fuzzer-no-link)
        endif()
    endif()
endfunction()

# --- TAK 2.3.3 Compatibility Core (Decoder — LGPL-2.1-or-later) ---
add_library(takdec_core STATIC
    src/tak_compat/tak_decoder.cpp
    src/tak_compat/tak_decoder_entropy.cpp
    src/tak_compat/tak_decoder_subframe.cpp
    src/tak_compat/tak_decoder_decorrelate.cpp
    src/tak_compat/tak_crc.cpp)
add_library(takx::takdec_core ALIAS takdec_core)
takx_apply_target_options(takdec_core)
target_include_directories(takdec_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(takdec_core PRIVATE Threads::Threads)

# --- TAK 2.3.3 Compatibility Core (Encoder — LGPL-2.1-or-later) ---
add_library(takenc_core STATIC
    src/tak_compat/tak_encoder.cpp
    src/tak_compat/tak_encoder_payload.cpp
    src/tak_compat/tak_encoder_frame.cpp
    src/tak_compat/tak_encoder_wav.cpp
    src/tak_compat/tak_encoder_filter.cpp
    src/tak_compat/tak_encoder_subframe.cpp
    src/tak_compat/tak_encoder_bitstream.cpp
    src/tak_compat/tak_encoder_entropy.cpp
    src/tak_compat/tak_encoder_decorrelate.cpp
    src/tak_compat/tak_encoder_md5.cpp
    src/tak_compat/ape_tag.cpp)
add_library(takx::takenc_core ALIAS takenc_core)
takx_apply_target_options(takenc_core)
target_include_directories(takenc_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(takenc_core PUBLIC takdec_core PRIVATE takx_core Threads::Threads)

# --- TAK-X Core Codec (Standalone MIT) ---
add_library(takx_core STATIC
    src/takx/takx_lpc.cpp
    src/takx/takx_nlms.cpp
    src/takx/takx_subframe.cpp
    src/takx/takx_decorrelate.cpp
    src/takx/takx_float.cpp
    src/takx/takx_predictor.cpp
    src/takx/takx_psycho.cpp
    src/takx/takx_codec.cpp
    src/takx/takx_encode.cpp
    src/takx/takx_decode.cpp)
add_library(takx::takx_core ALIAS takx_core)
takx_apply_target_options(takx_core)
target_include_directories(takx_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(takx_core PRIVATE Threads::Threads)

# --- Multi-Format Audio Transcoder Core (Native C++20 + Safe FFmpeg Bridge — Standalone MIT) ---
add_library(tak_io STATIC
    src/io/pcm_containers.cpp
    src/io/native_qoa.cpp
    src/io/native_flac.cpp
    src/io/ffmpeg_bridge.cpp
    src/io/audio_transcoder.cpp)
add_library(takx::tak_io ALIAS tak_io)
takx_apply_target_options(tak_io)
target_include_directories(tak_io PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)

# --- Unified CLI Executable ---
if(TAKX_BUILD_CLI)
    add_executable(takc
        src/cli/takc.cpp
        src/cli/takc_compat_decode.cpp
        src/cli/takc_compat_encode.cpp
        src/cli/takc_takx.cpp)
    if(WIN32)
        if(MSVC)
            target_sources(takc PRIVATE src/cli/takc_utf8.manifest)
        elseif(CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
            target_link_options(takc PRIVATE "-Xlinker" "/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/src/cli/takc_utf8.manifest")
        else()
            target_sources(takc PRIVATE src/cli/takc_utf8.rc)
        endif()
    endif()
    takx_apply_target_options(takc)
    target_link_libraries(takc PRIVATE takx::takdec_core takx::takenc_core takx::takx_core takx::tak_io)
    target_include_directories(takc PRIVATE src/cli)
endif()

# --- C++20 Library Consumer Example ---
if(TAKX_BUILD_EXAMPLES)
    add_executable(takx_library_example examples/library_example.cpp)
    takx_apply_target_options(takx_library_example)
    target_link_libraries(takx_library_example PRIVATE takx::takx_core takx::tak_io)
endif()

# --- Install & Package Export Rules (split into MIT vs LGPL components) ---
if(TAKX_INSTALL)
    include(GNUInstallDirs)
    include(CMakePackageConfigHelpers)

    # Standalone MIT component (takx_core + tak_io + MIT headers + MIT/NOTICE licenses)
    install(TARGETS takx_core tak_io
            EXPORT takxMitTargets
            COMPONENT takx_mit
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
            INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    install(DIRECTORY include/takx include/tak_io
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
            COMPONENT takx_mit)
    install(EXPORT takxMitTargets
            FILE takxMitTargets.cmake
            NAMESPACE takx::
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/takx
            COMPONENT takx_mit)
    install(FILES LICENSE NOTICE
            DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/takx
            COMPONENT takx_mit)

    # LGPL-2.1-or-later TAK 2.3.3 compatibility component (takdec_core + takenc_core + takc)
    install(TARGETS takdec_core takenc_core
            EXPORT takxCompatTargets
            COMPONENT takx_compat
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
            INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    if(TAKX_BUILD_CLI)
        install(TARGETS takc
                COMPONENT takx_compat
                RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    endif()
    install(DIRECTORY include/tak_decoder include/tak_encoder
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
            COMPONENT takx_compat)
    install(EXPORT takxCompatTargets
            FILE takxCompatTargets.cmake
            NAMESPACE takx::
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/takx
            COMPONENT takx_compat)
    install(FILES LICENSE-LGPL-2.1
            DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/takx
            COMPONENT takx_compat)

    configure_package_config_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/takxConfig.cmake.in"
        "${CMAKE_CURRENT_BINARY_DIR}/takxConfig.cmake"
        INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/takx")

    write_basic_package_version_file(
        "${CMAKE_CURRENT_BINARY_DIR}/takxConfigVersion.cmake"
        VERSION "${PROJECT_VERSION}"
        COMPATIBILITY SameMajorVersion)

    install(FILES
            "${CMAKE_CURRENT_BINARY_DIR}/takxConfig.cmake"
            "${CMAKE_CURRENT_BINARY_DIR}/takxConfigVersion.cmake"
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/takx
            COMPONENT takx_mit)
endif()

# --- CTest Integration ---
if(TAKX_BUILD_TESTS)
    include(CTest)
    if(BUILD_TESTING)
        add_executable(takx_unit_tests
            tests/unit/main.cpp
            tests/unit/test_rans.cpp
            tests/unit/test_predictors.cpp
            tests/unit/test_bitstream.cpp
            tests/unit/test_headers_and_seek.cpp
            tests/unit/test_security_hardening.cpp
            tests/unit/test_correctness_and_simd.cpp
            tests/unit/test_conformance_rules_and_kat.cpp
            tests/unit/test_encoder_v260.cpp)
        takx_apply_target_options(takx_unit_tests)
        target_include_directories(takx_unit_tests PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src/takx
            ${CMAKE_CURRENT_SOURCE_DIR}/src/io)
        target_link_libraries(takx_unit_tests PRIVATE takx::takdec_core takx::takenc_core takx::takx_core takx::tak_io)
        add_test(NAME cpp_unit_tests COMMAND takx_unit_tests)
        set_tests_properties(cpp_unit_tests PROPERTIES TIMEOUT 60)

        # Standalone corpus replay executables for all 5 fuzz targets (portable across GCC/Clang/MSVC)
        function(takx_add_fuzz_replay name src link_targets)
            add_executable(${name} tests/fuzz/fuzz_replay_main.cpp ${src})
            takx_apply_target_options(${name})
            target_include_directories(${name} PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/src/takx
                ${CMAKE_CURRENT_SOURCE_DIR}/src/io)
            target_link_libraries(${name} PRIVATE ${link_targets})
        endfunction()

        takx_add_fuzz_replay(takx_fuzz_replay_takx tests/fuzz/fuzz_takx_decode.cpp "takx::takx_core")
        takx_add_fuzz_replay(takx_fuzz_replay_takxc tests/fuzz/fuzz_takxc_decode.cpp "takx::takx_core")
        takx_add_fuzz_replay(takx_fuzz_replay_tak tests/fuzz/fuzz_tak_decode.cpp "takx::takdec_core")
        takx_add_fuzz_replay(takx_fuzz_replay_io tests/fuzz/fuzz_io_containers.cpp "takx::tak_io")
        takx_add_fuzz_replay(takx_fuzz_replay_takx_encode tests/fuzz/fuzz_takx_encode.cpp "takx::takx_core")

        add_test(NAME fuzz_corpus_replay_takx
                 COMMAND takx_fuzz_replay_takx
                         ${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/corpus/takx
                         ${CMAKE_CURRENT_SOURCE_DIR}/tests/conformance/vectors
                         ${CMAKE_CURRENT_SOURCE_DIR}/tests/conformance/v2_1_1/vectors
                         ${CMAKE_CURRENT_SOURCE_DIR}/tests/conformance/invalid)
        add_test(NAME fuzz_corpus_replay_takxc
                 COMMAND takx_fuzz_replay_takxc
                         ${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/corpus/takxc
                         ${CMAKE_CURRENT_SOURCE_DIR}/tests/conformance/vectors
                         ${CMAKE_CURRENT_SOURCE_DIR}/tests/conformance/invalid)
        add_test(NAME fuzz_corpus_replay_tak
                 COMMAND takx_fuzz_replay_tak
                         ${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/corpus/tak
                         ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/ref
                         ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/decorrelation)
        add_test(NAME fuzz_corpus_replay_io
                 COMMAND takx_fuzz_replay_io
                         ${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/corpus/io
                         ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/wavs
                         ${CMAKE_CURRENT_SOURCE_DIR}/tests/conformance/invalid)
        add_test(NAME fuzz_corpus_replay_takx_encode
                 COMMAND takx_fuzz_replay_takx_encode
                         ${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/corpus/takx_encode)

        if(TAKX_BUILD_FUZZERS)
            function(takx_add_libfuzzer name src link_targets)
                add_executable(${name} ${src})
                takx_apply_target_options(${name})
                target_compile_definitions(${name} PRIVATE TAKX_LIBFUZZER=1)
                target_include_directories(${name} PRIVATE
                    ${CMAKE_CURRENT_SOURCE_DIR}/src/takx
                    ${CMAKE_CURRENT_SOURCE_DIR}/src/io)
                target_compile_options(${name} PRIVATE -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer)
                target_link_options(${name} PRIVATE -fsanitize=fuzzer,address,undefined)
                target_link_libraries(${name} PRIVATE ${link_targets})
            endfunction()
            takx_add_libfuzzer(fuzz_takx_decode tests/fuzz/fuzz_takx_decode.cpp "takx::takx_core")
            takx_add_libfuzzer(fuzz_takxc_decode tests/fuzz/fuzz_takxc_decode.cpp "takx::takx_core")
            takx_add_libfuzzer(fuzz_tak_decode tests/fuzz/fuzz_tak_decode.cpp "takx::takdec_core")
            takx_add_libfuzzer(fuzz_io_containers tests/fuzz/fuzz_io_containers.cpp "takx::tak_io")
            takx_add_libfuzzer(fuzz_takx_encode tests/fuzz/fuzz_takx_encode.cpp "takx::takx_core")
        endif()

        if(TAKX_BUILD_EXAMPLES)
            add_test(NAME library_example COMMAND takx_library_example)
        endif()

        if(TAKX_BUILD_CLI)
            add_test(NAME cli_version COMMAND takc -version)
            add_test(NAME cli_formats COMMAND takc --formats)

            find_package(Python3 COMPONENTS Interpreter QUIET)
            if(NOT Python3_FOUND AND TAKX_REQUIRE_PYTHON)
                message(FATAL_ERROR "Python3 interpreter is required when TAKX_REQUIRE_PYTHON=ON")
            endif()
            if(Python3_FOUND)
                set(TAKX_CTEST_WORKDIR "${CMAKE_CURRENT_BINARY_DIR}/ctest_work")
                file(MAKE_DIRECTORY "${TAKX_CTEST_WORKDIR}")

                add_test(NAME conformance_vectors
                         COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_conformance.py)
                set_tests_properties(conformance_vectors PROPERTIES
                    ENVIRONMENT "TAKC_BIN=$<TARGET_FILE:takc>")

                add_test(NAME reference_decoder_conformance
                         COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/reference_decoder.py
                                 --check-conformance ${CMAKE_CURRENT_SOURCE_DIR}/tests/conformance)

                add_test(NAME stream_hash_manifest
                         COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_stream_hashes.py)
                set_tests_properties(stream_hash_manifest PROPERTIES
                    ENVIRONMENT "TAKC_BIN=$<TARGET_FILE:takc>")

                add_test(NAME tak_compat_extended
                         COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tak_compat_extended.py)
                set_tests_properties(tak_compat_extended PROPERTIES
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
endif()
