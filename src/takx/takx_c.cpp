// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/takx.h"

#include "takx/byte_reader.hpp"
#include "takx/md5.hpp"
#include "takx/takx_codec.hpp"
#include "takx/version.hpp"
#include "takx/worker_pool.hpp"
#include "takx_codec_internal.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <deque>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

    using namespace takx;
    using namespace takx::codec_detail;

    constexpr size_t kReadGrowChunk = size_t{1} << 20;

    bool to_sample_format(takx_sample_format fmt, SampleFormat &out) noexcept {
        switch (fmt) {
        case TAKX_SAMPLE_INT8:
            out = SampleFormat::Int8;
            return true;
        case TAKX_SAMPLE_INT16:
            out = SampleFormat::Int16;
            return true;
        case TAKX_SAMPLE_INT24:
            out = SampleFormat::Int24;
            return true;
        case TAKX_SAMPLE_INT32:
            out = SampleFormat::Int32;
            return true;
        case TAKX_SAMPLE_FLOAT32:
            out = SampleFormat::Float32;
            return true;
        case TAKX_SAMPLE_FLOAT64:
            out = SampleFormat::Float64;
            return true;
        }
        return false;
    }

    takx_status classify_exception(const std::exception &ex) noexcept {
        const char *msg = ex.what();
        if (msg == nullptr) return TAKX_ERR_INTERNAL;
        if (std::strstr(msg, "CRC") != nullptr || std::strstr(msg, "MD5") != nullptr ||
            std::strstr(msg, "corrupt") != nullptr || std::strstr(msg, "mismatch") != nullptr) {
            return TAKX_ERR_CORRUPT;
        }
        if (std::strstr(msg, "unsupported") != nullptr) {
            return TAKX_ERR_UNSUPPORTED;
        }
        if (std::strstr(msg, "invalid") != nullptr || std::strstr(msg, "malformed") != nullptr ||
            std::strstr(msg, "truncated") != nullptr || std::strstr(msg, "magic") != nullptr ||
            std::strstr(msg, "unknown") != nullptr || std::strstr(msg, "exceeds") != nullptr) {
            return TAKX_ERR_FORMAT;
        }
        if (std::strstr(msg, "range") != nullptr) {
            return TAKX_ERR_OUT_OF_RANGE;
        }
        return TAKX_ERR_INTERNAL;
    }

    enum class ReadResult : uint8_t { Ok, Eof, IoError };

    ReadResult cb_read_exact(const takx_decoder_callbacks &cb, uint8_t *dst, size_t n) noexcept {
        size_t got_total = 0;
        while (got_total < n) {
            int64_t const r = cb.read(cb.user_data, dst + got_total, n - got_total);
            if (r < 0) return ReadResult::IoError;
            if (r == 0) return ReadResult::Eof;
            auto const got = static_cast<uint64_t>(r);
            if (got > static_cast<uint64_t>(n - got_total)) return ReadResult::IoError;
            got_total += static_cast<size_t>(got);
        }
        return ReadResult::Ok;
    }

    ReadResult cb_read_payload(const takx_decoder_callbacks &cb, uint64_t plen, std::vector<uint8_t> &out) {
        out.clear();
        if (plen == 0u) return ReadResult::Ok;
        if (plen > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) return ReadResult::IoError;
        uint64_t remaining = plen;
        while (remaining > 0u) {
            size_t const step = static_cast<size_t>(std::min<uint64_t>(remaining, kReadGrowChunk));
            size_t const off = out.size();
            out.resize(off + step);
            ReadResult const rr = cb_read_exact(cb, out.data() + off, step);
            if (rr != ReadResult::Ok) return rr;
            remaining -= step;
        }
        return ReadResult::Ok;
    }

    // Reads the input to its end and counts the bytes.
    ReadResult cb_count_rest(const takx_decoder_callbacks &cb, uint64_t &count) {
        std::vector<uint8_t> buf(65536u);
        count = 0u;
        while (true) {
            int64_t const r = cb.read(cb.user_data, buf.data(), buf.size());
            if (r < 0 || static_cast<uint64_t>(r) > buf.size()) return ReadResult::IoError;
            if (r == 0) return ReadResult::Ok;
            count += static_cast<uint64_t>(r);
        }
    }

    bool cb_write_all(const takx_encoder_callbacks &cb, const uint8_t *src, size_t n) noexcept {
        size_t sent = 0;
        while (sent < n) {
            int64_t const w = cb.write(cb.user_data, src + sent, n - sent);
            if (w <= 0) return false;
            auto const wrote = static_cast<uint64_t>(w);
            if (wrote > static_cast<uint64_t>(n - sent)) return false;
            sent += static_cast<size_t>(wrote);
        }
        return true;
    }

    takx_status cb_write_chunk(const takx_encoder_callbacks &cb, uint8_t type, std::span<const uint8_t> payload,
                               uint64_t &bytes_written) noexcept {
        uint64_t const max_allowed = (type == kChunkWaveMeta) ? kMaxMetaChunkBytes : kMaxFrameChunkBytes;
        if (static_cast<uint64_t>(payload.size()) > max_allowed) return TAKX_ERR_OUT_OF_RANGE;
        std::array<uint8_t, 9> hdr{};
        hdr[0] = type;
        write_u64(hdr.data() + 1u, static_cast<uint64_t>(payload.size()));
        uint32_t const crc = detail::crc32_chunk(type, static_cast<uint64_t>(payload.size()), payload.data());
        std::array<uint8_t, 4> crc_le{};
        write_u32(crc_le.data(), crc);
        if (!cb_write_all(cb, hdr.data(), hdr.size())) return TAKX_ERR_IO;
        if (!payload.empty() && !cb_write_all(cb, payload.data(), payload.size())) return TAKX_ERR_IO;
        if (!cb_write_all(cb, crc_le.data(), crc_le.size())) return TAKX_ERR_IO;
        bytes_written += 9ULL + static_cast<uint64_t>(payload.size()) + 4ULL;
        return TAKX_OK;
    }

    void validate_wave_meta(std::span<const uint8_t> payload) {
        if (payload.size() < 16u) throw std::runtime_error("TAK-X: truncated WaveMeta header");
        ByteReader wm(payload);
        uint64_t const hlen = wm.read_u64_le("TAK-X: truncated WaveMeta header");
        uint64_t const tlen = wm.read_u64_le("TAK-X: truncated WaveMeta header");
        if (hlen > wm.remaining() || tlen != wm.remaining() - hlen) {
            throw std::runtime_error("TAK-X: malformed WaveMeta sizes");
        }
    }

    bool is_valid_sized_tag(const takx_tag_sized &tag) noexcept {
        return tag.key != nullptr && tag.key_len > 0u && (tag.value != nullptr || tag.value_len == 0u);
    }

    std::string sized_tag_key(const takx_tag_sized &tag) {
        return std::string(tag.key, tag.key_len);
    }

    std::string sized_tag_value(const takx_tag_sized &tag) {
        return (tag.value_len == 0u) ? std::string() : std::string(tag.value); // as before: up to the first NUL
    }

    // The body of takx_rewrite_tags() and takx_rewrite_tags_sized().
    // tools/check_tag_rewriter_fuzz_cov.py finds it by the start of its name.
    takx_status takx_rewrite_tags_map(const takx_decoder_callbacks &in_cb, const takx_encoder_callbacks &out_cb,
                                      const std::map<std::string, std::string> &new_tags) {
        std::vector<uint8_t> tags_payload;
        if (!new_tags.empty()) {
            tags_payload = serialize_tags_payload(new_tags);
            if (static_cast<uint64_t>(tags_payload.size()) > kMaxFrameChunkBytes) {
                return TAKX_ERR_OUT_OF_RANGE;
            }
        }

        std::array<uint8_t, kHeaderSize> hdr_in{};
        ReadResult const hrr = cb_read_exact(in_cb, hdr_in.data(), hdr_in.size());
        if (hrr == ReadResult::IoError) return TAKX_ERR_IO;
        if (hrr == ReadResult::Eof) return TAKX_ERR_FORMAT;

        TakxStreamInfo hdr_info = parse_header(hdr_in);
        bool const had_seek_table = (hdr_info.flags & kFlagHasSeekTable) != 0u;
        if (!tags_payload.empty()) {
            hdr_info.flags |= kFlagHasTags;
        } else {
            hdr_info.flags &= static_cast<uint8_t>(~kFlagHasTags);
        }

        auto const hdr_out = serialize_header(hdr_info);
        if (!cb_write_all(out_cb, hdr_out.data(), hdr_out.size())) return TAKX_ERR_IO;
        uint64_t bytes_written = hdr_out.size();

        bool tags_emitted = tags_payload.empty();
        bool saw_audio = false;
        std::vector<SeekEntry> seek_entries;
        std::vector<uint8_t> payload;

        auto flush_tags = [&]() -> takx_status {
            if (tags_emitted) return TAKX_OK;
            tags_emitted = true;
            return cb_write_chunk(out_cb, kChunkTags, tags_payload, bytes_written);
        };

        for (;;) {
            uint8_t type = 0u;
            ReadResult const trr = cb_read_exact(in_cb, &type, 1u);
            if (trr == ReadResult::IoError) return TAKX_ERR_IO;
            if (trr == ReadResult::Eof) return TAKX_ERR_FORMAT;

            if (type == kChunkFooter) {
                std::array<uint8_t, kFooterSize> foot_in{};
                foot_in[0] = kChunkFooter;
                ReadResult const frr = cb_read_exact(in_cb, foot_in.data() + 1u, foot_in.size() - 1u);
                if (frr == ReadResult::IoError) return TAKX_ERR_IO;
                if (frr == ReadResult::Eof) return TAKX_ERR_FORMAT;

                TakxStreamInfo foot_info = hdr_info;
                parse_footer_bytes(foot_in, foot_info);

                uint64_t trailing = 0u;
                if (cb_count_rest(in_cb, trailing) == ReadResult::IoError) return TAKX_ERR_IO;
                if (trailing > 0u) return TAKX_ERR_FORMAT; // the output would silently lack it

                takx_status st = flush_tags();
                if (st != TAKX_OK) return st;

                uint64_t seek_table_offset = 0u;
                if (had_seek_table) {
                    // The audio-frame loop enforces seek_entries.size() <= kMaxSeekTableEntries.
                    seek_table_offset = bytes_written;
                    auto const st_payload = serialize_seek_table_payload(seek_entries);
                    st = cb_write_chunk(out_cb, kChunkSeekTable, st_payload, bytes_written);
                    if (st != TAKX_OK) return st;
                }

                std::array<uint8_t, kFooterSize> foot_out = foot_in;
                write_u64(foot_out.data() + 17u, seek_table_offset);
                uint32_t const fcrc = detail::crc32_ieee(foot_out.data(), 41u);
                write_u32(foot_out.data() + 41u, fcrc);
                if (!cb_write_all(out_cb, foot_out.data(), foot_out.size())) return TAKX_ERR_IO;
                return TAKX_OK;
            }

            uint8_t raw_hdr[9]{};
            raw_hdr[0] = type;
            ReadResult const lrr = cb_read_exact(in_cb, raw_hdr + 1u, 8u);
            if (lrr == ReadResult::IoError) return TAKX_ERR_IO;
            if (lrr == ReadResult::Eof) return TAKX_ERR_FORMAT;

            uint64_t const plen = read_u64(raw_hdr + 1u);
            uint64_t const max_allowed = (type == kChunkWaveMeta) ? kMaxMetaChunkBytes : kMaxFrameChunkBytes;
            if (plen > max_allowed) return TAKX_ERR_FORMAT;

            ReadResult const prr = cb_read_payload(in_cb, plen, payload);
            if (prr == ReadResult::IoError) return TAKX_ERR_IO;
            if (prr == ReadResult::Eof) return TAKX_ERR_FORMAT;

            uint8_t crc_b[4]{};
            ReadResult const crr = cb_read_exact(in_cb, crc_b, 4u);
            if (crr == ReadResult::IoError) return TAKX_ERR_IO;
            if (crr == ReadResult::Eof) return TAKX_ERR_FORMAT;

            if (detail::crc32_chunk(type, plen, payload.data()) != read_u32(crc_b)) {
                return TAKX_ERR_CORRUPT;
            }

            if (type == kChunkTags || type == kChunkSeekTable) {
                continue;
            }
            if (type == kChunkWaveMeta) {
                validate_wave_meta(payload);
                if (!cb_write_all(out_cb, raw_hdr, sizeof(raw_hdr)) ||
                    !cb_write_all(out_cb, payload.data(), payload.size()) ||
                    !cb_write_all(out_cb, crc_b, sizeof(crc_b))) {
                    return TAKX_ERR_IO;
                }
                bytes_written += 9ULL + plen + 4ULL;
                if (!saw_audio) {
                    takx_status const st = flush_tags();
                    if (st != TAKX_OK) return st;
                }
                continue;
            }
            if (type == kChunkAudioFrame) {
                if (plen < 12ULL) return TAKX_ERR_FORMAT;
                uint64_t const f_start = read_u64(payload.data());
                uint32_t const f_n = read_u32(payload.data() + 8u);
                if (f_n < 1u || f_n > kMaxFrameSamples) return TAKX_ERR_FORMAT;
                takx_status const st = flush_tags();
                if (st != TAKX_OK) return st;
                saw_audio = true;
                if (had_seek_table) {
                    if (seek_entries.size() >= static_cast<size_t>(kMaxSeekTableEntries)) {
                        return TAKX_ERR_OUT_OF_RANGE;
                    }
                    SeekEntry se;
                    se.start_sample = f_start;
                    se.file_offset = bytes_written;
                    se.n_samples = f_n;
                    seek_entries.push_back(se);
                }
                // Copy raw audio frame header, payload, and CRC-32 verbatim without touching audio bytes.
                if (!cb_write_all(out_cb, raw_hdr, sizeof(raw_hdr)) ||
                    !cb_write_all(out_cb, payload.data(), payload.size()) ||
                    !cb_write_all(out_cb, crc_b, sizeof(crc_b))) {
                    return TAKX_ERR_IO;
                }
                bytes_written += 9ULL + plen + 4ULL;
                continue;
            }
            return TAKX_ERR_FORMAT;
        }
    }
} // namespace

