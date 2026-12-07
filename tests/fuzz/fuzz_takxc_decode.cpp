// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/takx_codec.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <sstream>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 96u || size > (4u << 20)) return 0;

    // Split input at first "TKXC" magic after byte 34, or at midpoint if absent.
    size_t split = size / 2u;
    for (size_t i = 34u; i + 4u <= size; ++i) {
        if (std::memcmp(data + i, "TKXC", 4) == 0) {
            split = i;
            break;
        }
    }

    std::string const takx_blob(reinterpret_cast<const char *>(data), split);
    std::string const corr_blob(reinterpret_cast<const char *>(data + split), size - split);

    // 1. Sequential hybrid verify decode
    try {
        std::istringstream ti(takx_blob);
        std::istringstream ci(corr_blob);
        takx::TakxDecodeOptions opts;
        opts.verify_only = true;
        opts.verify_md5 = true;
        opts.threads = 1;
        (void)takx::TakxCodec::decode_stream(ti, nullptr, opts, &ci);
    } catch (const std::exception &) {
    }

    // 2. Hybrid --seek verify decode
    try {
        std::istringstream ti(takx_blob);
        std::istringstream ci(corr_blob);
        takx::TakxDecodeOptions opts;
        opts.verify_only = true;
        opts.verify_md5 = false;
        opts.threads = 1;
        opts.has_range = true;
        opts.start_sample = 0u;
        opts.has_end_sample = true;
        opts.end_sample = 256u;
        (void)takx::TakxCodec::decode_stream(ti, nullptr, opts, &ci);
    } catch (const std::exception &) {
    }
    return 0;
}
