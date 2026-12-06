// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 mkduncan
// Original TAKX Audio Codec extension (no upstream counterpart in Snesnopic/takdecomp)
#ifndef TAK_ENCODER_FRAME_ENCODER_HPP
#define TAK_ENCODER_FRAME_ENCODER_HPP

#include "tak_encoder/encoder.hpp"
#include <cstdint>
#include <span>
#include <vector>

namespace takenc {

    /**
     * @brief Low-level raw PCM frame encoder API (§6).
     * Encodes caller-supplied planar or interleaved integer PCM frames directly
     * into TAK 2.3.3 container headers and independent CRC-24-protected audio frames,
     * with no WAV container or filesystem dependency.
     */
    class FrameEncoder {
      public:
        FrameEncoder(int sample_rate, int channels, int bps, const EncoderConfig &cfg, uint64_t total_samples = 0,
                     uint32_t channel_mask = 0);

        [[nodiscard]] int sample_rate() const noexcept { return sample_rate_; }
        [[nodiscard]] int channels() const noexcept { return channels_; }
        [[nodiscard]] int bps() const noexcept { return bps_; }
        [[nodiscard]] int frame_samples() const noexcept { return frame_samples_; }
        [[nodiscard]] int frame_size_type() const noexcept { return frame_size_type_; }

        // Builds the TAK 2.3.3 container header ("tBaK" + StreamInfo + EncoderInfo + End).
        [[nodiscard]] std::vector<uint8_t> build_container_header(uint64_t total_samples_override = 0) const;

        // Encodes one planar frame: planar[ch] must contain at least n_samples values
        // in signed bps-bit range ([-128..127] for 8-bit, [-32768..32767] for 16-bit,
        // [-8388608..8388607] for 24-bit). Thread-safe across independent calls.
        [[nodiscard]] std::vector<uint8_t> encode_planar_frame(const std::vector<std::vector<int32_t>> &planar,
                                                               int n_samples, uint32_t frame_num, bool is_last,
                                                               bool embed_info = false) const;

        // Convenience overload for interleaved signed int32_t PCM (length = n_samples * channels).
        [[nodiscard]] std::vector<uint8_t> encode_interleaved_frame(std::span<const int32_t> interleaved, int n_samples,
                                                                    uint32_t frame_num, bool is_last,
                                                                    bool embed_info = false) const;

      private:
        int sample_rate_ = 44100;
        int channels_ = 2;
        int bps_ = 16;
        int frame_samples_ = 4096;
        int frame_size_type_ = 4;
        uint64_t total_samples_ = 0;
        uint32_t channel_mask_ = 0;
        EncoderConfig cfg_;
    };

} // namespace takenc

#endif // TAK_ENCODER_FRAME_ENCODER_HPP