struct takx_decoder {
    takx_decoder_callbacks cb{};
    bool verify_md5 = true;
    bool seekable = false;
    bool has_footer = false;
    uint64_t file_size = 0;
    uint64_t trailing_bytes = 0;
    uint64_t first_audio_offset = kHeaderSize;
    uint64_t total_known_samples = 0;
    bool total_samples_known = false;
    TakxStreamInfo info{};
    uint32_t bytes_per_frame = 0;
    std::vector<std::pair<std::string, std::string>> tag_list;

    bool has_peeked_type = false;
    uint8_t peeked_type = 0;
    bool eof = false;
    bool saw_footer = false;
    bool md5_active = true;
    bool sequential_from_start = true;
    takx::Md5 md5_ctx;
    uint64_t current_sample = 0;
    uint64_t expected_next_sample = 0;
    uint64_t decoded_frames = 0;
    bool track_frame_continuity = true;

    std::vector<uint8_t> frame_pcm;
    uint64_t frame_start_sample = 0;
    uint32_t frame_sample_count = 0;
    uint32_t frame_cursor = 0;

    std::vector<std::vector<int64_t>> scratch_int;
    std::vector<std::vector<uint32_t>> scratch_f32;
    std::vector<std::vector<uint64_t>> scratch_f64;

    void rebuild_tag_list() {
        tag_list.clear();
        tag_list.reserve(info.tags.size());
        for (const auto &kv : info.tags) {
            tag_list.emplace_back(kv.first, kv.second);
        }
    }

    ReadResult read_chunk_type(uint8_t &type_out) noexcept {
        if (has_peeked_type) {
            type_out = peeked_type;
            has_peeked_type = false;
            return ReadResult::Ok;
        }
        return cb_read_exact(cb, &type_out, 1u);
    }

