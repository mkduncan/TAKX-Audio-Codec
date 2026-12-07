// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/takx_codec.hpp"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <sstream>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size > (4u << 20)) return 0; // cap per-input fuzz size at 4 MiB
    std::string const blob(reinterpret_cast<const char *>(data), size);

    // 1. Inspect stream metadata & SeekTable
    try {
        std::istringstream iss(blob);
        (void)takx::TakxCodec::inspect_stream(iss);
    } catch (const std::exception &) {
    }

    // 2. Sequential verify decode (single-threaded for deterministic fuzzing)
    try {
        std::istringstream iss(blob);
        takx::TakxDecodeOptions opts;
        opts.verify_only = true;
        opts.verify_md5 = true;
        opts.threads = 1;
        (void)takx::TakxCodec::decode_stream(iss, nullptr, opts);
    } catch (const std::exception &) {
    }

    // 3. Random-access --seek decode
    if (size >= 83u) {
        try {
            std::istringstream iss(blob);
            takx::TakxDecodeOptions opts;
            opts.verify_only = true;
            opts.verify_md5 = false;
            opts.threads = 1;
            opts.has_range = true;
            opts.start_sample = 16u;
            opts.has_end_sample = true;
            opts.end_sample = 512u;
            (void)takx::TakxCodec::decode_stream(iss, nullptr, opts);
        } catch (const std::exception &) {
        }
    }
    return 0;
}
