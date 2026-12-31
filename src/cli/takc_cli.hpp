// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/cli/takc.cpp
#ifndef TAKC_CLI_HPP
#define TAKC_CLI_HPP

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "tak_decoder/bitstream.hpp"
#include "tak_decoder/constants.hpp"
#include "tak_decoder/decoder.hpp"
#include "tak_decoder/seek_index.hpp"
#include "tak_decoder/simd_dot.hpp"
#include "tak_decoder/tak_crc.hpp"
#include "tak_decoder/trace.hpp"
#include "tak_encoder/ape_tag.hpp"
#include "tak_encoder/encoder.hpp"
#include "tak_encoder/md5.hpp"
#include "tak_encoder/wav_reader.hpp"
#include "tak_io/audio_transcoder.hpp"
#include "takx/takx_codec.hpp"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
inline void set_binary_mode(FILE *stream) {
    _setmode(_fileno(stream), _O_BINARY);
}
inline bool is_stdout_tty() noexcept {
    return _isatty(_fileno(stdout)) != 0;
}
#else
#include <unistd.h>
inline void set_binary_mode(FILE *) {}
inline bool is_stdout_tty() noexcept {
    return isatty(STDOUT_FILENO) != 0;
}
#endif

namespace takc_cli {

    // Keeps "42.3 %, 0:12 left" on one line of a terminal, and removes it when it goes out of scope, also
    // before an error message. Prints nothing when the output goes to a file or a pipe.
    class ProgressLine {
      public:
        explicit ProgressLine(bool enabled) : enabled_(enabled && is_stdout_tty()) {}
        ~ProgressLine() {
            if (width_ > 0u) std::cout << '\r' << std::string(width_, ' ') << '\r' << std::flush;
        }
        ProgressLine(const ProgressLine &) = delete;
        ProgressLine &operator=(const ProgressLine &) = delete;

        // Empty when nothing is to be shown. T is the type in which the encoder or decoder counts samples.
        template <typename T> std::function<void(T, T)> callback() {
            if (!enabled_) return nullptr;
            return [this](T done, T total) { update(static_cast<double>(done), static_cast<double>(total)); };
        }

      private:
        void update(double done, double total) {
            auto const now = std::chrono::steady_clock::now();
            if (total <= 0.0 || now - last_ < std::chrono::milliseconds(200)) return;
            last_ = now;
            double const share = done / total;
            double const elapsed = std::chrono::duration<double>(now - start_).count();
            char text[64]{};
            int len = std::snprintf(text, sizeof(text), "%5.1f %%", share * 100.0);
            if (elapsed >= 1.0 && done > 0.0) {
                auto const left = static_cast<long long>(std::llround(elapsed / share - elapsed));
                len += std::snprintf(text + len, sizeof(text) - static_cast<size_t>(len), ", %lld:%02lld left",
                                     left / 60, left % 60);
            }
            auto const width = static_cast<size_t>(len);
            std::cout << '\r' << text << std::string(width_ > width ? width_ - width : 0u, ' ') << std::flush;
            width_ = width;
        }

        bool enabled_;
        std::chrono::steady_clock::time_point const start_ = std::chrono::steady_clock::now();
        std::chrono::steady_clock::time_point last_ = start_;
        size_t width_ = 0u;
    };

    inline bool parse_flag_int(const std::string &text, int lo, int hi, int &out) {
        if (text.empty() || text[0] < '0' || text[0] > '9') return false;
        char *end = nullptr;
        errno = 0;
        long const value = std::strtol(text.c_str(), &end, 10);
        if (end != text.c_str() + text.size() || errno == ERANGE || value < lo || value > hi) return false;
        out = static_cast<int>(value);
        return true;
    }

    inline std::string hex16(const std::array<uint8_t, 16> &digest) {
        static constexpr char digits[] = "0123456789abcdef";
        std::string out;
        out.reserve(32);
        for (const uint8_t byte : digest) {
            out += digits[byte >> 4];
            out += digits[byte & 0x0f];
        }
        return out;
    }

    inline std::filesystem::path path_from_utf8(const std::string &utf8) {
#if defined(__cpp_char8_t)
        return std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t *>(utf8.data()), utf8.size()));
#else
        return std::filesystem::u8path(utf8);
