// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#ifndef TAK_IO_AUDIO_TRANSCODER_INTERNAL_HPP
#define TAK_IO_AUDIO_TRANSCODER_INTERNAL_HPP

#include "tak_io/audio_transcoder.hpp"
#include "takx/byte_reader.hpp"
#include "takx/md5.hpp"
#include "takx/version.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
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
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace takio::detail {

    // =====================================================================
    // Endian & String Helpers
    // =====================================================================
    inline std::filesystem::path path_from_utf8(const std::string &utf8) {
#if defined(__cpp_char8_t)
        return std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t *>(utf8.data()), utf8.size()));
#else
        return std::filesystem::u8path(utf8);
#endif
    }

    // Tags that carry a whole FLAC metadata block as base64, not text.
    inline bool is_binary_block_tag(const std::string &lower_key) noexcept {
        return lower_key == "metadata_block_picture" || lower_key == "metadata_block_cuesheet";
    }

    inline std::string to_lower_ascii(std::string s) {
        for (char &c : s) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return s;
    }

    inline void emit_warning(const TranscodeOptions &opts, const std::string &message) {
        if (opts.warnings != nullptr) {
            opts.warnings->push_back(message);
        } else {
            std::cerr << message << "\n";
        }
    }

    inline uint16_t rd_le16(const uint8_t *p) noexcept {
        return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
    }
    inline uint32_t rd_le24(const uint8_t *p) noexcept {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16);
    }
    inline uint32_t rd_le32(const uint8_t *p) noexcept {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
               (static_cast<uint32_t>(p[3]) << 24);
    }
    inline uint64_t rd_le64(const uint8_t *p) noexcept {
        return static_cast<uint64_t>(rd_le32(p)) | (static_cast<uint64_t>(rd_le32(p + 4u)) << 32);
    }

    inline uint16_t rd_be16(const uint8_t *p) noexcept {
        return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]);
    }
    inline uint32_t rd_be24(const uint8_t *p) noexcept {
        return (static_cast<uint32_t>(p[0]) << 16) | (static_cast<uint32_t>(p[1]) << 8) | static_cast<uint32_t>(p[2]);
    }
    inline uint32_t rd_be32(const uint8_t *p) noexcept {
        return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
               (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
    }
    inline uint64_t rd_be64(const uint8_t *p) noexcept {
        return (static_cast<uint64_t>(rd_be32(p)) << 32) | static_cast<uint64_t>(rd_be32(p + 4u));
    }

    inline void wr_le16(uint8_t *p, uint16_t v) noexcept {
        p[0] = static_cast<uint8_t>(v & 0xFFu);
        p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    }
    inline void wr_le32(uint8_t *p, uint32_t v) noexcept {
        p[0] = static_cast<uint8_t>(v & 0xFFu);
        p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    }
    inline void wr_le64(uint8_t *p, uint64_t v) noexcept {
        wr_le32(p, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
        wr_le32(p + 4u, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFULL));
    }

    inline void wr_be16(uint8_t *p, uint16_t v) noexcept {
        p[0] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        p[1] = static_cast<uint8_t>(v & 0xFFu);
    }
    inline void wr_be32(uint8_t *p, uint32_t v) noexcept {
        p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
        p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        p[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        p[3] = static_cast<uint8_t>(v & 0xFFu);
    }
    inline void wr_be64(uint8_t *p, uint64_t v) noexcept {
        wr_be32(p, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFULL));
        wr_be32(p + 4u, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
    }

    inline void push_be16(std::vector<uint8_t> &v, uint16_t x) {
        uint8_t b[2]{};
        wr_be16(b, x);
        v.insert(v.end(), b, b + 2);
    }
    inline void push_be24(std::vector<uint8_t> &v, uint32_t x) {
        v.push_back(static_cast<uint8_t>((x >> 16) & 0xFFu));
        v.push_back(static_cast<uint8_t>((x >> 8) & 0xFFu));
        v.push_back(static_cast<uint8_t>(x & 0xFFu));
    }
    inline void push_be32(std::vector<uint8_t> &v, uint32_t x) {
        uint8_t b[4]{};
        wr_be32(b, x);
        v.insert(v.end(), b, b + 4);
    }
    inline void push_be64(std::vector<uint8_t> &v, uint64_t x) {
        uint8_t b[8]{};
        wr_be64(b, x);
        v.insert(v.end(), b, b + 8);
    }
    inline void push_le16(std::vector<uint8_t> &v, uint16_t x) {
        uint8_t b[2]{};
        wr_le16(b, x);
        v.insert(v.end(), b, b + 2);
    }
    inline void push_le32(std::vector<uint8_t> &v, uint32_t x) {
        uint8_t b[4]{};
        wr_le32(b, x);
        v.insert(v.end(), b, b + 4);
    }
    inline void push_le64(std::vector<uint8_t> &v, uint64_t x) {
        uint8_t b[8]{};
        wr_le64(b, x);
        v.insert(v.end(), b, b + 8);
    }

    inline int32_t sign_extend24(uint32_t u) noexcept {
        u &= 0xFFFFFFu;
        if ((u & 0x800000u) != 0u) u |= 0xFF000000u;
        return static_cast<int32_t>(u);
    }

    // IEEE-754 80-bit big-endian extended float (Apple AIFF COMM sampleRate).
    inline double decode_apple_ext80(const uint8_t b[10]) noexcept {
        uint16_t const se = rd_be16(b);
        uint64_t const mant = rd_be64(b + 2u);
        int const exp = static_cast<int>(se & 0x7FFFu);
        if (exp == 0 && mant == 0ULL) return 0.0;
        if (exp == 0x7FFF) return 0.0;
        double val = std::ldexp(static_cast<double>(mant), (exp - 16383) - 63);
        return ((se & 0x8000u) != 0u) ? -val : val;
    }

    inline void encode_apple_ext80(double val, uint8_t out[10]) noexcept {
        std::memset(out, 0, 10u);
        if (!(val > 0.0) && !(val < 0.0)) return;
        uint16_t sign = 0u;
        if (val < 0.0) {
            sign = 0x8000u;
            val = -val;
        }
        int e = 0;
        double const frac = std::frexp(val, &e); // val = frac * 2^e, frac in [0.5, 1.0)
        int const biased = 16383 + (e - 1);
        if (biased <= 0 || biased >= 0x7FFF) return;
        double const scaled = std::ldexp(frac, 64);
        uint64_t const mant = static_cast<uint64_t>(scaled);
        wr_be16(out, static_cast<uint16_t>(sign | static_cast<uint16_t>(biased)));
        wr_be64(out + 2u, mant);
    }

    enum class PcmKind : uint8_t { Int8 = 0, Int16 = 1, Int24 = 2, Int32 = 3, Float32 = 4, Float64 = 5 };

    inline uint16_t pcm_kind_bits(PcmKind k) noexcept {
        if (k == PcmKind::Int8) return 8u;
        if (k == PcmKind::Int16) return 16u;
        if (k == PcmKind::Int24) return 24u;
        if (k == PcmKind::Int32 || k == PcmKind::Float32) return 32u;
        return 64u;
    }

    struct DecodedAudio {
        PcmKind kind = PcmKind::Int16;
        uint32_t sample_rate = 44100;
        uint16_t channels = 2;
        uint32_t channel_mask = 0;
        uint64_t num_frames = 0;
        // Interleaved little-endian canonical WAV-ready bytes:
        // Int8 is unsigned uint8_t [0..255] (WAV convention); Int16/24/32 signed LE; Float32/64 IEEE LE.
        std::vector<uint8_t> wav_pcm;
        std::map<std::string, std::string> tags;
        std::vector<size_t> dropped_picture_sizes; // embedded pictures that exceed the tag limits
        std::string warning;                       // what is wrong with the file although all of its audio is here
    };

    // The tags of a file under the names that FLAC files use, with several values of one key as in DecodedAudio.
    struct ForeignTags {
        std::map<std::string, std::string> tags;
        std::map<std::string, size_t> fields_left_out; // by the names that the file has for them, and how often
        std::vector<size_t> dropped_picture_sizes;     // pictures that exceed the tag limits

        bool empty() const noexcept { return tags.empty() && fields_left_out.empty() && dropped_picture_sizes.empty(); }
    };

    struct Json {
        std::string name;        // in an object
        std::string text;        // of a string, number, or word
        std::vector<Json> items; // of an object or an array

        const Json &at(std::string_view key) const; // an empty value when there is none
    };

    struct ProbedAudioInfo {
        bool ok = false;
        std::string codec_name;
        std::string sample_fmt;
        int bits_per_raw_sample = 0;
        int sample_rate = 0;
        int channels = 0;
        Json probe; // all that ffprobe says
    };

    // --- pcm_containers.cpp ---
    double read_norm_sample(const DecodedAudio &a, uint64_t frame, uint16_t ch) noexcept;
    int32_t read_int_sample(const DecodedAudio &a, uint64_t frame, uint16_t ch, int target_bits) noexcept;
    void convert_pcm_bits_in_place(DecodedAudio &a, int target_bits);
    void write_canonical_wav_stream(std::ostream &os, const DecodedAudio &a, bool force_rf64);
    void write_canonical_wav_file(const std::string &path, const DecodedAudio &a, bool force_rf64 = false);
    DecodedAudio read_wav_bytes_any(const uint8_t *data, size_t size);
    void write_compressed_wav_stream(std::ostream &os, const DecodedAudio &a, const std::string &codec);
    DecodedAudio decode_aiff_bytes(const uint8_t *data, size_t size);
    void write_aiff_stream(std::ostream &os, const DecodedAudio &a, const std::string &out_codec, bool force_aifc);
    DecodedAudio decode_w64_bytes(const uint8_t *data, size_t size);
    void write_w64_stream(std::ostream &os, const DecodedAudio &a);
    DecodedAudio decode_caf_bytes(const uint8_t *data, size_t size);
    void write_caf_stream(std::ostream &os, const DecodedAudio &a, const std::string &out_codec);
    DecodedAudio decode_au_bytes(const uint8_t *data, size_t size);
    void write_au_stream(std::ostream &os, const DecodedAudio &a, const std::string &out_codec);
    DecodedAudio decode_raw_bytes(const uint8_t *data, size_t size, const RawAudioSpec &spec);
    void write_raw_stream(std::ostream &os, const DecodedAudio &a, const RawAudioSpec &spec, AudioFormat fmt);
    bool probe_pcm_container_header(const std::string &path, AudioFormat fmt, AudioStreamHeader &out);

    // --- native_qoa.cpp ---
    DecodedAudio decode_qoa_bytes(const uint8_t *data, size_t size);
    void write_qoa_stream(std::ostream &os, const DecodedAudio &a);

    // --- native_flac.cpp ---
    bool is_valid_flac_cuesheet_block(std::span<const uint8_t> data) noexcept;
    struct FlacPicture { // points into the parsed block
        uint32_t type = 0u;
        std::string_view mime_type;
        std::string_view description;
        std::span<const uint8_t> data;
    };
    bool parse_flac_picture_block(std::span<const uint8_t> block, FlacPicture &out) noexcept;
    bool base64_decode(std::string_view text, std::vector<uint8_t> &out);
    // Adds a valid picture block to `tags`. Returns false when the pictures of the file would exceed the tag limits.
    bool store_flac_picture(std::map<std::string, std::string> &tags, std::span<const uint8_t> block);
    // Both throw soon after `cancel` becomes true. `expected_bytes`: the size of the audio, when it is known.
    // When `check_declared_samples` is true, a non-zero STREAMINFO sample total must match decoded samples.
    DecodedAudio decode_flac_bytes(const uint8_t *data, size_t size, const std::atomic<bool> *cancel = nullptr,
                                   size_t expected_bytes = 0, bool check_declared_samples = false);
    bool probe_flac_header(const std::string &path, AudioStreamHeader &out);
    void write_flac_stream(std::ostream &os, const DecodedAudio &src_a, int preset,
                           const std::map<std::string, std::string> &tags, const std::atomic<bool> *cancel = nullptr,
                           const std::function<void(double)> &progress = nullptr);
    // Copies a .flac file with `tags` in place of its own metadata; the bytes of the audio stay as they are.
    void copy_flac_with_tags(std::istream &is, std::ostream &os, const std::map<std::string, std::string> &tags);

    // --- tag_readers.cpp ---
    // Reads the tags of a WAV, RF64, AIFF, CAF, Ogg, MP4 or DSF file, and ID3v2 and APE tags of every other one.
    ForeignTags read_foreign_tags(std::istream &is);
    // `read_picture` gets the index of a stream and returns the bytes of the picture in it.
    ForeignTags tags_from_ffprobe(const Json &probe,
                                  const std::function<std::vector<uint8_t>(const std::string &)> &read_picture);
    Json parse_json(std::string_view text); // throws std::runtime_error
    // Moves the tags to `out`, and names those that are not kept in one warning.
    void take_foreign_tags(ForeignTags &&found, const std::string &input_path, const TranscodeOptions &opts,
                           std::map<std::string, std::string> &out);

    // --- ffmpeg_bridge.cpp ---
    std::vector<uint8_t> slurp_file_or_stdin(const std::string &path);
    void stream_file_to_stdout(const std::string &path);
    std::vector<std::string> split_multivalue_tag_parts(const std::string &value);
    std::string sanitize_ffmpeg_metadata_value(const std::string &value);
    // Replaces the joined text FFmpeg wrote for repeated tags in an MP3 or MP4 file, and adds the pictures. Returns
    // false, with the file unchanged, when there is nothing to write or the file is not laid out as FFmpeg writes it.
    // `pictures_left_out` is the number of pictures in `tags` that are not in the file.
    bool patch_tags_in_file(const std::string &path, AudioFormat fmt, const std::map<std::string, std::string> &tags,
                            size_t &pictures_left_out);
    ProbedAudioInfo probe_with_ffprobe(const std::string &path);
    // The tags of a file that FFmpeg decodes. FFmpeg joins several values of one field or takes only the first, so its
    // own answer counts only where there is no reader for the format.
    ForeignTags read_tags_beside_ffmpeg(const std::string &path, const ProbedAudioInfo &probed);
    bool is_lossy_codec_name(const std::string &cn);
    // One silent sample in the format that ffmpeg_decode_to_wav() would write. Throws when it would refuse the file.
    DecodedAudio probe_ffmpeg_output(const std::string &input_path, AudioFormat in_fmt, const TranscodeOptions &opts);
    void ffmpeg_decode_to_wav(const std::string &input_path, AudioFormat in_fmt, const TranscodeOptions &opts,
                              const std::string &wav_out_path, std::map<std::string, std::string> &tags_out);
    void ffmpeg_encode_from_wav(const std::string &wav_in_path, const std::string &output_path, AudioFormat out_fmt,
                                const TranscodeOptions &opts, const std::map<std::string, std::string> &tags);
    bool is_native_readable_format(AudioFormat f) noexcept;
    bool is_native_writable_format(AudioFormat f, const std::string &out_codec) noexcept;

} // namespace takio::detail

#endif // TAK_IO_AUDIO_TRANSCODER_INTERNAL_HPP
