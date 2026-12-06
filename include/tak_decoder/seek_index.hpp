// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 mkduncan
// Original TAKX Audio Codec extension (no upstream counterpart in Snesnopic/takdecomp)
#ifndef TAK_DECODER_SEEK_INDEX_HPP
#define TAK_DECODER_SEEK_INDEX_HPP

#include "tak_decoder/bitstream.hpp"
#include "tak_decoder/constants.hpp"
#include "tak_decoder/decoder.hpp"
#include "tak_decoder/streaminfo.hpp"
#include "tak_decoder/tak_crc.hpp"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <istream>
#include <limits>
#include <span>
#include <string>
#include <vector>

namespace takdecomp {

    /**
     * @brief Bounded sliding-window stream reader for O(frame) incremental decoding.
     * Supports seekable files and non-seekable pipes (stdin) without buffering
     * the full compressed stream in memory.
     */
    class BufferedTakReader {
    public:
        static constexpr size_t kDefaultReadChunk = 256u * 1024u;
        static constexpr size_t kDefaultMinUnread = 1024u * 1024u; // Exceeds any valid TAK 2.3.3 frame

        explicit BufferedTakReader(std::istream &is,
                                   uint64_t byte_limit = std::numeric_limits<uint64_t>::max(),
                                   size_t min_unread = kDefaultMinUnread,
                                   size_t read_chunk = kDefaultReadChunk)
            : is_(is),
              remaining_limit_(byte_limit),
              min_unread_(std::max<size_t>(min_unread, 65536u)),
              read_chunk_(std::max<size_t>(read_chunk, 16384u)) {
            buf_.reserve(min_unread_ + read_chunk_);
        }

        // Ensures at least min_bytes (or up to EOF / byte_limit) are unread in the window.
        size_t ensure(size_t min_bytes = 0) {
            size_t const target = (min_bytes > 0) ? min_bytes : min_unread_;
            size_t unread = buf_.size() - pos_;
            if (unread >= target || eof_ || remaining_limit_ == 0) {
                return unread;
            }

            // Compact consumed prefix before refilling to keep memory strictly bounded.
            if (pos_ > 0 && (pos_ >= buf_.size() / 2u || buf_.size() + read_chunk_ > target + read_chunk_ * 2u)) {
                if (unread > 0) {
                    std::memmove(buf_.data(), buf_.data() + pos_, unread);
                }
                buf_.resize(unread);
                pos_ = 0;
            }

            while (unread < target && !eof_ && remaining_limit_ > 0) {
                size_t const want = static_cast<size_t>(
                    std::min<uint64_t>(static_cast<uint64_t>(std::max(read_chunk_, target - unread)),
                                       remaining_limit_));
                size_t const old_sz = buf_.size();
                buf_.resize(old_sz + want);
                is_.read(reinterpret_cast<char *>(buf_.data() + old_sz), static_cast<std::streamsize>(want));
                std::streamsize const got = is_.gcount();
                if (got <= 0) {
                    buf_.resize(old_sz);
                    eof_ = true;
                    break;
                }
                size_t const got_u = static_cast<size_t>(got);
                buf_.resize(old_sz + got_u);
                remaining_limit_ -= got_u;
                unread = buf_.size() - pos_;
                if (got_u < want && is_.eof()) {
                    eof_ = true;
                }
            }
            return unread;
        }

        [[nodiscard]] std::span<const uint8_t> available() const noexcept {
            return std::span<const uint8_t>(buf_.data() + pos_, buf_.size() - pos_);
        }

        void consume(size_t n) noexcept {
            size_t const take = std::min(n, buf_.size() - pos_);
            pos_ += take;
            total_consumed_ += take;
            if (pos_ == buf_.size()) {
                buf_.clear();
                pos_ = 0;
            }
        }

        // Repositions an underlying seekable stream to abs_offset and resets the sliding window.
        bool seek_and_reset(uint64_t abs_offset, uint64_t new_limit) {
            is_.clear();
            is_.seekg(static_cast<std::streamoff>(abs_offset), std::ios::beg);
            if (!is_) return false;
            buf_.clear();
            pos_ = 0;
            remaining_limit_ = new_limit;
            eof_ = false;
            total_consumed_ = 0;
            return true;
        }

