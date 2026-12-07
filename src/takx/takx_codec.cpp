// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/takx_codec.hpp"
#include "takx/byte_reader.hpp"
#include "takx/md5.hpp"
#include "takx/psycho.hpp"
#include "takx/takx_rans.hpp"
#include "takx/worker_pool.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <vector>

namespace takx {

    namespace {

        constexpr size_t kHeaderSize = 34u;
        constexpr size_t kFooterSize = 49u;
        constexpr size_t kCorrHeaderSize = 62u;
        constexpr size_t kCorrFooterSize = 65u;

        constexpr uint8_t kChunkWaveMeta = 0x01u;
        constexpr uint8_t kChunkSeekTable = 0x02u;
        constexpr uint8_t kChunkTags = 0x03u;
        constexpr uint8_t kChunkAudioFrame = 0x10u;
        constexpr uint8_t kChunkCorrFrame = 0x11u;
        constexpr uint8_t kChunkFooter = 0xFFu;

        constexpr uint8_t kFlagHasWaveMeta = 0x01u;
        constexpr uint8_t kFlagHasSeekTable = 0x02u;
        constexpr uint8_t kFlagHasMd5 = 0x04u;
        constexpr uint8_t kFlagExactFile = 0x08u;
        constexpr uint8_t kFlagHasTags = 0x10u;
        constexpr uint8_t kFlagLossy = 0x20u;

        constexpr uint64_t kMaxFrameChunkBytes = 64ULL * 1024ULL * 1024ULL;
        constexpr uint64_t kMaxMetaChunkBytes = 256ULL * 1024ULL * 1024ULL;
        constexpr uint32_t kMaxFrameSamples = 65536u;
        constexpr uint32_t kMaxSeekTableEntries = static_cast<uint32_t>((kMaxFrameChunkBytes - 12ULL) / 6ULL);

        inline uint16_t read_u16(const uint8_t *p) noexcept {
            return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
        }

        inline uint32_t read_u32(const uint8_t *p) noexcept {
            return rans::read_u32_le(p);
        }

        inline uint64_t read_u64(const uint8_t *p) noexcept {
            return rans::read_u64_le(p);
        }

        inline void write_u16(uint8_t *p, uint16_t v) noexcept {
            p[0] = static_cast<uint8_t>(v & 0xFFu);
            p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        }

        inline void write_u32(uint8_t *p, uint32_t v) noexcept {
            p[0] = static_cast<uint8_t>(v & 0xFFu);
            p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
            p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
            p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
        }

        inline void write_u64(uint8_t *p, uint64_t v) noexcept {
            for (int i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFFu);
        }

        struct ExtendedWavInfo {
            SampleFormat format = SampleFormat::Int16;
            uint8_t bits_per_sample = 16;
            uint16_t channels = 2;
            uint32_t sample_rate = 44100;
            uint32_t channel_mask = 0;
            uint32_t block_align = 4;
            uint64_t data_bytes = 0;
            uint64_t total_samples = 0;
            bool is_rf64 = false;
            bool unknown_length = false;
            std::vector<uint8_t> head;
            std::vector<uint8_t> tail;
        };

        bool read_exact(std::istream &is, uint8_t *dst, size_t n) {
            if (n == 0) return true;
            is.read(reinterpret_cast<char *>(dst), static_cast<std::streamsize>(n));
            return static_cast<size_t>(is.gcount()) == n;
        }

        ExtendedWavInfo parse_extended_wav(std::istream &is, bool ignore_header_size, uint64_t input_file_size) {
            ExtendedWavInfo info;
            auto read_append = [&](size_t n) -> size_t {
                size_t const off = info.head.size();
                info.head.resize(off + n);
                if (!read_exact(is, info.head.data() + off, n)) {
                    throw std::runtime_error("TAK-X: truncated WAV/RF64 header");
                }
                return off;
            };

            size_t const riff_off = read_append(12u);
            const bool is_riff = std::memcmp(info.head.data() + riff_off, "RIFF", 4) == 0;
            const bool is_rf64 = std::memcmp(info.head.data() + riff_off, "RF64", 4) == 0;
            if ((!is_riff && !is_rf64) || std::memcmp(info.head.data() + riff_off + 8u, "WAVE", 4) != 0) {
                throw std::runtime_error("TAK-X: input is not a valid RIFF/RF64 WAVE stream");
            }
            info.is_rf64 = is_rf64;

            bool got_fmt = false;
            bool got_ds64 = false;
            uint64_t ds64_data_size = 0;

            static constexpr uint8_t kGuidPcm[16] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                                     0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
            static constexpr uint8_t kGuidFloat[16] = {0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                                       0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};

            while (true) {
                size_t const hdr_off = read_append(8u);
                const char id[4] = {
                    static_cast<char>(info.head[hdr_off + 0]),
                    static_cast<char>(info.head[hdr_off + 1]),
                    static_cast<char>(info.head[hdr_off + 2]),
                    static_cast<char>(info.head[hdr_off + 3]),
                };
                uint32_t const chunk_sz = read_u32(info.head.data() + hdr_off + 4u);

                if (std::memcmp(id, "data", 4) == 0) {
                    if (!got_fmt) throw std::runtime_error("TAK-X: WAV data chunk encountered before fmt chunk");
                    uint64_t const bytes = (is_rf64 && chunk_sz == 0xFFFFFFFFu && got_ds64)
                                               ? ds64_data_size
                                               : static_cast<uint64_t>(chunk_sz);

                    bool const is_stdin = (&is == &std::cin);
                    if (ignore_header_size || (is_stdin && (chunk_sz == 0xFFFFFFFFu || chunk_sz == 0u))) {
                        info.unknown_length = true;
                        info.data_bytes = 0;
                        info.total_samples = 0;
                    } else if (chunk_sz == 0xFFFFFFFFu && !is_rf64) {
                        if (input_file_size > info.head.size()) {
                            info.data_bytes = input_file_size - info.head.size();
                            info.total_samples = info.data_bytes / info.block_align;
                        } else {
                            info.unknown_length = true;
                            info.data_bytes = 0;
                            info.total_samples = 0;
                        }
                    } else {
                        info.data_bytes = bytes;
                        if (info.block_align == 0 || (info.data_bytes % info.block_align) != 0) {
                            throw std::runtime_error("TAK-X: WAV data size is not aligned to sample frame size");
                        }
                        info.total_samples = info.data_bytes / info.block_align;
                    }
                    break;
                }

                uint64_t const padded_sz = static_cast<uint64_t>(chunk_sz) + (chunk_sz & 1u);
                if (padded_sz > kMaxMetaChunkBytes) {
                    throw std::runtime_error("TAK-X: WAV metadata chunk exceeds 256 MiB safety limit");
                }
                size_t const body_off = read_append(static_cast<size_t>(padded_sz));

                if (std::memcmp(id, "ds64", 4) == 0 && chunk_sz >= 28u) {
                    ds64_data_size = read_u64(info.head.data() + body_off + 8u);
                    got_ds64 = true;
                } else if (std::memcmp(id, "fmt ", 4) == 0) {
                    if (chunk_sz < 16u) throw std::runtime_error("TAK-X: WAV fmt chunk too small");
                    const uint8_t *f = info.head.data() + body_off;
                    uint16_t const fmt_tag = read_u16(f + 0u);
                    uint16_t const ch = read_u16(f + 2u);
                    uint32_t const sr = read_u32(f + 4u);
                    uint16_t const ba = read_u16(f + 12u);
                    uint16_t const bps = read_u16(f + 14u);

                    if (ch < 1u || ch > 32u) {
                        throw std::runtime_error("TAK-X: channel count must be in 1..32");
                    }
                    if (sr < 1u || sr > 768000u) {
                        throw std::runtime_error("TAK-X: sample rate must be in 1..768000 Hz");
                    }

                    bool is_float = false;
                    uint32_t mask = 0;
                    if (fmt_tag == 1u) {
                        is_float = false;
                    } else if (fmt_tag == 3u) {
                        is_float = true;
                    } else if (fmt_tag == 0xFFFEu) {
                        if (chunk_sz < 40u) throw std::runtime_error("TAK-X: WAVE_FORMAT_EXTENSIBLE fmt too small");
                        uint16_t const valid_bps = read_u16(f + 18u);
                        mask = read_u32(f + 20u);
                        const uint8_t *guid = f + 24u;
                        if (std::memcmp(guid, kGuidPcm, 16) == 0) {
                            is_float = false;
                        } else if (std::memcmp(guid, kGuidFloat, 16) == 0) {
                            is_float = true;
                        } else {
                            throw std::runtime_error("TAK-X: unsupported WAVE_FORMAT_EXTENSIBLE SubFormat GUID");
                        }
                        if (valid_bps != bps) {
                            throw std::runtime_error(
                                "TAK-X: padded valid_bits_per_sample != container bits_per_sample unsupported");
                        }
                    } else {
                        throw std::runtime_error("TAK-X: unsupported WAV format tag (only PCM int 8/16/24/32 and IEEE "
                                                 "float 32/64 supported)");
                    }

                    if (is_float) {
                        if (bps == 32u)
                            info.format = SampleFormat::Float32;
                        else if (bps == 64u)
                            info.format = SampleFormat::Float64;
                        else
                            throw std::runtime_error("TAK-X: IEEE float bit depth must be 32 or 64");
                    } else {
                        if (bps == 8u)
                            info.format = SampleFormat::Int8;
                        else if (bps == 16u)
                            info.format = SampleFormat::Int16;
                        else if (bps == 24u)
                            info.format = SampleFormat::Int24;
                        else if (bps == 32u)
                            info.format = SampleFormat::Int32;
                        else
                            throw std::runtime_error("TAK-X: integer bit depth must be 8, 16, 24, or 32");
                    }

                    uint32_t const expected_ba = static_cast<uint32_t>(ch) * (static_cast<uint32_t>(bps) / 8u);
                    if (ba != expected_ba) {
                        throw std::runtime_error("TAK-X: WAV block_align mismatch");
                    }

                    info.bits_per_sample = static_cast<uint8_t>(bps);
                    info.channels = ch;
                    info.sample_rate = sr;
                    info.channel_mask = mask;
                    info.block_align = expected_ba;
                    got_fmt = true;
                }
            }

            return info;
        }

