// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 mkduncan
#include "tak_decoder/bitstream.hpp"
#include "tak_decoder/decoder.hpp"
#include "tak_decoder/seek_index.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <span>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 8u || size > (2u << 20)) return 0;

    // 1. Fuzz TKST seek index parser directly
    {
        takdecomp::SeekIndex idx;
        (void)idx.parse_tkst(data, size);
    }

    // 2. Fuzz full TAK container header + metadata + up to 4 frames
    if (std::memcmp(data, "tBaK", 4) != 0) {
        // Also try raw frame header parse directly on arbitrary bytes
        try {
            takdecomp::StreamInfo si;
            takdecomp::BitStreamReader gb(std::span<const uint8_t>(data, size));
            takdecomp::Decoder::decode_frame_header(gb, si);
        } catch (const std::exception &e) {
            (void)e;
        }
        return 0;
    }

    try {
        size_t pos = 4u;
        takdecomp::StreamInfo info;
        bool has_si = false;
        while (pos + 4u <= size) {
            uint8_t const btype = data[pos] & 0x7Fu;
            uint32_t const blen = static_cast<uint32_t>(data[pos + 1u]) | (static_cast<uint32_t>(data[pos + 2u]) << 8) |
                                  (static_cast<uint32_t>(data[pos + 3u]) << 16);
            pos += 4u;
            if (btype == 0u) break; // End of metadata
            if (blen > size - pos) return 0;
            if (btype == 1u && blen >= 10u) {
                takdecomp::BitStreamReader gb(std::span<const uint8_t>(data + pos, blen));
                info = takdecomp::Decoder::parse_streaminfo(gb);
                has_si = true;
            } else if (btype == 2u) {
                takdecomp::SeekIndex idx;
                (void)idx.parse_tkst(data + pos, blen);
            }
            pos += blen;
        }
        if (has_si && pos < size) {
            takdecomp::Decoder dec;
            std::vector<std::vector<int32_t>> out;
            for (int f = 0; f < 4 && pos < size; ++f) {
                size_t const consumed = dec.decode_frame(std::span<const uint8_t>(data + pos, size - pos), info, out);
                if (consumed == 0u || consumed > size - pos) break;
                pos += consumed;
            }
        }
    } catch (const std::exception &e) {
        (void)e;
    }
    return 0;
}