        [[nodiscard]] bool at_end() const noexcept {
            return (buf_.size() == pos_) && (eof_ || remaining_limit_ == 0);
        }

        [[nodiscard]] bool eof_reached() const noexcept {
            return eof_ || remaining_limit_ == 0;
        }

        [[nodiscard]] uint64_t total_consumed() const noexcept {
            return total_consumed_;
        }

        [[nodiscard]] size_t buffer_capacity() const noexcept {
            return buf_.capacity();
        }

    private:
        std::istream &is_;
        std::vector<uint8_t> buf_;
        size_t pos_ = 0;
        uint64_t remaining_limit_ = 0;
        uint64_t total_consumed_ = 0;
        size_t min_unread_ = kDefaultMinUnread;
        size_t read_chunk_ = kDefaultReadChunk;
        bool eof_ = false;
    };

    /**
     * @brief TAK SeekTable (0x02) + fallback CRC-24-verified sync-scan random-access index.
     * Supports O(1) seeking when a TKST SeekTable metadata block is present, and
     * O(log N) bounded-memory binary-search seeking on any TAK 2.3.3 stream.
     */
    class SeekIndex {
    public:
        struct Entry {
            uint32_t frame_num = 0;
            uint64_t rel_offset = 0; // byte offset relative to audio_start
        };

        struct SeekTarget {
            uint64_t abs_offset = 0;     // file byte offset of a validated frame header <= target_frame
            uint32_t start_frame = 0;    // frame index at abs_offset
            uint32_t target_frame = 0;   // frame containing the requested sample
            uint32_t skip_samples = 0;   // samples to discard inside target_frame
        };

        static constexpr char kMagic[4] = {'T', 'K', 'S', 'T'};

        // Serializes a TKST SeekTable (0x02) block body (including trailing 3-byte CRC-24).
        static std::vector<uint8_t> serialize(const std::vector<Entry> &entries, uint16_t interval_frames) {
            size_t const body_len = 12u + entries.size() * 12u;
            std::vector<uint8_t> out(body_len + 3u, 0);
            std::memcpy(out.data(), kMagic, 4);
            out[4] = 1u; // version 1
            out[5] = 0u; // flags
            out[6] = static_cast<uint8_t>(interval_frames & 0xFFu);
            out[7] = static_cast<uint8_t>((interval_frames >> 8) & 0xFFu);
            uint32_t const cnt = static_cast<uint32_t>(entries.size());
            out[8] = static_cast<uint8_t>(cnt & 0xFFu);
            out[9] = static_cast<uint8_t>((cnt >> 8) & 0xFFu);
            out[10] = static_cast<uint8_t>((cnt >> 16) & 0xFFu);
            out[11] = static_cast<uint8_t>((cnt >> 24) & 0xFFu);

            size_t off = 12u;
            for (const auto &e : entries) {
                out[off + 0] = static_cast<uint8_t>(e.frame_num & 0xFFu);
                out[off + 1] = static_cast<uint8_t>((e.frame_num >> 8) & 0xFFu);
                out[off + 2] = static_cast<uint8_t>((e.frame_num >> 16) & 0xFFu);
                out[off + 3] = static_cast<uint8_t>((e.frame_num >> 24) & 0xFFu);
                for (int b = 0; b < 8; ++b) {
                    out[off + 4 + static_cast<size_t>(b)] =
                        static_cast<uint8_t>((e.rel_offset >> (8 * b)) & 0xFFu);
                }
                off += 12u;
            }

            uint32_t const crc = compute_crc24(out.data(), body_len);
            out[body_len + 0] = static_cast<uint8_t>((crc >> 16) & 0xFFu);
            out[body_len + 1] = static_cast<uint8_t>((crc >> 8) & 0xFFu);
            out[body_len + 2] = static_cast<uint8_t>(crc & 0xFFu);
            return out;
        }