    takx_status read_and_check_footer() {
        std::array<uint8_t, kFooterSize> fbytes{};
        fbytes[0] = kChunkFooter;
        ReadResult const rr = cb_read_exact(cb, fbytes.data() + 1u, kFooterSize - 1u);
        if (rr == ReadResult::IoError) return TAKX_ERR_IO;
        if (rr == ReadResult::Eof) return TAKX_ERR_FORMAT;
        parse_footer_bytes(fbytes, info);
        saw_footer = true;
        has_footer = true;
        total_known_samples = info.total_samples;
        total_samples_known = true;
        if (sequential_from_start) {
            if (expected_next_sample != info.total_samples || decoded_frames != info.total_frames) {
                return TAKX_ERR_CORRUPT;
            }
            if (md5_active && verify_md5 && info.has_md5) {
                md5_ctx.finalize();
                if (md5_ctx.digest() != info.md5) return TAKX_ERR_CORRUPT;
            }
        }
        md5_active = false;
        eof = true;
        return TAKX_OK;
    }

    takx_status decode_next_frame(bool skip_payload_decode, uint64_t seek_target) {
        frame_pcm.clear();
        frame_sample_count = 0;
        frame_cursor = 0;

        while (true) {
            uint8_t type = 0;
            ReadResult const tr = read_chunk_type(type);
            if (tr == ReadResult::IoError) return TAKX_ERR_IO;
            if (tr == ReadResult::Eof) {
                if (!saw_footer) return TAKX_ERR_FORMAT;
                eof = true;
                return TAKX_OK;
            }
            if (type == kChunkFooter) {
                return read_and_check_footer();
            }

            uint8_t len_b[8]{};
            ReadResult const lr = cb_read_exact(cb, len_b, 8u);
            if (lr == ReadResult::IoError) return TAKX_ERR_IO;
            if (lr == ReadResult::Eof) return TAKX_ERR_FORMAT;
            uint64_t const plen = read_u64(len_b);
            uint64_t const max_allowed = (type == kChunkWaveMeta) ? kMaxMetaChunkBytes : kMaxFrameChunkBytes;
            if (plen > max_allowed) return TAKX_ERR_FORMAT;

            // Fast-skip audio frame payloads while linearly scanning to a seek target on seekable streams.
            if (skip_payload_decode && type == kChunkAudioFrame && seekable && plen >= 12ULL) {
                uint8_t fhdr[12]{};
                ReadResult const fr = cb_read_exact(cb, fhdr, 12u);
                if (fr == ReadResult::IoError) return TAKX_ERR_IO;
                if (fr == ReadResult::Eof) return TAKX_ERR_FORMAT;
                uint64_t const f_start = read_u64(fhdr);
                uint32_t const f_n = read_u32(fhdr + 8u);
                if (f_n < 1u || f_n > kMaxFrameSamples) return TAKX_ERR_FORMAT;
                if (f_start <= std::numeric_limits<uint64_t>::max() - static_cast<uint64_t>(f_n) &&
                    f_start + static_cast<uint64_t>(f_n) <= seek_target) {
                    uint64_t const skip_bytes = (plen - 12ULL) + 4ULL;
                    if (skip_bytes > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) return TAKX_ERR_IO;
                    if (cb.seek(cb.user_data, static_cast<int64_t>(skip_bytes), TAKX_SEEK_CUR) < 0) return TAKX_ERR_IO;
                    expected_next_sample = f_start + static_cast<uint64_t>(f_n);
                    continue;
                }
                std::vector<uint8_t> rest;
                ReadResult const br = cb_read_payload(cb, plen - 12ULL, rest);
                if (br == ReadResult::IoError) return TAKX_ERR_IO;
                if (br == ReadResult::Eof) return TAKX_ERR_FORMAT;
                uint8_t crc_b[4]{};
                ReadResult const cr = cb_read_exact(cb, crc_b, 4u);
                if (cr == ReadResult::IoError) return TAKX_ERR_IO;
                if (cr == ReadResult::Eof) return TAKX_ERR_FORMAT;
                std::vector<uint8_t> payload(static_cast<size_t>(plen));
                std::memcpy(payload.data(), fhdr, 12u);
                if (!rest.empty()) std::memcpy(payload.data() + 12u, rest.data(), rest.size());
                if (detail::crc32_chunk(kChunkAudioFrame, plen, payload.data()) != read_u32(crc_b)) {
                    return TAKX_ERR_CORRUPT;
                }
                return unpack_audio_frame(f_start, f_n, std::span<const uint8_t>(payload).subspan(12u));
            }

            std::vector<uint8_t> payload;
            ReadResult const br = cb_read_payload(cb, plen, payload);
            if (br == ReadResult::IoError) return TAKX_ERR_IO;
            if (br == ReadResult::Eof) return TAKX_ERR_FORMAT;
            uint8_t crc_b[4]{};
            ReadResult const cr = cb_read_exact(cb, crc_b, 4u);
            if (cr == ReadResult::IoError) return TAKX_ERR_IO;
            if (cr == ReadResult::Eof) return TAKX_ERR_FORMAT;
            if (detail::crc32_chunk(type, plen, payload.data()) != read_u32(crc_b)) return TAKX_ERR_CORRUPT;

            if (type != kChunkAudioFrame) {
                if (type == kChunkWaveMeta) {
                    validate_wave_meta(payload);
                } else if (type == kChunkTags) {
                    parse_tags_payload(payload, info.tags);
                    rebuild_tag_list();
                } else if (type == kChunkSeekTable) {
                    parse_seek_table_payload(payload, info.seek_table);
                } else {
                    return TAKX_ERR_FORMAT;
                }
                continue;
            }

            if (plen < 12ULL) return TAKX_ERR_FORMAT;
            uint64_t const f_start = read_u64(payload.data());
            uint32_t const f_n = read_u32(payload.data() + 8u);
            if (f_n < 1u || f_n > kMaxFrameSamples) return TAKX_ERR_FORMAT;
            if (track_frame_continuity && f_start != expected_next_sample) return TAKX_ERR_CORRUPT;
            if (skip_payload_decode && f_start <= std::numeric_limits<uint64_t>::max() - static_cast<uint64_t>(f_n) &&
                f_start + static_cast<uint64_t>(f_n) <= seek_target) {
                expected_next_sample = f_start + static_cast<uint64_t>(f_n);
                continue;
            }
            return unpack_audio_frame(f_start, f_n, std::span<const uint8_t>(payload).subspan(12u));
        }
    }

    takx_status unpack_audio_frame(uint64_t f_start, uint32_t f_n, std::span<const uint8_t> encoded) {
        int const ch = static_cast<int>(info.channels);
        int const n = static_cast<int>(f_n);
        if (info.format == SampleFormat::Float32) {
            detail::decode_float32_frame(encoded, ch, n, scratch_f32);
            pack_pcm_float32(scratch_f32, ch, 0, n, frame_pcm);
        } else if (info.format == SampleFormat::Float64) {
            detail::decode_float64_frame(encoded, ch, n, scratch_f64);
            pack_pcm_float64(scratch_f64, ch, 0, n, frame_pcm);
        } else {
            detail::decode_int_frame(encoded, ch, n, scratch_int);
            pack_pcm_int(scratch_int, info.format, ch, 0, n, frame_pcm);
        }
        frame_start_sample = f_start;
        frame_sample_count = f_n;
        frame_cursor = 0;
        expected_next_sample = f_start + static_cast<uint64_t>(f_n);
        decoded_frames++;
        if (md5_active && verify_md5 && info.has_md5) {
            md5_ctx.update(frame_pcm.data(), frame_pcm.size());
        }
        return TAKX_OK;
    }
};

struct takx_encoder {
    takx_encoder_callbacks cb{};
    TakxConfig cfg{};
    TakxStreamInfo hdr_info{};
    uint32_t bytes_per_frame = 0;
    uint64_t declared_total_samples = 0;
    int base_frame_samples = 16384;
    int num_threads = 1;
    std::vector<uint8_t> wave_head;
    std::vector<uint8_t> wave_tail;
    std::map<std::string, std::string> tags;

