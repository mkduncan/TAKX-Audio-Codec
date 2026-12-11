// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/takx_codec.hpp"
#include "takx_codec_internal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <sstream>
#include <streambuf>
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

    // Repairs TKX2 header, chunk, and footer CRC-32 fields in-place so libFuzzer
    // penetrates past container checksum rejection into predictors, float frames, and rANS.
    void repair_tkx2_crcs(uint8_t *data, size_t size) noexcept {
        if (size < 34u || std::memcmp(data, "TKX2", 4) != 0) return;
        write_u32_le(data + 30u, takx::detail::crc32_ieee(data, 30u));
        size_t pos = 34u;
        while (pos < size) {
            uint8_t const ct = data[pos];
            if (ct == 0xFFu) {
                if (size - pos >= 49u) {
                    write_u32_le(data + pos + 41u, takx::detail::crc32_ieee(data + pos, 41u));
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
    // Repair CRCs on 75% of mutations; keep 25% unrepaired so bad-CRC rejection stays exercised.
    if ((seed & 3u) != 0u) {
        repair_tkx2_crcs(data, out_size);
    }
    return out_size;
}
#endif

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size > (4u << 20)) return 0; // cap per-input fuzz size at 4 MiB
    std::string const blob(reinterpret_cast<const char *>(data), size);

    // 1. Inspect stream metadata & SeekTable
    try {
        std::istringstream iss(blob);
        (void)takx::TakxCodec::inspect_stream(iss);
    } catch (const std::exception &e) {
        (void)e;
    }

    // 2. Sequential verify decode (single-threaded for deterministic fuzzing)
    try {
        std::istringstream iss(blob);
        takx::TakxDecodeOptions opts;
        opts.verify_only = true;
        opts.verify_md5 = true;
        opts.threads = 1;
        (void)takx::TakxCodec::decode_stream(iss, nullptr, opts);
    } catch (const std::exception &e) {
        (void)e;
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
        } catch (const std::exception &e) {
            (void)e;
        }
    }

    // 4. Damaged-stream recovery decode (--recover) into a bounded discard sink
    struct BoundedDiscardStreambuf final : public std::streambuf {
        size_t max_bytes = 0;
        size_t written = 0;
        explicit BoundedDiscardStreambuf(size_t limit) noexcept : max_bytes(limit) {}
        int_type overflow(int_type ch) override {
            if (traits_type::eq_int_type(ch, traits_type::eof())) return traits_type::not_eof(ch);
            if (written >= max_bytes) return traits_type::eof();
            ++written;
            return ch;
        }
        std::streamsize xsputn(const char *, std::streamsize n) override {
            if (n <= 0) return 0;
            size_t const rem = (written < max_bytes) ? (max_bytes - written) : 0u;
            size_t const take = std::min<size_t>(static_cast<size_t>(n), rem);
            written += take;
            return static_cast<std::streamsize>(take);
        }
    };
    try {
        std::istringstream iss(blob);
        BoundedDiscardStreambuf sink(size_t{4} << 20);
        std::ostream null_out(&sink);
        takx::TakxDecodeOptions opts;
        opts.verify_only = false;
        opts.verify_md5 = true;
        opts.recover_damaged = true;
        opts.threads = 1;
        (void)takx::TakxCodec::decode_stream(iss, &null_out, opts);
    } catch (const std::exception &e) {
        (void)e;
    }
    return 0;
}