        // Parses and validates a TKST SeekTable (0x02) payload (including 3-byte CRC-24).
        // Returns true if valid TKST format; returns false cleanly for legacy/foreign 0x02 blocks.
        bool parse_tkst(const uint8_t *data, size_t size) {
            entries_.clear();
            interval_frames_ = 0;
            if (size < 15u || std::memcmp(data, kMagic, 4) != 0) {
                return false;
            }
            size_t const body_len = size - 3u;
            uint32_t const calc = compute_crc24(data, body_len);
            uint32_t const stored = (static_cast<uint32_t>(data[body_len]) << 16) |
                                    (static_cast<uint32_t>(data[body_len + 1]) << 8) |
                                    static_cast<uint32_t>(data[body_len + 2]);
            if (calc != stored) return false;
            if (data[4] != 1u) return false;

            uint16_t const iv = static_cast<uint16_t>(static_cast<uint16_t>(data[6]) |
                                                      static_cast<uint16_t>(static_cast<uint16_t>(data[7]) << 8));
            uint32_t const cnt = static_cast<uint32_t>(data[8]) |
                                 (static_cast<uint32_t>(data[9]) << 8) |
                                 (static_cast<uint32_t>(data[10]) << 16) |
                                 (static_cast<uint32_t>(data[11]) << 24);
            if (12u + static_cast<size_t>(cnt) * 12u != body_len) return false;

            entries_.reserve(cnt);
            size_t off = 12u;
            for (uint32_t i = 0; i < cnt; ++i) {
                Entry e;
                e.frame_num = static_cast<uint32_t>(data[off]) |
                              (static_cast<uint32_t>(data[off + 1]) << 8) |
                              (static_cast<uint32_t>(data[off + 2]) << 16) |
                              (static_cast<uint32_t>(data[off + 3]) << 24);
                e.rel_offset = 0;
                for (int b = 0; b < 8; ++b) {
                    e.rel_offset |= static_cast<uint64_t>(data[off + 4 + static_cast<size_t>(b)]) << (8 * b);
                }
                if (i > 0 && (e.frame_num <= entries_.back().frame_num || e.rel_offset < entries_.back().rel_offset)) {
                    entries_.clear();
                    return false;
                }
                entries_.push_back(e);
                off += 12u;
            }
            interval_frames_ = iv;
            return !entries_.empty();
        }

        [[nodiscard]] bool has_entries() const noexcept { return !entries_.empty(); }
        [[nodiscard]] size_t size() const noexcept { return entries_.size(); }
        [[nodiscard]] uint16_t interval_frames() const noexcept { return interval_frames_; }
        [[nodiscard]] const std::vector<Entry> &entries() const noexcept { return entries_; }

        // Resolves a sample-accurate seek target on a seekable stream.
        // Uses O(1) TKST lookup when available, otherwise O(log N) CRC-24-verified sync binary search.
        bool resolve_sample(std::istream &is, uint64_t audio_start, uint64_t audio_size,
                            const StreamInfo &si, uint64_t target_sample, SeekTarget &out) const {
            if (si.frame_samples <= 0 || audio_size == 0) return false;
            if (si.samples > 0 && target_sample >= static_cast<uint64_t>(si.samples)) return false;

            uint32_t const target_frame = static_cast<uint32_t>(target_sample / static_cast<uint64_t>(si.frame_samples));
            uint32_t const skip_samples = static_cast<uint32_t>(target_sample % static_cast<uint64_t>(si.frame_samples));
            out.target_frame = target_frame;
            out.skip_samples = skip_samples;

            if (target_frame == 0) {
                out.abs_offset = audio_start;
                out.start_frame = 0;
                return true;
            }

            // Fast Path A: O(1) binary search inside CRC-verified TKST table.
            if (!entries_.empty()) {
                auto it = std::upper_bound(entries_.begin(), entries_.end(), target_frame,
                                           [](uint32_t tf, const Entry &e) { return tf < e.frame_num; });
                if (it != entries_.begin()) {
                    --it;
                    if (it->rel_offset < audio_size) {
                        uint64_t const cand_abs = audio_start + it->rel_offset;
                        uint32_t found_fno = 0;
                        if (validate_frame_at(is, cand_abs, audio_start + audio_size, si, found_fno) &&
                            found_fno == it->frame_num) {
                            out.abs_offset = cand_abs;
                            out.start_frame = found_fno;
                            return true;
                        }
                    }
                }
            }

            // Fallback Path B: O(log N) CRC-24-verified frame-sync binary search.
            uint64_t lo = 0;
            uint64_t hi = audio_size;
            uint64_t best_rel = 0;
            uint32_t best_fno = 0;

            constexpr uint64_t kLinearThreshold = 128u * 1024u;
            std::vector<uint8_t> probe_buf;
            for (int iter = 0; iter < 32 && (hi - lo) > kLinearThreshold; ++iter) {
                uint64_t const mid = lo + (hi - lo) / 2u;
                uint64_t found_rel = 0;
                uint32_t found_fno = 0;
                if (!find_next_valid_frame(is, audio_start, audio_size, mid, hi, si, probe_buf,
                                           found_rel, found_fno)) {
                    hi = mid;
                    continue;
                }
                if (found_fno <= target_frame) {
                    if (found_fno >= best_fno) {
                        best_fno = found_fno;
                        best_rel = found_rel;
                    }
                    if (found_fno == target_frame) break;
                    lo = found_rel + 4u;
                } else {
                    hi = mid;
                }
            }

            out.abs_offset = audio_start + best_rel;
            out.start_frame = best_fno;
            return true;
        }

