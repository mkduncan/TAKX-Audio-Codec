// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/takx_codec.hpp"
#include "takx_codec_internal.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <sstream>
#include <string>

#ifdef TAKX_LIBFUZZER
extern "C" size_t LLVMFuzzerMutate(uint8_t *data, size_t size, size_t max_size);

namespace {

    void write_u32_le(uint8_t *dst, uint32_t v) noexcept {
        dst[0] = static_cast<uint8_t>(v & 0xFFu);
        dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        dst[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        dst[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    }

    uint64_t read_u64_le(const uint8_t *src) noexcept {
        uint64_t v = 0;
        for (size_t i = 0; i < 8u; ++i) v |= static_cast<uint64_t>(src[i]) << (i * 8u);
        return v;
    }

    void repair_stream_crcs(uint8_t *data, size_t size, const char *magic, size_t hdr_sz, size_t hdr_crc_off,
                            size_t ftr_sz, size_t ftr_crc_off) noexcept {
        if (size < hdr_sz || std::memcmp(data, magic, 4) != 0) return;
        write_u32_le(data + hdr_crc_off, takx::detail::crc32_ieee(data, hdr_crc_off));
        size_t pos = hdr_sz;
        while (pos < size) {
            uint8_t const ct = data[pos];
            if (ct == 0xFFu) {
                if (size - pos >= ftr_sz) {
                    write_u32_le(data + pos + ftr_crc_off, takx::detail::crc32_ieee(data + pos, ftr_crc_off));
                }
                break;
            }
            if (size - pos < 13u) break;
            uint64_t const plen = read_u64_le(data + pos + 1u);
            if (plen > size - pos - 13u) break;
            uint32_t const crc = takx::detail::crc32_chunk(ct, plen, data + pos + 9u);
            write_u32_le(data + pos + 9u + static_cast<size_t>(plen), crc);
            pos += 13u + static_cast<size_t>(plen);
        }
    }

} // namespace

extern "C" size_t LLVMFuzzerCustomMutator(uint8_t *data, size_t size, size_t max_size, unsigned int seed) {
    size_t const out_size = LLVMFuzzerMutate(data, size, max_size);
    if ((seed & 3u) != 0u && out_size >= 96u) {
        size_t split = out_size / 2u;
        for (size_t i = 34u; i + 4u <= out_size; ++i) {
            if (std::memcmp(data + i, "TKXC", 4) == 0) {
                split = i;
                break;
            }
        }
        repair_stream_crcs(data, split, "TKX2", 34u, 30u, 49u, 41u);
        repair_stream_crcs(data + split, out_size - split, "TKXC", 62u, 58u, 65u, 57u);
    }
    return out_size;
}
#endif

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
    } catch (const std::exception &e) {
        (void)e;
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
    } catch (const std::exception &e) {
        (void)e;
    }
    return 0;
}