#endif
    }

    inline std::string utf8_from_path(const std::filesystem::path &path) {
#if defined(__cpp_char8_t)
        std::u8string const u8 = path.u8string();
        return std::string(reinterpret_cast<const char *>(u8.data()), u8.size());
#else
        return path.u8string();
#endif
    }

    // A cue sheet lists positions in the whole recording; they are wrong for a part cut out with --seek.
    inline void drop_cue_sheets(std::map<std::string, std::string> &tags) {
        std::erase_if(tags, [](const auto &tag) {
            std::string key = tag.first;
            for (char &c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return key == "metadata_block_cuesheet" || key == "cuesheet";
        });
    }

    inline void merge_extracted_tags(std::map<std::string, std::string> &dst_cli_tags,
                                     const std::map<std::string, std::string> &src_tags) {
        auto to_lower_ascii = [](const std::string &s) {
            std::string out;
            out.reserve(s.size());
            for (char const c : s) {
                out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
            }
            return out;
        };
        std::unordered_set<std::string> seen;
        seen.reserve(dst_cli_tags.size() + src_tags.size());
        for (const auto &[dk, dv] : dst_cli_tags) {
            (void)dv;
            seen.insert(to_lower_ascii(dk));
        }
        for (const auto &[k, v] : src_tags) {
            if (seen.insert(to_lower_ascii(k)).second) {
                dst_cli_tags[k] = v;
            }
        }
    }

    // a damaged or truncated input cannot leave a plausible-looking partial WAV.
    // This is the backstop for failures before the rename; it must be declared
    // before the output stream so the stream is closed before the file is removed.
    class PartialOutputFile {
      public:
        void track(const std::string &path) { path_ = path_from_utf8(path); }

        void keep() { path_.clear(); }

        ~PartialOutputFile() {
            if (!path_.empty()) {
                std::error_code ec;
                std::filesystem::remove(path_, ec);
            }
        }

      private:
        std::filesystem::path path_; // made at once: while an exception is thrown, there may be no memory for it
    };

    inline std::string make_sibling_temp_path(const std::string &dest_path) {
        static std::atomic<uint64_t> seq{0};
        uint64_t const id = ++seq;
        uint64_t const ticks = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        return dest_path + ".takc_tmp_" + std::to_string(ticks) + "_" + std::to_string(id);
    }

    inline void atomic_replace_file(const std::string &tmp_path, const std::string &dest_path) {
        std::error_code ec;
        std::filesystem::rename(path_from_utf8(tmp_path), path_from_utf8(dest_path), ec);
        if (ec) {
            throw std::runtime_error("failed to finalize output file '" + dest_path + "': " + ec.message());
        }
    }

    inline bool parse_seek_position(const std::string &token, int sample_rate, uint64_t &out_sample) {
        if (token.empty()) return false;
        bool const is_sec = (token.back() == 's' || token.back() == 'S');
        std::string const num = is_sec ? token.substr(0, token.size() - 1) : token;
        if (num.empty() || num[0] == '-') return false;
        char *end = nullptr;
        errno = 0;
        if (is_sec) {
            double const sec = std::strtod(num.c_str(), &end);
            if (end != num.c_str() + num.size() || errno == ERANGE || !std::isfinite(sec) || sec < 0.0) return false;
            out_sample = static_cast<uint64_t>(std::llround(sec * static_cast<double>(sample_rate)));
            return true;
        }
        unsigned long long const val = std::strtoull(num.c_str(), &end, 10);
        if (end != num.c_str() + num.size() || errno == ERANGE) return false;
        out_sample = static_cast<uint64_t>(val);
        return true;
    }

    inline bool parse_seek_range(const std::string &spec, int sample_rate, uint64_t total_samples, uint64_t &start_out,
                                 uint64_t &end_out) {
        size_t const colon = spec.find(':');
        std::string const s_part = (colon == std::string::npos) ? spec : spec.substr(0, colon);
        std::string const e_part = (colon == std::string::npos) ? std::string() : spec.substr(colon + 1);
        if (!parse_seek_position(s_part, sample_rate, start_out)) return false;
        if (e_part.empty()) {
            end_out = total_samples;
        } else {
            if (!parse_seek_position(e_part, sample_rate, end_out)) return false;
        }
        if (end_out > total_samples) end_out = total_samples;
        return start_out < end_out;
    }

    // Decodes (or, in test mode, only verifies) a stream using bounded O(frame) memory

    class PrefixedStreambuf final : public std::streambuf {
      public:
        PrefixedStreambuf(std::streambuf *orig, const char *prefix, size_t len) noexcept : orig_(orig), len_(len) {
            if (len > 0) std::memcpy(buf_.data(), prefix, len);
        }

      protected:
        int_type underflow() override {
            if (pos_ < len_) {
                return traits_type::to_int_type(buf_[pos_]);
            }
            return orig_ != nullptr ? orig_->sgetc() : traits_type::eof();
        }

        int_type uflow() override {
            if (pos_ < len_) {
                return traits_type::to_int_type(buf_[pos_++]);
            }
            return orig_ != nullptr ? orig_->sbumpc() : traits_type::eof();
        }

        std::streamsize xsgetn(char *s, std::streamsize count) override {
            if (count <= 0) return 0;
            std::streamsize total = 0;
            if (pos_ < len_) {
                size_t const take = std::min<size_t>(len_ - pos_, static_cast<size_t>(count));
                std::memcpy(s, buf_.data() + pos_, take);
                pos_ += take;
                s += take;
                count -= static_cast<std::streamsize>(take);
                total += static_cast<std::streamsize>(take);
            }
            if (count > 0 && orig_ != nullptr) {
                total += orig_->sgetn(s, count);
            }
            return total;
        }

      private:
        std::streambuf *orig_ = nullptr;
        std::array<char, 64> buf_{};
        size_t pos_ = 0;
        size_t len_ = 0;
    };

    struct CinRdbufGuard {
        std::streambuf *saved = nullptr;
        explicit CinRdbufGuard(std::streambuf *replacement) noexcept : saved(std::cin.rdbuf(replacement)) {}
        ~CinRdbufGuard() {
            if (saved != nullptr) std::cin.rdbuf(saved);
        }
        CinRdbufGuard(const CinRdbufGuard &) = delete;
        CinRdbufGuard &operator=(const CinRdbufGuard &) = delete;
    };

    // Captures whole-file MD5s (and the 16x64 KiB sample MD5) from the bytes read and written during a folder
    // conversion so the caller can skip reopening and re-reading the source and output files. Any empty field falls
    // back to a separate file pass.
    struct StreamHashCapture {
        uint64_t expected_source_size = 0;
        std::filesystem::path source_correction;
        bool want_source = false;
        bool want_sample = false;
        bool want_output = false;
        bool direct_output = false;
        std::string source_hash;
        std::string sample_hash;
        std::string output_hash;
        std::function<void(double)> progress; // gets the share of the file that is done
    };

    // For an encoder or decoder that counts samples in T. `hashes` has to outlive the callback.
    template <typename T> std::function<void(T, T)> share_callback(const StreamHashCapture &hashes) {
        return [&tell = hashes.progress](T done, T total) {
            if (total > 0) tell(static_cast<double>(done) / static_cast<double>(total));
        };
    }

    // Two-lane FIFO MD5 pairer: pairs 64-byte blocks from an input stream (lane 0) and an output stream (lane 1)
    // through takenc::MD5::transform_pair_blocks() so both digests share the serial round latency on one core.
    class SharedDualMd5 {
      public:
        static constexpr size_t kHighWaterBlocks = 16384u; // 1 MiB cap on unpaired queued blocks

        SharedDualMd5() = default;
        SharedDualMd5(const SharedDualMd5 &) = delete;
        SharedDualMd5 &operator=(const SharedDualMd5 &) = delete;

        void push(size_t lane, const uint8_t *data, size_t len) {
            if (len == 0u || data == nullptr) return;
            Lane &cur = lanes_[lane];
            if (!cur.active) return;
            cur.total_bytes += static_cast<uint64_t>(len);

            size_t off = 0u;
            if (cur.partial_len > 0u) {
                size_t const need = 64u - cur.partial_len;
                if (len < need) {
                    std::memcpy(cur.partial + cur.partial_len, data, len);
                    cur.partial_len += len;
                    return;
                }
                std::memcpy(cur.partial + cur.partial_len, data, need);
                cur.partial_len = 0u;
                feed_blocks(lane, cur.partial, 1u);
                off = need;
            }

            size_t const rem = len - off;
            size_t const n_blocks = rem / 64u;
            if (n_blocks > 0u) {
                feed_blocks(lane, data + off, n_blocks);
                off += n_blocks * 64u;
            }
            if (off < len) {
                cur.partial_len = len - off;
                std::memcpy(cur.partial, data + off, cur.partial_len);
            }
        }

        void discard(size_t lane) {
            Lane &cur = lanes_[lane];
            if (!cur.active) return;
            cur.active = false;
            cur.q.clear();
            cur.q_off = 0u;
            drain_lane(1u - lane);
        }

        std::string finish(size_t lane) {
            Lane &cur = lanes_[lane];
            if (!cur.active) return {};
            drain_lane(lane);
            drain_lane(1u - lane);
            cur.active = false;

            uint64_t const total_bits = cur.total_bytes * 8ULL;
            cur.partial[cur.partial_len++] = 0x80u;
            if (cur.partial_len > 56u) {
                std::memset(cur.partial + cur.partial_len, 0, 64u - cur.partial_len);
                takenc::MD5::transform_single_blocks(cur.state, cur.partial, 1u);
                cur.partial_len = 0u;
            }
            std::memset(cur.partial + cur.partial_len, 0, 56u - cur.partial_len);
            for (size_t i = 0u; i < 8u; ++i) {
                cur.partial[56u + i] = static_cast<uint8_t>((total_bits >> (i * 8u)) & 0xFFu);
            }
            takenc::MD5::transform_single_blocks(cur.state, cur.partial, 1u);
            cur.partial_len = 0u;

            static constexpr char kHex[] = "0123456789abcdef";
            std::string out(32u, '0');
            for (size_t i = 0u; i < 4u; ++i) {
                uint32_t const w = cur.state[i];
                for (size_t b = 0u; b < 4u; ++b) {
                    uint8_t const byte = static_cast<uint8_t>((w >> (b * 8u)) & 0xFFu);
                    size_t const idx = (i * 4u + b) * 2u;
                    out[idx] = kHex[byte >> 4u];
                    out[idx + 1u] = kHex[byte & 0x0Fu];
                }
            }
            return out;
        }

      private:
        struct Lane {
            uint32_t state[4] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
            uint64_t total_bytes = 0u;
            uint8_t partial[64]{};
            size_t partial_len = 0u;
            std::vector<uint8_t> q;
            size_t q_off = 0u;
            bool active = true;
        };

        [[nodiscard]] size_t queued_blocks(size_t lane) const noexcept {
            return (lanes_[lane].q.size() - lanes_[lane].q_off) / 64u;
        }

        void drain_lane(size_t lane) {
            Lane &l = lanes_[lane];
            size_t const avail = queued_blocks(lane);
            if (avail > 0u) {
                takenc::MD5::transform_single_blocks(l.state, l.q.data() + l.q_off, avail);
                l.q.clear();
                l.q_off = 0u;
            }
        }

        void feed_blocks(size_t lane, const uint8_t *blocks, size_t count) {
            Lane &cur = lanes_[lane];
            Lane &other = lanes_[1u - lane];

            if (!other.active) {
                drain_lane(lane);
                takenc::MD5::transform_single_blocks(cur.state, blocks, count);
                return;
            }

            size_t const oq = queued_blocks(1u - lane);
            if (oq > 0u) {
                size_t const pair_n = std::min(oq, count);
                takenc::MD5::transform_pair_blocks(cur.state, blocks, other.state, other.q.data() + other.q_off,
                                                   pair_n);
                other.q_off += pair_n * 64u;
                if (other.q_off == other.q.size()) {
                    other.q.clear();
                    other.q_off = 0u;
                }
                blocks += pair_n * 64u;
                count -= pair_n;
                if (count == 0u) return;
            }

            // Now other has 0 queued blocks. Enforce strict FIFO high-water cap on cur.q before queuing new blocks.
            size_t const cq = queued_blocks(lane);
            if (cq + count > kHighWaterBlocks) {
                size_t excess = (cq + count) - kHighWaterBlocks;
                size_t const from_q = std::min(excess, cq);
                if (from_q > 0u) {
                    takenc::MD5::transform_single_blocks(cur.state, cur.q.data() + cur.q_off, from_q);
                    cur.q_off += from_q * 64u;
                    if (cur.q_off == cur.q.size()) {
                        cur.q.clear();
                        cur.q_off = 0u;
                    }
                    excess -= from_q;
                }
                if (excess > 0u) {
                    takenc::MD5::transform_single_blocks(cur.state, blocks, excess);
                    blocks += excess * 64u;
                    count -= excess;
                }
            }
            if (count == 0u) return;

            size_t const add_bytes = count * 64u;
            if (cur.q_off > 0u && cur.q.size() + add_bytes > kHighWaterBlocks * 64u) {
                size_t const keep = cur.q.size() - cur.q_off;
                if (keep > 0u) std::memmove(cur.q.data(), cur.q.data() + cur.q_off, keep);
                cur.q.resize(keep);
                cur.q_off = 0u;
            }
            size_t const old_sz = cur.q.size();
            cur.q.resize(old_sz + add_bytes);
            std::memcpy(cur.q.data() + old_sz, blocks, add_bytes);
        }

        Lane lanes_[2];
    };

    // File input streambuf that computes the whole-file MD5 (and optional 16x64 KiB sample MD5 matching
    // sample_source_hash()) over bytes [0, hashed_end_) as they are read sequentially.
    class HashingInputStreambuf final : public std::streambuf {
      public:
        static constexpr size_t kBufSize = 256u << 10;
        static constexpr uint64_t kMaxSeekDrain = 256u << 10;
        static constexpr uint64_t kSamplePiece = 64u << 10;
        static constexpr uint64_t kSamplePieces = 16u;

        HashingInputStreambuf(uint64_t sample_file_size, bool compute_sample, const std::atomic<bool> *cancel = nullptr,
                              SharedDualMd5 *dual = nullptr)
            :
#if defined(_LIBCPP_VERSION)
              file_buf_(64u << 10),
#endif
              buf_(kBufSize), dual_(dual), sample_size_(sample_file_size), compute_sample_(compute_sample),
              cancel_(cancel) {
#if defined(_LIBCPP_VERSION)
            // LLVM/Apple libc++'s basic_filebuf does not override xsgetn/xsputn, so pubsetbuf(nullptr, 0)
            // turns bulk sgetn() calls into one read(2) syscall per byte. Keep a 64 KiB buffer on libc++.
            file_.pubsetbuf(file_buf_.data(), static_cast<std::streamsize>(file_buf_.size()));
#else
            file_.pubsetbuf(nullptr, 0);
#endif
            if (compute_sample_) {
                uint64_t const last = (sample_size_ > kSamplePiece) ? (sample_size_ - kSamplePiece) : 0u;
                for (uint64_t i = 0; i < kSamplePieces; ++i) {
                    uint64_t const off = (sample_size_ <= kSamplePiece * kSamplePieces)
                                             ? i * kSamplePiece
                                             : (last / (kSamplePieces - 1u)) * i;
                    if (off >= sample_size_) break;
                    uint64_t const want = std::min(kSamplePiece, sample_size_ - off);
                    sample_ranges_[sample_count_++] = {off, off + want};
                }
            }
        }
        ~HashingInputStreambuf() override {
            if (!finalized_ && dual_ != nullptr) dual_->discard(0u);
        }
        HashingInputStreambuf(const HashingInputStreambuf &) = delete;
        HashingInputStreambuf &operator=(const HashingInputStreambuf &) = delete;

        bool open(const std::filesystem::path &path) {
            return file_.open(path, std::ios::binary | std::ios::in) != nullptr;
        }

        // Verifies EOF on the open file descriptor, drains any unhashed tail bytes (such as trailing metadata or
        // tags), hashes the optional correction file, and emits the digests. Returns false to trigger fallback.
        bool finish(uint64_t expected_size, const std::filesystem::path &correction, std::string &full_hash_out,
                    std::string &sample_hash_out) {
            if (finalized_ || !file_.is_open()) return false;
            if (cancel_ != nullptr && cancel_->load(std::memory_order_relaxed)) return false;

            pos_type const end_pos = file_.pubseekoff(0, std::ios_base::end, std::ios_base::in);
            if (end_pos == pos_type(off_type(-1))) return false;
            uint64_t const actual_size = static_cast<uint64_t>(end_pos);
            if (actual_size != expected_size || hashed_end_ > actual_size) return false;

            if (hashed_end_ < actual_size) {
                if (file_.pubseekpos(pos_type(static_cast<off_type>(hashed_end_)), std::ios_base::in) ==
                    pos_type(off_type(-1))) {
                    return false;
                }
                while (hashed_end_ < actual_size) {
                    if (cancel_ != nullptr && cancel_->load(std::memory_order_relaxed)) return false;
                    std::streamsize const got = file_.sgetn(buf_.data(), static_cast<std::streamsize>(buf_.size()));
                    if (got <= 0) return false;
                    feed_sequential(reinterpret_cast<const uint8_t *>(buf_.data()), static_cast<size_t>(got));
                }
                if (hashed_end_ != actual_size) return false;
            }

            if (!correction.empty()) {
                std::ifstream cifs(correction, std::ios::binary);
                if (!cifs) return false;
                while (cifs) {
                    if (cancel_ != nullptr && cancel_->load(std::memory_order_relaxed)) return false;
                    cifs.read(buf_.data(), static_cast<std::streamsize>(buf_.size()));
                    auto const got = static_cast<size_t>(cifs.gcount());
                    if (got > 0u) update_main(reinterpret_cast<const uint8_t *>(buf_.data()), got);
                }
                if (!cifs.eof()) return false;
            }

            finalized_ = true;
            if (dual_ != nullptr) {
                full_hash_out = dual_->finish(0u);
            } else {
                md5_.finalize();
                full_hash_out = md5_.to_string();
            }
            if (compute_sample_ && sample_size_ == expected_size && sample_idx_ == sample_count_) {
                sample_md5_.finalize();
                sample_hash_out = sample_md5_.to_string();
            }
            return !full_hash_out.empty();
        }

      protected:
        int_type underflow() override {
            if (gptr() < egptr()) return traits_type::to_int_type(*gptr());
            uint64_t const read_off = file_pos_;
            std::streamsize const got = file_.sgetn(buf_.data(), static_cast<std::streamsize>(buf_.size()));
            if (got <= 0) return traits_type::eof();
            buf_start_ = read_off;
            file_pos_ = read_off + static_cast<uint64_t>(got);
            setg(buf_.data(), buf_.data(), buf_.data() + got);
            record_chunk(read_off, reinterpret_cast<const uint8_t *>(buf_.data()), static_cast<size_t>(got));
            return traits_type::to_int_type(*gptr());
        }

        std::streamsize xsgetn(char *s, std::streamsize count) override {
            if (count <= 0) return 0;
            std::streamsize total = 0;
            while (count > 0) {
                std::streamsize const avail = egptr() - gptr();
                if (avail > 0) {
                    std::streamsize const take = std::min(avail, count);
                    std::memcpy(s, gptr(), static_cast<size_t>(take));
                    gbump(static_cast<int>(take));
                    s += take;
                    count -= take;
                    total += take;
                    continue;
                }
                if (static_cast<size_t>(count) >= buf_.size()) {
                    uint64_t const read_off = file_pos_;
                    std::streamsize const got = file_.sgetn(s, count);
                    if (got <= 0) break;
                    file_pos_ = read_off + static_cast<uint64_t>(got);
                    buf_start_ = file_pos_;
                    setg(nullptr, nullptr, nullptr);
                    record_chunk(read_off, reinterpret_cast<const uint8_t *>(s), static_cast<size_t>(got));
                    bool const short_read = (got < count);
                    s += got;
                    count -= got;
                    total += got;
                    if (short_read) break;
                    continue;
                }
                if (traits_type::eq_int_type(underflow(), traits_type::eof())) break;
            }
            return total;
        }

        pos_type seekoff(off_type off, std::ios_base::seekdir dir, std::ios_base::openmode which) override {
            if ((which & std::ios_base::in) == 0) return pos_type(off_type(-1));
            uint64_t const cur = buf_start_ + static_cast<uint64_t>(gptr() - eback());
            if (dir == std::ios_base::cur && off == 0) {
                return pos_type(static_cast<off_type>(cur));
            }
            uint64_t const buf_end = buf_start_ + static_cast<uint64_t>(egptr() - eback());
            if (dir == std::ios_base::beg && off >= 0) {
                uint64_t const target = static_cast<uint64_t>(off);
                if (eback() != nullptr && target >= buf_start_ && target <= buf_end) {
                    setg(eback(), eback() + static_cast<std::ptrdiff_t>(target - buf_start_), egptr());
                    return pos_type(static_cast<off_type>(target));
                }
                if (!finalized_ && target > hashed_end_ && (target - hashed_end_) <= kMaxSeekDrain &&
                    drain_to(target)) {
                    return pos_type(static_cast<off_type>(target));
                }
            } else if (dir == std::ios_base::cur) {
                uint64_t target = cur;
                if (off < 0) {
                    uint64_t const mag = static_cast<uint64_t>(-(off + 1)) + 1u;
                    if (mag > cur) return pos_type(off_type(-1));
                    target = cur - mag;
                } else {
                    target = cur + static_cast<uint64_t>(off);
                }
                if (eback() != nullptr && target >= buf_start_ && target <= buf_end) {
                    setg(eback(), eback() + static_cast<std::ptrdiff_t>(target - buf_start_), egptr());
                    return pos_type(static_cast<off_type>(target));
                }
                if (!finalized_ && target > hashed_end_ && (target - hashed_end_) <= kMaxSeekDrain &&
                    drain_to(target)) {
                    return pos_type(static_cast<off_type>(target));
                }
                pos_type const np = file_.pubseekpos(pos_type(static_cast<off_type>(target)), std::ios_base::in);
                if (np == pos_type(off_type(-1))) return np;
                file_pos_ = static_cast<uint64_t>(np);
                buf_start_ = file_pos_;
                setg(nullptr, nullptr, nullptr);
                return np;
            }
            pos_type const np = file_.pubseekoff(off, dir, std::ios_base::in);
            if (np == pos_type(off_type(-1))) return np;
            file_pos_ = static_cast<uint64_t>(np);
            buf_start_ = file_pos_;
            setg(nullptr, nullptr, nullptr);
            return np;
        }

        pos_type seekpos(pos_type sp, std::ios_base::openmode which) override {
            return seekoff(off_type(sp), std::ios_base::beg, which);
        }

      private:
        void update_main(const uint8_t *data, size_t len) {
            if (dual_ != nullptr) {
                dual_->push(0u, data, len);
            } else {
                md5_.update(data, len);
            }
        }

        bool drain_to(uint64_t target) {
            if (file_pos_ != hashed_end_) {
                if (file_.pubseekpos(pos_type(static_cast<off_type>(hashed_end_)), std::ios_base::in) ==
                    pos_type(off_type(-1))) {
                    return false;
                }
                file_pos_ = hashed_end_;
            }
            setg(nullptr, nullptr, nullptr);
            while (hashed_end_ < target) {
                size_t const want = static_cast<size_t>(std::min<uint64_t>(buf_.size(), target - hashed_end_));
                std::streamsize const got = file_.sgetn(buf_.data(), static_cast<std::streamsize>(want));
                if (got <= 0) {
                    buf_start_ = file_pos_;
                    return false;
                }
                file_pos_ += static_cast<uint64_t>(got);
                feed_sequential(reinterpret_cast<const uint8_t *>(buf_.data()), static_cast<size_t>(got));
            }
            buf_start_ = file_pos_;
            return hashed_end_ == target;
        }

        void record_chunk(uint64_t off, const uint8_t *data, size_t len) {
            if (len == 0u || finalized_) return;
            if (off <= hashed_end_ && off + static_cast<uint64_t>(len) > hashed_end_) {
                uint64_t const skip = hashed_end_ - off;
                feed_sequential(data + skip, len - static_cast<size_t>(skip));
            }
        }

        void feed_sequential(const uint8_t *data, size_t len) {
            uint64_t const seg_start = hashed_end_;
            uint64_t const seg_end = seg_start + static_cast<uint64_t>(len);
            update_main(data, len);
            if (compute_sample_) {
                while (sample_idx_ < sample_count_) {
                    uint64_t const r_start = sample_ranges_[sample_idx_].first;
                    uint64_t const r_end = sample_ranges_[sample_idx_].second;
                    if (r_start >= seg_end) break;
                    if (r_end <= seg_start) {
                        ++sample_idx_;
                        continue;
                    }
                    uint64_t const lo = std::max(seg_start, r_start);
                    uint64_t const hi = std::min(seg_end, r_end);
                    sample_md5_.update(data + static_cast<size_t>(lo - seg_start), static_cast<size_t>(hi - lo));
                    if (hi == r_end) {
                        ++sample_idx_;
                    } else {
                        break;
                    }
                }
            }
            hashed_end_ = seg_end;
        }

#if defined(_LIBCPP_VERSION)
        std::vector<char> file_buf_; // declared before file_ so file_ closes before file_buf_ is freed
#endif
        std::filebuf file_;
        std::vector<char> buf_;
        takenc::MD5 md5_;
        SharedDualMd5 *dual_ = nullptr;
        takenc::MD5 sample_md5_;
        std::array<std::pair<uint64_t, uint64_t>, kSamplePieces> sample_ranges_{};
        size_t sample_count_ = 0;
        size_t sample_idx_ = 0;
        uint64_t sample_size_ = 0;
        bool compute_sample_ = false;
        const std::atomic<bool> *cancel_ = nullptr;
        uint64_t file_pos_ = 0;
        uint64_t buf_start_ = 0;
        uint64_t hashed_end_ = 0;
        bool finalized_ = false;
    };

    // File output streambuf that computes the whole-file MD5 as bytes are written sequentially.
    // Any seek away from the current end disables the hash so the caller falls back to a file pass.
    class HashingOutputStreambuf final : public std::streambuf {
      public:
        static constexpr size_t kBufSize = 256u << 10;

        explicit HashingOutputStreambuf(SharedDualMd5 *dual = nullptr)
            :
#if defined(_LIBCPP_VERSION)
              file_buf_(64u << 10),
#endif
              buf_(kBufSize), dual_(dual) {
#if defined(_LIBCPP_VERSION)
            // LLVM/Apple libc++'s basic_filebuf does not override xsgetn/xsputn, so pubsetbuf(nullptr, 0)
            // turns bulk sputn() calls into one write(2) syscall per byte. Keep a 64 KiB buffer on libc++.
            file_.pubsetbuf(file_buf_.data(), static_cast<std::streamsize>(file_buf_.size()));
#else
            file_.pubsetbuf(nullptr, 0);
#endif
            setp(buf_.data(), buf_.data() + buf_.size());
        }
        ~HashingOutputStreambuf() override {
            try {
                if (file_.is_open()) {
                    (void)flush_buf();
                    file_.close();
                }
            } catch (...) {
                io_error_ = true;
            }
            if (!finalized_ && dual_ != nullptr) dual_->discard(1u);
        }
        HashingOutputStreambuf(const HashingOutputStreambuf &) = delete;
        HashingOutputStreambuf &operator=(const HashingOutputStreambuf &) = delete;

        bool open(const std::filesystem::path &path) {
            return file_.open(path, std::ios::binary | std::ios::out | std::ios::trunc) != nullptr;
        }

        bool close() {
            if (!file_.is_open()) return !io_error_;
            bool const flushed = flush_buf();
            bool const closed = (file_.close() != nullptr);
            if (!flushed || !closed) {
                io_error_ = true;
                if (dual_ != nullptr) dual_->discard(1u);
            }
            return !io_error_;
        }

        bool finish(uint64_t expected_size, std::string &hash_out) {
            if (finalized_ || !sequential_ || io_error_ || bytes_written_ != expected_size) {
                if (!finalized_ && dual_ != nullptr) dual_->discard(1u);
                return false;
            }
            finalized_ = true;
            if (dual_ != nullptr) {
                hash_out = dual_->finish(1u);
            } else {
                md5_.finalize();
                hash_out = md5_.to_string();
            }
            return !hash_out.empty();
        }

      protected:
        int_type overflow(int_type ch) override {
            if (!flush_buf()) return traits_type::eof();
            if (!traits_type::eq_int_type(ch, traits_type::eof())) {
                *pptr() = traits_type::to_char_type(ch);
                pbump(1);
            }
            return traits_type::not_eof(ch);
        }

        std::streamsize xsputn(const char *s, std::streamsize count) override {
            if (count <= 0) return 0;
            std::streamsize const avail = epptr() - pptr();
            if (count <= avail) {
                std::memcpy(pptr(), s, static_cast<size_t>(count));
                pbump(static_cast<int>(count));
                return count;
            }
            if (!flush_buf()) return 0;
            if (static_cast<size_t>(count) >= buf_.size()) {
                std::streamsize const wrote = file_.sputn(s, count);
                if (wrote != count) {
                    io_error_ = true;
                    if (dual_ != nullptr) dual_->discard(1u);
                    return wrote;
                }
                if (sequential_ && !finalized_) {
                    update_main(reinterpret_cast<const uint8_t *>(s), static_cast<size_t>(wrote));
                    bytes_written_ += static_cast<uint64_t>(wrote);
                }
                pos_ += static_cast<uint64_t>(wrote);
                return wrote;
            }
            std::memcpy(pptr(), s, static_cast<size_t>(count));
            pbump(static_cast<int>(count));
            return count;
        }

        int sync() override {
            if (!flush_buf()) return -1;
            return file_.pubsync();
        }

        pos_type seekoff(off_type off, std::ios_base::seekdir dir, std::ios_base::openmode which) override {
            if ((which & std::ios_base::out) == 0) return pos_type(off_type(-1));
            if (dir == std::ios_base::cur && off == 0) {
                return pos_type(static_cast<off_type>(pos_ + static_cast<uint64_t>(pptr() - pbase())));
            }
            if (!flush_buf()) return pos_type(off_type(-1));
            pos_type const np = file_.pubseekoff(off, dir, std::ios_base::out);
            if (np == pos_type(off_type(-1))) return np;
            uint64_t const new_pos = static_cast<uint64_t>(np);
            if (new_pos != pos_) {
                sequential_ = false;
                if (dual_ != nullptr) dual_->discard(1u);
            }
            pos_ = new_pos;
            return np;
        }

        pos_type seekpos(pos_type sp, std::ios_base::openmode which) override {
            return seekoff(off_type(sp), std::ios_base::beg, which);
        }

      private:
        void update_main(const uint8_t *data, size_t len) {
            if (dual_ != nullptr) {
                dual_->push(1u, data, len);
            } else {
                md5_.update(data, len);
            }
        }

        bool flush_buf() {
            std::ptrdiff_t const n = pptr() - pbase();
            if (n <= 0) return true;
            std::streamsize const wrote = file_.sputn(pbase(), n);
            setp(buf_.data(), buf_.data() + buf_.size());
            if (wrote != n) {
                io_error_ = true;
                if (dual_ != nullptr) dual_->discard(1u);
                return false;
            }
            if (sequential_ && !finalized_) {
                update_main(reinterpret_cast<const uint8_t *>(buf_.data()), static_cast<size_t>(n));
                bytes_written_ += static_cast<uint64_t>(n);
            }
            pos_ += static_cast<uint64_t>(n);
            return true;
        }

#if defined(_LIBCPP_VERSION)
        std::vector<char> file_buf_; // declared before file_ so file_ flushes/closes before file_buf_ is freed
#endif
        std::filebuf file_;
        std::vector<char> buf_;
        takenc::MD5 md5_;
        SharedDualMd5 *dual_ = nullptr;
        uint64_t pos_ = 0;
        uint64_t bytes_written_ = 0;
        bool sequential_ = true;
        bool io_error_ = false;
        bool finalized_ = false;
    };

    // --- takc_compat_decode.cpp ---
    int do_file_info(const std::string &input_file, bool no_correction = false,
                     const std::string &explicit_corr_file = {});
    // `warning` receives what is otherwise written to stderr about a cut-off tag block. Fails without a message soon
    // after `cancel` becomes true.
    int do_decode(const std::string &input_file, const std::string &output_file, bool test_only, bool check_md5,
                  bool quiet = false, bool no_correction = false, const std::string &explicit_corr_file = {},
                  bool require_correction = false, const std::string &seek_spec = {}, int threads = 0,
                  std::string *warning = nullptr, const std::atomic<bool> *cancel = nullptr,
                  StreamHashCapture *hashes = nullptr);
    std::map<std::string, std::string> extract_tak_ape_tags(const std::string &tak_path);
    bool tak_file_has_wave_meta(const std::string &tak_path);
    // Throws when the metadata in front of the audio is damaged. `md5_out` receives the MD5 of the audio, or nothing
    // when the file stores none.
    takdecomp::StreamInfo check_tak_header(const std::string &tak_path, std::string *md5_out = nullptr);

    // --- takc_compat_encode.cpp ---
    int verify_encoded(const std::string &input_file, const std::string &tak_file, bool ignore_header_size,
                       bool check_stored_md5, bool quiet, bool no_correction = true,
                       const std::string &explicit_corr_file = {}, std::string *tak_hash_out = nullptr);
    bool configure_preset(const std::string &p, takenc::EncoderConfig &cfg);
    // `warning` receives what is otherwise written to stderr about parts of the source that are not stored.
    int do_encode(const std::string &input_file, const std::string &output_file, const takenc::EncoderConfig &cfg,
                  bool quiet, std::string *warning = nullptr, StreamHashCapture *hashes = nullptr);

    // --- takc_takx.cpp ---
    bool has_takx_ext(const std::string &path);
    int do_takx_file_info(const std::string &input_file, bool no_correction, const std::string &explicit_corr);
    int do_takx_encode(const std::string &input_file, const std::string &output_file, const takenc::EncoderConfig &cfg,
                       bool no_pitch, bool no_sparse, bool no_nlms, bool no_adaptive, bool quiet,
                       StreamHashCapture *hashes = nullptr);
    std::string trailing_bytes_warning(uint64_t bytes);
    // `warning` receives what is otherwise written to stderr about ignored bytes after the end of the stream. Fails
    // without a message soon after `cancel` becomes true.
    int do_takx_decode(const std::string &input_file, const std::string &output_file, bool test_only, bool quiet,
                       bool no_correction, const std::string &explicit_corr_file, bool require_correction, int threads,
                       const std::string &seek_spec, bool recover_damaged = false, std::string *warning = nullptr,
                       const std::atomic<bool> *cancel = nullptr, StreamHashCapture *hashes = nullptr);

    // --- takc_folder.cpp ---
    struct FolderConvertOptions {
        std::string input_dir;
        std::string output_dir;
        takenc::EncoderConfig cfg;
        takio::TranscodeOptions topts;
        bool use_takx = true;
        takio::AudioFormat decode_to = takio::AudioFormat::Unknown; // Flac or Wav: convert .tak/.takx files back
        bool dry_run = false;
        bool prune = false;       // move and delete the outputs of moved and deleted sources
        bool prune_all = false;   // also when most sources are gone
        bool copy_others = false; // copy lossy music, covers, cue sheets, logs and playlists as they are
        bool takx_no_pitch = false;
        bool takx_no_sparse = false;
        bool takx_no_nlms = false;
        bool takx_no_adaptive = false;
        bool no_correction = false;
        bool require_correction = false;
        bool quiet = false;
    };

    struct FolderVerifyOptions {
        std::string input_dir;
        std::string source_dir; // --source <music>: verify recorded sources against <input_dir>/.takc_state.tsv
        bool record = false;    // --record: compare the sources without an MD5 there with their copies, and record them
        bool restore = false;   // --restore: put damaged sources back from their copies
        bool dry_run = false;   // with --restore
        bool ignore_header_size = false; // -ihs: the library was made with it
        int threads = 0;
        bool no_correction = false;
        bool require_correction = false;
        bool quiet = false;
    };

    int do_folder_convert(const FolderConvertOptions &opts);
    int do_folder_verify(const FolderVerifyOptions &opts);
    int do_folder_verify_source(const FolderVerifyOptions &opts);

} // namespace takc_cli

#endif // TAKC_CLI_HPP