    private:
        static bool validate_frame_at(std::istream &is, uint64_t abs_pos, uint64_t abs_end,
                                      const StreamInfo &base_si, uint32_t &frame_num_out) {
            if (abs_pos + 8u > abs_end) return false;
            uint8_t hdr[128]{};
            size_t const to_read = static_cast<size_t>(std::min<uint64_t>(sizeof(hdr), abs_end - abs_pos));
            is.clear();
            is.seekg(static_cast<std::streamoff>(abs_pos), std::ios::beg);
            is.read(reinterpret_cast<char *>(hdr), static_cast<std::streamsize>(to_read));
            size_t const got = static_cast<size_t>(is.gcount());
            if (got < 8u || hdr[0] != 0xFFu || hdr[1] != 0xA0u) return false;
            try {
                StreamInfo tmp = base_si;
                BitStreamReader gb(std::span<const uint8_t>(hdr, got));
                Decoder::decode_frame_header(gb, tmp);
                if (tmp.sample_rate != base_si.sample_rate || tmp.channels != base_si.channels ||
                    tmp.bps != base_si.bps) {
                    return false;
                }
                frame_num_out = static_cast<uint32_t>(tmp.frame_num);
                return true;
            } catch (...) {
                return false;
            }
        }

        static bool find_next_valid_frame(std::istream &is, uint64_t audio_start, uint64_t audio_size,
                                          uint64_t start_rel, uint64_t end_rel, const StreamInfo &base_si,
                                          std::vector<uint8_t> &buf,
                                          uint64_t &out_rel, uint32_t &out_fno) {
            if (start_rel >= end_rel || end_rel > audio_size) return false;
            constexpr size_t kProbeWindow = 256u * 1024u;
            size_t const win = static_cast<size_t>(std::min<uint64_t>(kProbeWindow, end_rel - start_rel));
            if (win < 8u) return false;
            buf.resize(win);
            is.clear();
            is.seekg(static_cast<std::streamoff>(audio_start + start_rel), std::ios::beg);
            is.read(reinterpret_cast<char *>(buf.data()), static_cast<std::streamsize>(win));
            size_t const got = static_cast<size_t>(is.gcount());
            if (got < 8u) return false;

            for (size_t i = 0; i + 8u <= got; ++i) {
                if (buf[i] != 0xFFu || buf[i + 1] != 0xA0u) continue;
                try {
                    StreamInfo tmp = base_si;
                    size_t const avail = std::min<size_t>(128u, got - i);
                    BitStreamReader gb(std::span<const uint8_t>(buf.data() + i, avail));
                    Decoder::decode_frame_header(gb, tmp);
                    if (tmp.sample_rate == base_si.sample_rate && tmp.channels == base_si.channels &&
                        tmp.bps == base_si.bps) {
                        out_rel = start_rel + i;
                        out_fno = static_cast<uint32_t>(tmp.frame_num);
                        return true;
                    }
                } catch (const std::exception &) {
                    // False sync bytes inside audio payload; continue scanning.
                    continue;
                }
            }
            return false;
        }

        std::vector<Entry> entries_;
        uint16_t interval_frames_ = 0;
    };

} // namespace takdecomp

#endif // TAK_DECODER_SEEK_INDEX_HPP
