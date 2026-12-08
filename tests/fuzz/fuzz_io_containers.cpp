// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "audio_transcoder_internal.hpp"

#include <cstddef>
#include <cstdint>
#include <exception>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size == 0u || size > (2u << 20)) return 0;

    // Exercise every native container/codec parser in src/io/ on untrusted bytes
    try {
        (void)takio::detail::read_wav_bytes_any(data, size);
    } catch (const std::exception &e) {
        (void)e;
    }
    try {
        (void)takio::detail::decode_aiff_bytes(data, size);
    } catch (const std::exception &e) {
        (void)e;
    }
    try {
        (void)takio::detail::decode_w64_bytes(data, size);
    } catch (const std::exception &e) {
        (void)e;
    }
    try {
        (void)takio::detail::decode_caf_bytes(data, size);
    } catch (const std::exception &e) {
        (void)e;
    }
    try {
        (void)takio::detail::decode_au_bytes(data, size);
    } catch (const std::exception &e) {
        (void)e;
    }
    try {
        (void)takio::detail::decode_flac_bytes(data, size);
    } catch (const std::exception &e) {
        (void)e;
    }
    try {
        (void)takio::detail::decode_qoa_bytes(data, size);
    } catch (const std::exception &e) {
        (void)e;
    }
    return 0;
}
