// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/include/tak_encoder/wav_reader.hpp
#ifndef TAK_ENCODER_WAV_READER_HPP
#define TAK_ENCODER_WAV_READER_HPP

#include <cstdint>
#include <iostream>
#include <vector>

namespace takenc {
    struct WavInfo {
        uint16_t channels;
        uint32_t sample_rate;
        uint16_t bps;                // TAK target PCM bit depth (8, 16, or 24)
        uint16_t src_bps;            // Source WAV sample container bits (8, 16, 24, or 32 for float)
        uint64_t data_size;          // 64-bit to support RF64 (>4 GB WAV)
        bool is_float = false;       // true for 32-bit IEEE float (allowed only when allow_float=true)
        bool is_rf64 = false;        // true when input container is RF64/ds64
        bool unknown_length = false; // true for non-seekable streaming WAV sentinel (0xFFFFFFFF / 0)
        std::vector<uint8_t> fmt_chunk;

        struct ForeignChunk {
            char id[4];
            std::vector<uint8_t> data;
        };

        std::vector<ForeignChunk> foreign_chunks;
        std::vector<uint8_t> header_data;
    };

    // ignore_header_size mirrors -ihs: the data chunk's declared size is not
    // checked against the file, because a streaming source may leave it bogus.
    // allow_float permits 32-bit IEEE float WAV input (converted to 24-bit PCM
    // for psychoacoustic -lossy encoding; strictly rejected in lossless mode).
    WavInfo read_wav_header(std::istream &is, bool ignore_header_size = false, bool allow_float = false);
} // namespace takenc

#endif // TAK_ENCODER_WAV_READER_HPP