    bool header_written = false;
    bool finished = false;
    bool failed = false;
    uint64_t bytes_written = 0;
    uint64_t samples_dispatched = 0;
    uint64_t total_frames = 0;
    takx::Md5 md5_ctx;
    std::vector<SeekEntry> seek_entries;
    std::vector<uint8_t> pending_pcm;
    std::unique_ptr<takx::WorkerPool> pool;
    std::deque<std::future<EncodedFrameJobResult>> in_flight;
    size_t max_in_flight = 1;

    takx_status emit_header_if_needed() {
        if (header_written) return TAKX_OK;
        std::vector<uint8_t> tags_payload;
        if (!tags.empty()) {
            tags_payload = serialize_tags_payload(tags);
        }
        bool const write_wave_meta = !wave_head.empty();
        hdr_info.flags = 0u;
        if (write_wave_meta) hdr_info.flags |= kFlagHasWaveMeta | kFlagExactFile;
        if (cfg.write_seek_table) hdr_info.flags |= kFlagHasSeekTable;
        if (cfg.write_md5) hdr_info.flags |= kFlagHasMd5;
        if (!tags_payload.empty()) hdr_info.flags |= kFlagHasTags;
        hdr_info.total_samples = declared_total_samples;

        auto const hdr_bytes = serialize_header(hdr_info);
        if (!cb_write_all(cb, hdr_bytes.data(), hdr_bytes.size())) return TAKX_ERR_IO;
        bytes_written += hdr_bytes.size();

        if (write_wave_meta) {
            std::vector<uint8_t> meta;
            meta.reserve(16u + wave_head.size() + wave_tail.size());
            rans::push_u64_le(meta, static_cast<uint64_t>(wave_head.size()));
            rans::push_u64_le(meta, static_cast<uint64_t>(wave_tail.size()));
            meta.insert(meta.end(), wave_head.begin(), wave_head.end());
            meta.insert(meta.end(), wave_tail.begin(), wave_tail.end());
            takx_status const st = cb_write_chunk(cb, kChunkWaveMeta, meta, bytes_written);
            if (st != TAKX_OK) return st;
        }
        if (!tags_payload.empty()) {
            takx_status const st = cb_write_chunk(cb, kChunkTags, tags_payload, bytes_written);
            if (st != TAKX_OK) return st;
        }
        header_written = true;
        return TAKX_OK;
    }

    takx_status drain_one() {
        EncodedFrameJobResult res = in_flight.front().get();
        in_flight.pop_front();
        SeekEntry se;
        se.start_sample = res.start_sample;
        se.file_offset = bytes_written;
        se.n_samples = res.n_samples;
        seek_entries.push_back(se);
        takx_status const st = cb_write_chunk(cb, kChunkAudioFrame, res.chunk_payload, bytes_written);
        if (st != TAKX_OK) return st;
        total_frames++;
        return TAKX_OK;
    }

    takx_status dispatch_frames(bool flush_all) {
        int const preset = std::clamp(cfg.preset, 0, 4);
        while (true) {
            size_t const avail_sz = pending_pcm.size() / bytes_per_frame;
            if (avail_sz == 0u) break;
            if (!flush_all && avail_sz < static_cast<size_t>(base_frame_samples)) break;

            int const avail_samples =
                static_cast<int>(std::min<size_t>(avail_sz, static_cast<size_t>(base_frame_samples)));
            int frame_n = avail_samples;
            if (cfg.enable_adaptive_frames && preset >= 1 && avail_samples >= 2048) {
                bool const split_long_nonstationary =
                    (preset >= 4 && cfg.max_compression && base_frame_samples > 32768);
                frame_n =
                    choose_adaptive_frame_len(pending_pcm.data(), avail_samples, base_frame_samples, hdr_info.format,
                                              hdr_info.channels, bytes_per_frame, split_long_nonstationary, nullptr);
            }

            size_t const frame_bytes = static_cast<size_t>(frame_n) * bytes_per_frame;
            std::vector<uint8_t> raw(pending_pcm.begin(),
                                     pending_pcm.begin() + static_cast<std::ptrdiff_t>(frame_bytes));
            pending_pcm.erase(pending_pcm.begin(), pending_pcm.begin() + static_cast<std::ptrdiff_t>(frame_bytes));
            if (cfg.write_md5) {
                md5_ctx.update(raw.data(), raw.size());
            }

            uint64_t const start_s = samples_dispatched;
            samples_dispatched += static_cast<uint64_t>(frame_n);

            // `cfg` is not copied: MSVC ends the program when a capture that follows a moved vector throws.
            auto job_fn = [chunk = std::move(raw), fmt = hdr_info.format, ch = hdr_info.channels, n = frame_n, start_s,
                           &c = cfg]() -> EncodedFrameJobResult {
                EncodedFrameJobResult job;
                job.start_sample = start_s;
                job.n_samples = static_cast<uint32_t>(n);
                std::vector<uint8_t> encoded;
                if (fmt == SampleFormat::Float32) {
                    std::vector<std::vector<uint32_t>> bits;
                    unpack_pcm_float32(chunk.data(), ch, n, bits);
                    encoded = detail::encode_float32_frame(bits, n, c, &job.stats);
                } else if (fmt == SampleFormat::Float64) {
                    std::vector<std::vector<uint64_t>> bits;
                    unpack_pcm_float64(chunk.data(), ch, n, bits);
                    encoded = detail::encode_float64_frame(bits, n, c, &job.stats);
                } else {
                    std::vector<std::vector<int64_t>> planar;
                    unpack_pcm_int(chunk.data(), fmt, ch, n, planar);
                    encoded = detail::encode_int_frame(planar, n, c, &job.stats);
                }
                job.chunk_payload.reserve(12u + encoded.size());
                rans::push_u64_le(job.chunk_payload, start_s);
                rans::push_u32_le(job.chunk_payload, static_cast<uint32_t>(n));
                job.chunk_payload.insert(job.chunk_payload.end(), encoded.begin(), encoded.end());
                return job;
            };

            if (pool != nullptr) {
                in_flight.push_back(pool->submit(std::move(job_fn)));
                while (in_flight.size() >= max_in_flight) {
                    takx_status const st = drain_one();
                    if (st != TAKX_OK) return st;
                }
            } else {
                std::promise<EncodedFrameJobResult> prom;
                prom.set_value(job_fn());
                in_flight.push_back(prom.get_future());
                takx_status const st = drain_one();
                if (st != TAKX_OK) return st;
            }
        }
        return TAKX_OK;
    }

    ~takx_encoder() {
        // Wait for any in-flight tasks before destroying the worker pool.
        for (auto &f : in_flight) {
            try {
                if (f.valid()) f.wait();
            } catch (...) {
                failed = true;
            }
        }
    }
};

