// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/byte_reader.hpp"
#include "takx/md5.hpp"
#include "takx/psycho.hpp"
#include "takx/simd_primitives.hpp"
#include "takx/takx_rans.hpp"
#include "takx_codec_internal.hpp"
#include "takx_predictor_internal.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <vector>

namespace takx {

    namespace codec_detail {

        bool read_exact(std::istream &is, uint8_t *dst, size_t n) {
            if (n == 0) return true;
            is.read(reinterpret_cast<char *>(dst), static_cast<std::streamsize>(n));
            return static_cast<size_t>(is.gcount()) == n;
        }

        bool read_chunk_payload(std::istream &is, uint64_t plen, std::vector<uint8_t> &out) {
            out.clear();
            if (plen == 0ULL) return true;
            constexpr size_t kSlab = 65536u;
            if (plen <= kSlab) {
                out.resize(static_cast<size_t>(plen));
                return read_exact(is, out.data(), static_cast<size_t>(plen));
            }
            size_t const target = static_cast<size_t>(plen);
            out.reserve(kSlab);
            std::array<uint8_t, kSlab> buf{};
            while (out.size() < target) {
                size_t const want = std::min(kSlab, target - out.size());
                if (!read_exact(is, buf.data(), want)) {
                    out.clear();
                    return false;
                }
                out.insert(out.end(), buf.data(), buf.data() + want);
            }
            return true;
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

        ReadAt read_at_from(std::istream &is) {
            return [&is](uint64_t offset, uint8_t *dst, size_t n) {
                is.clear();
                is.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
                return read_exact(is, dst, n);
            };
        }

        static bool read_footer_at(const ReadAt &read_at, uint64_t offset, TakxStreamInfo &footer) {
            std::array<uint8_t, kFooterSize> f{};
            if (!read_at(offset, f.data(), f.size())) return false;
            try {
                parse_footer_bytes(f, footer);
            } catch (const std::exception &) {
                return false;
            }
            return true;
        }

        // Whether the audio frame of `entry` starts at its offset and ends at `end`.
        static bool frame_fits(const ReadAt &read_at, const SeekEntry &entry, uint64_t end) {
            std::array<uint8_t, 21> h{}; // chunk type, payload length, start sample, sample count
            return entry.file_offset < end && read_at(entry.file_offset, h.data(), h.size()) &&
                   h[0] == kChunkAudioFrame && read_u64(h.data() + 1u) == end - entry.file_offset - 13ULL &&
                   read_u64(h.data() + 9u) == entry.start_sample && read_u32(h.data() + 17u) == entry.n_samples;
        }

        // Whether the footer at `footer_at` belongs to a stream that fills the file from byte 0. Its seek table must
        // end right before it and list every frame, and the first and the last frame must be where the table says.
        static bool seek_table_covers_file(const ReadAt &read_at, const TakxStreamInfo &footer, uint64_t footer_at) {
            uint64_t const table_at = footer.seek_table_offset;
            if (table_at < kHeaderSize || table_at > footer_at || footer_at - table_at < 13ULL) return false;
            uint64_t const plen = footer_at - table_at - 13ULL;
            std::array<uint8_t, 9> h{};
            if (plen > kMaxFrameChunkBytes || !read_at(table_at, h.data(), h.size()) || h[0] != kChunkSeekTable ||
                read_u64(h.data() + 1u) != plen) {
                return false;
            }
            std::vector<uint8_t> payload(static_cast<size_t>(plen) + 4u);
            if (!read_at(table_at + 9ULL, payload.data(), payload.size())) return false;
            uint32_t const crc = read_u32(payload.data() + plen);
            payload.resize(static_cast<size_t>(plen));
            if (detail::crc32_chunk(kChunkSeekTable, plen, payload.data()) != crc) return false;

            std::vector<SeekEntry> table;
            try {
                parse_seek_table_payload(payload, table);
            } catch (const std::exception &) {
                return false;
            }
            if (table.empty() || table.size() != footer.total_frames ||
                table.back().start_sample + table.back().n_samples != footer.total_samples) {
                return false;
            }

            uint64_t pos = kHeaderSize;
            while (pos < table.front().file_offset) {
                if (!read_at(pos, h.data(), h.size()) || (h[0] != kChunkWaveMeta && h[0] != kChunkTags)) return false;
                uint64_t const skip = read_u64(h.data() + 1u);
                if (skip > kMaxMetaChunkBytes) return false;
                pos += 13ULL + skip;
            }
            return pos == table.front().file_offset &&
                   frame_fits(read_at, table.front(), table.size() > 1u ? table[1].file_offset : table_at) &&
                   frame_fits(read_at, table.back(), table_at);
        }

        std::optional<uint64_t> find_stream_footer(const ReadAt &read_at, uint64_t file_size) {
            if (file_size < kHeaderSize + kFooterSize) return std::nullopt;
            uint64_t const last = file_size - kFooterSize;
            TakxStreamInfo footer;
            if (read_footer_at(read_at, last, footer) && seek_table_covers_file(read_at, footer, last)) return last;

            uint64_t pos = kHeaderSize;
            while (pos <= last) {
                std::array<uint8_t, 9> h{};
                if (!read_at(pos, h.data(), h.size())) return std::nullopt;
                if (h[0] == kChunkFooter) {
                    return read_footer_at(read_at, pos, footer) ? std::optional<uint64_t>(pos) : std::nullopt;
                }
                uint64_t const plen = read_u64(h.data() + 1u);
                if ((h[0] != kChunkWaveMeta && h[0] != kChunkSeekTable && h[0] != kChunkTags &&
                     h[0] != kChunkAudioFrame) ||
                    plen > kMaxMetaChunkBytes) {
                    return std::nullopt;
                }
                pos += 13ULL + plen;
            }
            return std::nullopt;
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
            uint64_t existing_bytes = 0ULL;
            for (const auto &[ek, ev] : tags) {
                existing_bytes += static_cast<uint64_t>(ek.size()) + static_cast<uint64_t>(ev.size());
            }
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
                auto it = tags.find(key);
                if (it != tags.end()) {
                    existing_bytes -=
                        static_cast<uint64_t>(it->first.size()) + static_cast<uint64_t>(it->second.size());
                } else if (tags.size() >= 65536u) {
                    throw std::runtime_error("TAK-X: cumulative tag count exceeds 65536");
                }
                uint64_t const entry_bytes = static_cast<uint64_t>(key.size()) + static_cast<uint64_t>(val.size());
                if (entry_bytes > kMaxFrameChunkBytes || existing_bytes > kMaxFrameChunkBytes - entry_bytes) {
                    throw std::runtime_error("TAK-X: cumulative tag metadata exceeds 64 MiB limit");
                }
                existing_bytes += entry_bytes;
                tags[std::move(key)] = std::move(val);
            }
            if (!r.eof()) throw std::runtime_error("TAK-X: trailing garbage in tags chunk");
        }

