// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/tak_encoder_wav.cpp
#include "tak_encoder/wav_reader.hpp"
#include <cstring>
#include <stdexcept>
#include <string>

namespace takenc {
    namespace {
        // RIFF integers are little-endian; reading them through the host's
        // representation would break on a big-endian machine.
        uint16_t le16(const uint8_t *p) {
            return static_cast<uint16_t>(p[0] | (p[1] << 8));
        }

        uint32_t le32(const uint8_t *p) {
            return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                   (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
        }

        uint64_t le64(const uint8_t *p) {
            return static_cast<uint64_t>(le32(p)) | (static_cast<uint64_t>(le32(p + 4)) << 32);
        }

        // KSDATAFORMAT_SUBTYPE_PCM
        constexpr uint8_t kPcmSubformat[16] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                               0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};

        // KSDATAFORMAT_SUBTYPE_IEEE_FLOAT
        constexpr uint8_t kFloatSubformat[16] = {0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                                 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};

        // Guard against gigabyte header allocations on non-seekable streams.
        constexpr size_t kMaxWavHeaderBytes = size_t{64} * 1024u * 1024u;
    } // namespace

    WavInfo read_wav_header(std::istream &is, bool ignore_header_size, bool allow_float) {
        char chunk_id[4];
        uint8_t size_bytes[4];
        WavInfo info{};

        auto push_data = [&](const void *data, size_t size) {
            if (info.header_data.size() + size > kMaxWavHeaderBytes) {
                throw std::runtime_error("WAV header metadata exceeds maximum supported size");
            }
            auto const *bytes = static_cast<const uint8_t *>(data);
            info.header_data.insert(info.header_data.end(), bytes, bytes + size);
        };

        // Every header read is checked: a short file must fail here instead of
        // leaving uninitialised stack bytes to be compared and copied.
        auto read_bytes = [&](void *dst, size_t size, const char *what) {
            if (size == 0) return;
            is.read(static_cast<char *>(dst), static_cast<std::streamsize>(size));
            if (!is || static_cast<size_t>(is.gcount()) != size) {
                throw std::runtime_error(std::string("Truncated WAV ") + what);
            }
        };

        // Chunk sizes are checked against the file length before they size an
        // allocation, so a corrupt header cannot ask for gigabytes. A stream
        // that cannot seek (stdin, a pipe) has no known length and is read
        // sequentially instead. Never seek std::cin: on Windows UCRT, tellg()
        // on a piped stdin can report >= 0 while seekg() discards pipe bytes.
        int64_t file_size = -1;
        if (&is != &std::cin) {
            auto const start = is.tellg();
            if (start >= 0) {
                is.seekg(0, std::ios::end);
                auto const end = is.tellg();
                if (is && end >= start) {
                    is.seekg(start);
                    if (is) {
                        file_size = static_cast<int64_t>(end);
                    }
                }
                if (file_size < 0) is.clear();
            } else {
                is.clear();
            }
        }

        read_bytes(chunk_id, 4, "header");
        bool const is_riff = (std::memcmp(chunk_id, "RIFF", 4) == 0);
        bool const is_rf64 = (std::memcmp(chunk_id, "RF64", 4) == 0);
        if (!is_riff && !is_rf64) throw std::runtime_error("Not a RIFF/RF64 file");
        info.is_rf64 = is_rf64;
        push_data(chunk_id, 4);

        read_bytes(size_bytes, 4, "header");
        push_data(size_bytes, 4);

        read_bytes(chunk_id, 4, "header");
        if (std::memcmp(chunk_id, "WAVE", 4) != 0) throw std::runtime_error("Not a WAVE file");
        push_data(chunk_id, 4);

        bool found_data = false;
        bool has_ds64 = false;
        uint64_t ds64_data_size = 0;

        while (is.read(chunk_id, 4)) {
            read_bytes(size_bytes, 4, "chunk header");
            uint32_t const chunk_size = le32(size_bytes);
            push_data(chunk_id, 4);
            push_data(size_bytes, 4);

            bool const is_data_chunk = std::memcmp(chunk_id, "data", 4) == 0;
            uint64_t eff_chunk_size = chunk_size;
            bool data_unknown_len = false;
            if (is_data_chunk && file_size < 0 && !ignore_header_size) {
                bool const is_stream_sentinel = (chunk_size == 0xFFFFFFFFu || chunk_size == 0u ||
                                                 chunk_size == 0x7FFFF000u || chunk_size == 0xFFFFFF00u);
                if (is_stream_sentinel && (!is_rf64 || !has_ds64)) {
                    data_unknown_len = true;
                    eff_chunk_size = 0;
                }
            }
            if (is_data_chunk && is_rf64 && chunk_size == 0xFFFFFFFFu && !data_unknown_len) {
                if (has_ds64) {
                    eff_chunk_size = ds64_data_size;
                } else if (!ignore_header_size) {
                    throw std::runtime_error("RF64 data chunk requires a preceding ds64 chunk");
                }
            }

            // -ihs (or a streaming WAV sentinel on a non-seekable pipe) means the
            // data chunk's declared size is unknown until EOF.
            bool const check_size = (!ignore_header_size && !data_unknown_len) || !is_data_chunk;
            if (check_size && !is_rf64 && chunk_size > 0x7FFFFFFFu) {
                throw std::runtime_error("Invalid WAV chunk size");
            }
            if (check_size && !is_data_chunk && chunk_size > 0x7FFFFFFFu) {
                throw std::runtime_error("Invalid WAV chunk size");
            }
            if (check_size && file_size >= 0) {
                auto const data_pos = is.tellg();
                if (data_pos < 0) throw std::runtime_error("Could not read WAV header");
                uint64_t const rem = static_cast<uint64_t>(file_size - static_cast<int64_t>(data_pos));
                if (eff_chunk_size > rem) {
                    throw std::runtime_error("Truncated WAV chunk");
                }
            }

            if (is_rf64 && std::memcmp(chunk_id, "ds64", 4) == 0) {
                if (chunk_size < 28) throw std::runtime_error("Invalid RF64 ds64 chunk size");
                if (chunk_size > kMaxWavHeaderBytes - info.header_data.size()) {
                    throw std::runtime_error("RF64 ds64 chunk exceeds maximum supported size");
                }
                std::vector<uint8_t> ds64(chunk_size);
                read_bytes(ds64.data(), chunk_size, "ds64 chunk");
                push_data(ds64.data(), chunk_size);
                ds64_data_size = le64(ds64.data() + 8);
                has_ds64 = true;
                if ((chunk_size & 1u) != 0) {
                    char pad = 0;
                    read_bytes(&pad, 1, "pad byte");
                    push_data(&pad, 1);
                }
            } else if (std::memcmp(chunk_id, "fmt ", 4) == 0) {
                if (chunk_size < 16) throw std::runtime_error("Invalid fmt chunk size");
                if (chunk_size > kMaxWavHeaderBytes - info.header_data.size()) {
                    throw std::runtime_error("WAV fmt chunk exceeds maximum supported size");
                }
                info.fmt_chunk.resize(chunk_size);
                read_bytes(info.fmt_chunk.data(), chunk_size, "fmt chunk");
                push_data(info.fmt_chunk.data(), chunk_size);

                const uint8_t *const f = info.fmt_chunk.data();
                uint16_t const audio_format = le16(f);
                info.channels = le16(f + 2);
                info.sample_rate = le32(f + 4);
                uint16_t const block_align = le16(f + 12);
                uint16_t const raw_bps = le16(f + 14);
                info.src_bps = raw_bps;
                info.bps = raw_bps;
                info.is_float = false;

                if (audio_format == 0xFFFE) {
                    if (chunk_size < 40) {
                        throw std::runtime_error("Invalid WAVE_FORMAT_EXTENSIBLE fmt chunk");
                    }
                    bool const is_pcm_sub = (std::memcmp(f + 24, kPcmSubformat, 16) == 0);
                    bool const is_flt_sub = (std::memcmp(f + 24, kFloatSubformat, 16) == 0);
                    if (is_flt_sub && allow_float) {
                        info.is_float = true;
                    } else if (!is_pcm_sub) {
                        throw std::runtime_error(
                            "Unsupported WAV subformat (only PCM is supported; use -lossy for 32-bit IEEE float)");
                    }
                    uint16_t const valid_bits = le16(f + 18);
                    if (valid_bits > raw_bps) {
                        throw std::runtime_error("WAV valid bits exceed the container size");
                    }
                } else if (audio_format == 3) {
                    if (!allow_float) {
                        throw std::runtime_error("Unsupported audio format (32-bit IEEE float requires -lossy mode; "
                                                 "lossless TAK supports 8/16/24-bit integer PCM)");
                    }
                    info.is_float = true;
                } else if (audio_format != 1) {
                    throw std::runtime_error("Unsupported audio format (only PCM is supported)");
                }
                if (info.sample_rate < 6000) {
                    throw std::runtime_error("Unsupported sample rate (minimum 6000 Hz)");
                }
                if (info.sample_rate > 192000) {
                    throw std::runtime_error("Unsupported sample rate (maximum 192000 Hz)");
                }
                if (info.channels < 1 || info.channels > 6) {
                    throw std::runtime_error("Unsupported number of channels (1 to 6)");
                }
                if (info.is_float) {
                    if (raw_bps != 32) {
                        throw std::runtime_error("Unsupported IEEE float bit depth (only 32-bit float is supported)");
                    }
                    info.bps = 24; // Quantized to 24-bit integer PCM for TAK 2.3.3 bitstream
                } else if (raw_bps != 8 && raw_bps != 16 && raw_bps != 24) {
                    throw std::runtime_error("Unsupported bit depth (only 8, 16, 24 bits are supported)");
                }
                if (block_align != info.channels * (raw_bps / 8)) {
                    throw std::runtime_error("WAV block alignment does not match channels and bit depth");
                }

                // Chunks are padded to an even length. The pad byte has to be
                // consumed here and only here: skipping it and then reading it
                // would swallow the first byte of the next chunk header.
                if ((chunk_size & 1u) != 0) {
                    char pad = 0;
                    read_bytes(&pad, 1, "pad byte");
                    push_data(&pad, 1);
                }
            } else if (is_data_chunk) {
                info.data_size = eff_chunk_size;
                info.unknown_length = data_unknown_len;
                found_data = true;
                break;
            } else {
                // Foreign chunk
                if (chunk_size > kMaxWavHeaderBytes - info.header_data.size()) {
                    throw std::runtime_error("WAV foreign chunk exceeds maximum supported size");
                }
                WavInfo::ForeignChunk fc;
                std::memcpy(fc.id, chunk_id, 4);
                fc.data.resize(chunk_size);
                read_bytes(fc.data.data(), chunk_size, "chunk");
                push_data(fc.data.data(), chunk_size);
                info.foreign_chunks.push_back(std::move(fc));

                // Chunk size must be padded to 2 bytes
                if (chunk_size % 2 != 0) {
                    char pad = 0;
                    read_bytes(&pad, 1, "pad byte");
                    push_data(&pad, 1);
                }
            }
        }

        if (info.fmt_chunk.empty()) throw std::runtime_error("No fmt chunk");
        if (!found_data) throw std::runtime_error("No data chunk");

        return info;
    }
} // namespace takenc
