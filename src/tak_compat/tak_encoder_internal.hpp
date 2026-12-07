// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/tak_encoder.cpp
#ifndef TAK_ENCODER_INTERNAL_HPP
#define TAK_ENCODER_INTERNAL_HPP

#include "tak_decoder/constants.hpp"
#include "tak_encoder/bitstream_writer.hpp"
#include "tak_encoder/encoder.hpp"
#include "tak_encoder/wav_reader.hpp"
#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <vector>

namespace takenc::detail {

    constexpr int64_t kMaxTotalSamples = (1LL << takdecomp::constants::SIZE_SAMPLES_NUM_BITS) - 1;
    constexpr int kMaxFrameNum = (1 << takdecomp::constants::FRAME_HEADER_NO_BITS) - 1;
    constexpr uint64_t kMaxLastFramePos = (1ULL << takdecomp::constants::LAST_FRAME_POS_BITS) - 1ULL;
    constexpr size_t kMaxLastFrameSize = (1u << takdecomp::constants::LAST_FRAME_SIZE_BITS) - 1u;

    void write_metadata_block(std::ostream &os, uint8_t tag, const uint8_t *payload, size_t payload_size);
    bool has_no_audio_samples(const WavInfo &wav, std::istream &is, const EncoderConfig &cfg);
    int32_t wrap_bps_diff(int32_t orig, int32_t lossy, int bps);
    int detect_trailing_zero_shift(const int32_t *samples, int len, int bps);
    void select_frame_size(int sample_rate, int bps, const EncoderConfig &cfg, int &frame_samples_out,
                           int &frame_size_type_out);
    std::vector<std::vector<int32_t>> unpack_pcm_frame(const std::vector<uint8_t> &raw_bytes, int n_samples,
                                                       int channels, int bps, bool is_float = false);
    void pack_pcm_frame(const std::vector<std::vector<int32_t>> &c, int n_samples, int channels, int bps,
                        std::vector<uint8_t> &out_bytes);
    BitStreamWriter encode_single_channel_best(const std::vector<int32_t> &raw, int bps, int sample_shift,
                                               int sample_rate, const EncoderConfig &cfg);
    void encode_stereo_payload(const std::vector<std::vector<int32_t>> &raw_c, int n, int bps, int sample_rate,
                               const EncoderConfig &cfg, BitStreamWriter &fw);
    void encode_multichannel_payload(const std::vector<std::vector<int32_t>> &raw_c, int channels, int n, int bps,
                                     int sample_rate, const EncoderConfig &cfg, BitStreamWriter &fw);

} // namespace takenc::detail

#endif // TAK_ENCODER_INTERNAL_HPP