extern "C" {

TAKX_API uint32_t takx_c_api_version() {
    return TAKX_C_API_VERSION;
}

TAKX_API const char *takx_library_version_string() {
    return TAKX_VERSION_STRING;
}

TAKX_API const char *takx_status_string(takx_status status) {
    switch (status) {
    case TAKX_OK:
        return "ok";
    case TAKX_ERR_INVALID_ARG:
        return "invalid argument";
    case TAKX_ERR_IO:
        return "I/O error";
    case TAKX_ERR_FORMAT:
        return "invalid or truncated TAK-X stream";
    case TAKX_ERR_CORRUPT:
        return "CRC or MD5 verification failed";
    case TAKX_ERR_UNSUPPORTED:
        return "unsupported TAK-X stream feature";
    case TAKX_ERR_NO_MEMORY:
        return "out of memory";
    case TAKX_ERR_OUT_OF_RANGE:
        return "value or index out of range";
    case TAKX_ERR_STATE:
        return "invalid operation for current handle state";
    case TAKX_ERR_INTERNAL:
        return "internal error";
    }
    return "unknown status";
}

TAKX_API uint32_t takx_sample_format_bits(takx_sample_format fmt) {
    SampleFormat sf = SampleFormat::Int16;
    if (!to_sample_format(fmt, sf)) return 0u;
    return static_cast<uint32_t>(format_bits_per_sample(sf));
}

TAKX_API void takx_decoder_options_init(takx_decoder_options *opts) {
    if (opts == nullptr) return;
    std::memset(opts, 0, sizeof(*opts));
    opts->struct_size = static_cast<uint32_t>(sizeof(*opts));
    opts->verify_md5 = 1;
}

TAKX_API takx_status takx_decoder_open(const takx_decoder_callbacks *cb, const takx_decoder_options *opts,
                                       takx_decoder **out_dec) {
    if (out_dec == nullptr) return TAKX_ERR_INVALID_ARG;
    *out_dec = nullptr;
    if (cb == nullptr || cb->read == nullptr) return TAKX_ERR_INVALID_ARG;
    if (opts != nullptr && opts->struct_size != 0u && opts->struct_size != sizeof(*opts)) {
        return TAKX_ERR_INVALID_ARG;
    }

    try {
        auto dec = std::make_unique<takx_decoder>();
        dec->cb = *cb;
        dec->verify_md5 = (opts == nullptr) ? true : (opts->verify_md5 != 0);

        std::array<uint8_t, kHeaderSize> hdr{};
        ReadResult const hr = cb_read_exact(dec->cb, hdr.data(), hdr.size());
        if (hr == ReadResult::IoError) return TAKX_ERR_IO;
        if (hr == ReadResult::Eof) return TAKX_ERR_FORMAT;
        dec->info = parse_header(hdr);
        dec->bytes_per_frame =
            static_cast<uint32_t>(dec->info.channels) * static_cast<uint32_t>(dec->info.bits_per_sample / 8u);
        if (dec->info.total_samples > 0u) {
            dec->total_known_samples = dec->info.total_samples;
            dec->total_samples_known = true;
        }

        if (dec->cb.seek != nullptr) {
            int64_t const end_pos = dec->cb.seek(dec->cb.user_data, 0, TAKX_SEEK_END);
            if (end_pos >= static_cast<int64_t>(kHeaderSize)) {
                dec->seekable = true;
                dec->file_size = static_cast<uint64_t>(end_pos);
                if (dec->file_size >= static_cast<uint64_t>(kHeaderSize + kFooterSize)) {
                    auto const read_at = [&dec](uint64_t offset, uint8_t *dst, size_t n) {
                        auto const pos = static_cast<int64_t>(offset);
                        return dec->cb.seek(dec->cb.user_data, pos, TAKX_SEEK_SET) == pos &&
                               cb_read_exact(dec->cb, dst, n) == ReadResult::Ok;
                    };
                    uint64_t const last = dec->file_size - kFooterSize;
                    int64_t const foff =
                        static_cast<int64_t>(find_stream_footer(read_at, dec->file_size).value_or(last));
                    if (dec->cb.seek(dec->cb.user_data, foff, TAKX_SEEK_SET) == foff) {
                        std::array<uint8_t, kFooterSize> fbytes{};
                        if (cb_read_exact(dec->cb, fbytes.data(), fbytes.size()) == ReadResult::Ok) {
                            try {
                                parse_footer_bytes(fbytes, dec->info);
                                dec->has_footer = true;
                                dec->trailing_bytes = last - static_cast<uint64_t>(foff);
                                dec->total_known_samples = dec->info.total_samples;
                                dec->total_samples_known = true;
                            } catch (const std::exception &) {
                                dec->has_footer = false;
                            }
                        }
                    }
                    if (dec->has_footer && dec->info.has_seek_table && dec->info.seek_table_offset >= kHeaderSize &&
                        dec->file_size >= 13ULL && dec->info.seek_table_offset < dec->file_size - 13ULL) {
                        auto const soff = static_cast<int64_t>(dec->info.seek_table_offset);
                        if (dec->cb.seek(dec->cb.user_data, soff, TAKX_SEEK_SET) == soff) {
                            uint8_t shdr[9]{};
                            if (cb_read_exact(dec->cb, shdr, 9u) == ReadResult::Ok && shdr[0] == kChunkSeekTable) {
                                uint64_t const plen = read_u64(shdr + 1u);
                                if (plen <= kMaxFrameChunkBytes) {
                                    std::vector<uint8_t> st_buf;
                                    uint8_t crc_b[4]{};
                                    if (cb_read_payload(dec->cb, plen, st_buf) == ReadResult::Ok &&
                                        cb_read_exact(dec->cb, crc_b, 4u) == ReadResult::Ok &&
                                        detail::crc32_chunk(kChunkSeekTable, plen, st_buf.data()) == read_u32(crc_b)) {
                                        try {
                                            parse_seek_table_payload(st_buf, dec->info.seek_table);
                                        } catch (const std::exception &) {
                                            dec->info.seek_table.clear();
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                if (dec->cb.seek(dec->cb.user_data, static_cast<int64_t>(kHeaderSize), TAKX_SEEK_SET) !=
                    static_cast<int64_t>(kHeaderSize)) {
                    return TAKX_ERR_IO;
                }
            }
        }

        // Scan leading metadata chunks (WaveMeta, Tags) so tags are ready right after open().
        uint64_t cursor = kHeaderSize;
        while (true) {
            uint8_t type = 0;
            ReadResult const tr = cb_read_exact(dec->cb, &type, 1u);
            if (tr == ReadResult::IoError) return TAKX_ERR_IO;
            if (tr == ReadResult::Eof) return TAKX_ERR_FORMAT;
            if (type == kChunkAudioFrame || type == kChunkFooter || type == kChunkSeekTable) {
                dec->first_audio_offset = cursor;
                dec->has_peeked_type = true;
                dec->peeked_type = type;
                break;
            }
            if (type != kChunkWaveMeta && type != kChunkTags) return TAKX_ERR_FORMAT;
            uint8_t len_b[8]{};
            ReadResult const lr = cb_read_exact(dec->cb, len_b, 8u);
            if (lr == ReadResult::IoError) return TAKX_ERR_IO;
            if (lr == ReadResult::Eof) return TAKX_ERR_FORMAT;
            uint64_t const plen = read_u64(len_b);
            uint64_t const max_allowed = (type == kChunkWaveMeta) ? kMaxMetaChunkBytes : kMaxFrameChunkBytes;
            if (plen > max_allowed) return TAKX_ERR_FORMAT;
            std::vector<uint8_t> payload;
            ReadResult const br = cb_read_payload(dec->cb, plen, payload);
            if (br == ReadResult::IoError) return TAKX_ERR_IO;
            if (br == ReadResult::Eof) return TAKX_ERR_FORMAT;
            uint8_t crc_b[4]{};
            ReadResult const cr = cb_read_exact(dec->cb, crc_b, 4u);
            if (cr == ReadResult::IoError) return TAKX_ERR_IO;
            if (cr == ReadResult::Eof) return TAKX_ERR_FORMAT;
            if (detail::crc32_chunk(type, plen, payload.data()) != read_u32(crc_b)) return TAKX_ERR_CORRUPT;
            if (type == kChunkWaveMeta) {
                validate_wave_meta(payload);
            } else {
                parse_tags_payload(payload, dec->info.tags);
                dec->rebuild_tag_list();
            }
            cursor += 9ULL + plen + 4ULL;
        }

        *out_dec = dec.release();
        return TAKX_OK;
    } catch (const std::bad_alloc &) {
        return TAKX_ERR_NO_MEMORY;
    } catch (const std::exception &ex) {
        return classify_exception(ex);
    } catch (...) {
        return TAKX_ERR_INTERNAL;
    }
}

TAKX_API takx_status takx_decoder_get_info(const takx_decoder *dec, takx_stream_info *out_info) {
    if (dec == nullptr || out_info == nullptr) return TAKX_ERR_INVALID_ARG;
    std::memset(out_info, 0, sizeof(*out_info));
    out_info->struct_size = static_cast<uint32_t>(sizeof(*out_info));
    out_info->format_version = dec->info.version;
    out_info->sample_format = static_cast<uint8_t>(dec->info.format);
    out_info->bits_per_sample = dec->info.bits_per_sample;
    out_info->flags = dec->info.flags;
    out_info->channels = dec->info.channels;
    out_info->is_lossy = dec->info.is_lossy ? 1u : 0u;
    out_info->lossy_quality = dec->info.lossy_quality;
    out_info->sample_rate = dec->info.sample_rate;
    out_info->channel_mask = dec->info.channel_mask;
    out_info->bytes_per_frame = dec->bytes_per_frame;
    out_info->total_samples = dec->info.total_samples;
    out_info->total_frames = dec->info.total_frames;
    out_info->has_seek_table = dec->info.has_seek_table ? 1u : 0u;
    out_info->has_md5 = dec->info.has_md5 ? 1u : 0u;
    out_info->has_tags = !dec->tag_list.empty() ? 1u : 0u;
    out_info->has_wave_meta = dec->info.has_wave_meta ? 1u : 0u;
    out_info->tag_count = static_cast<uint32_t>(dec->tag_list.size());
    std::memcpy(out_info->md5, dec->info.md5.data(), 16u);
    return TAKX_OK;
}

TAKX_API takx_status takx_decoder_get_trailing_bytes(const takx_decoder *dec, uint64_t *out_bytes) {
    if (dec == nullptr || out_bytes == nullptr) return TAKX_ERR_INVALID_ARG;
    *out_bytes = dec->trailing_bytes;
    return dec->seekable ? TAKX_OK : TAKX_ERR_UNSUPPORTED;
}

TAKX_API size_t takx_decoder_get_tag_count(const takx_decoder *dec) {
    if (dec == nullptr) return 0u;
    return dec->tag_list.size();
}

TAKX_API takx_status takx_decoder_get_tag(const takx_decoder *dec, size_t index, const char **out_key,
                                          size_t *out_key_len, const char **out_value, size_t *out_value_len) {
    if (dec == nullptr) return TAKX_ERR_INVALID_ARG;
    if (index >= dec->tag_list.size()) return TAKX_ERR_OUT_OF_RANGE;
    const auto &kv = dec->tag_list[index];
    if (out_key != nullptr) *out_key = kv.first.c_str();
    if (out_key_len != nullptr) *out_key_len = kv.first.size();
    if (out_value != nullptr) *out_value = kv.second.c_str();
    if (out_value_len != nullptr) *out_value_len = kv.second.size();
    return TAKX_OK;
}

TAKX_API takx_status takx_decoder_get_tag_sized(const takx_decoder *dec, size_t index, takx_tag_sized *out_tag) {
    if (out_tag == nullptr) return TAKX_ERR_INVALID_ARG;
    return takx_decoder_get_tag(dec, index, &out_tag->key, &out_tag->key_len, &out_tag->value, &out_tag->value_len);
}

TAKX_API takx_status takx_decoder_find_tag(const takx_decoder *dec, const char *key, const char **out_value,
                                           size_t *out_value_len) {
    if (dec == nullptr || key == nullptr) return TAKX_ERR_INVALID_ARG;
    try {
        auto it = dec->info.tags.find(std::string(key));
        if (it == dec->info.tags.end()) return TAKX_ERR_OUT_OF_RANGE;
        if (out_value != nullptr) *out_value = it->second.c_str();
        if (out_value_len != nullptr) *out_value_len = it->second.size();
        return TAKX_OK;
    } catch (const std::bad_alloc &) {
        return TAKX_ERR_NO_MEMORY;
    } catch (...) {
        return TAKX_ERR_INTERNAL;
    }
}

TAKX_API takx_status takx_decoder_read_frames(takx_decoder *dec, void *pcm_out, size_t max_frames,
                                              size_t *out_frames_read) {
    if (out_frames_read != nullptr) *out_frames_read = 0u;
    if (dec == nullptr || out_frames_read == nullptr) return TAKX_ERR_INVALID_ARG;
    if (max_frames == 0u) return TAKX_OK;
    if (pcm_out == nullptr) return TAKX_ERR_INVALID_ARG;
    if (dec->bytes_per_frame == 0u || max_frames > std::numeric_limits<size_t>::max() / dec->bytes_per_frame) {
        return TAKX_ERR_OUT_OF_RANGE;
    }

    try {
        auto *dst = static_cast<uint8_t *>(pcm_out);
        size_t written = 0u;
        while (written < max_frames) {
            if (dec->frame_cursor >= dec->frame_sample_count) {
                if (dec->eof) break;
                takx_status const st = dec->decode_next_frame(false, 0u);
                if (st != TAKX_OK) {
                    *out_frames_read = written;
                    return st;
                }
                if (dec->eof) break;
            }
            size_t const avail = static_cast<size_t>(dec->frame_sample_count - dec->frame_cursor);
            size_t const take = std::min(max_frames - written, avail);
            size_t const src_off = static_cast<size_t>(dec->frame_cursor) * dec->bytes_per_frame;
            size_t const nbytes = take * dec->bytes_per_frame;
            std::memcpy(dst + written * dec->bytes_per_frame, dec->frame_pcm.data() + src_off, nbytes);
            dec->frame_cursor += static_cast<uint32_t>(take);
            dec->current_sample += static_cast<uint64_t>(take);
            written += take;
        }
        *out_frames_read = written;
        return TAKX_OK;
    } catch (const std::bad_alloc &) {
        return TAKX_ERR_NO_MEMORY;
    } catch (const std::exception &ex) {
        return classify_exception(ex);
    } catch (...) {
        return TAKX_ERR_INTERNAL;
    }
}

TAKX_API takx_status takx_decoder_seek(takx_decoder *dec, uint64_t sample_index) {
    if (dec == nullptr) return TAKX_ERR_INVALID_ARG;
    if (!dec->seekable || dec->cb.seek == nullptr) return TAKX_ERR_UNSUPPORTED;
    if (dec->total_samples_known && sample_index > dec->total_known_samples) return TAKX_ERR_OUT_OF_RANGE;

    try {
        // Fast path: target already inside the currently decoded frame buffer.
        if (dec->frame_sample_count > 0u && sample_index >= dec->frame_start_sample &&
            sample_index <= dec->frame_start_sample + static_cast<uint64_t>(dec->frame_sample_count)) {
            if (sample_index != dec->current_sample) {
                dec->md5_active = false;
                dec->sequential_from_start = false;
            }
            dec->frame_cursor = static_cast<uint32_t>(sample_index - dec->frame_start_sample);
            dec->current_sample = sample_index;
            dec->eof = false;
            return TAKX_OK;
        }

        dec->frame_pcm.clear();
        dec->frame_sample_count = 0u;
        dec->frame_cursor = 0u;
        dec->has_peeked_type = false;
        dec->eof = false;
        dec->saw_footer = false;

        if (dec->total_samples_known && sample_index == dec->total_known_samples) {
            dec->current_sample = sample_index;
            dec->md5_active = false;
            dec->eof = true;
            return TAKX_OK;
        }

        bool jumped = false;
        if (sample_index == 0u) {
            if (dec->cb.seek(dec->cb.user_data, static_cast<int64_t>(dec->first_audio_offset), TAKX_SEEK_SET) !=
                static_cast<int64_t>(dec->first_audio_offset)) {
                return TAKX_ERR_IO;
            }
            dec->md5_ctx = takx::Md5{};
            dec->md5_active = true;
            dec->sequential_from_start = true;
            dec->expected_next_sample = 0u;
            dec->decoded_frames = 0u;
            dec->track_frame_continuity = true;
            dec->current_sample = 0u;
            return TAKX_OK;
        }

        dec->md5_active = false;
        dec->sequential_from_start = false;
        if (!dec->info.seek_table.empty()) {
            auto it = std::upper_bound(dec->info.seek_table.begin(), dec->info.seek_table.end(), sample_index,
                                       [](uint64_t target, const SeekEntry &se) {
                                           if (se.start_sample > std::numeric_limits<uint64_t>::max() -
                                                                     static_cast<uint64_t>(se.n_samples)) {
                                               return true;
                                           }
                                           return target < se.start_sample + static_cast<uint64_t>(se.n_samples);
                                       });
            if (it != dec->info.seek_table.end() && it->file_offset >= kHeaderSize &&
                it->file_offset < dec->file_size) {
                auto const off = static_cast<int64_t>(it->file_offset);
                if (dec->cb.seek(dec->cb.user_data, off, TAKX_SEEK_SET) == off) {
                    dec->expected_next_sample = it->start_sample;
                    dec->track_frame_continuity = false;
                    jumped = true;
                }
            }
        }
        if (!jumped) {
            if (dec->cb.seek(dec->cb.user_data, static_cast<int64_t>(dec->first_audio_offset), TAKX_SEEK_SET) !=
                static_cast<int64_t>(dec->first_audio_offset)) {
                return TAKX_ERR_IO;
            }
            dec->expected_next_sample = 0u;
            dec->track_frame_continuity = true;
        }

        takx_status const st = dec->decode_next_frame(true, sample_index);
        if (st != TAKX_OK) return st;
        if (dec->eof) {
            if (dec->total_samples_known && sample_index == dec->total_known_samples) {
                dec->current_sample = sample_index;
                return TAKX_OK;
            }
            return TAKX_ERR_OUT_OF_RANGE;
        }
        if (sample_index < dec->frame_start_sample ||
            sample_index >= dec->frame_start_sample + static_cast<uint64_t>(dec->frame_sample_count)) {
            return TAKX_ERR_OUT_OF_RANGE;
        }
        dec->frame_cursor = static_cast<uint32_t>(sample_index - dec->frame_start_sample);
        dec->current_sample = sample_index;
        dec->track_frame_continuity = true;
        return TAKX_OK;
    } catch (const std::bad_alloc &) {
        return TAKX_ERR_NO_MEMORY;
    } catch (const std::exception &ex) {
        return classify_exception(ex);
    } catch (...) {
        return TAKX_ERR_INTERNAL;
    }
}

TAKX_API void takx_decoder_close(takx_decoder *dec) {
    delete dec;
}

TAKX_API void takx_encoder_config_init(takx_encoder_config *cfg) {
    if (cfg == nullptr) return;
    std::memset(cfg, 0, sizeof(*cfg));
    cfg->struct_size = static_cast<uint32_t>(sizeof(*cfg));
    cfg->sample_format = TAKX_SAMPLE_INT16;
    cfg->channels = 2u;
    cfg->sample_rate = 44100u;
    cfg->preset = 2;
    cfg->write_seek_table = 1;
    cfg->write_md5 = 1;
    cfg->enable_adaptive_frames = 1;
}

TAKX_API takx_status takx_encoder_create(const takx_encoder_callbacks *cb, const takx_encoder_config *cfg,
                                         takx_encoder **out_enc) {
    if (out_enc == nullptr) return TAKX_ERR_INVALID_ARG;
    *out_enc = nullptr;
    if (cb == nullptr || cb->write == nullptr || cfg == nullptr) return TAKX_ERR_INVALID_ARG;
    if (cfg->struct_size != 0u && cfg->struct_size != sizeof(*cfg)) return TAKX_ERR_INVALID_ARG;
    if (cfg->channels < 1u || cfg->channels > 32u) return TAKX_ERR_INVALID_ARG;
    if (cfg->sample_rate < 1u || cfg->sample_rate > 768000u) return TAKX_ERR_INVALID_ARG;
    if (cfg->preset < 0 || cfg->preset > 4) return TAKX_ERR_INVALID_ARG;
    if (cfg->wave_head_size > 0u && cfg->wave_head == nullptr) return TAKX_ERR_INVALID_ARG;
    if (cfg->wave_tail_size > 0u && cfg->wave_tail == nullptr) return TAKX_ERR_INVALID_ARG;
    if (cfg->wave_tail_size > 0u && cfg->wave_head_size == 0u) return TAKX_ERR_INVALID_ARG;

    SampleFormat sf = SampleFormat::Int16;
    if (!to_sample_format(cfg->sample_format, sf)) return TAKX_ERR_INVALID_ARG;

    uint64_t const max_meta = kMaxMetaChunkBytes - 16ULL;
    if (static_cast<uint64_t>(cfg->wave_head_size) > max_meta ||
        static_cast<uint64_t>(cfg->wave_tail_size) > max_meta - static_cast<uint64_t>(cfg->wave_head_size)) {
        return TAKX_ERR_OUT_OF_RANGE;
    }

    try {
        auto enc = std::make_unique<takx_encoder>();
        enc->cb = *cb;
        enc->cfg.preset = cfg->preset;
        enc->cfg.extra_search = (cfg->extra_search != 0) || (cfg->max_compression != 0);
        enc->cfg.max_compression = (cfg->max_compression != 0);
        enc->cfg.threads = cfg->threads;
        enc->cfg.write_seek_table = (cfg->write_seek_table != 0);
        enc->cfg.write_md5 = (cfg->write_md5 != 0);
        enc->cfg.enable_adaptive_frames = (cfg->enable_adaptive_frames != 0);
        enc->cfg.wave_metadata_mode = (cfg->wave_head_size > 0u) ? 1 : 0;

        enc->hdr_info.version = 2u;
        enc->hdr_info.format = sf;
        enc->hdr_info.bits_per_sample = static_cast<uint8_t>(format_bits_per_sample(sf));
        enc->hdr_info.sample_rate = cfg->sample_rate;
        enc->hdr_info.channels = cfg->channels;
        enc->hdr_info.channel_mask = cfg->channel_mask;
        enc->hdr_info.total_samples = cfg->total_samples;
        enc->declared_total_samples = cfg->total_samples;
        enc->bytes_per_frame =
            static_cast<uint32_t>(cfg->channels) * static_cast<uint32_t>(enc->hdr_info.bits_per_sample / 8u);
        enc->base_frame_samples =
            compute_base_frame_samples(enc->cfg.preset, enc->cfg.max_compression, cfg->sample_rate, sf);

        int nt = cfg->threads;
        if (nt <= 0) {
            unsigned int const hc = std::thread::hardware_concurrency();
            nt = static_cast<int>(std::clamp(hc == 0u ? 1u : hc, 1u, 16u));
        } else {
            nt = std::min(nt, 64);
        }
        enc->num_threads = nt;
        if (nt > 1) {
            enc->pool = std::make_unique<takx::WorkerPool>(static_cast<size_t>(nt));
            enc->max_in_flight = static_cast<size_t>(nt) * size_t{2};
        }

        if (cfg->wave_head_size > 0u) {
            enc->wave_head.assign(cfg->wave_head, cfg->wave_head + cfg->wave_head_size);
        }
        if (cfg->wave_tail_size > 0u) {
            enc->wave_tail.assign(cfg->wave_tail, cfg->wave_tail + cfg->wave_tail_size);
        }
        enc->pending_pcm.reserve(static_cast<size_t>(enc->base_frame_samples) * enc->bytes_per_frame * 2u);

        *out_enc = enc.release();
        return TAKX_OK;
    } catch (const std::bad_alloc &) {
        return TAKX_ERR_NO_MEMORY;
    } catch (const std::exception &ex) {
        return classify_exception(ex);
    } catch (...) {
        return TAKX_ERR_INTERNAL;
    }
}

TAKX_API takx_status takx_encoder_add_tag(takx_encoder *enc, const char *key, const char *value) {
    if (enc == nullptr || key == nullptr || value == nullptr || key[0] == '\0') return TAKX_ERR_INVALID_ARG;
    if (enc->header_written || enc->finished || enc->failed) return TAKX_ERR_STATE;
    try {
        enc->tags[std::string(key)] = std::string(value);
        return TAKX_OK;
    } catch (const std::bad_alloc &) {
        return TAKX_ERR_NO_MEMORY;
    } catch (...) {
        return TAKX_ERR_INTERNAL;
    }
}

TAKX_API takx_status takx_encoder_add_tag_sized(takx_encoder *enc, const takx_tag_sized *tag) {
    if (enc == nullptr || tag == nullptr || !is_valid_sized_tag(*tag)) return TAKX_ERR_INVALID_ARG;
    if (enc->header_written || enc->finished || enc->failed) return TAKX_ERR_STATE;
    try {
        enc->tags[sized_tag_key(*tag)] = sized_tag_value(*tag);
        return TAKX_OK;
    } catch (const std::bad_alloc &) {
        return TAKX_ERR_NO_MEMORY;
    } catch (...) {
        return TAKX_ERR_INTERNAL;
    }
}

TAKX_API takx_status takx_encoder_write_frames(takx_encoder *enc, const void *pcm_in, size_t num_frames) {
    if (enc == nullptr) return TAKX_ERR_INVALID_ARG;
    if (enc->finished || enc->failed) return TAKX_ERR_STATE;
    if (num_frames == 0u) return TAKX_OK;
    if (pcm_in == nullptr) return TAKX_ERR_INVALID_ARG;
    if (num_frames > std::numeric_limits<size_t>::max() / enc->bytes_per_frame) return TAKX_ERR_OUT_OF_RANGE;

    try {
        takx_status st = enc->emit_header_if_needed();
        if (st != TAKX_OK) {
            enc->failed = true;
            return st;
        }
        const auto *src = static_cast<const uint8_t *>(pcm_in);
        size_t const nbytes = num_frames * enc->bytes_per_frame;
        enc->pending_pcm.insert(enc->pending_pcm.end(), src, src + nbytes);
        st = enc->dispatch_frames(false);
        if (st != TAKX_OK) {
            enc->failed = true;
            return st;
        }
        return TAKX_OK;
    } catch (const std::bad_alloc &) {
        enc->failed = true;
        return TAKX_ERR_NO_MEMORY;
    } catch (const std::exception &ex) {
        enc->failed = true;
        return classify_exception(ex);
    } catch (...) {
        enc->failed = true;
        return TAKX_ERR_INTERNAL;
    }
}

TAKX_API takx_status takx_encoder_finish(takx_encoder *enc) {
    if (enc == nullptr) return TAKX_ERR_INVALID_ARG;
    if (enc->finished || enc->failed) return TAKX_ERR_STATE;

    try {
        takx_status st = enc->emit_header_if_needed();
        if (st == TAKX_OK) st = enc->dispatch_frames(true);
        while (st == TAKX_OK && !enc->in_flight.empty()) {
            st = enc->drain_one();
        }
        if (st != TAKX_OK) {
            enc->failed = true;
            return st;
        }
        if (enc->declared_total_samples > 0u && enc->samples_dispatched != enc->declared_total_samples) {
            enc->failed = true;
            return TAKX_ERR_INVALID_ARG;
        }

        uint64_t seek_table_offset = 0u;
        bool seek_table_omitted = false;
        if (enc->cfg.write_seek_table) {
            if (enc->seek_entries.size() <= static_cast<size_t>(kMaxSeekTableEntries)) {
                seek_table_offset = enc->bytes_written;
                auto const st_payload = serialize_seek_table_payload(enc->seek_entries);
                st = cb_write_chunk(enc->cb, kChunkSeekTable, st_payload, enc->bytes_written);
                if (st != TAKX_OK) {
                    enc->failed = true;
                    return st;
                }
            } else {
                enc->hdr_info.flags &= static_cast<uint8_t>(~kFlagHasSeekTable);
                seek_table_omitted = true;
            }
        }

        std::array<uint8_t, 16> md5_digest{};
        if (enc->cfg.write_md5) {
            enc->md5_ctx.finalize();
            md5_digest = enc->md5_ctx.digest();
        }

        std::array<uint8_t, kFooterSize> footer{};
        footer[0] = kChunkFooter;
        write_u64(footer.data() + 1u, enc->samples_dispatched);
        write_u64(footer.data() + 9u, enc->total_frames);
        write_u64(footer.data() + 17u, seek_table_offset);
        if (enc->cfg.write_md5) {
            std::memcpy(footer.data() + 25u, md5_digest.data(), 16u);
        }
        uint32_t const fcrc = detail::crc32_ieee(footer.data(), 41u);
        write_u32(footer.data() + 41u, fcrc);
        footer[45] = '2';
        footer[46] = 'X';
        footer[47] = 'K';
        footer[48] = 'T';
        if (!cb_write_all(enc->cb, footer.data(), footer.size())) {
            enc->failed = true;
            return TAKX_ERR_IO;
        }
        enc->bytes_written += footer.size();

        if (enc->cb.seek != nullptr && (enc->hdr_info.total_samples != enc->samples_dispatched || seek_table_omitted)) {
            if (enc->cb.seek(enc->cb.user_data, 0, TAKX_SEEK_SET) == 0) {
                enc->hdr_info.total_samples = enc->samples_dispatched;
                auto const patched = serialize_header(enc->hdr_info);
                if (!cb_write_all(enc->cb, patched.data(), patched.size()) ||
                    enc->cb.seek(enc->cb.user_data, 0, TAKX_SEEK_END) < 0) {
                    enc->failed = true;
                    return TAKX_ERR_IO;
                }
            }
        }
        enc->finished = true;
        return TAKX_OK;
    } catch (const std::bad_alloc &) {
        enc->failed = true;
        return TAKX_ERR_NO_MEMORY;
    } catch (const std::exception &ex) {
        enc->failed = true;
        return classify_exception(ex);
    } catch (...) {
        enc->failed = true;
        return TAKX_ERR_INTERNAL;
    }
}

TAKX_API void takx_encoder_destroy(takx_encoder *enc) {
    delete enc;
}

TAKX_API takx_status takx_rewrite_tags(const takx_decoder_callbacks *in_cb, const takx_encoder_callbacks *out_cb,
                                       const takx_tag_entry *tags, size_t tag_count) {
    if (in_cb == nullptr || in_cb->read == nullptr || out_cb == nullptr || out_cb->write == nullptr) {
        return TAKX_ERR_INVALID_ARG;
    }
    if (tag_count > 0u && tags == nullptr) return TAKX_ERR_INVALID_ARG;

    try {
        std::map<std::string, std::string> new_tags;
        for (size_t i = 0u; i < tag_count; ++i) {
            if (tags[i].key == nullptr || tags[i].key[0] == '\0' || tags[i].value == nullptr) {
                return TAKX_ERR_INVALID_ARG;
            }
            new_tags[std::string(tags[i].key)] = std::string(tags[i].value);
        }
        return takx_rewrite_tags_map(*in_cb, *out_cb, new_tags);
    } catch (const std::bad_alloc &) {
        return TAKX_ERR_NO_MEMORY;
    } catch (const std::exception &ex) {
        return classify_exception(ex);
    } catch (...) {
        return TAKX_ERR_INTERNAL;
    }
}

TAKX_API takx_status takx_rewrite_tags_sized(const takx_decoder_callbacks *in_cb, const takx_encoder_callbacks *out_cb,
                                             const takx_tag_sized *tags, size_t tag_count) {
    if (in_cb == nullptr || in_cb->read == nullptr || out_cb == nullptr || out_cb->write == nullptr) {
        return TAKX_ERR_INVALID_ARG;
    }
    if (tag_count > 0u && tags == nullptr) return TAKX_ERR_INVALID_ARG;

    try {
        std::map<std::string, std::string> new_tags;
        for (size_t i = 0u; i < tag_count; ++i) {
            if (!is_valid_sized_tag(tags[i])) return TAKX_ERR_INVALID_ARG;
            if (!new_tags.emplace(sized_tag_key(tags[i]), sized_tag_value(tags[i])).second) {
                return TAKX_ERR_INVALID_ARG; // one of the two would be lost
            }
        }
        return takx_rewrite_tags_map(*in_cb, *out_cb, new_tags);
    } catch (const std::bad_alloc &) {
        return TAKX_ERR_NO_MEMORY;
    } catch (const std::exception &ex) {
        return classify_exception(ex);
    } catch (...) {
        return TAKX_ERR_INTERNAL;
    }
}

} // extern "C"