        // Synthesizes a valid RIFF or RF64 WAVE header (used when WaveMeta is absent or during --seek).
        std::vector<uint8_t> build_wav_header(const TakxStreamInfo &info, uint64_t num_samples, bool use_rf64) {
            uint32_t const bytes_per_sample = static_cast<uint32_t>(info.bits_per_sample) / 8u;
            uint32_t const block_align = static_cast<uint32_t>(info.channels) * bytes_per_sample;
            uint64_t const data_bytes = num_samples * static_cast<uint64_t>(block_align);
            uint32_t const byte_rate = info.sample_rate * block_align;
            bool const is_float = (info.format == SampleFormat::Float32 || info.format == SampleFormat::Float64);
            bool const extensible = (info.channels > 2u || info.channel_mask != 0u);
            uint32_t const fmt_chunk_sz = extensible ? 40u : 16u;
            bool const force_rf64 = use_rf64 || (data_bytes > 0xFFFFFF00ULL);

            std::vector<uint8_t> h;
            h.reserve(force_rf64 ? 128u : 80u);
            auto push_str = [&](const char *s) {
                for (int i = 0; i < 4; ++i) h.push_back(static_cast<uint8_t>(s[i]));
            };

            uint64_t const riff_payload_bytes =
                4ULL + (force_rf64 ? 36ULL : 0ULL) + (8ULL + fmt_chunk_sz) + 8ULL + data_bytes;

            push_str(force_rf64 ? "RF64" : "RIFF");
            rans::push_u32_le(h, force_rf64 ? 0xFFFFFFFFu : static_cast<uint32_t>(riff_payload_bytes));
            push_str("WAVE");

            if (force_rf64) {
                push_str("ds64");
                rans::push_u32_le(h, 28u);
                rans::push_u64_le(h, riff_payload_bytes);
                rans::push_u64_le(h, data_bytes);
                rans::push_u64_le(h, num_samples);
                rans::push_u32_le(h, 0u);
            }

            push_str("fmt ");
            rans::push_u32_le(h, fmt_chunk_sz);
            rans::push_u16_le(h, extensible ? 0xFFFEu : (is_float ? 3u : 1u));
            rans::push_u16_le(h, info.channels);
            rans::push_u32_le(h, info.sample_rate);
            rans::push_u32_le(h, byte_rate);
            rans::push_u16_le(h, static_cast<uint16_t>(block_align));
            rans::push_u16_le(h, info.bits_per_sample);
            if (extensible) {
                rans::push_u16_le(h, 22u);
                rans::push_u16_le(h, info.bits_per_sample);
                rans::push_u32_le(h, info.channel_mask);
                static constexpr uint8_t kGuidPcm[16] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                                         0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
                static constexpr uint8_t kGuidFloat[16] = {0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                                           0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
                const uint8_t *g = is_float ? kGuidFloat : kGuidPcm;
                h.insert(h.end(), g, g + 16);
            }

            push_str("data");
            rans::push_u32_le(h, force_rf64 ? 0xFFFFFFFFu : static_cast<uint32_t>(data_bytes));
            return h;
        }

        std::array<uint8_t, kHeaderSize> serialize_header(const TakxStreamInfo &info) {
            std::array<uint8_t, kHeaderSize> h{};
            h[0] = 'T';
            h[1] = 'K';
            h[2] = 'X';
            h[3] = '2';
            h[4] = info.version;
            h[5] = info.flags;
            h[6] = static_cast<uint8_t>(info.format);
            h[7] = info.bits_per_sample;
            write_u32(h.data() + 8u, info.sample_rate);
            write_u16(h.data() + 12u, info.channels);
            write_u32(h.data() + 14u, info.channel_mask);
            write_u64(h.data() + 18u, info.total_samples);
            h[26] = info.lossy_quality;
            h[27] = 0u;
            h[28] = 0u;
            h[29] = 0u;
            uint32_t const crc = detail::crc32_ieee(h.data(), 30u);
            write_u32(h.data() + 30u, crc);
            return h;
        }

        TakxStreamInfo parse_header(const std::array<uint8_t, kHeaderSize> &h) {
            if (std::memcmp(h.data(), "TKX2", 4) != 0) {
                throw std::runtime_error("TAK-X: invalid file magic (expected TKX2)");
            }
            uint32_t const expected_crc = read_u32(h.data() + 30u);
            uint32_t const actual_crc = detail::crc32_ieee(h.data(), 30u);
            if (expected_crc != actual_crc) {
                throw std::runtime_error("TAK-X: header CRC-32 mismatch");
            }
            TakxStreamInfo info;
            info.version = h[4];
            if (info.version != 2u) {
                throw std::runtime_error("TAK-X: unsupported container version");
            }
            info.flags = h[5];
            if ((info.flags & 0xC0u) != 0u) {
                throw std::runtime_error("TAK-X: unknown reserved header flags");
            }
            info.has_wave_meta = (info.flags & kFlagHasWaveMeta) != 0u;
            info.has_seek_table = (info.flags & kFlagHasSeekTable) != 0u;
            info.has_md5 = (info.flags & kFlagHasMd5) != 0u;
            info.exact_file_reconstructible = (info.flags & kFlagExactFile) != 0u;
            info.has_tags = (info.flags & kFlagHasTags) != 0u;
            info.is_lossy = (info.flags & kFlagLossy) != 0u;
            info.lossy_quality = h[26];
            if (info.is_lossy && info.lossy_quality > 5u) {
                throw std::runtime_error("TAK-X: invalid lossy quality index");
            }
            if (h[6] > static_cast<uint8_t>(SampleFormat::Float64)) {
                throw std::runtime_error("TAK-X: unknown sample format");
            }
            info.format = static_cast<SampleFormat>(h[6]);
            info.bits_per_sample = h[7];
            if (info.bits_per_sample != static_cast<uint8_t>(format_bits_per_sample(info.format))) {
                throw std::runtime_error("TAK-X: bits_per_sample mismatch with format");
            }
            info.sample_rate = read_u32(h.data() + 8u);
            info.channels = read_u16(h.data() + 12u);
            info.channel_mask = read_u32(h.data() + 14u);
            info.total_samples = read_u64(h.data() + 18u);

            if (info.channels < 1u || info.channels > 32u || info.sample_rate < 1u || info.sample_rate > 768000u) {
                throw std::runtime_error("TAK-X: stream parameters out of valid range");
            }
            return info;
        }

        void write_chunk(std::ostream &os, uint8_t type, std::span<const uint8_t> payload, uint64_t &bytes_written) {
            uint64_t const max_allowed = (type == kChunkWaveMeta) ? kMaxMetaChunkBytes : kMaxFrameChunkBytes;
            if (static_cast<uint64_t>(payload.size()) > max_allowed) {
                throw std::runtime_error("TAK-X: chunk payload exceeds format limit");
            }
            std::array<uint8_t, 9> hdr{};
            hdr[0] = type;
            write_u64(hdr.data() + 1u, static_cast<uint64_t>(payload.size()));
            uint32_t const crc = detail::crc32_chunk(type, static_cast<uint64_t>(payload.size()), payload.data());

            std::array<uint8_t, 4> crc_le{};
            write_u32(crc_le.data(), crc);

            os.write(reinterpret_cast<const char *>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
            if (!payload.empty()) {
                os.write(reinterpret_cast<const char *>(payload.data()), static_cast<std::streamsize>(payload.size()));
            }
            os.write(reinterpret_cast<const char *>(crc_le.data()), 4);
            if (!os) throw std::runtime_error("TAK-X: write error while emitting chunk");
            bytes_written += 9ULL + static_cast<uint64_t>(payload.size()) + 4ULL;
        }

        void parse_footer_bytes(const std::array<uint8_t, kFooterSize> &f, TakxStreamInfo &info) {
            if (f[0] != kChunkFooter || std::memcmp(f.data() + 45u, "2XKT", 4) != 0) {
                throw std::runtime_error("TAK-X: invalid footer magic");
            }
            uint32_t const exp_crc = read_u32(f.data() + 41u);
            uint32_t const act_crc = detail::crc32_ieee(f.data(), 41u);
            if (exp_crc != act_crc) {
                throw std::runtime_error("TAK-X: footer CRC-32 mismatch");
            }
            info.total_samples = read_u64(f.data() + 1u);
            info.total_frames = read_u64(f.data() + 9u);
            info.seek_table_offset = read_u64(f.data() + 17u);
            std::memcpy(info.md5.data(), f.data() + 25u, 16u);
        }

        std::vector<uint8_t> serialize_seek_table_payload(const std::vector<SeekEntry> &entries) {
            if (entries.size() > static_cast<size_t>(kMaxSeekTableEntries)) {
                throw std::runtime_error("TAK-X: seek table exceeds 11,184,808 entry limit");
            }
            std::vector<uint8_t> out;
            uint32_t const count = static_cast<uint32_t>(entries.size());
            if (count == 0u) {
                rans::push_u32_le(out, 0u);
                return out;
            }
            out.reserve(12u + static_cast<size_t>(count) * 6u);
            rans::push_u32_le(out, count);
            rans::push_u64_le(out, entries[0].file_offset);
            for (uint32_t i = 0; i < count; ++i) {
                uint64_t const prev_off = (i == 0u) ? entries[0].file_offset : entries[i - 1u].file_offset;
                if (entries[i].file_offset < prev_off || (entries[i].file_offset - prev_off) > 0xFFFFFFFFULL ||
                    entries[i].n_samples == 0u || entries[i].n_samples > kMaxFrameSamples) {
                    throw std::runtime_error("TAK-X: seek entry delta out of range");
                }
                rans::push_u32_le(out, static_cast<uint32_t>(entries[i].file_offset - prev_off));
                rans::push_u16_le(out, static_cast<uint16_t>(entries[i].n_samples - 1u));
            }
            return out;
        }

        void parse_seek_table_payload(std::span<const uint8_t> payload, std::vector<SeekEntry> &entries) {
            ByteReader r(payload);
            uint32_t const count = r.read_u32_le("TAK-X: truncated seek table");
            if (count == 0u) {
                if (!r.eof()) throw std::runtime_error("TAK-X: malformed empty seek table");
                entries.clear();
                return;
            }
            if (count > kMaxSeekTableEntries || !r.has(8u) ||
                r.remaining() - 8u != static_cast<uint64_t>(count) * 6ULL) {
                throw std::runtime_error("TAK-X: malformed seek table size");
            }
            entries.resize(count);
            uint64_t cur_off = r.read_u64_le("TAK-X: truncated seek table");
            uint64_t cur_samp = 0ULL;
            for (uint32_t i = 0; i < count; ++i) {
                cur_off += static_cast<uint64_t>(r.read_u32_le("TAK-X: truncated seek table"));
                uint32_t const ns = static_cast<uint32_t>(r.read_u16_le("TAK-X: truncated seek table")) + 1u;
                entries[i].start_sample = cur_samp;
                entries[i].file_offset = cur_off;
                entries[i].n_samples = ns;
                cur_samp += ns;
            }
        }

        std::vector<uint8_t> serialize_tags_payload(const std::map<std::string, std::string> &tags) {
            if (tags.size() > 65536u) {
                throw std::runtime_error("TAK-X: excessive tag count");
            }
            uint64_t total_sz = 4ULL;
            for (const auto &[k, v] : tags) {
                if (k.empty() || k.size() > (1u << 20)) {
                    throw std::runtime_error("TAK-X: invalid tag key length");
                }
                if (v.size() > (16u << 20)) {
                    throw std::runtime_error("TAK-X: tag value exceeds 16 MiB limit");
                }
                total_sz += 8ULL + static_cast<uint64_t>(k.size()) + static_cast<uint64_t>(v.size());
                if (total_sz > kMaxFrameChunkBytes) {
                    throw std::runtime_error("TAK-X: tags payload exceeds 64 MiB limit");
                }
            }
            std::vector<uint8_t> out;
            out.reserve(static_cast<size_t>(total_sz));
            rans::push_u32_le(out, static_cast<uint32_t>(tags.size()));
            for (const auto &[k, v] : tags) {
                rans::push_u32_le(out, static_cast<uint32_t>(k.size()));
                rans::push_u32_le(out, static_cast<uint32_t>(v.size()));
                out.insert(out.end(), k.begin(), k.end());
                out.insert(out.end(), v.begin(), v.end());
            }
            return out;
        }

        void parse_tags_payload(std::span<const uint8_t> payload, std::map<std::string, std::string> &tags) {
            ByteReader r(payload);
            uint32_t const count = r.read_u32_le("TAK-X: truncated tags chunk");
            if (count > 65536u) throw std::runtime_error("TAK-X: excessive tag count");
            for (uint32_t i = 0; i < count; ++i) {
                if (!r.has(8u)) throw std::runtime_error("TAK-X: truncated tag entry");
                uint32_t const klen = r.read_u32_le("TAK-X: truncated tag entry");
                uint32_t const vlen = r.read_u32_le("TAK-X: truncated tag entry");
                if (klen == 0 || klen > (1u << 20) || vlen > (16u << 20) || !r.has(klen) ||
                    static_cast<size_t>(vlen) > r.remaining() - static_cast<size_t>(klen)) {
                    throw std::runtime_error("TAK-X: invalid tag entry lengths");
                }
                std::string key = r.read_string(klen, "TAK-X: invalid tag entry lengths");
                std::string val = r.read_string(vlen, "TAK-X: invalid tag entry lengths");
                tags[std::move(key)] = std::move(val);
            }
            if (!r.eof()) throw std::runtime_error("TAK-X: trailing garbage in tags chunk");
        }

        // =========================================================================
        // Hybrid Sidecar (.takxc / "TKXC") Header & Footer Helpers
        // =========================================================================
        struct CorrHeaderInfo {
            SampleFormat orig_format = SampleFormat::Int16;
            uint8_t orig_bps = 16;
            uint8_t flags = 0;
            uint32_t sample_rate = 44100;
            uint16_t channels = 2;
            uint64_t total_samples = 0;
            std::array<uint8_t, 16> lossy_md5{};
            std::array<uint8_t, 16> orig_md5{};
            uint64_t seek_table_offset = 0;
            uint64_t total_frames = 0;
        };

        std::array<uint8_t, kCorrHeaderSize> serialize_corr_header(const CorrHeaderInfo &ci) {
            std::array<uint8_t, kCorrHeaderSize> h{};
            h[0] = 'T';
            h[1] = 'K';
            h[2] = 'X';
            h[3] = 'C';
            h[4] = 2u;
            h[5] = static_cast<uint8_t>(ci.orig_format);
            h[6] = ci.orig_bps;
            h[7] = ci.flags;
            write_u32(h.data() + 8u, ci.sample_rate);
            write_u16(h.data() + 12u, ci.channels);
            write_u64(h.data() + 14u, ci.total_samples);
            std::memcpy(h.data() + 22u, ci.lossy_md5.data(), 16u);
            std::memcpy(h.data() + 38u, ci.orig_md5.data(), 16u);
            write_u32(h.data() + 54u, 0u);
            uint32_t const crc = detail::crc32_ieee(h.data(), 58u);
            write_u32(h.data() + 58u, crc);
            return h;
        }

        CorrHeaderInfo parse_corr_header(const std::array<uint8_t, kCorrHeaderSize> &h) {
            if (std::memcmp(h.data(), "TKXC", 4) != 0) {
                throw std::runtime_error("TAK-X: invalid correction file magic (expected TKXC)");
            }
            if (read_u32(h.data() + 58u) != detail::crc32_ieee(h.data(), 58u)) {
                throw std::runtime_error("TAK-X: correction header CRC-32 mismatch");
            }
            if (h[4] != 2u || h[5] > static_cast<uint8_t>(SampleFormat::Float64)) {
                throw std::runtime_error("TAK-X: unsupported correction version or format");
            }
            CorrHeaderInfo ci;
            ci.orig_format = static_cast<SampleFormat>(h[5]);
            ci.orig_bps = h[6];
            ci.flags = h[7];
            ci.sample_rate = read_u32(h.data() + 8u);
            ci.channels = read_u16(h.data() + 12u);
            ci.total_samples = read_u64(h.data() + 14u);
            std::memcpy(ci.lossy_md5.data(), h.data() + 22u, 16u);
            std::memcpy(ci.orig_md5.data(), h.data() + 38u, 16u);
            if (ci.orig_bps != static_cast<uint8_t>(format_bits_per_sample(ci.orig_format)) || ci.channels < 1u ||
                ci.channels > 32u || ci.sample_rate < 1u || ci.sample_rate > 768000u) {
                throw std::runtime_error("TAK-X: invalid correction header audio parameters");
            }
            return ci;
        }

        std::array<uint8_t, kCorrFooterSize> serialize_corr_footer(const CorrHeaderInfo &ci) {
            std::array<uint8_t, kCorrFooterSize> f{};
            f[0] = kChunkFooter;
            write_u64(f.data() + 1u, ci.total_samples);
            write_u64(f.data() + 9u, ci.total_frames);
            write_u64(f.data() + 17u, ci.seek_table_offset);
            std::memcpy(f.data() + 25u, ci.lossy_md5.data(), 16u);
            std::memcpy(f.data() + 41u, ci.orig_md5.data(), 16u);
            uint32_t const crc = detail::crc32_ieee(f.data(), 57u);
            write_u32(f.data() + 57u, crc);
            f[61] = 'C';
            f[62] = 'X';
            f[63] = 'K';
            f[64] = 'T';
            return f;
        }

        void parse_corr_footer(const std::array<uint8_t, kCorrFooterSize> &f, CorrHeaderInfo &ci) {
            if (f[0] != kChunkFooter || std::memcmp(f.data() + 61u, "CXKT", 4) != 0) {
                throw std::runtime_error("TAK-X: invalid correction footer magic");
            }
            if (read_u32(f.data() + 57u) != detail::crc32_ieee(f.data(), 57u)) {
                throw std::runtime_error("TAK-X: correction footer CRC-32 mismatch");
            }
            ci.total_samples = read_u64(f.data() + 1u);
            ci.total_frames = read_u64(f.data() + 9u);
            ci.seek_table_offset = read_u64(f.data() + 17u);
            std::memcpy(ci.lossy_md5.data(), f.data() + 25u, 16u);
            std::memcpy(ci.orig_md5.data(), f.data() + 41u, 16u);
        }

        // Unpacks interleaved raw PCM bytes into planar int64_t / uint32_t / uint64_t.
        void unpack_pcm_int(const uint8_t *raw, SampleFormat fmt, int channels, int n_samples,
                            std::vector<std::vector<int64_t>> &planar) {
            planar.assign(static_cast<size_t>(channels), std::vector<int64_t>(static_cast<size_t>(n_samples), 0));
            const uint8_t *p = raw;
            if (fmt == SampleFormat::Int8) {
                for (int i = 0; i < n_samples; ++i) {
                    for (int ch = 0; ch < channels; ++ch) {
                        planar[static_cast<size_t>(ch)][static_cast<size_t>(i)] = static_cast<int64_t>(*p++) - 128LL;
                    }
                }
            } else if (fmt == SampleFormat::Int16) {
                for (int i = 0; i < n_samples; ++i) {
                    for (int ch = 0; ch < channels; ++ch) {
                        int16_t const v = static_cast<int16_t>(read_u16(p));
                        p += 2;
                        planar[static_cast<size_t>(ch)][static_cast<size_t>(i)] = static_cast<int64_t>(v);
                    }
                }
            } else if (fmt == SampleFormat::Int24) {
                for (int i = 0; i < n_samples; ++i) {
                    for (int ch = 0; ch < channels; ++ch) {
                        uint32_t u = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                                     (static_cast<uint32_t>(p[2]) << 16);
                        p += 3;
                        if ((u & 0x800000u) != 0u) u |= 0xFF000000u;
                        planar[static_cast<size_t>(ch)][static_cast<size_t>(i)] =
                            static_cast<int64_t>(static_cast<int32_t>(u));
                    }
                }
            } else if (fmt == SampleFormat::Int32) {
                for (int i = 0; i < n_samples; ++i) {
                    for (int ch = 0; ch < channels; ++ch) {
                        int32_t const v = static_cast<int32_t>(read_u32(p));
                        p += 4;
                        planar[static_cast<size_t>(ch)][static_cast<size_t>(i)] = static_cast<int64_t>(v);
                    }
                }
            }
        }

        void unpack_pcm_float32(const uint8_t *raw, int channels, int n_samples,
                                std::vector<std::vector<uint32_t>> &bits) {
            bits.assign(static_cast<size_t>(channels), std::vector<uint32_t>(static_cast<size_t>(n_samples), 0u));
            const uint8_t *p = raw;
            for (int i = 0; i < n_samples; ++i) {
                for (int ch = 0; ch < channels; ++ch) {
                    bits[static_cast<size_t>(ch)][static_cast<size_t>(i)] = read_u32(p);
                    p += 4;
                }
            }
        }

        void unpack_pcm_float64(const uint8_t *raw, int channels, int n_samples,
                                std::vector<std::vector<uint64_t>> &bits) {
            bits.assign(static_cast<size_t>(channels), std::vector<uint64_t>(static_cast<size_t>(n_samples), 0ULL));
            const uint8_t *p = raw;
            for (int i = 0; i < n_samples; ++i) {
                for (int ch = 0; ch < channels; ++ch) {
                    bits[static_cast<size_t>(ch)][static_cast<size_t>(i)] = read_u64(p);
                    p += 8;
                }
            }
        }

        void pack_pcm_int(const std::vector<std::vector<int64_t>> &planar, SampleFormat fmt, int channels, int start,
                          int count, std::vector<uint8_t> &out) {
            size_t const bps_bytes = static_cast<size_t>(format_bits_per_sample(fmt) / 8);
            out.resize(static_cast<size_t>(count) * static_cast<size_t>(channels) * bps_bytes);
            uint8_t *p = out.data();

            if (fmt == SampleFormat::Int8) {
                for (int i = start; i < start + count; ++i) {
                    for (int ch = 0; ch < channels; ++ch) {
                        int64_t const v = planar[static_cast<size_t>(ch)][static_cast<size_t>(i)];
                        if (v < -128LL || v > 127LL)
                            throw std::runtime_error("TAK-X: decoded 8-bit sample out of range");
                        *p++ = static_cast<uint8_t>(v + 128LL);
                    }
                }
            } else if (fmt == SampleFormat::Int16) {
                if (channels == 2) {
                    const int64_t *__restrict c0 = planar[0].data() + start;
                    const int64_t *__restrict c1 = planar[1].data() + start;
                    uint64_t oob = 0ULL;
                    int i = 0;
                    for (; i + 3 < count; i += 4) {
                        int64_t const a0 = c0[i + 0], b0 = c1[i + 0];
                        int64_t const a1 = c0[i + 1], b1 = c1[i + 1];
                        int64_t const a2 = c0[i + 2], b2 = c1[i + 2];
                        int64_t const a3 = c0[i + 3], b3 = c1[i + 3];
                        oob |= static_cast<uint64_t>(a0 + 32768LL) | static_cast<uint64_t>(b0 + 32768LL) |
                               static_cast<uint64_t>(a1 + 32768LL) | static_cast<uint64_t>(b1 + 32768LL) |
                               static_cast<uint64_t>(a2 + 32768LL) | static_cast<uint64_t>(b2 + 32768LL) |
                               static_cast<uint64_t>(a3 + 32768LL) | static_cast<uint64_t>(b3 + 32768LL);
                        write_u32(p + 0, (static_cast<uint32_t>(a0) & 0xFFFFu) | (static_cast<uint32_t>(b0) << 16));
                        write_u32(p + 4, (static_cast<uint32_t>(a1) & 0xFFFFu) | (static_cast<uint32_t>(b1) << 16));
                        write_u32(p + 8, (static_cast<uint32_t>(a2) & 0xFFFFu) | (static_cast<uint32_t>(b2) << 16));
                        write_u32(p + 12, (static_cast<uint32_t>(a3) & 0xFFFFu) | (static_cast<uint32_t>(b3) << 16));
                        p += 16;
                    }
                    for (; i < count; ++i) {
                        int64_t const a = c0[i], b = c1[i];
                        oob |= static_cast<uint64_t>(a + 32768LL) | static_cast<uint64_t>(b + 32768LL);
                        write_u32(p, (static_cast<uint32_t>(a) & 0xFFFFu) | (static_cast<uint32_t>(b) << 16));
                        p += 4;
                    }
                    if ((oob & ~0xFFFFULL) != 0ULL) {
                        throw std::runtime_error("TAK-X: decoded 16-bit sample out of range");
                    }
                } else if (channels == 1) {
                    const int64_t *__restrict c0 = planar[0].data() + start;
                    uint64_t oob = 0ULL;
                    for (int i = 0; i < count; ++i) {
                        int64_t const a = c0[i];
                        oob |= static_cast<uint64_t>(a + 32768LL);
                        write_u16(p, static_cast<uint16_t>(a));
                        p += 2;
                    }
                    if ((oob & ~0xFFFFULL) != 0ULL) {
                        throw std::runtime_error("TAK-X: decoded 16-bit sample out of range");
                    }
                } else {
                    for (int i = start; i < start + count; ++i) {
                        for (int ch = 0; ch < channels; ++ch) {
                            int64_t const v = planar[static_cast<size_t>(ch)][static_cast<size_t>(i)];
                            if (v < -32768LL || v > 32767LL)
                                throw std::runtime_error("TAK-X: decoded 16-bit sample out of range");
                            write_u16(p, static_cast<uint16_t>(static_cast<int16_t>(v)));
                            p += 2;
                        }
                    }
                }
            } else if (fmt == SampleFormat::Int24) {
                if (channels == 2) {
                    const int64_t *__restrict c0 = planar[0].data() + start;
                    const int64_t *__restrict c1 = planar[1].data() + start;
                    uint64_t oob = 0ULL;
                    for (int i = 0; i < count; ++i) {
                        int64_t const a = c0[i], b = c1[i];
                        oob |= static_cast<uint64_t>(a + 8388608LL) | static_cast<uint64_t>(b + 8388608LL);
                        uint32_t const ua = static_cast<uint32_t>(a);
                        uint32_t const ub = static_cast<uint32_t>(b);
                        p[0] = static_cast<uint8_t>(ua & 0xFFu);
                        p[1] = static_cast<uint8_t>((ua >> 8) & 0xFFu);
                        p[2] = static_cast<uint8_t>((ua >> 16) & 0xFFu);
                        p[3] = static_cast<uint8_t>(ub & 0xFFu);
                        p[4] = static_cast<uint8_t>((ub >> 8) & 0xFFu);
                        p[5] = static_cast<uint8_t>((ub >> 16) & 0xFFu);
                        p += 6;
                    }
                    if ((oob & ~0xFFFFFFULL) != 0ULL) {
                        throw std::runtime_error("TAK-X: decoded 24-bit sample out of range");
                    }
                } else {
                    for (int i = start; i < start + count; ++i) {
                        for (int ch = 0; ch < channels; ++ch) {
                            int64_t const v = planar[static_cast<size_t>(ch)][static_cast<size_t>(i)];
                            if (v < -8388608LL || v > 8388607LL)
                                throw std::runtime_error("TAK-X: decoded 24-bit sample out of range");
                            uint32_t const u = static_cast<uint32_t>(static_cast<int32_t>(v));
                            p[0] = static_cast<uint8_t>(u & 0xFFu);
                            p[1] = static_cast<uint8_t>((u >> 8) & 0xFFu);
                            p[2] = static_cast<uint8_t>((u >> 16) & 0xFFu);
                            p += 3;
                        }
                    }
                }
            } else if (fmt == SampleFormat::Int32) {
                for (int i = start; i < start + count; ++i) {
                    for (int ch = 0; ch < channels; ++ch) {
                        int64_t const v = planar[static_cast<size_t>(ch)][static_cast<size_t>(i)];
                        if (v < static_cast<int64_t>(std::numeric_limits<int32_t>::min()) ||
                            v > static_cast<int64_t>(std::numeric_limits<int32_t>::max())) {
                            throw std::runtime_error("TAK-X: decoded 32-bit sample out of range");
                        }
                        write_u32(p, static_cast<uint32_t>(static_cast<int32_t>(v)));
                        p += 4;
                    }
                }
            }
        }

        void pack_pcm_float32(const std::vector<std::vector<uint32_t>> &bits, int channels, int start, int count,
                              std::vector<uint8_t> &out) {
            out.resize(static_cast<size_t>(count) * static_cast<size_t>(channels) * 4u);
            uint8_t *p = out.data();
            for (int i = start; i < start + count; ++i) {
                for (int ch = 0; ch < channels; ++ch) {
                    write_u32(p, bits[static_cast<size_t>(ch)][static_cast<size_t>(i)]);
                    p += 4;
                }
            }
        }

        void pack_pcm_float64(const std::vector<std::vector<uint64_t>> &bits, int channels, int start, int count,
                              std::vector<uint8_t> &out) {
            out.resize(static_cast<size_t>(count) * static_cast<size_t>(channels) * 8u);
            uint8_t *p = out.data();
            for (int i = start; i < start + count; ++i) {
                for (int ch = 0; ch < channels; ++ch) {
                    write_u64(p, bits[static_cast<size_t>(ch)][static_cast<size_t>(i)]);
                    p += 8;
                }
            }
        }

        // Encodes a per-frame hybrid correction payload (supports Int8/16/24/32, Float32, Float64).
        std::vector<uint8_t> encode_correction_payload(const uint8_t *orig_raw, const uint8_t *lossy_raw,
                                                       SampleFormat fmt, int channels, int n_samples, int preset) {
            if (fmt == SampleFormat::Float32) {
                std::vector<std::vector<uint32_t>> ob, lb;
                unpack_pcm_float32(orig_raw, channels, n_samples, ob);
                unpack_pcm_float32(lossy_raw, channels, n_samples, lb);
                std::vector<uint8_t> out;
                std::vector<int64_t> diff(static_cast<size_t>(n_samples));
                for (int ch = 0; ch < channels; ++ch) {
                    for (int i = 0; i < n_samples; ++i) {
                        uint32_t const d = ob[static_cast<size_t>(ch)][static_cast<size_t>(i)] -
                                           lb[static_cast<size_t>(ch)][static_cast<size_t>(i)];
                        diff[static_cast<size_t>(i)] = static_cast<int64_t>(static_cast<int32_t>(d));
                    }
                    auto rb = rans::encode_residuals(diff.data(), n_samples, std::min(preset, 2));
                    rans::push_u32_le(out, static_cast<uint32_t>(rb.size()));
                    out.insert(out.end(), rb.begin(), rb.end());
                }
                return out;
            }
            if (fmt == SampleFormat::Float64) {
                std::vector<std::vector<uint64_t>> ob, lb;
                unpack_pcm_float64(orig_raw, channels, n_samples, ob);
                unpack_pcm_float64(lossy_raw, channels, n_samples, lb);
                std::vector<uint8_t> out;
                std::vector<int64_t> diff(static_cast<size_t>(n_samples));
                for (int ch = 0; ch < channels; ++ch) {
                    for (int i = 0; i < n_samples; ++i) {
                        uint64_t const d = ob[static_cast<size_t>(ch)][static_cast<size_t>(i)] -
                                           lb[static_cast<size_t>(ch)][static_cast<size_t>(i)];
                        diff[static_cast<size_t>(i)] = static_cast<int64_t>(d);
                    }
                    auto rb = rans::encode_residuals(diff.data(), n_samples, std::min(preset, 2));
                    rans::push_u32_le(out, static_cast<uint32_t>(rb.size()));
                    out.insert(out.end(), rb.begin(), rb.end());
                }
                return out;
            }
            std::vector<std::vector<int64_t>> op, lp;
            unpack_pcm_int(orig_raw, fmt, channels, n_samples, op);
            unpack_pcm_int(lossy_raw, fmt, channels, n_samples, lp);
            for (int ch = 0; ch < channels; ++ch) {
                for (int i = 0; i < n_samples; ++i) {
                    op[static_cast<size_t>(ch)][static_cast<size_t>(i)] -=
                        lp[static_cast<size_t>(ch)][static_cast<size_t>(i)];
                }
            }
            TakxConfig ccfg;
            ccfg.preset = std::min(preset, 2);
            ccfg.enable_pitch = false;
            ccfg.enable_sparse = false;
            ccfg.enable_nlms = false;
            return detail::encode_int_frame(op, n_samples, ccfg, nullptr);
        }

        // Applies a decoded correction payload onto the lossy planar/float buffers in-place.
        void apply_correction_int(std::span<const uint8_t> corr_payload, int channels, int n_samples,
                                  std::vector<std::vector<int64_t>> &planar) {
            std::vector<std::vector<int64_t>> diff;
            detail::decode_int_frame(corr_payload, channels, n_samples, diff);
            for (int ch = 0; ch < channels; ++ch) {
                for (int i = 0; i < n_samples; ++i) {
                    planar[static_cast<size_t>(ch)][static_cast<size_t>(i)] +=
                        diff[static_cast<size_t>(ch)][static_cast<size_t>(i)];
                }
            }
        }

        void apply_correction_float32(std::span<const uint8_t> corr_payload, int channels, int n_samples,
                                      std::vector<std::vector<uint32_t>> &bits) {
            ByteReader r(corr_payload);
            std::vector<int64_t> diff(static_cast<size_t>(n_samples));
            for (int ch = 0; ch < channels; ++ch) {
                uint32_t const rlen = r.read_u32_le("TAK-X: truncated float32 correction");
                auto rspan = r.read_span(static_cast<size_t>(rlen), "TAK-X: truncated float32 correction body");
                rans::decode_residuals(rspan, diff.data(), n_samples);
                for (int i = 0; i < n_samples; ++i) {
                    bits[static_cast<size_t>(ch)][static_cast<size_t>(i)] +=
                        static_cast<uint32_t>(static_cast<int32_t>(diff[static_cast<size_t>(i)]));
                }
            }
        }

        void apply_correction_float64(std::span<const uint8_t> corr_payload, int channels, int n_samples,
                                      std::vector<std::vector<uint64_t>> &bits) {
            ByteReader r(corr_payload);
            std::vector<int64_t> diff(static_cast<size_t>(n_samples));
            for (int ch = 0; ch < channels; ++ch) {
                uint32_t const rlen = r.read_u32_le("TAK-X: truncated float64 correction");
                auto rspan = r.read_span(static_cast<size_t>(rlen), "TAK-X: truncated float64 correction body");
                rans::decode_residuals(rspan, diff.data(), n_samples);
                for (int i = 0; i < n_samples; ++i) {
                    bits[static_cast<size_t>(ch)][static_cast<size_t>(i)] +=
                        static_cast<uint64_t>(diff[static_cast<size_t>(i)]);
                }
            }
        }

        // Content-adaptive transient boundary detector: returns frame length in [1024..avail].
        int choose_adaptive_frame_len(const uint8_t *raw_pcm, int avail_samples, int max_frame_samples,
                                      SampleFormat fmt, int channels, uint32_t block_align) {
            int const limit = std::min(avail_samples, max_frame_samples);
            if (limit <= 1536) return limit;

            constexpr int kSub = 512;
            int const n_blocks = limit / kSub;
            if (n_blocks < 3) return limit;

            auto block_energy = [&](int b) -> double {
                int const s0 = b * kSub;
                double e = 0.0;
                const uint8_t *p = raw_pcm + static_cast<size_t>(s0) * block_align;
                int const step = 4;
                for (int i = 0; i < kSub; i += step) {
                    const uint8_t *sp = p + static_cast<size_t>(i) * block_align;
                    double v = 0.0;
                    if (fmt == SampleFormat::Int16) {
                        v = static_cast<double>(static_cast<int16_t>(read_u16(sp))) / 32768.0;
                    } else if (fmt == SampleFormat::Int24) {
                        uint32_t u = static_cast<uint32_t>(sp[0]) | (static_cast<uint32_t>(sp[1]) << 8) |
                                     (static_cast<uint32_t>(sp[2]) << 16);
                        if ((u & 0x800000u) != 0u) u |= 0xFF000000u;
                        v = static_cast<double>(static_cast<int32_t>(u)) / 8388608.0;
                    } else if (fmt == SampleFormat::Int32) {
                        v = static_cast<double>(static_cast<int32_t>(read_u32(sp))) / 2147483648.0;
                    } else if (fmt == SampleFormat::Int8) {
                        v = (static_cast<double>(sp[0]) - 128.0) / 128.0;
                    } else if (fmt == SampleFormat::Float32) {
                        float const f = std::bit_cast<float>(read_u32(sp));
                        v = std::isfinite(f) ? static_cast<double>(f) : 0.0;
                    } else {
                        double const d = std::bit_cast<double>(read_u64(sp));
                        v = std::isfinite(d) ? d : 0.0;
                    }
                    e += v * v;
                }
                (void)channels;
                return e / (static_cast<double>(kSub) / static_cast<double>(step));
            };

            double prev_e = block_energy(0);
            for (int b = 1; b < n_blocks; ++b) {
                double const cur_e = block_energy(b);
                if (b >= 12) { // split outer frame only on true digital-silence <-> blast transitions; internal DP
                               // subframes handle musical transients.
                    double const hi = std::max(cur_e, prev_e);
                    double const lo = std::min(cur_e, prev_e);
                    if (hi > 1e-4 && lo < 1e-9) {
                        return b * kSub;
                    }
                }
                prev_e = cur_e;
            }
            return limit;
        }

        // Psychoacoustic quantization helper converting raw PCM chunk -> perceptual raw PCM chunk.
        void apply_psycho_to_raw_chunk(takx::PsychoacousticProcessor &psycho, const std::vector<uint8_t> &orig_raw,
                                       SampleFormat fmt, int channels, int n_samples,
                                       std::vector<uint8_t> &lossy_raw_out) {
            std::vector<std::vector<int32_t>> pbuf(static_cast<size_t>(channels),
                                                   std::vector<int32_t>(static_cast<size_t>(n_samples), 0));
            if (fmt == SampleFormat::Int8 || fmt == SampleFormat::Int16 || fmt == SampleFormat::Int24) {
                std::vector<std::vector<int64_t>> pl;
                unpack_pcm_int(orig_raw.data(), fmt, channels, n_samples, pl);
                for (int ch = 0; ch < channels; ++ch) {
                    for (int i = 0; i < n_samples; ++i) {
                        pbuf[static_cast<size_t>(ch)][static_cast<size_t>(i)] =
                            static_cast<int32_t>(pl[static_cast<size_t>(ch)][static_cast<size_t>(i)]);
                    }
                }
                psycho.process_frame(pbuf, nullptr, 0);
                for (int ch = 0; ch < channels; ++ch) {
                    for (int i = 0; i < n_samples; ++i) {
                        pl[static_cast<size_t>(ch)][static_cast<size_t>(i)] =
                            static_cast<int64_t>(pbuf[static_cast<size_t>(ch)][static_cast<size_t>(i)]);
                    }
                }
                pack_pcm_int(pl, fmt, channels, 0, n_samples, lossy_raw_out);
            } else if (fmt == SampleFormat::Int32) {
                std::vector<std::vector<int64_t>> pl;
                unpack_pcm_int(orig_raw.data(), fmt, channels, n_samples, pl);
                for (int ch = 0; ch < channels; ++ch) {
                    for (int i = 0; i < n_samples; ++i) {
                        int64_t const s24 = std::clamp<int64_t>(
                            (pl[static_cast<size_t>(ch)][static_cast<size_t>(i)] + 128LL) >> 8, -8388608LL, 8388607LL);
                        pbuf[static_cast<size_t>(ch)][static_cast<size_t>(i)] = static_cast<int32_t>(s24);
                    }
                }
                psycho.process_frame(pbuf, nullptr, 0);
                for (int ch = 0; ch < channels; ++ch) {
                    for (int i = 0; i < n_samples; ++i) {
                        pl[static_cast<size_t>(ch)][static_cast<size_t>(i)] =
                            static_cast<int64_t>(static_cast<uint64_t>(static_cast<int64_t>(
                                                     pbuf[static_cast<size_t>(ch)][static_cast<size_t>(i)]))
                                                 << 8);
                    }
                }
                pack_pcm_int(pl, fmt, channels, 0, n_samples, lossy_raw_out);
            } else if (fmt == SampleFormat::Float32) {
                std::vector<std::vector<uint32_t>> fb;
                unpack_pcm_float32(orig_raw.data(), channels, n_samples, fb);
                for (int ch = 0; ch < channels; ++ch) {
                    for (int i = 0; i < n_samples; ++i) {
                        float const f = std::bit_cast<float>(fb[static_cast<size_t>(ch)][static_cast<size_t>(i)]);
                        double const c =
                            std::isfinite(f) ? std::clamp(static_cast<double>(f), -1.0, 8388607.0 / 8388608.0) : 0.0;
                        pbuf[static_cast<size_t>(ch)][static_cast<size_t>(i)] = static_cast<int32_t>(
                            std::clamp<long long>(std::llround(c * 8388608.0), -8388608LL, 8388607LL));
                    }
                }
                psycho.process_frame(pbuf, nullptr, 0);
                for (int ch = 0; ch < channels; ++ch) {
                    for (int i = 0; i < n_samples; ++i) {
                        float const qf = static_cast<float>(
                            static_cast<double>(pbuf[static_cast<size_t>(ch)][static_cast<size_t>(i)]) / 8388608.0);
                        fb[static_cast<size_t>(ch)][static_cast<size_t>(i)] = std::bit_cast<uint32_t>(qf);
                    }
                }
                pack_pcm_float32(fb, channels, 0, n_samples, lossy_raw_out);
            } else {
                std::vector<std::vector<uint64_t>> fb;
                unpack_pcm_float64(orig_raw.data(), channels, n_samples, fb);
                for (int ch = 0; ch < channels; ++ch) {
                    for (int i = 0; i < n_samples; ++i) {
                        double const d = std::bit_cast<double>(fb[static_cast<size_t>(ch)][static_cast<size_t>(i)]);
                        double const c = std::isfinite(d) ? std::clamp(d, -1.0, 8388607.0 / 8388608.0) : 0.0;
                        pbuf[static_cast<size_t>(ch)][static_cast<size_t>(i)] = static_cast<int32_t>(
                            std::clamp<long long>(std::llround(c * 8388608.0), -8388608LL, 8388607LL));
                    }
                }
                psycho.process_frame(pbuf, nullptr, 0);
                for (int ch = 0; ch < channels; ++ch) {
                    for (int i = 0; i < n_samples; ++i) {
                        double const qd =
                            static_cast<double>(pbuf[static_cast<size_t>(ch)][static_cast<size_t>(i)]) / 8388608.0;
                        fb[static_cast<size_t>(ch)][static_cast<size_t>(i)] = std::bit_cast<uint64_t>(qd);
                    }
                }
                pack_pcm_float64(fb, channels, 0, n_samples, lossy_raw_out);
            }
        }

        struct EncodedFrameJobResult {
            uint64_t start_sample = 0;
            uint32_t n_samples = 0;
            std::vector<uint8_t> chunk_payload;
            std::vector<uint8_t> corr_chunk_payload;
            FrameStats stats;
        };

    } // namespace

    namespace detail {
        std::vector<uint8_t> serialize_seek_table_payload_internal(const std::vector<SeekEntry> &entries) {
            return serialize_seek_table_payload(entries);
        }
        void parse_seek_table_payload_internal(std::span<const uint8_t> payload, std::vector<SeekEntry> &entries) {
            parse_seek_table_payload(payload, entries);
        }
        std::vector<uint8_t> serialize_tags_payload_internal(const std::map<std::string, std::string> &tags) {
            return serialize_tags_payload(tags);
        }
        void parse_tags_payload_internal(std::span<const uint8_t> payload, std::map<std::string, std::string> &tags) {
            parse_tags_payload(payload, tags);
        }
        void write_chunk_internal(std::ostream &os, uint8_t type, std::span<const uint8_t> payload,
                                  uint64_t &bytes_written) {
            write_chunk(os, type, payload, bytes_written);
        }
    } // namespace detail

    bool TakxCodec::is_takx_magic(const char magic[4]) noexcept {
        return std::memcmp(magic, "TKX2", 4) == 0;
    }

    bool TakxCodec::is_takx_file(const std::string &path) {
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs) return false;
        char magic[4]{};
        ifs.read(magic, 4);
        return ifs.gcount() == 4 && is_takx_magic(magic);
    }

