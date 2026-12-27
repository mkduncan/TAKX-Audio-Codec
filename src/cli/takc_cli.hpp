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
        void track(std::string path) { path_ = std::move(path); }

        void keep() { path_.clear(); }

        ~PartialOutputFile() {
            if (!path_.empty()) {
                std::error_code ec;
                std::filesystem::remove(path_from_utf8(path_), ec);
            }
        }

      private:
        std::string path_;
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

    // --- takc_compat_decode.cpp ---
    int do_file_info(const std::string &input_file, bool no_correction = false,
                     const std::string &explicit_corr_file = {});
    // `warning` receives what is otherwise written to stderr about a cut-off tag block. Fails without a message soon
    // after `cancel` becomes true.
    int do_decode(const std::string &input_file, const std::string &output_file, bool test_only, bool check_md5,
                  bool quiet = false, bool no_correction = false, const std::string &explicit_corr_file = {},
                  bool require_correction = false, const std::string &seek_spec = {}, int threads = 0,
                  std::string *warning = nullptr, const std::atomic<bool> *cancel = nullptr);
    std::map<std::string, std::string> extract_tak_ape_tags(const std::string &tak_path);
    bool tak_file_has_wave_meta(const std::string &tak_path);
    // Throws when the metadata in front of the audio is damaged.
    takdecomp::StreamInfo check_tak_header(const std::string &tak_path);

    // --- takc_compat_encode.cpp ---
    int verify_encoded(const std::string &input_file, const std::string &tak_file, bool ignore_header_size,
                       bool check_stored_md5, bool quiet, bool no_correction = true,
                       const std::string &explicit_corr_file = {});
    bool configure_preset(const std::string &p, takenc::EncoderConfig &cfg);
    // `warning` receives what is otherwise written to stderr about parts of the source that are not stored.
    int do_encode(const std::string &input_file, const std::string &output_file, const takenc::EncoderConfig &cfg,
                  bool quiet, std::string *warning = nullptr);

    // --- takc_takx.cpp ---
    bool has_takx_ext(const std::string &path);
    int do_takx_file_info(const std::string &input_file, bool no_correction, const std::string &explicit_corr);
    int do_takx_encode(const std::string &input_file, const std::string &output_file, const takenc::EncoderConfig &cfg,
                       bool no_pitch, bool no_sparse, bool no_nlms, bool no_adaptive, bool quiet);
    std::string trailing_bytes_warning(uint64_t bytes);
    // `warning` receives what is otherwise written to stderr about ignored bytes after the end of the stream. Fails
    // without a message soon after `cancel` becomes true.
    int do_takx_decode(const std::string &input_file, const std::string &output_file, bool test_only, bool quiet,
                       bool no_correction, const std::string &explicit_corr_file, bool require_correction, int threads,
                       const std::string &seek_spec, bool recover_damaged = false, std::string *warning = nullptr,
                       const std::atomic<bool> *cancel = nullptr);

    // --- takc_folder.cpp ---
    struct FolderConvertOptions {
        std::string input_dir;
        std::string output_dir;
        takenc::EncoderConfig cfg;
        takio::TranscodeOptions topts;
        bool use_takx = true;
        takio::AudioFormat decode_to = takio::AudioFormat::Unknown; // Flac or Wav: convert .tak/.takx files back
        bool dry_run = false;
        bool prune = false;     // move and delete the outputs of moved and deleted sources
        bool prune_all = false; // also when most sources are gone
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
