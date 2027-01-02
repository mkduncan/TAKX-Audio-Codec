// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#ifndef TAKX_CODEC_INTERNAL_HPP
#define TAKX_CODEC_INTERNAL_HPP

#include "takx/psycho.hpp"
#include "takx/takx_codec.hpp"
#include "takx/takx_rans.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace takx::codec_detail {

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

    struct EncodedFrameJobResult {
        uint64_t start_sample = 0;
        uint32_t n_samples = 0;
        std::vector<uint8_t> chunk_payload;
        std::vector<uint8_t> corr_chunk_payload;
        FrameStats stats;
    };

    bool read_exact(std::istream &is, uint8_t *dst, size_t n);
    bool read_chunk_payload(std::istream &is, uint64_t plen, std::vector<uint8_t> &out);
    ExtendedWavInfo parse_extended_wav(std::istream &is, bool ignore_header_size, uint64_t input_file_size);
    std::vector<uint8_t> build_wav_header(const TakxStreamInfo &info, uint64_t num_samples, bool use_rf64);
    std::array<uint8_t, kHeaderSize> serialize_header(const TakxStreamInfo &info);
    TakxStreamInfo parse_header(const std::array<uint8_t, kHeaderSize> &h);
    void write_chunk(std::ostream &os, uint8_t type, std::span<const uint8_t> payload, uint64_t &bytes_written);
    void parse_footer_bytes(const std::array<uint8_t, kFooterSize> &f, TakxStreamInfo &info);

    // Reads `n` bytes at an absolute offset; false when they cannot be read.
    using ReadAt = std::function<bool(uint64_t offset, uint8_t *dst, size_t n)>;
    ReadAt read_at_from(std::istream &is);

    // Offset of the footer that ends the stream starting at byte 0, which is where sequential decoding stops. Other
    // data may follow it. The last footer of the file is taken when the seek table before it describes the whole file;
    // otherwise the chunks are followed from the start. nullopt: they lead to no valid footer (damaged or truncated).
    std::optional<uint64_t> find_stream_footer(const ReadAt &read_at, uint64_t file_size);
    std::vector<uint8_t> serialize_seek_table_payload(const std::vector<SeekEntry> &entries);
    void parse_seek_table_payload(std::span<const uint8_t> payload, std::vector<SeekEntry> &entries);
    std::vector<uint8_t> serialize_tags_payload(const std::map<std::string, std::string> &tags);
    void parse_tags_payload(std::span<const uint8_t> payload, std::map<std::string, std::string> &tags);

    std::array<uint8_t, kCorrHeaderSize> serialize_corr_header(const CorrHeaderInfo &ci);
    CorrHeaderInfo parse_corr_header(const std::array<uint8_t, kCorrHeaderSize> &h);
    std::array<uint8_t, kCorrFooterSize> serialize_corr_footer(const CorrHeaderInfo &ci);
    void parse_corr_footer(const std::array<uint8_t, kCorrFooterSize> &f, CorrHeaderInfo &ci);

    void unpack_pcm_int(const uint8_t *raw, SampleFormat fmt, int channels, int n_samples,
                        std::vector<std::vector<int64_t>> &planar);
    void unpack_pcm_float32(const uint8_t *raw, int channels, int n_samples, std::vector<std::vector<uint32_t>> &bits);
    void unpack_pcm_float64(const uint8_t *raw, int channels, int n_samples, std::vector<std::vector<uint64_t>> &bits);
    void pack_pcm_int(const std::vector<std::vector<int64_t>> &planar, SampleFormat fmt, int channels, int start,
                      int count, std::vector<uint8_t> &out);
    void pack_pcm_float32(const std::vector<std::vector<uint32_t>> &bits, int channels, int start, int count,
                          std::vector<uint8_t> &out);
    void pack_pcm_float64(const std::vector<std::vector<uint64_t>> &bits, int channels, int start, int count,
                          std::vector<uint8_t> &out);

    // Encodes one frame of interleaved PCM in any format. `short_search` is for integer samples: see FrameQueue.
    std::vector<uint8_t> encode_pcm_frame(const uint8_t *raw, SampleFormat fmt, int channels, int n_samples,
                                          const TakxConfig &cfg, bool short_search, FrameStats *stats_out);
    std::vector<uint8_t> encode_correction_payload(const uint8_t *orig_raw, const uint8_t *lossy_raw, SampleFormat fmt,
                                                   int channels, int n_samples, int preset);
    void apply_correction_int(std::span<const uint8_t> corr_payload, int channels, int n_samples,
                              std::vector<std::vector<int64_t>> &planar);
    void apply_correction_float32(std::span<const uint8_t> corr_payload, int channels, int n_samples,
                                  std::vector<std::vector<uint32_t>> &bits);
    void apply_correction_float64(std::span<const uint8_t> corr_payload, int channels, int n_samples,
                                  std::vector<std::vector<uint64_t>> &bits);
    int compute_base_frame_samples(int preset, bool max_compression, uint32_t sample_rate, SampleFormat fmt) noexcept;
    int choose_adaptive_frame_len(const uint8_t *raw_pcm, int avail_samples, int max_frame_samples, SampleFormat fmt,
                                  int channels, uint32_t block_align, bool split_long_nonstationary = false,
                                  EncoderWorkCounter *work_out = nullptr);
    void apply_psycho_to_raw_chunk(takx::PsychoacousticProcessor &psycho, const std::vector<uint8_t> &orig_raw,
                                   SampleFormat fmt, int channels, int n_samples, std::vector<uint8_t> &lossy_raw_out);

} // namespace takx::codec_detail

#endif // TAKX_CODEC_INTERNAL_HPP