        // =========================================================================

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
#if TAK_ARM_NEON && (!defined(__BYTE_ORDER__) || __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
                    if (!takx::simd::simd_disabled()) {
                        uint64x2_t voob = vdupq_n_u64(0ULL);
                        uint64x2_t const voff = vdupq_n_u64(32768ULL);
                        for (; i + 7 < count; i += 8) {
                            int64x2_t const a01 = vld1q_s64(c0 + i + 0);
                            int64x2_t const a23 = vld1q_s64(c0 + i + 2);
                            int64x2_t const a45 = vld1q_s64(c0 + i + 4);
                            int64x2_t const a67 = vld1q_s64(c0 + i + 6);
                            int64x2_t const b01 = vld1q_s64(c1 + i + 0);
                            int64x2_t const b23 = vld1q_s64(c1 + i + 2);
                            int64x2_t const b45 = vld1q_s64(c1 + i + 4);
                            int64x2_t const b67 = vld1q_s64(c1 + i + 6);
                            voob = vorrq_u64(voob, vaddq_u64(vreinterpretq_u64_s64(a01), voff));
                            voob = vorrq_u64(voob, vaddq_u64(vreinterpretq_u64_s64(a23), voff));
                            voob = vorrq_u64(voob, vaddq_u64(vreinterpretq_u64_s64(a45), voff));
                            voob = vorrq_u64(voob, vaddq_u64(vreinterpretq_u64_s64(a67), voff));
                            voob = vorrq_u64(voob, vaddq_u64(vreinterpretq_u64_s64(b01), voff));
                            voob = vorrq_u64(voob, vaddq_u64(vreinterpretq_u64_s64(b23), voff));
                            voob = vorrq_u64(voob, vaddq_u64(vreinterpretq_u64_s64(b45), voff));
                            voob = vorrq_u64(voob, vaddq_u64(vreinterpretq_u64_s64(b67), voff));
                            int32x4_t const a32_lo = vcombine_s32(vmovn_s64(a01), vmovn_s64(a23));
                            int32x4_t const a32_hi = vcombine_s32(vmovn_s64(a45), vmovn_s64(a67));
                            int32x4_t const b32_lo = vcombine_s32(vmovn_s64(b01), vmovn_s64(b23));
                            int32x4_t const b32_hi = vcombine_s32(vmovn_s64(b45), vmovn_s64(b67));
                            int16x8_t const a16 = vcombine_s16(vmovn_s32(a32_lo), vmovn_s32(a32_hi));
                            int16x8_t const b16 = vcombine_s16(vmovn_s32(b32_lo), vmovn_s32(b32_hi));
                            vst1q_u8(p + 0, vreinterpretq_u8_s16(vzip1q_s16(a16, b16)));
                            vst1q_u8(p + 16, vreinterpretq_u8_s16(vzip2q_s16(a16, b16)));
                            p += 32;
                        }
                        oob |= vgetq_lane_u64(voob, 0) | vgetq_lane_u64(voob, 1);
                    }
#endif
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
                    int i = 0;
#if TAK_ARM_NEON && (!defined(__BYTE_ORDER__) || __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
                    if (!takx::simd::simd_disabled()) {
                        uint64x2_t voob = vdupq_n_u64(0ULL);
                        uint64x2_t const voff = vdupq_n_u64(32768ULL);
                        for (; i + 7 < count; i += 8) {
                            int64x2_t const a01 = vld1q_s64(c0 + i + 0);
                            int64x2_t const a23 = vld1q_s64(c0 + i + 2);
                            int64x2_t const a45 = vld1q_s64(c0 + i + 4);
                            int64x2_t const a67 = vld1q_s64(c0 + i + 6);
                            voob = vorrq_u64(voob, vaddq_u64(vreinterpretq_u64_s64(a01), voff));
                            voob = vorrq_u64(voob, vaddq_u64(vreinterpretq_u64_s64(a23), voff));
                            voob = vorrq_u64(voob, vaddq_u64(vreinterpretq_u64_s64(a45), voff));
                            voob = vorrq_u64(voob, vaddq_u64(vreinterpretq_u64_s64(a67), voff));
                            int32x4_t const a32_lo = vcombine_s32(vmovn_s64(a01), vmovn_s64(a23));
                            int32x4_t const a32_hi = vcombine_s32(vmovn_s64(a45), vmovn_s64(a67));
                            int16x8_t const a16 = vcombine_s16(vmovn_s32(a32_lo), vmovn_s32(a32_hi));
                            vst1q_u8(p, vreinterpretq_u8_s16(a16));
                            p += 16;
                        }
                        oob |= vgetq_lane_u64(voob, 0) | vgetq_lane_u64(voob, 1);
                    }
#endif
                    for (; i < count; ++i) {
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
                    int i = 0;
#if TAK_ARM_NEON && (!defined(__BYTE_ORDER__) || __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
                    if (!takx::simd::simd_disabled()) {
                        uint64x2_t voob = vdupq_n_u64(0ULL);
                        uint64x2_t const voff = vdupq_n_u64(8388608ULL);
                        static constexpr uint8_t kIdxLo[16] = {0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14, 16, 17, 18, 20};
                        static constexpr uint8_t kIdxHi[8] = {5, 6, 8, 9, 10, 12, 13, 14};
                        uint8x16_t const idx_lo = vld1q_u8(kIdxLo);
                        uint8x8_t const idx_hi = vld1_u8(kIdxHi);
                        for (; i + 3 < count; i += 4) {
                            int64x2_t const a01 = vld1q_s64(c0 + i + 0);
                            int64x2_t const a23 = vld1q_s64(c0 + i + 2);
                            int64x2_t const b01 = vld1q_s64(c1 + i + 0);
                            int64x2_t const b23 = vld1q_s64(c1 + i + 2);
                            voob = vorrq_u64(voob, vaddq_u64(vreinterpretq_u64_s64(a01), voff));
                            voob = vorrq_u64(voob, vaddq_u64(vreinterpretq_u64_s64(a23), voff));
                            voob = vorrq_u64(voob, vaddq_u64(vreinterpretq_u64_s64(b01), voff));
                            voob = vorrq_u64(voob, vaddq_u64(vreinterpretq_u64_s64(b23), voff));
                            int32x4_t const a32 = vcombine_s32(vmovn_s64(a01), vmovn_s64(a23));
                            int32x4_t const b32 = vcombine_s32(vmovn_s64(b01), vmovn_s64(b23));
                            uint8x16x2_t pair;
                            pair.val[0] = vreinterpretq_u8_s32(vzip1q_s32(a32, b32));
                            pair.val[1] = vreinterpretq_u8_s32(vzip2q_s32(a32, b32));
                            vst1q_u8(p, vqtbl2q_u8(pair, idx_lo));
                            vst1_u8(p + 16, vqtbl1_u8(pair.val[1], idx_hi));
                            p += 24;
                        }
                        oob |= vgetq_lane_u64(voob, 0) | vgetq_lane_u64(voob, 1);
                    }
#endif
                    for (; i < count; ++i) {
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
                if (channels == 2) {
                    const int64_t *__restrict c0 = planar[0].data() + start;
                    const int64_t *__restrict c1 = planar[1].data() + start;
                    uint64_t oob = 0ULL;
                    int i = 0;
#if TAK_ARM_NEON && (!defined(__BYTE_ORDER__) || __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
                    if (!takx::simd::simd_disabled()) {
                        uint64x2_t voob = vdupq_n_u64(0ULL);
                        uint64x2_t const voff = vdupq_n_u64(0x80000000ULL);
                        for (; i + 3 < count; i += 4) {
                            int64x2_t const a01 = vld1q_s64(c0 + i + 0);
                            int64x2_t const a23 = vld1q_s64(c0 + i + 2);
                            int64x2_t const b01 = vld1q_s64(c1 + i + 0);
                            int64x2_t const b23 = vld1q_s64(c1 + i + 2);
                            voob = vorrq_u64(voob, vaddq_u64(vreinterpretq_u64_s64(a01), voff));
                            voob = vorrq_u64(voob, vaddq_u64(vreinterpretq_u64_s64(a23), voff));
                            voob = vorrq_u64(voob, vaddq_u64(vreinterpretq_u64_s64(b01), voff));
                            voob = vorrq_u64(voob, vaddq_u64(vreinterpretq_u64_s64(b23), voff));
                            int32x4_t const a32 = vcombine_s32(vmovn_s64(a01), vmovn_s64(a23));
                            int32x4_t const b32 = vcombine_s32(vmovn_s64(b01), vmovn_s64(b23));
                            vst1q_u8(p + 0, vreinterpretq_u8_s32(vzip1q_s32(a32, b32)));
                            vst1q_u8(p + 16, vreinterpretq_u8_s32(vzip2q_s32(a32, b32)));
                            p += 32;
                        }
                        oob |= vgetq_lane_u64(voob, 0) | vgetq_lane_u64(voob, 1);
                    }
#endif
                    for (; i < count; ++i) {
                        int64_t const a = c0[i], b = c1[i];
                        oob |= (static_cast<uint64_t>(a) + 0x80000000ULL) | (static_cast<uint64_t>(b) + 0x80000000ULL);
                        write_u32(p + 0, static_cast<uint32_t>(static_cast<int32_t>(a)));
                        write_u32(p + 4, static_cast<uint32_t>(static_cast<int32_t>(b)));
                        p += 8;
                    }
                    if ((oob & ~0xFFFFFFFFULL) != 0ULL) {
                        throw std::runtime_error("TAK-X: decoded 32-bit sample out of range");
                    }
                } else {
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

        std::vector<uint8_t> encode_pcm_frame(const uint8_t *raw, SampleFormat fmt, int channels, int n_samples,
                                              const TakxConfig &cfg, bool short_search, FrameStats *stats_out) {
            if (fmt == SampleFormat::Float32) {
                std::vector<std::vector<uint32_t>> bits;
                unpack_pcm_float32(raw, channels, n_samples, bits);
                return detail::encode_float32_frame(bits, n_samples, cfg, stats_out);
            }
            if (fmt == SampleFormat::Float64) {
                std::vector<std::vector<uint64_t>> bits;
                unpack_pcm_float64(raw, channels, n_samples, bits);
                return detail::encode_float64_frame(bits, n_samples, cfg, stats_out);
            }
            if (cfg.preset <= 0 && channels == 2 && (fmt == SampleFormat::Int16 || fmt == SampleFormat::Int24) &&
                cfg.decode_complexity_lambda <= 0.0 &&
                (cfg.max_decode_taps == 0 || cfg.max_decode_taps >= detail::kFastFitMaxOrder)) {
                std::vector<uint8_t> frame =
                    detail::encode_fast_stereo_frame(raw, n_samples, fmt == SampleFormat::Int16 ? 2 : 3, stats_out);
                if (!frame.empty()) return frame;
            }
            std::vector<std::vector<int64_t>> planar;
            unpack_pcm_int(raw, fmt, channels, n_samples, planar);
            return detail::search_int_frame(planar, n_samples, cfg, short_search, stats_out);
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
                                      SampleFormat fmt, int channels, uint32_t block_align,
                                      bool split_long_nonstationary, EncoderWorkCounter *work_out) {
            int const limit = std::min(avail_samples, max_frame_samples);
            if (limit <= 1536) return limit;

            constexpr int kSub = 512;
            int const n_blocks = limit / kSub;
            if (n_blocks < 3) return limit;

            auto decode_ch0 = [&](const uint8_t *sp) -> double {
                if (fmt == SampleFormat::Int16) {
                    return static_cast<double>(static_cast<int16_t>(read_u16(sp))) / 32768.0;
                }
                if (fmt == SampleFormat::Int24) {
                    uint32_t u = static_cast<uint32_t>(sp[0]) | (static_cast<uint32_t>(sp[1]) << 8) |
                                 (static_cast<uint32_t>(sp[2]) << 16);
                    if ((u & 0x800000u) != 0u) u |= 0xFF000000u;
                    return static_cast<double>(static_cast<int32_t>(u)) / 8388608.0;
                }
                if (fmt == SampleFormat::Int32) {
                    return static_cast<double>(static_cast<int32_t>(read_u32(sp))) / 2147483648.0;
                }
                if (fmt == SampleFormat::Int8) {
                    return (static_cast<double>(sp[0]) - 128.0) / 128.0;
                }
                if (fmt == SampleFormat::Float32) {
                    float const f = std::bit_cast<float>(read_u32(sp));
                    return std::isfinite(f) ? static_cast<double>(f) : 0.0;
                }
                double const d = std::bit_cast<double>(read_u64(sp));
                return std::isfinite(d) ? d : 0.0;
            };

            auto block_energy = [&](int b) -> double {
                int const s0 = b * kSub;
                double e = 0.0;
                const uint8_t *p = raw_pcm + static_cast<size_t>(s0) * block_align;
                int const step = 4;
                for (int i = 0; i < kSub; i += step) {
                    double const v = decode_ch0(p + static_cast<size_t>(i) * block_align);
                    e += v * v;
                }
                (void)channels;
                return e / (static_cast<double>(kSub) / static_cast<double>(step));
            };

            std::vector<double> energies(static_cast<size_t>(n_blocks));
            double prev_e = block_energy(0);
            energies[0] = prev_e;
            for (int b = 1; b < n_blocks; ++b) {
                double const cur_e = block_energy(b);
                energies[static_cast<size_t>(b)] = cur_e;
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

            if (split_long_nonstationary && limit > 32768 && n_blocks > 64) {
                std::vector<double> r1(static_cast<size_t>(n_blocks), 0.0);
                for (int b = 0; b < n_blocks; ++b) {
                    const uint8_t *p = raw_pcm + static_cast<size_t>(b * kSub) * block_align;
                    double cross = 0.0;
                    double p0 = 0.0;
                    double p1 = 0.0;
                    for (int i = 1; i < kSub; i += 4) {
                        double const x0 = decode_ch0(p + static_cast<size_t>(i - 1) * block_align);
                        double const x1 = decode_ch0(p + static_cast<size_t>(i) * block_align);
                        cross += x0 * x1;
                        p0 += x0 * x0;
                        p1 += x1 * x1;
                    }
                    double const denom = std::sqrt(p0 * p1);
                    r1[static_cast<size_t>(b)] = (denom > 1e-12) ? (cross / denom) : 0.0;
                }

                std::vector<double> e_sorted = energies;
                std::stable_sort(e_sorted.begin(), e_sorted.end());
                double const p90_e = e_sorted[(e_sorted.size() * 9u) / 10u];
                if (p90_e > 1e-5) {
                    std::vector<double> pref_max(static_cast<size_t>(n_blocks));
                    std::vector<double> suff_max(static_cast<size_t>(n_blocks));
                    pref_max[0] = energies[0];
                    for (int b = 1; b < n_blocks; ++b) {
                        pref_max[static_cast<size_t>(b)] =
                            std::max(pref_max[static_cast<size_t>(b) - size_t{1}], energies[static_cast<size_t>(b)]);
                    }
                    suff_max[static_cast<size_t>(n_blocks) - size_t{1}] =
                        energies[static_cast<size_t>(n_blocks) - size_t{1}];
                    for (int b = n_blocks - 2; b >= 0; --b) {
                        suff_max[static_cast<size_t>(b)] =
                            std::max(suff_max[static_cast<size_t>(b) + size_t{1}], energies[static_cast<size_t>(b)]);
                    }

                    int quiet_blocks = 0;
                    for (int b = 0; b < n_blocks; ++b) {
                        if (energies[static_cast<size_t>(b)] < p90_e * 5e-3) ++quiet_blocks;
                    }
                    int valley_b = -1;
                    double min_valley_e = std::numeric_limits<double>::infinity();
                    int const v_hi = std::min(72, n_blocks - 2);
                    for (int b = 24; b <= v_hi; ++b) {
                        double const eb = energies[static_cast<size_t>(b)];
                        if (eb < p90_e * 5e-3 && pref_max[static_cast<size_t>(b) - size_t{1}] > p90_e * 0.1 &&
                            suff_max[static_cast<size_t>(b) + size_t{1}] > p90_e * 0.1) {
                            if (eb < min_valley_e) {
                                min_valley_e = eb;
                                valley_b = b;
                            }
                        }
                    }
                    if (quiet_blocks >= 3 && valley_b >= 24) {
                        return valley_b * kSub;
                    }

                    int switches = 0;
                    for (int b = 1; b < n_blocks; ++b) {
                        size_t const bi = static_cast<size_t>(b);
                        if (energies[bi] > p90_e * 1e-3 && energies[bi - size_t{1}] > p90_e * 1e-3 &&
                            std::abs(r1[bi] - r1[bi - size_t{1}]) > 0.30) {
                            ++switches;
                        }
                    }
                    if (switches >= 7) {
                        int split_b = 64;
                        double min_split_e = std::numeric_limits<double>::infinity();
                        int const s_hi = std::min(64, n_blocks - 1);
                        for (int b = 40; b <= s_hi; ++b) {
                            if (energies[static_cast<size_t>(b)] < min_split_e) {
                                min_split_e = energies[static_cast<size_t>(b)];
                                split_b = b;
                            }
                        }
                        return split_b * kSub;
                    }
                }

                if (fmt != SampleFormat::Float32 && fmt != SampleFormat::Float64 && channels >= 1 && channels <= 2) {
                    int const mid = (limit / 2) & ~511;
                    if (mid >= 16384 && limit - mid >= 16384) {
                        takx::detail::ScopedEncWork ws(work_out);
                        std::vector<std::vector<int64_t>> planar;
                        unpack_pcm_int(raw_pcm, fmt, channels, limit, planar);
                        auto est_window = [&](int start, int len) -> double {
                            if (channels == 1) {
                                return takx::detail::quick_channel_cost(planar[0].data() + start, len);
                            }
                            const int64_t *Lp = planar[0].data() + start;
                            const int64_t *Rp = planar[1].data() + start;
                            double const cL = takx::detail::quick_channel_cost(Lp, len);
                            double const cR = takx::detail::quick_channel_cost(Rp, len);
                            std::vector<int64_t> M(static_cast<size_t>(len));
                            std::vector<int64_t> S(static_cast<size_t>(len));
                            for (int i = 0; i < len; ++i) {
                                int64_t const s = Lp[i] - Rp[i];
                                S[static_cast<size_t>(i)] = s;
                                M[static_cast<size_t>(i)] = Rp[i] + (s >> 1);
                            }
                            double const cM = takx::detail::quick_channel_cost(M.data(), len);
                            double const cS = takx::detail::quick_channel_cost(S.data(), len);
                            return std::min(cL + cR, cM + cS);
                        };
                        double const whole_bits = est_window(0, limit);
                        double const split_bits = est_window(0, mid) + est_window(mid, limit - mid);
                        if (split_bits + 1800.0 * static_cast<double>(channels) < whole_bits) {
                            return mid;
                        }
                    }
                }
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

    } // namespace codec_detail

    using namespace codec_detail;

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
            std::vector<uint8_t> payload;
            uint8_t crc_b[4]{};
            if (!read_chunk_payload(takx_in, plen, payload) || !read_exact(takx_in, crc_b, 4u)) {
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
                uint64_t const last = static_cast<uint64_t>(fsize) - kFooterSize;
                uint64_t const footer_at =
                    find_stream_footer(read_at_from(takx_in), static_cast<uint64_t>(fsize)).value_or(last);
                takx_in.clear();
                takx_in.seekg(static_cast<std::streamoff>(footer_at), std::ios::beg);
                std::array<uint8_t, kFooterSize> f{};
                if (read_exact(takx_in, f.data(), f.size())) {
                    parse_footer_bytes(f, info);
                    info.trailing_bytes = last - footer_at;
                    if (info.has_seek_table && info.seek_table_offset >= kHeaderSize &&
                        static_cast<uint64_t>(fsize) >= 13ULL &&
                        info.seek_table_offset < static_cast<uint64_t>(fsize) - 13ULL) {
                        takx_in.seekg(static_cast<std::streamoff>(info.seek_table_offset), std::ios::beg);
                        uint8_t chdr[9]{};
                        if (read_exact(takx_in, chdr, 9u) && chdr[0] == kChunkSeekTable) {
                            uint64_t const plen = read_u64(chdr + 1u);
                            if (plen <= kMaxFrameChunkBytes) {
                                std::vector<uint8_t> buf;
                                uint8_t crc_b[4]{};
                                if (read_chunk_payload(takx_in, plen, buf) && read_exact(takx_in, crc_b, 4u)) {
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

} // namespace takx