    TakxEncodeResult TakxCodec::encode_file(const std::string &wav_path, const std::string &takx_path,
                                            const TakxConfig &cfg) {
        std::vector<char> in_io_buf(512u * 1024u);
        std::ifstream ifs;
        ifs.rdbuf()->pubsetbuf(in_io_buf.data(), static_cast<std::streamsize>(in_io_buf.size()));
        ifs.open(wav_path, std::ios::binary);
        if (!ifs) throw std::runtime_error("TAK-X: cannot open input WAV file: " + wav_path);
        ifs.seekg(0, std::ios::end);
        uint64_t const fsize = static_cast<uint64_t>(ifs.tellg());
        ifs.seekg(0, std::ios::beg);

        std::string corr_path;
        bool const want_corr = (cfg.lossy_quality >= 0 && cfg.write_correction);
        if (want_corr) {
            corr_path = cfg.correction_file.empty() ? (takx_path + "c") : cfg.correction_file;
            if (corr_path == takx_path) {
                throw std::runtime_error("TAK-X: hybrid correction path cannot equal main .takx output path");
            }
        }

        static std::atomic<uint64_t> tmp_seq{0};
        std::string const suffix =
            ".takx_tmp_" + std::to_string(++tmp_seq) + "_" +
            std::to_string(static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::string const tmp_takx_path = takx_path + suffix;
        std::string const tmp_corr_path = want_corr ? (corr_path + suffix) : std::string{};

        struct FileCleanupGuard {
            std::ofstream *f1 = nullptr;
            std::ofstream *f2 = nullptr;
            std::string p1;
            std::string p2;
            bool committed = false;
            ~FileCleanupGuard() noexcept {
                if (!committed) {
                    if (f1 != nullptr) f1->close();
                    if (f2 != nullptr) f2->close();
                    std::error_code ec;
                    if (!p1.empty()) std::filesystem::remove(p1, ec);
                    if (!p2.empty()) std::filesystem::remove(p2, ec);
                }
            }
        };

        TakxEncodeResult enc_res;
        FileCleanupGuard guard{nullptr, nullptr, tmp_takx_path, tmp_corr_path, false};
        {
            std::vector<char> out_io_buf(512u * 1024u);
            std::ofstream ofs;
            ofs.rdbuf()->pubsetbuf(out_io_buf.data(), static_cast<std::streamsize>(out_io_buf.size()));
            ofs.open(tmp_takx_path, std::ios::binary | std::ios::trunc);
            if (!ofs) throw std::runtime_error("TAK-X: cannot create output TAK-X file: " + takx_path);
            guard.f1 = &ofs;

            std::ofstream corr_ofs;
            std::ostream *corr_ptr = nullptr;
            if (want_corr) {
                corr_ofs.open(tmp_corr_path, std::ios::binary | std::ios::trunc);
                if (!corr_ofs) throw std::runtime_error("TAK-X: cannot create .takxc correction file: " + corr_path);
                guard.f2 = &corr_ofs;
                corr_ptr = &corr_ofs;
            }

            enc_res = encode_stream(ifs, ofs, cfg, fsize, corr_ptr);
            ofs.flush();
            if (!ofs) throw std::runtime_error("TAK-X: failed writing output TAK-X file: " + takx_path);
            if (corr_ptr != nullptr) {
                corr_ofs.flush();
                if (!corr_ofs) throw std::runtime_error("TAK-X: failed writing .takxc correction file: " + corr_path);
            }
            guard.f1 = nullptr;
            guard.f2 = nullptr;
        }

        auto atomic_rename = [](const std::string &src, const std::string &dst) {
            std::error_code ec;
            std::filesystem::rename(src, dst, ec);
            if (ec) {
                std::filesystem::remove(dst, ec);
                ec.clear();
                std::filesystem::rename(src, dst, ec);
                if (ec) {
                    throw std::runtime_error("TAK-X: failed to finalize output file '" + dst + "': " + ec.message());
                }
            }
        };
        atomic_rename(tmp_takx_path, takx_path);
        guard.p1.clear();
        if (want_corr) {
            atomic_rename(tmp_corr_path, corr_path);
            guard.p2.clear();
        }
        guard.committed = true;
        return enc_res;
    }

    TakxEncodeResult TakxCodec::encode_stream(std::istream &wav_in, std::ostream &takx_out, const TakxConfig &cfg,
                                              uint64_t input_file_size, std::ostream *corr_out) {
        bool const is_stdin = (&wav_in == &std::cin);
        bool const is_stdout = (&takx_out == &std::cout);
        bool const is_lossy = (cfg.lossy_quality >= 0);
        bool const write_corr = (is_lossy && cfg.write_correction && corr_out != nullptr);

        // Validate tags upfront before emitting any bytes.
        std::vector<uint8_t> tags_payload;
        if (!cfg.tags.empty()) {
            tags_payload = serialize_tags_payload(cfg.tags);
        }

        ExtendedWavInfo wav = parse_extended_wav(wav_in, cfg.ignore_header_size, input_file_size);

        bool const can_seek_in = (!is_stdin && !wav.unknown_length && input_file_size > 0);
        bool tail_captured = false;
        if (can_seek_in && cfg.wave_metadata_mode != 0) {
            uint64_t const tail_start = static_cast<uint64_t>(wav.head.size()) + wav.data_bytes;
            if (tail_start >= input_file_size) {
                tail_captured = true;
            } else {
                uint64_t const tail_len = input_file_size - tail_start;
                if (static_cast<uint64_t>(wav.head.size()) <= kMaxMetaChunkBytes - 16ULL &&
                    tail_len <= kMaxMetaChunkBytes - 16ULL - static_cast<uint64_t>(wav.head.size())) {
                    auto const saved = wav_in.tellg();
                    wav_in.seekg(static_cast<std::streamoff>(tail_start), std::ios::beg);
                    wav.tail.resize(static_cast<size_t>(tail_len));
                    if (read_exact(wav_in, wav.tail.data(), static_cast<size_t>(tail_len))) {
                        tail_captured = true;
                    } else {
                        wav.tail.clear();
                    }
                    wav_in.clear();
                    wav_in.seekg(saved, std::ios::beg);
                }
            }
        }

        bool const wave_meta_fits = (cfg.wave_metadata_mode != 0) &&
                                    (static_cast<uint64_t>(wav.head.size()) <= kMaxMetaChunkBytes - 16ULL) &&
                                    (static_cast<uint64_t>(wav.tail.size()) <=
                                     kMaxMetaChunkBytes - 16ULL - static_cast<uint64_t>(wav.head.size()));
        bool const write_wave_meta = wave_meta_fits;
        bool const exact_file = (write_wave_meta && can_seek_in && tail_captured && (!is_lossy || write_corr));
        if (cfg.require_exact_file && !exact_file) {
            throw std::runtime_error("TAK-X: --strict-archival failed: exact whole-file WAV/RF64 roundtrip requires "
                                     "lossless (or -lossy -c hybrid) encoding from a seekable input with preserved "
                                     "metadata <= 256 MiB (-wm1)");
        }

        TakxStreamInfo hdr_info;
        hdr_info.version = 2u;
        hdr_info.format = wav.format;
        hdr_info.bits_per_sample = wav.bits_per_sample;
        hdr_info.sample_rate = wav.sample_rate;
        hdr_info.channels = wav.channels;
        hdr_info.channel_mask = wav.channel_mask;
        hdr_info.total_samples = wav.total_samples;
        hdr_info.flags = 0u;
        if (write_wave_meta) hdr_info.flags |= kFlagHasWaveMeta;
        if (cfg.write_seek_table) hdr_info.flags |= kFlagHasSeekTable;
        if (cfg.write_md5) hdr_info.flags |= kFlagHasMd5;
        if (!is_lossy && exact_file) hdr_info.flags |= kFlagExactFile;
        if (!cfg.tags.empty()) hdr_info.flags |= kFlagHasTags;
        if (is_lossy) {
            hdr_info.flags |= kFlagLossy;
            hdr_info.lossy_quality = static_cast<uint8_t>(std::clamp(cfg.lossy_quality, 0, 5));
        }

        uint64_t bytes_written = 0;
        auto hdr_bytes = serialize_header(hdr_info);
        takx_out.write(reinterpret_cast<const char *>(hdr_bytes.data()),
                       static_cast<std::streamsize>(hdr_bytes.size()));
        if (!takx_out) throw std::runtime_error("TAK-X: failed to write header");
        bytes_written += hdr_bytes.size();

        std::vector<uint8_t> meta_payload;
        if (write_wave_meta) {
            meta_payload.reserve(16u + wav.head.size() + wav.tail.size());
            rans::push_u64_le(meta_payload, static_cast<uint64_t>(wav.head.size()));
            rans::push_u64_le(meta_payload, static_cast<uint64_t>(wav.tail.size()));
            meta_payload.insert(meta_payload.end(), wav.head.begin(), wav.head.end());
            meta_payload.insert(meta_payload.end(), wav.tail.begin(), wav.tail.end());
            write_chunk(takx_out, kChunkWaveMeta, meta_payload, bytes_written);
        }

        if (!tags_payload.empty()) {
            write_chunk(takx_out, kChunkTags, tags_payload, bytes_written);
        }

        // Initialize .takxc correction sidecar if requested.
        uint64_t corr_bytes_written = 0;
        CorrHeaderInfo corr_hdr;
        std::vector<SeekEntry> corr_seek_entries;
        if (write_corr) {
            corr_hdr.orig_format = wav.format;
            corr_hdr.orig_bps = wav.bits_per_sample;
            corr_hdr.flags = 0u;
            if (write_wave_meta) corr_hdr.flags |= kFlagHasWaveMeta;
            if (cfg.write_seek_table) corr_hdr.flags |= kFlagHasSeekTable;
            if (exact_file) corr_hdr.flags |= kFlagExactFile;
            corr_hdr.sample_rate = wav.sample_rate;
            corr_hdr.channels = wav.channels;
            corr_hdr.total_samples = wav.total_samples;
            auto ch_bytes = serialize_corr_header(corr_hdr);
            corr_out->write(reinterpret_cast<const char *>(ch_bytes.data()),
                            static_cast<std::streamsize>(ch_bytes.size()));
            if (!(*corr_out)) throw std::runtime_error("TAK-X: failed to write correction header");
            corr_bytes_written += ch_bytes.size();
            if (write_wave_meta) {
                write_chunk(*corr_out, kChunkWaveMeta, meta_payload, corr_bytes_written);
            }
        }

        int const preset = std::clamp(cfg.preset, 0, 4);
        int base_frame_samples =
            (preset == 0)
                ? 8192
                : ((preset == 1)
                       ? 12288
                       : ((preset == 2) ? 16384 : ((preset == 3) ? 24576 : (cfg.max_compression ? 49152 : 32768))));
        if (wav.sample_rate > 96000u)
            base_frame_samples = std::min(65536, (base_frame_samples * 3) / 2);
        else if (wav.sample_rate > 48000u)
            base_frame_samples = std::min(49152, (base_frame_samples * 5) / 4);

        int num_threads = cfg.threads;
        if (num_threads <= 0) {
            unsigned int const hc = std::thread::hardware_concurrency();
            num_threads = static_cast<int>(std::clamp(hc == 0u ? 1u : hc, 1u, 16u));
        } else {
            num_threads = std::min(num_threads, 64);
        }

        std::unique_ptr<takx::WorkerPool> pool;
        if (num_threads > 1) {
            pool = std::make_unique<takx::WorkerPool>(static_cast<size_t>(num_threads));
        }

        std::unique_ptr<takx::PsychoacousticProcessor> psycho;
        if (is_lossy) {
            int const eff_psy_bps =
                (wav.bits_per_sample == 8u || wav.bits_per_sample == 16u) ? static_cast<int>(wav.bits_per_sample) : 24;
            psycho = std::make_unique<takx::PsychoacousticProcessor>(static_cast<int>(wav.sample_rate),
                                                                     static_cast<int>(wav.channels), eff_psy_bps,
                                                                     std::clamp(cfg.lossy_quality, 0, 5));
        }

        takx::Md5 main_md5_ctx;
        takx::Md5 orig_md5_ctx;
        std::vector<SeekEntry> seek_entries;
        std::deque<std::future<EncodedFrameJobResult>> in_flight;
        size_t const max_in_flight = (pool != nullptr) ? static_cast<size_t>(num_threads * 2) : 1u;

        uint64_t total_frames = 0;
        double sum_macs = 0.0;
        uint64_t pitch_sf_total = 0;
        uint64_t sparse_sf_total = 0;
        uint64_t nlms_ch_total = 0;
        uint64_t delay_fir_total = 0;

        auto drain_one = [&]() {
            EncodedFrameJobResult res = in_flight.front().get();
            in_flight.pop_front();
            SeekEntry se;
            se.start_sample = res.start_sample;
            se.file_offset = bytes_written;
            se.n_samples = res.n_samples;
            seek_entries.push_back(se);
            write_chunk(takx_out, kChunkAudioFrame, res.chunk_payload, bytes_written);
            if (write_corr) {
                SeekEntry cse;
                cse.start_sample = res.start_sample;
                cse.file_offset = corr_bytes_written;
                cse.n_samples = res.n_samples;
                corr_seek_entries.push_back(cse);
                write_chunk(*corr_out, kChunkCorrFrame, res.corr_chunk_payload, corr_bytes_written);
            }
            total_frames++;
            sum_macs += res.stats.decode_macs;
            pitch_sf_total += res.stats.pitch_subframes;
            sparse_sf_total += res.stats.sparse_subframes;
            nlms_ch_total += res.stats.nlms_channels;
            if (res.stats.used_delay_fir) delay_fir_total++;
        };

        std::vector<uint8_t> pending_pcm;
        size_t const max_buf_bytes = static_cast<size_t>(base_frame_samples) * wav.block_align;
        pending_pcm.reserve(max_buf_bytes * 2u);

        uint64_t bytes_remaining = wav.unknown_length ? std::numeric_limits<uint64_t>::max() : wav.data_bytes;
        uint64_t samples_dispatched = 0;
        uint64_t total_pcm_bytes = 0;
        bool eof_reached = false;

        auto refill_pcm = [&]() {
            if (eof_reached) return;
            while (pending_pcm.size() < max_buf_bytes && bytes_remaining > 0) {
                size_t const want =
                    static_cast<size_t>(std::min<uint64_t>(max_buf_bytes - pending_pcm.size(), bytes_remaining));
                size_t const old_sz = pending_pcm.size();
                pending_pcm.resize(old_sz + want);
                wav_in.read(reinterpret_cast<char *>(pending_pcm.data() + old_sz), static_cast<std::streamsize>(want));
                size_t const got = static_cast<size_t>(wav_in.gcount());
                pending_pcm.resize(old_sz + got);
                if (!wav.unknown_length) bytes_remaining -= got;
                if (got == 0) {
                    eof_reached = true;
                    break;
                }
            }
            if (!wav.unknown_length && bytes_remaining == 0) eof_reached = true;
        };

        while (true) {
            refill_pcm();
            int const avail_samples = static_cast<int>(pending_pcm.size() / wav.block_align);
            if (avail_samples == 0) {
                if (!pending_pcm.empty()) {
                    throw std::runtime_error("TAK-X: input PCM stream ends with incomplete sample frame");
                }
                break;
            }

            int frame_n = std::min(avail_samples, base_frame_samples);
            if (cfg.enable_adaptive_frames && preset >= 1 && avail_samples >= 2048) {
                frame_n = choose_adaptive_frame_len(pending_pcm.data(), avail_samples, base_frame_samples, wav.format,
                                                    wav.channels, wav.block_align);
            }

            size_t const frame_bytes = static_cast<size_t>(frame_n) * wav.block_align;
            std::vector<uint8_t> orig_chunk(pending_pcm.begin(),
                                            pending_pcm.begin() + static_cast<std::ptrdiff_t>(frame_bytes));
            pending_pcm.erase(pending_pcm.begin(), pending_pcm.begin() + static_cast<std::ptrdiff_t>(frame_bytes));
            total_pcm_bytes += orig_chunk.size();

            std::vector<uint8_t> main_chunk;
            std::vector<uint8_t> corr_orig_chunk;
            if (is_lossy) {
                if (write_corr) {
                    orig_md5_ctx.update(orig_chunk.data(), orig_chunk.size());
                }
                apply_psycho_to_raw_chunk(*psycho, orig_chunk, wav.format, wav.channels, frame_n, main_chunk);
                if (cfg.write_md5 || write_corr) {
                    main_md5_ctx.update(main_chunk.data(), main_chunk.size());
                }
                if (write_corr) {
                    corr_orig_chunk = std::move(orig_chunk);
                }
            } else {
                if (cfg.write_md5) {
                    main_md5_ctx.update(orig_chunk.data(), orig_chunk.size());
                }
                main_chunk = std::move(orig_chunk);
            }

            uint64_t const start_s = samples_dispatched;
            samples_dispatched += static_cast<uint64_t>(frame_n);

            auto encode_job = [raw = std::move(main_chunk), orig = std::move(corr_orig_chunk), write_corr,
                               fmt = wav.format, ch = wav.channels, n = frame_n, start_s,
                               cfg]() -> EncodedFrameJobResult {
                EncodedFrameJobResult job;
                job.start_sample = start_s;
                job.n_samples = static_cast<uint32_t>(n);

                std::vector<uint8_t> encoded;
                if (fmt == SampleFormat::Float32) {
                    std::vector<std::vector<uint32_t>> bits;
                    unpack_pcm_float32(raw.data(), ch, n, bits);
                    encoded = detail::encode_float32_frame(bits, n, cfg, &job.stats);
                } else if (fmt == SampleFormat::Float64) {
                    std::vector<std::vector<uint64_t>> bits;
                    unpack_pcm_float64(raw.data(), ch, n, bits);
                    encoded = detail::encode_float64_frame(bits, n, cfg, &job.stats);
                } else {
                    std::vector<std::vector<int64_t>> planar;
                    unpack_pcm_int(raw.data(), fmt, ch, n, planar);
                    encoded = detail::encode_int_frame(planar, n, cfg, &job.stats);
                }

                job.chunk_payload.reserve(12u + encoded.size());
                rans::push_u64_le(job.chunk_payload, start_s);
                rans::push_u32_le(job.chunk_payload, static_cast<uint32_t>(n));
                job.chunk_payload.insert(job.chunk_payload.end(), encoded.begin(), encoded.end());

                if (write_corr) {
                    auto cbytes = encode_correction_payload(orig.data(), raw.data(), fmt, ch, n, cfg.preset);
                    job.corr_chunk_payload.reserve(12u + cbytes.size());
                    rans::push_u64_le(job.corr_chunk_payload, start_s);
                    rans::push_u32_le(job.corr_chunk_payload, static_cast<uint32_t>(n));
                    job.corr_chunk_payload.insert(job.corr_chunk_payload.end(), cbytes.begin(), cbytes.end());
                }
                return job;
            };

            if (pool != nullptr) {
                in_flight.push_back(pool->submit(std::move(encode_job)));
                while (in_flight.size() >= max_in_flight) drain_one();
            } else {
                std::promise<EncodedFrameJobResult> prom;
                prom.set_value(encode_job());
                in_flight.push_back(prom.get_future());
                drain_one();
            }
        }

        while (!in_flight.empty()) drain_one();

        if (!wav.unknown_length && samples_dispatched != wav.total_samples) {
            throw std::runtime_error("TAK-X: truncated WAV PCM data (fewer samples than header declared)");
        }

        uint64_t seek_table_offset = 0;
        bool seek_table_omitted = false;
        if (cfg.write_seek_table) {
            if (seek_entries.size() <= static_cast<size_t>(kMaxSeekTableEntries)) {
                seek_table_offset = bytes_written;
                auto st_payload = serialize_seek_table_payload(seek_entries);
                write_chunk(takx_out, kChunkSeekTable, st_payload, bytes_written);
            } else {
                hdr_info.flags &= static_cast<uint8_t>(~kFlagHasSeekTable);
                seek_table_omitted = true;
            }
        }

        std::array<uint8_t, 16> md5_digest{};
        if (cfg.write_md5 || write_corr) {
            main_md5_ctx.finalize();
            md5_digest = main_md5_ctx.digest();
        }
        std::array<uint8_t, 16> orig_md5_digest = md5_digest;
        if (write_corr) {
            orig_md5_ctx.finalize();
            orig_md5_digest = orig_md5_ctx.digest();
        }

        std::array<uint8_t, kFooterSize> footer{};
        footer[0] = kChunkFooter;
        write_u64(footer.data() + 1u, samples_dispatched);
        write_u64(footer.data() + 9u, total_frames);
        write_u64(footer.data() + 17u, seek_table_offset);
        if (cfg.write_md5) {
            std::memcpy(footer.data() + 25u, md5_digest.data(), 16u);
        }
        uint32_t const fcrc = detail::crc32_ieee(footer.data(), 41u);
        write_u32(footer.data() + 41u, fcrc);
        footer[45] = '2';
        footer[46] = 'X';
        footer[47] = 'K';
        footer[48] = 'T';

        takx_out.write(reinterpret_cast<const char *>(footer.data()), static_cast<std::streamsize>(footer.size()));
        if (!takx_out) throw std::runtime_error("TAK-X: failed to write stream footer");
        bytes_written += footer.size();

        if (!is_stdout && (hdr_info.total_samples != samples_dispatched || seek_table_omitted)) {
            takx_out.seekp(0, std::ios::beg);
            if (takx_out) {
                hdr_info.total_samples = samples_dispatched;
                auto patched = serialize_header(hdr_info);
                takx_out.write(reinterpret_cast<const char *>(patched.data()),
                               static_cast<std::streamsize>(patched.size()));
                takx_out.seekp(0, std::ios::end);
            }
            takx_out.clear();
        }
        takx_out.flush();
        if (!takx_out) throw std::runtime_error("TAK-X: failed to flush output stream");

        if (write_corr) {
            uint64_t corr_st_off = 0;
            if (cfg.write_seek_table) {
                if (corr_seek_entries.size() <= static_cast<size_t>(kMaxSeekTableEntries)) {
                    corr_st_off = corr_bytes_written;
                    auto cst = serialize_seek_table_payload(corr_seek_entries);
                    write_chunk(*corr_out, kChunkSeekTable, cst, corr_bytes_written);
                } else {
                    corr_hdr.flags &= static_cast<uint8_t>(~kFlagHasSeekTable);
                }
            }
            corr_hdr.total_samples = samples_dispatched;
            corr_hdr.total_frames = total_frames;
            corr_hdr.seek_table_offset = corr_st_off;
            corr_hdr.lossy_md5 = md5_digest;
            corr_hdr.orig_md5 = orig_md5_digest;
            auto cf = serialize_corr_footer(corr_hdr);
            corr_out->write(reinterpret_cast<const char *>(cf.data()), static_cast<std::streamsize>(cf.size()));
            if (!(*corr_out)) throw std::runtime_error("TAK-X: failed to write correction footer");
            corr_bytes_written += cf.size();

            if (corr_out != &std::cout) {
                corr_out->seekp(0, std::ios::beg);
                if (*corr_out) {
                    auto ch_patched = serialize_corr_header(corr_hdr);
                    corr_out->write(reinterpret_cast<const char *>(ch_patched.data()),
                                    static_cast<std::streamsize>(ch_patched.size()));
                    corr_out->seekp(0, std::ios::end);
                }
                corr_out->clear();
            }
            corr_out->flush();
            if (!(*corr_out)) throw std::runtime_error("TAK-X: failed to flush correction stream");
        }

        TakxEncodeResult out_res;
        out_res.md5 = md5_digest;
        out_res.orig_md5 = orig_md5_digest;
        out_res.lossy = is_lossy;
        out_res.has_correction = write_corr;
        if (psycho != nullptr) {
            const auto &ps = psycho->stats();
            if (ps.channel_frames > 0) {
                out_res.avg_shift_bits = ps.sum_shift_bits / static_cast<double>(ps.channel_frames);
            }
            if (ps.sum_error_sq > 0.0 && ps.sum_signal_sq > 0.0) {
                out_res.snr_db = 10.0 * std::log10(ps.sum_signal_sq / ps.sum_error_sq);
            } else {
                out_res.snr_db = 144.0;
            }
        }
        out_res.exact_file_reconstructible = exact_file;
        out_res.total_samples = samples_dispatched;
        out_res.total_frames = total_frames;
        out_res.input_pcm_bytes = total_pcm_bytes;
        out_res.output_bytes = bytes_written;
        out_res.correction_bytes = corr_bytes_written;
        out_res.avg_decode_macs = (total_frames > 0) ? (sum_macs / static_cast<double>(total_frames)) : 0.0;
        out_res.pitch_subframes = pitch_sf_total;
        out_res.sparse_subframes = sparse_sf_total;
        out_res.nlms_channels = nlms_ch_total;
        out_res.delay_fir_frames = delay_fir_total;
        return out_res;
    }

    TakxStreamInfo TakxCodec::inspect_file(const std::string &takx_path) {
        std::ifstream ifs(takx_path, std::ios::binary);
        if (!ifs) throw std::runtime_error("TAK-X: cannot open file: " + takx_path);
        return inspect_stream(ifs);
    }

    TakxStreamInfo TakxCodec::inspect_stream(std::istream &takx_in) {
        std::array<uint8_t, kHeaderSize> hdr{};
        if (!read_exact(takx_in, hdr.data(), hdr.size())) {
            throw std::runtime_error("TAK-X: truncated header");
        }
        TakxStreamInfo info = parse_header(hdr);

        // Scan leading metadata chunks (WaveMeta / Tags) before first AudioFrame/Footer.
        while (true) {
            int const ctype = takx_in.peek();
            if (ctype == EOF) break;
            uint8_t const type = static_cast<uint8_t>(ctype);
            if (type != kChunkWaveMeta && type != kChunkTags) break;
            (void)takx_in.get();
            uint8_t len_b[8]{};
            if (!read_exact(takx_in, len_b, 8u)) throw std::runtime_error("TAK-X: truncated metadata length");
            uint64_t const plen = read_u64(len_b);
            uint64_t const max_allowed = (type == kChunkWaveMeta) ? kMaxMetaChunkBytes : kMaxFrameChunkBytes;
            if (plen > max_allowed) throw std::runtime_error("TAK-X: metadata chunk too large");
            std::vector<uint8_t> payload(static_cast<size_t>(plen));
            uint8_t crc_b[4]{};
            if (!read_exact(takx_in, payload.data(), payload.size()) || !read_exact(takx_in, crc_b, 4u)) {
                throw std::runtime_error("TAK-X: truncated metadata body");
            }
            if (detail::crc32_chunk(type, plen, payload.data()) != read_u32(crc_b)) {
                throw std::runtime_error("TAK-X: metadata chunk CRC-32 mismatch");
            }
            if (type == kChunkTags) {
                parse_tags_payload(payload, info.tags);
            }
        }

        if (&takx_in != &std::cin) {
            takx_in.seekg(0, std::ios::end);
            std::streamoff const fsize = takx_in.tellg();
            if (fsize >= static_cast<std::streamoff>(kHeaderSize + kFooterSize)) {
                takx_in.seekg(fsize - static_cast<std::streamoff>(kFooterSize), std::ios::beg);
                std::array<uint8_t, kFooterSize> f{};
                if (read_exact(takx_in, f.data(), f.size())) {
                    parse_footer_bytes(f, info);
                    if (info.has_seek_table && info.seek_table_offset >= kHeaderSize &&
                        static_cast<uint64_t>(fsize) >= 13ULL &&
                        info.seek_table_offset < static_cast<uint64_t>(fsize) - 13ULL) {
                        takx_in.seekg(static_cast<std::streamoff>(info.seek_table_offset), std::ios::beg);
                        uint8_t chdr[9]{};
                        if (read_exact(takx_in, chdr, 9u) && chdr[0] == kChunkSeekTable) {
                            uint64_t const plen = read_u64(chdr + 1u);
                            if (plen <= kMaxFrameChunkBytes) {
                                std::vector<uint8_t> buf(static_cast<size_t>(plen));
                                uint8_t crc_b[4]{};
                                if (read_exact(takx_in, buf.data(), buf.size()) && read_exact(takx_in, crc_b, 4u)) {
                                    if (detail::crc32_chunk(kChunkSeekTable, plen, buf.data()) == read_u32(crc_b)) {
                                        parse_seek_table_payload(buf, info.seek_table);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        return info;
    }

    TakxDecodeResult TakxCodec::decode_file(const std::string &takx_path, const std::string &wav_out_path,
                                            const TakxDecodeOptions &opts) {
        std::vector<char> in_io_buf(512u * 1024u);
        std::ifstream ifs;
        ifs.rdbuf()->pubsetbuf(in_io_buf.data(), static_cast<std::streamsize>(in_io_buf.size()));
        ifs.open(takx_path, std::ios::binary);
        if (!ifs) throw std::runtime_error("TAK-X: cannot open input file: " + takx_path);

        // Peek header flags so lossless .takx files skip filesystem probes for .takxc unless explicitly requested.
        bool is_lossy_hdr = true;
        {
            std::array<uint8_t, kHeaderSize> peek_hdr{};
            if (read_exact(ifs, peek_hdr.data(), peek_hdr.size())) {
                is_lossy_hdr = (peek_hdr[5] & kFlagLossy) != 0u;
            }
            ifs.clear();
            ifs.seekg(0, std::ios::beg);
        }

        // Discover optional .takxc correction sidecar unless -noc is set.
        std::ifstream corr_ifs;
        std::istream *corr_ptr = nullptr;
        if (!opts.ignore_correction && (is_lossy_hdr || opts.require_correction || !opts.correction_file.empty())) {
            std::string const cand = opts.correction_file.empty() ? (takx_path + "c") : opts.correction_file;
            corr_ifs.open(cand, std::ios::binary);
            if (corr_ifs) {
                corr_ptr = &corr_ifs;
            } else if (opts.require_correction || !opts.correction_file.empty()) {
                throw std::runtime_error("TAK-X: required .takxc correction file not found: " + cand);
            }
        }

        if (opts.verify_only) {
            return decode_stream(ifs, nullptr, opts, corr_ptr);
        }

        std::error_code ex_ec;
        bool const dest_exists = std::filesystem::exists(wav_out_path, ex_ec);
        std::string const write_path = dest_exists ? (wav_out_path + ".takx_tmp") : wav_out_path;

        std::vector<char> out_io_buf(512u * 1024u);
        std::ofstream ofs;
        ofs.rdbuf()->pubsetbuf(out_io_buf.data(), static_cast<std::streamsize>(out_io_buf.size()));
        ofs.open(write_path, std::ios::binary | std::ios::trunc);
        if (!ofs) throw std::runtime_error("TAK-X: cannot create output WAV file: " + wav_out_path);

        struct DecodeCleanupGuard {
            std::ofstream *f = nullptr;
            std::string p;
            bool committed = false;
            ~DecodeCleanupGuard() noexcept {
                if (!committed) {
                    if (f != nullptr) f->close();
                    std::error_code ec;
                    if (!p.empty()) std::filesystem::remove(p, ec);
                }
            }
        };
        DecodeCleanupGuard guard{&ofs, write_path, false};
        TakxDecodeResult res = decode_stream(ifs, &ofs, opts, corr_ptr);
        ofs.close();
        if (dest_exists) {
            std::error_code ec;
            std::filesystem::rename(write_path, wav_out_path, ec);
            if (ec) {
                std::filesystem::remove(wav_out_path, ec);
                ec.clear();
                std::filesystem::rename(write_path, wav_out_path, ec);
                if (ec) throw std::runtime_error("TAK-X: failed to finalize output WAV file");
            }
        }
        guard.committed = true;
        return res;
    }

    TakxDecodeResult TakxCodec::decode_stream(std::istream &takx_in, std::ostream *wav_out,
                                              const TakxDecodeOptions &opts, std::istream *corr_in) {
        bool const is_stdin = (&takx_in == &std::cin);
        bool const is_stdout = (wav_out == &std::cout);

        if (corr_in == nullptr && (opts.require_correction || !opts.correction_file.empty())) {
            throw std::runtime_error("TAK-X: hybrid correction file required (-c) but not available");
        }

        std::array<uint8_t, kHeaderSize> hdr{};
        if (!read_exact(takx_in, hdr.data(), hdr.size())) {
            throw std::runtime_error("TAK-X: truncated container header");
        }
        TakxStreamInfo info = parse_header(hdr);

        CorrHeaderInfo corr_info;
        bool const use_corr = (corr_in != nullptr);
        std::vector<uint8_t> corr_wave_head;
        std::vector<uint8_t> corr_wave_tail;
        if (use_corr) {
            std::array<uint8_t, kCorrHeaderSize> chdr{};
            if (!read_exact(*corr_in, chdr.data(), chdr.size())) {
                throw std::runtime_error("TAK-X: truncated .takxc correction header");
            }
            corr_info = parse_corr_header(chdr);
            if (corr_info.orig_format != info.format || corr_info.channels != info.channels ||
                corr_info.sample_rate != info.sample_rate) {
                throw std::runtime_error("TAK-X: .takxc correction stream format does not match .takx stream");
            }
        }

        // Fast O(1) seek-table range decode when --seek is requested on a seekable file.
        if (opts.has_range && !is_stdin) {
            takx_in.seekg(0, std::ios::end);
            std::streamoff const fsize = takx_in.tellg();
            if (fsize < static_cast<std::streamoff>(kHeaderSize + kFooterSize)) {
                throw std::runtime_error("TAK-X: truncated file (missing footer)");
            }
            takx_in.seekg(fsize - static_cast<std::streamoff>(kFooterSize), std::ios::beg);
            std::array<uint8_t, kFooterSize> fbytes{};
            if (!read_exact(takx_in, fbytes.data(), fbytes.size())) {
                throw std::runtime_error("TAK-X: failed to read footer");
            }
            parse_footer_bytes(fbytes, info);

            uint64_t const range_start = std::min(opts.start_sample, info.total_samples);
            uint64_t const range_end =
                opts.has_end_sample ? std::min(opts.end_sample, info.total_samples) : info.total_samples;
            if (range_end < range_start) {
                throw std::runtime_error("TAK-X: --seek end sample is before start sample");
            }
            uint64_t const want_samples = range_end - range_start;

            bool jumped = false;
            if (info.has_seek_table && info.seek_table_offset >= kHeaderSize && static_cast<uint64_t>(fsize) >= 13ULL &&
                info.seek_table_offset < static_cast<uint64_t>(fsize) - 13ULL) {
                takx_in.seekg(static_cast<std::streamoff>(info.seek_table_offset), std::ios::beg);
                uint8_t chdr[9]{};
                if (read_exact(takx_in, chdr, 9u) && chdr[0] == kChunkSeekTable) {
                    uint64_t const plen = read_u64(chdr + 1u);
                    if (plen <= kMaxFrameChunkBytes) {
                        std::vector<uint8_t> st_buf(static_cast<size_t>(plen));
                        uint8_t crc_b[4]{};
                        if (read_exact(takx_in, st_buf.data(), st_buf.size()) && read_exact(takx_in, crc_b, 4u) &&
                            detail::crc32_chunk(kChunkSeekTable, plen, st_buf.data()) == read_u32(crc_b)) {
                            parse_seek_table_payload(st_buf, info.seek_table);
                            if (!info.seek_table.empty()) {
                                auto it = std::upper_bound(info.seek_table.begin(), info.seek_table.end(), range_start,
                                                           [](uint64_t target, const SeekEntry &se) {
                                                               return target < se.start_sample + se.n_samples;
                                                           });
                                if (it != info.seek_table.end()) {
                                    takx_in.seekg(static_cast<std::streamoff>(it->file_offset), std::ios::beg);
                                    jumped = true;
                                } else {
                                    jumped = true;
                                    takx_in.seekg(fsize - static_cast<std::streamoff>(kFooterSize), std::ios::beg);
                                }
                            }
                        }
                    }
                }
            }
            if (!jumped) {
                takx_in.clear();
                takx_in.seekg(static_cast<std::streamoff>(kHeaderSize), std::ios::beg);
            }

            // Also jump in .takxc if hybrid correction is active and seekable.
            if (use_corr && corr_in != &std::cin) {
                corr_in->seekg(0, std::ios::end);
                std::streamoff const cfsize = corr_in->tellg();
                if (cfsize < static_cast<std::streamoff>(kCorrHeaderSize + kCorrFooterSize)) {
                    throw std::runtime_error("TAK-X: truncated .takxc file");
                }
                corr_in->seekg(cfsize - static_cast<std::streamoff>(kCorrFooterSize), std::ios::beg);
                std::array<uint8_t, kCorrFooterSize> cfbytes{};
                if (!read_exact(*corr_in, cfbytes.data(), cfbytes.size())) {
                    throw std::runtime_error("TAK-X: failed to read .takxc footer");
                }
                parse_corr_footer(cfbytes, corr_info);
                if (info.has_md5 && corr_info.lossy_md5 != info.md5) {
                    throw std::runtime_error("TAK-X: .takxc lossy MD5 mismatch (wrong correction file)");
                }
                bool cjumped = false;
                if ((corr_info.flags & kFlagHasSeekTable) != 0u && corr_info.seek_table_offset >= kCorrHeaderSize &&
                    static_cast<uint64_t>(cfsize) >= 13ULL &&
                    corr_info.seek_table_offset < static_cast<uint64_t>(cfsize) - 13ULL) {
                    corr_in->seekg(static_cast<std::streamoff>(corr_info.seek_table_offset), std::ios::beg);
                    uint8_t cshdr[9]{};
                    if (read_exact(*corr_in, cshdr, 9u) && cshdr[0] == kChunkSeekTable) {
                        uint64_t const cplen = read_u64(cshdr + 1u);
                        if (cplen <= kMaxFrameChunkBytes) {
                            std::vector<uint8_t> cst_buf(static_cast<size_t>(cplen));
                            uint8_t ccrc[4]{};
                            if (read_exact(*corr_in, cst_buf.data(), cst_buf.size()) &&
                                read_exact(*corr_in, ccrc, 4u) &&
                                detail::crc32_chunk(kChunkSeekTable, cplen, cst_buf.data()) == read_u32(ccrc)) {
                                std::vector<SeekEntry> ctable;
                                parse_seek_table_payload(cst_buf, ctable);
                                auto cit = std::upper_bound(ctable.begin(), ctable.end(), range_start,
                                                            [](uint64_t target, const SeekEntry &se) {
                                                                return target < se.start_sample + se.n_samples;
                                                            });
                                if (cit != ctable.end()) {
                                    corr_in->seekg(static_cast<std::streamoff>(cit->file_offset), std::ios::beg);
                                    cjumped = true;
                                }
                            }
                        }
                    }
                }
                if (!cjumped) {
                    corr_in->clear();
                    corr_in->seekg(static_cast<std::streamoff>(kCorrHeaderSize), std::ios::beg);
                }
            }

            if (!opts.verify_only && wav_out != nullptr) {
                auto wh = build_wav_header(info, want_samples, false);
                wav_out->write(reinterpret_cast<const char *>(wh.data()), static_cast<std::streamsize>(wh.size()));
            }

            auto read_next_corr_frame = [&](uint64_t exp_start, uint32_t exp_n, std::vector<uint8_t> &cpayload) {
                while (true) {
                    int const ct = corr_in->get();
                    if (ct == EOF || static_cast<uint8_t>(ct) == kChunkFooter) {
                        throw std::runtime_error("TAK-X: missing correction frame during --seek");
                    }
                    uint8_t clen_b[8]{};
                    if (!read_exact(*corr_in, clen_b, 8u)) throw std::runtime_error("TAK-X: truncated .takxc chunk");
                    uint64_t const cplen = read_u64(clen_b);
                    uint8_t const ctype = static_cast<uint8_t>(ct);
                    if (ctype != kChunkCorrFrame) {
                        uint64_t const max_allowed =
                            (ctype == kChunkWaveMeta) ? kMaxMetaChunkBytes : kMaxFrameChunkBytes;
                        if (cplen > max_allowed) {
                            throw std::runtime_error("TAK-X: oversized .takxc chunk during --seek");
                        }
                        if (ctype != kChunkWaveMeta && ctype != kChunkSeekTable && ctype != kChunkTags) {
                            throw std::runtime_error("TAK-X: unknown .takxc chunk type during --seek");
                        }
                        std::vector<uint8_t> skip_body(static_cast<size_t>(cplen));
                        uint8_t skip_crc[4]{};
                        if (!read_exact(*corr_in, skip_body.data(), skip_body.size()) ||
                            !read_exact(*corr_in, skip_crc, 4u)) {
                            throw std::runtime_error("TAK-X: truncated .takxc chunk during --seek");
                        }
                        if (detail::crc32_chunk(ctype, cplen, skip_body.data()) != read_u32(skip_crc)) {
                            throw std::runtime_error("TAK-X: .takxc chunk CRC-32 mismatch during --seek");
                        }
                        continue;
                    }
                    if (cplen < 12ULL || cplen > kMaxFrameChunkBytes) {
                        throw std::runtime_error("TAK-X: invalid .takxc frame size");
                    }
                    cpayload.resize(static_cast<size_t>(cplen));
                    uint8_t ccrc[4]{};
                    if (!read_exact(*corr_in, cpayload.data(), cpayload.size()) || !read_exact(*corr_in, ccrc, 4u)) {
                        throw std::runtime_error("TAK-X: truncated .takxc frame body");
                    }
                    if (detail::crc32_chunk(ctype, cplen, cpayload.data()) != read_u32(ccrc)) {
                        throw std::runtime_error("TAK-X: .takxc frame CRC-32 mismatch");
                    }
                    uint64_t const cs = read_u64(cpayload.data());
                    uint32_t const cn = read_u32(cpayload.data() + 8u);
                    if (cs + cn <= range_start) continue;
                    if (cs != exp_start || cn != exp_n) {
                        throw std::runtime_error("TAK-X: .takxc frame sample alignment mismatch");
                    }
                    return;
                }
            };

            TakxDecodeResult res;
            res.info = info;
            res.used_correction = use_corr;
            std::vector<uint8_t> pcm_buf;
            std::vector<uint8_t> corr_payload;
            std::vector<std::vector<int64_t>> int_planar;
            std::vector<std::vector<uint32_t>> f32_bits;
            std::vector<std::vector<uint64_t>> f64_bits;

            bool started_range = false;
            uint64_t expected_next_sample = 0;

            while (res.decoded_samples < want_samples) {
                int const ctype = takx_in.get();
                if (ctype == EOF || static_cast<uint8_t>(ctype) == kChunkFooter) break;
                uint8_t len_b[8]{};
                if (!read_exact(takx_in, len_b, 8u)) throw std::runtime_error("TAK-X: truncated chunk length");
                uint64_t const plen = read_u64(len_b);
                uint8_t const type = static_cast<uint8_t>(ctype);

                if (type != kChunkAudioFrame) {
                    uint64_t const max_allowed = (type == kChunkWaveMeta) ? kMaxMetaChunkBytes : kMaxFrameChunkBytes;
                    if (plen > max_allowed) throw std::runtime_error("TAK-X: oversized chunk");
                    if (type != kChunkWaveMeta && type != kChunkSeekTable && type != kChunkTags) {
                        throw std::runtime_error("TAK-X: unknown container chunk type");
                    }
                    std::vector<uint8_t> skip_body(static_cast<size_t>(plen));
                    uint8_t skip_crc[4]{};
                    if (!read_exact(takx_in, skip_body.data(), skip_body.size()) ||
                        !read_exact(takx_in, skip_crc, 4u)) {
                        throw std::runtime_error("TAK-X: truncated chunk body or CRC");
                    }
                    if (detail::crc32_chunk(type, plen, skip_body.data()) != read_u32(skip_crc)) {
                        throw std::runtime_error("TAK-X: chunk CRC-32 mismatch");
                    }
                    continue;
                }
                if (plen > kMaxFrameChunkBytes) {
                    throw std::runtime_error("TAK-X: invalid audio frame chunk size");
                }
                std::vector<uint8_t> payload(static_cast<size_t>(plen));
                uint8_t crc_b[4]{};
                if (!read_exact(takx_in, payload.data(), payload.size()) || !read_exact(takx_in, crc_b, 4u)) {
                    throw std::runtime_error("TAK-X: truncated audio frame chunk");
                }
                if (detail::crc32_chunk(type, plen, payload.data()) != read_u32(crc_b)) {
                    throw std::runtime_error("TAK-X: audio frame CRC-32 mismatch");
                }
                if (plen < 12ULL) {
                    throw std::runtime_error("TAK-X: invalid audio frame chunk size");
                }
                uint64_t const f_start = read_u64(payload.data());
                uint32_t const f_n = read_u32(payload.data() + 8u);
                if (f_n == 0 || f_n > kMaxFrameSamples) throw std::runtime_error("TAK-X: invalid frame sample count");
                uint64_t const f_end = f_start + f_n;
                if (f_end <= range_start) continue;
                if (!started_range) {
                    if (f_start > range_start) {
                        throw std::runtime_error("TAK-X: seek range missed start sample");
                    }
                    started_range = true;
                    expected_next_sample = f_start;
                }
                if (f_start != expected_next_sample) {
                    throw std::runtime_error("TAK-X: non-contiguous frame sample index");
                }
                expected_next_sample = f_end;
                if (f_start >= range_end) break;

                if (use_corr) {
                    read_next_corr_frame(f_start, f_n, corr_payload);
                }

                int const slice_lo = static_cast<int>(std::max(f_start, range_start) - f_start);
                int const slice_hi = static_cast<int>(std::min(f_end, range_end) - f_start);
                int const slice_n = slice_hi - slice_lo;

                auto fspan = std::span<const uint8_t>(payload).subspan(12u);
                if (info.format == SampleFormat::Float32) {
                    detail::decode_float32_frame(fspan, info.channels, static_cast<int>(f_n), f32_bits);
                    if (use_corr) {
                        apply_correction_float32(std::span<const uint8_t>(corr_payload).subspan(12u), info.channels,
                                                 static_cast<int>(f_n), f32_bits);
                    }
                    pack_pcm_float32(f32_bits, info.channels, slice_lo, slice_n, pcm_buf);
                } else if (info.format == SampleFormat::Float64) {
                    detail::decode_float64_frame(fspan, info.channels, static_cast<int>(f_n), f64_bits);
                    if (use_corr) {
                        apply_correction_float64(std::span<const uint8_t>(corr_payload).subspan(12u), info.channels,
                                                 static_cast<int>(f_n), f64_bits);
                    }
                    pack_pcm_float64(f64_bits, info.channels, slice_lo, slice_n, pcm_buf);
                } else {
                    detail::decode_int_frame(fspan, info.channels, static_cast<int>(f_n), int_planar);
                    if (use_corr) {
                        apply_correction_int(std::span<const uint8_t>(corr_payload).subspan(12u), info.channels,
                                             static_cast<int>(f_n), int_planar);
                    }
                    pack_pcm_int(int_planar, info.format, info.channels, slice_lo, slice_n, pcm_buf);
                }
                if (!opts.verify_only && wav_out != nullptr && !pcm_buf.empty()) {
                    wav_out->write(reinterpret_cast<const char *>(pcm_buf.data()),
                                   static_cast<std::streamsize>(pcm_buf.size()));
                    if (!(*wav_out)) throw std::runtime_error("TAK-X: output write error");
                }
                res.decoded_samples += static_cast<uint64_t>(slice_n);
                res.decoded_frames++;
            }

            if (res.decoded_samples != want_samples) {
                throw std::runtime_error("TAK-X: truncated stream before end of seek range");
            }
            if (wav_out != nullptr) {
                wav_out->flush();
                if (!(*wav_out)) throw std::runtime_error("TAK-X: output flush error");
            }
            return res;
        }

        // Pre-scan correction metadata chunks if .takxc is attached.
        if (use_corr) {
            while (true) {
                int const ct = corr_in->peek();
                if (ct == EOF) break;
                uint8_t const ctype = static_cast<uint8_t>(ct);
                if (ctype != kChunkWaveMeta) break;
                (void)corr_in->get();
                uint8_t clen_b[8]{};
                if (!read_exact(*corr_in, clen_b, 8u)) throw std::runtime_error("TAK-X: truncated .takxc WaveMeta");
                uint64_t const cplen = read_u64(clen_b);
                if (cplen < 16ULL || cplen > kMaxMetaChunkBytes)
                    throw std::runtime_error("TAK-X: invalid .takxc WaveMeta");
                std::vector<uint8_t> cp(static_cast<size_t>(cplen));
                uint8_t ccrc[4]{};
                if (!read_exact(*corr_in, cp.data(), cp.size()) || !read_exact(*corr_in, ccrc, 4u)) {
                    throw std::runtime_error("TAK-X: truncated .takxc WaveMeta body");
                }
                if (detail::crc32_chunk(ctype, cplen, cp.data()) != read_u32(ccrc)) {
                    throw std::runtime_error("TAK-X: .takxc WaveMeta CRC-32 mismatch");
                }
                ByteReader wm(cp);
                uint64_t const hlen = wm.read_u64_le("TAK-X: malformed .takxc WaveMeta");
                uint64_t const tlen = wm.read_u64_le("TAK-X: malformed .takxc WaveMeta");
                if (hlen > wm.remaining() || tlen != wm.remaining() - hlen) {
                    throw std::runtime_error("TAK-X: malformed .takxc WaveMeta");
                }
                auto hspan = wm.read_span_u64(hlen, "TAK-X: malformed .takxc WaveMeta");
                auto tspan = wm.read_span_u64(tlen, "TAK-X: malformed .takxc WaveMeta");
                corr_wave_head.assign(hspan.begin(), hspan.end());
                corr_wave_tail.assign(tspan.begin(), tspan.end());
            }
        }

        // Full sequential O(frame)-RAM streaming decode (parallelized across WorkerPool).
        int num_threads = opts.threads;
        if (num_threads <= 0) {
            if (info.total_samples > 0 && info.total_samples <= 32768ULL) {
                num_threads = 1;
            } else {
                unsigned int const hc = std::thread::hardware_concurrency();
                num_threads = static_cast<int>(std::clamp(hc == 0u ? 1u : hc, 1u, 16u));
            }
        } else {
            num_threads = std::min(num_threads, 64);
        }
        std::unique_ptr<takx::WorkerPool> pool;
        if (num_threads > 1) {
            pool = std::make_unique<takx::WorkerPool>(static_cast<size_t>(num_threads));
        }
        size_t const max_in_flight = (pool != nullptr) ? static_cast<size_t>(num_threads * 2) : 1u;

        bool wrote_wav_header = false;
        bool synthesized_header = false;
        std::vector<uint8_t> meta_tail;

        auto ensure_output_header = [&]() {
            if (opts.verify_only || wav_out == nullptr || wrote_wav_header) return;
            if (use_corr && opts.restore_wave_meta && (corr_info.flags & kFlagExactFile) != 0u && !opts.has_range &&
                !corr_wave_head.empty()) {
                wav_out->write(reinterpret_cast<const char *>(corr_wave_head.data()),
                               static_cast<std::streamsize>(corr_wave_head.size()));
                if (!(*wav_out)) throw std::runtime_error("TAK-X: failed to write restored WAV header");
                meta_tail = corr_wave_tail;
                wrote_wav_header = true;
                return;
            }
            auto wh = build_wav_header(info, info.total_samples, false);
            wav_out->write(reinterpret_cast<const char *>(wh.data()), static_cast<std::streamsize>(wh.size()));
            if (!(*wav_out)) throw std::runtime_error("TAK-X: failed to write WAV header");
            wrote_wav_header = true;
            synthesized_header = true;
        };

        struct DecodedFrameJobResult {
            uint64_t f_start = 0;
            uint32_t f_n = 0;
            std::vector<uint8_t> lossy_pcm;
            std::vector<uint8_t> final_pcm;
        };

        std::deque<std::future<DecodedFrameJobResult>> in_flight;
        takx::Md5 main_md5_ctx;
        takx::Md5 restored_md5_ctx;

        TakxDecodeResult res;
        res.used_correction = use_corr;
        bool saw_footer = false;
        uint64_t expected_next_sample = 0;
        uint64_t written_range_samples = 0;

        auto drain_decoded = [&]() {
            DecodedFrameJobResult dj = in_flight.front().get();
            in_flight.pop_front();

            if (use_corr) {
                main_md5_ctx.update(dj.lossy_pcm.data(), dj.lossy_pcm.size());
                restored_md5_ctx.update(dj.final_pcm.data(), dj.final_pcm.size());
            } else if (opts.verify_md5 && info.has_md5) {
                main_md5_ctx.update(dj.final_pcm.data(), dj.final_pcm.size());
            }

            if (!opts.verify_only && wav_out != nullptr) {
                ensure_output_header();
                if (opts.has_range) {
                    uint64_t const f_end = dj.f_start + dj.f_n;
                    uint64_t const r_end = opts.has_end_sample ? opts.end_sample : std::numeric_limits<uint64_t>::max();
                    if (f_end > opts.start_sample && dj.f_start < r_end) {
                        uint64_t const lo = std::max(dj.f_start, opts.start_sample) - dj.f_start;
                        uint64_t const hi = std::min(f_end, r_end) - dj.f_start;
                        size_t const ba =
                            static_cast<size_t>(info.channels) * static_cast<size_t>(info.bits_per_sample / 8u);
                        wav_out->write(reinterpret_cast<const char *>(dj.final_pcm.data() + lo * ba),
                                       static_cast<std::streamsize>((hi - lo) * ba));
                        if (!(*wav_out)) throw std::runtime_error("TAK-X: output PCM write error");
                        written_range_samples += (hi - lo);
                    }
                } else {
                    wav_out->write(reinterpret_cast<const char *>(dj.final_pcm.data()),
                                   static_cast<std::streamsize>(dj.final_pcm.size()));
                    if (!(*wav_out)) throw std::runtime_error("TAK-X: output PCM write error");
                }
            }
            res.decoded_samples += dj.f_n;
            res.decoded_frames++;
        };

        auto read_seq_corr_frame = [&](uint64_t exp_start, uint32_t exp_n, std::vector<uint8_t> &cpayload) {
            while (true) {
                int const ct = corr_in->get();
                if (ct == EOF || static_cast<uint8_t>(ct) == kChunkFooter) {
                    throw std::runtime_error("TAK-X: .takxc truncated before matching audio frame");
                }
                uint8_t clen_b[8]{};
                if (!read_exact(*corr_in, clen_b, 8u)) throw std::runtime_error("TAK-X: truncated .takxc chunk length");
                uint64_t const cplen = read_u64(clen_b);
                uint8_t const ctype = static_cast<uint8_t>(ct);
                uint64_t const max_allowed = (ctype == kChunkWaveMeta) ? kMaxMetaChunkBytes : kMaxFrameChunkBytes;
                if (cplen > max_allowed) throw std::runtime_error("TAK-X: oversized .takxc chunk");
                std::vector<uint8_t> body(static_cast<size_t>(cplen));
                uint8_t ccrc_b[4]{};
                if (!read_exact(*corr_in, body.data(), body.size()) || !read_exact(*corr_in, ccrc_b, 4u)) {
                    throw std::runtime_error("TAK-X: truncated .takxc chunk body");
                }
                if (ctype != kChunkCorrFrame) {
                    if (ctype != kChunkWaveMeta && ctype != kChunkSeekTable && ctype != kChunkTags) {
                        throw std::runtime_error("TAK-X: unknown .takxc chunk type");
                    }
                    if (detail::crc32_chunk(ctype, cplen, body.data()) != read_u32(ccrc_b)) {
                        throw std::runtime_error("TAK-X: .takxc chunk CRC-32 mismatch");
                    }
                    continue;
                }
                if (detail::crc32_chunk(kChunkCorrFrame, cplen, body.data()) != read_u32(ccrc_b)) {
                    throw std::runtime_error("TAK-X: .takxc correction frame CRC-32 mismatch");
                }
                if (cplen < 12ULL) throw std::runtime_error("TAK-X: .takxc frame chunk too small");
                if (read_u64(body.data()) != exp_start || read_u32(body.data() + 8u) != exp_n) {
                    throw std::runtime_error("TAK-X: .takxc frame alignment mismatch");
                }
                cpayload = std::move(body);
                return;
            }
        };

        while (true) {
            int const ctype = takx_in.get();
            if (ctype == EOF) break;
            uint8_t const type = static_cast<uint8_t>(ctype);

            if (type == kChunkFooter) {
                std::array<uint8_t, kFooterSize> fbytes{};
                fbytes[0] = kChunkFooter;
                if (!read_exact(takx_in, fbytes.data() + 1u, kFooterSize - 1u)) {
                    throw std::runtime_error("TAK-X: truncated stream footer");
                }
                parse_footer_bytes(fbytes, info);
                saw_footer = true;
                break;
            }

            uint8_t len_b[8]{};
            if (!read_exact(takx_in, len_b, 8u)) throw std::runtime_error("TAK-X: truncated chunk length");
            uint64_t const plen = read_u64(len_b);

            uint64_t const max_allowed = (type == kChunkWaveMeta) ? kMaxMetaChunkBytes : kMaxFrameChunkBytes;
            if (plen > max_allowed) throw std::runtime_error("TAK-X: chunk length exceeds safety limit");

            std::vector<uint8_t> payload(static_cast<size_t>(plen));
            uint8_t crc_b[4]{};
            if (!read_exact(takx_in, payload.data(), payload.size()) || !read_exact(takx_in, crc_b, 4u)) {
                throw std::runtime_error("TAK-X: truncated chunk body or CRC");
            }
            uint32_t const stored_crc = read_u32(crc_b);

            if (type != kChunkAudioFrame) {
                if (detail::crc32_chunk(type, plen, payload.data()) != stored_crc) {
                    throw std::runtime_error("TAK-X: chunk CRC-32 mismatch");
                }
                if (type == kChunkWaveMeta) {
                    if (plen < 16ULL) throw std::runtime_error("TAK-X: truncated WaveMeta header");
                    ByteReader wm(payload);
                    uint64_t const hlen = wm.read_u64_le("TAK-X: truncated WaveMeta header");
                    uint64_t const tlen = wm.read_u64_le("TAK-X: truncated WaveMeta header");
                    if (hlen > wm.remaining() || tlen != wm.remaining() - hlen) {
                        throw std::runtime_error("TAK-X: malformed WaveMeta sizes");
                    }
                    auto hspan = wm.read_span_u64(hlen, "TAK-X: malformed WaveMeta sizes");
                    auto tspan = wm.read_span_u64(tlen, "TAK-X: malformed WaveMeta sizes");

                    if (!use_corr && !opts.verify_only && wav_out != nullptr && opts.restore_wave_meta &&
                        info.exact_file_reconstructible && !opts.has_range && !wrote_wav_header) {
                        if (!hspan.empty()) {
                            wav_out->write(reinterpret_cast<const char *>(hspan.data()),
                                           static_cast<std::streamsize>(hspan.size()));
                            if (!(*wav_out)) throw std::runtime_error("TAK-X: failed to write restored WAV header");
                        }
                        if (!tspan.empty()) {
                            meta_tail.assign(tspan.begin(), tspan.end());
                        }
                        wrote_wav_header = true;
                    }
                } else if (type == kChunkTags) {
                    parse_tags_payload(payload, info.tags);
                } else if (type == kChunkSeekTable) {
                    parse_seek_table_payload(payload, info.seek_table);
                } else {
                    throw std::runtime_error("TAK-X: unknown container chunk type");
                }
                continue;
            }

            if (detail::crc32_chunk(kChunkAudioFrame, plen, payload.data()) != stored_crc) {
                throw std::runtime_error("TAK-X: audio frame CRC-32 mismatch");
            }
            if (plen < 12ULL) throw std::runtime_error("TAK-X: audio frame chunk too small");
            uint64_t const f_start = read_u64(payload.data());
            uint32_t const f_n = read_u32(payload.data() + 8u);
            if (f_n == 0 || f_n > kMaxFrameSamples) throw std::runtime_error("TAK-X: invalid frame sample count");
            if (f_start != expected_next_sample) {
                throw std::runtime_error("TAK-X: non-contiguous frame sample index");
            }
            expected_next_sample += f_n;

            std::vector<uint8_t> corr_payload;
            if (use_corr) {
                read_seq_corr_frame(f_start, f_n, corr_payload);
            }

            auto decode_job = [pay = std::move(payload), cpay = std::move(corr_payload), use_corr, fmt = info.format,
                               ch = info.channels, f_start, f_n]() -> DecodedFrameJobResult {
                DecodedFrameJobResult dj;
                dj.f_start = f_start;
                dj.f_n = f_n;
                auto fspan = std::span<const uint8_t>(pay).subspan(12u);

                if (fmt == SampleFormat::Float32) {
                    std::vector<std::vector<uint32_t>> f32_bits;
                    detail::decode_float32_frame(fspan, ch, static_cast<int>(f_n), f32_bits);
                    if (use_corr) {
                        pack_pcm_float32(f32_bits, ch, 0, static_cast<int>(f_n), dj.lossy_pcm);
                        apply_correction_float32(std::span<const uint8_t>(cpay).subspan(12u), ch, static_cast<int>(f_n),
                                                 f32_bits);
                    }
                    pack_pcm_float32(f32_bits, ch, 0, static_cast<int>(f_n), dj.final_pcm);
                } else if (fmt == SampleFormat::Float64) {
                    std::vector<std::vector<uint64_t>> f64_bits;
                    detail::decode_float64_frame(fspan, ch, static_cast<int>(f_n), f64_bits);
                    if (use_corr) {
                        pack_pcm_float64(f64_bits, ch, 0, static_cast<int>(f_n), dj.lossy_pcm);
                        apply_correction_float64(std::span<const uint8_t>(cpay).subspan(12u), ch, static_cast<int>(f_n),
                                                 f64_bits);
                    }
                    pack_pcm_float64(f64_bits, ch, 0, static_cast<int>(f_n), dj.final_pcm);
                } else {
                    static thread_local std::vector<std::vector<int64_t>> tl_int_planar;
                    detail::decode_int_frame(fspan, ch, static_cast<int>(f_n), tl_int_planar);
                    if (use_corr) {
                        pack_pcm_int(tl_int_planar, fmt, ch, 0, static_cast<int>(f_n), dj.lossy_pcm);
                        apply_correction_int(std::span<const uint8_t>(cpay).subspan(12u), ch, static_cast<int>(f_n),
                                             tl_int_planar);
                    }
                    pack_pcm_int(tl_int_planar, fmt, ch, 0, static_cast<int>(f_n), dj.final_pcm);
                }
                return dj;
            };

            if (pool != nullptr) {
                in_flight.push_back(pool->submit(std::move(decode_job)));
                while (in_flight.size() >= max_in_flight) drain_decoded();
            } else {
                std::promise<DecodedFrameJobResult> prom;
                try {
                    prom.set_value(decode_job());
                } catch (...) {
                    prom.set_exception(std::current_exception());
                }
                in_flight.push_back(prom.get_future());
                drain_decoded();
            }
        }

        while (!in_flight.empty()) drain_decoded();

        if (!saw_footer) {
            throw std::runtime_error("TAK-X: stream truncated before footer");
        }
        if (res.decoded_samples != info.total_samples) {
            throw std::runtime_error("TAK-X: decoded sample count does not match footer");
        }
        if (res.decoded_frames != info.total_frames) {
            throw std::runtime_error("TAK-X: decoded frame count does not match footer");
        }

        if (use_corr) {
            // Consume any trailing SeekTable in .takxc and validate its CXKT footer.
            bool saw_cfooter = false;
            while (true) {
                int const ct = corr_in->get();
                if (ct == EOF) break;
                uint8_t const ctype = static_cast<uint8_t>(ct);
                if (ctype == kChunkFooter) {
                    std::array<uint8_t, kCorrFooterSize> cf{};
                    cf[0] = kChunkFooter;
                    if (!read_exact(*corr_in, cf.data() + 1u, kCorrFooterSize - 1u)) {
                        throw std::runtime_error("TAK-X: truncated .takxc footer");
                    }
                    parse_corr_footer(cf, corr_info);
                    saw_cfooter = true;
                    break;
                }
                uint8_t clen_b[8]{};
                if (!read_exact(*corr_in, clen_b, 8u))
                    throw std::runtime_error("TAK-X: truncated .takxc trailing chunk");
                uint64_t const cplen = read_u64(clen_b);
                uint64_t const max_allowed = (ctype == kChunkWaveMeta) ? kMaxMetaChunkBytes : kMaxFrameChunkBytes;
                if (cplen > max_allowed) throw std::runtime_error("TAK-X: oversized .takxc trailing chunk");
                if (ctype != kChunkWaveMeta && ctype != kChunkSeekTable && ctype != kChunkTags) {
                    throw std::runtime_error("TAK-X: unknown .takxc trailing chunk type");
                }
                std::vector<uint8_t> body(static_cast<size_t>(cplen));
                uint8_t ccrc_b[4]{};
                if (!read_exact(*corr_in, body.data(), body.size()) || !read_exact(*corr_in, ccrc_b, 4u)) {
                    throw std::runtime_error("TAK-X: truncated .takxc trailing chunk body");
                }
                if (detail::crc32_chunk(ctype, cplen, body.data()) != read_u32(ccrc_b)) {
                    throw std::runtime_error("TAK-X: .takxc trailing chunk CRC-32 mismatch");
                }
            }
            if (!saw_cfooter) throw std::runtime_error("TAK-X: .takxc missing CXKT footer");
            if (corr_info.total_samples != res.decoded_samples || corr_info.total_frames != res.decoded_frames) {
                throw std::runtime_error("TAK-X: .takxc sample/frame count mismatch");
            }
        }

        if (use_corr) {
            main_md5_ctx.finalize();
            auto const main_md5 = main_md5_ctx.digest();
            if (info.has_md5 && main_md5 != info.md5) {
                throw std::runtime_error("TAK-X: MD5 verification FAILED (decoded PCM differs from footer MD5)");
            }
            if (main_md5 != corr_info.lossy_md5) {
                throw std::runtime_error("TAK-X: .takxc lossy MD5 mismatch (wrong correction file paired)");
            }
            restored_md5_ctx.finalize();
            res.computed_md5 = restored_md5_ctx.digest();
            if (res.computed_md5 != corr_info.orig_md5) {
                throw std::runtime_error("TAK-X: hybrid lossless MD5 verification FAILED");
            }
            res.md5_verified = true;
        } else if (opts.verify_md5 && info.has_md5) {
            main_md5_ctx.finalize();
            auto const main_md5 = main_md5_ctx.digest();
            if (main_md5 != info.md5) {
                throw std::runtime_error("TAK-X: MD5 verification FAILED (decoded PCM differs from footer MD5)");
            }
            res.computed_md5 = main_md5;
            res.md5_verified = true;
        }

        if (!opts.verify_only && wav_out != nullptr) {
            ensure_output_header();
            if (!meta_tail.empty()) {
                wav_out->write(reinterpret_cast<const char *>(meta_tail.data()),
                               static_cast<std::streamsize>(meta_tail.size()));
                if (!(*wav_out)) throw std::runtime_error("TAK-X: failed to write restored WAV tail");
            } else if (synthesized_header && !is_stdout) {
                if (!(*wav_out)) throw std::runtime_error("TAK-X: output stream write error");
                wav_out->seekp(0, std::ios::beg);
                if (*wav_out) {
                    uint64_t const hdr_samples = opts.has_range ? written_range_samples : res.decoded_samples;
                    auto fixed = build_wav_header(info, hdr_samples, false);
                    wav_out->write(reinterpret_cast<const char *>(fixed.data()),
                                   static_cast<std::streamsize>(fixed.size()));
                    if (!(*wav_out)) throw std::runtime_error("TAK-X: failed to patch WAV header");
                    wav_out->seekp(0, std::ios::end);
                } else {
                    wav_out->clear();
                }
            }
            wav_out->flush();
            if (!(*wav_out)) throw std::runtime_error("TAK-X: output flush error");
        }

        res.info = std::move(info);
        return res;
    }

} // namespace takx
