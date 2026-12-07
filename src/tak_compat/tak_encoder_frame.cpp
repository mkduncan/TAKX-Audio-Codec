// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 mkduncan
// Original TAKX Audio Codec extension (no upstream counterpart in Snesnopic/takdecomp)
#include "tak_decoder/constants.hpp"
#include "tak_decoder/tak_crc.hpp"
#include "tak_encoder/bitstream_writer.hpp"
#include "tak_encoder/frame_encoder.hpp"
#include "tak_encoder_internal.hpp"
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <utility>
#include <vector>

namespace takenc {

    using namespace detail;

    // ============================================================================
    // Low-Level Raw PCM FrameEncoder API (§6)
    // ============================================================================

    FrameEncoder::FrameEncoder(int sample_rate, int channels, int bps, const EncoderConfig &cfg, uint64_t total_samples,
                               uint32_t channel_mask)
        : sample_rate_(sample_rate), channels_(channels), bps_(bps), total_samples_(total_samples),
          channel_mask_(channel_mask), cfg_(cfg) {
        if (sample_rate_ < 6000 || sample_rate_ > 192000) {
            throw std::invalid_argument("Unsupported TAK sample rate (6000..192000 Hz)");
        }
        if (channels_ < 1 || channels_ > 6) {
            throw std::invalid_argument("Unsupported TAK channel count (1..6)");
        }
        if (bps_ != 8 && bps_ != 16 && bps_ != 24) {
            throw std::invalid_argument("Unsupported TAK bit depth (8, 16, or 24)");
        }
        if (static_cast<int64_t>(total_samples_) > kMaxTotalSamples) {
            throw std::invalid_argument("Total sample count exceeds TAK 35-bit limit");
        }
        select_frame_size(sample_rate_, bps_, cfg_, frame_samples_, frame_size_type_);
    }

    static void write_format_info_bits(BitStreamWriter &fw, int channels, int bps, uint32_t channel_mask) {
        if (channels > 2) {
            fw.write_bits(1, 1);
            fw.write_bits(static_cast<uint32_t>(bps - 1), takdecomp::constants::FORMAT_VALID_BITS);
            if (channel_mask != 0u) {
                fw.write_bits(1, 1);
                constexpr uint32_t tak_channel_layouts[19] = {0,      0x1,    0x2,    0x4,     0x8,    0x10,  0x20,
                                                              0x40,   0x80,   0x100,  0x200,   0x400,  0x800, 0x1000,
                                                              0x2000, 0x4000, 0x8000, 0x10000, 0x20000};
                int written = 0;
                for (int i = 1; i < 19 && written < channels; i++) {
                    if ((channel_mask & tak_channel_layouts[i]) != 0u) {
                        fw.write_bits(static_cast<uint32_t>(i), takdecomp::constants::FORMAT_CH_LAYOUT_BITS);
                        written++;
                    }
                }
                while (written < channels) {
                    fw.write_bits(0, takdecomp::constants::FORMAT_CH_LAYOUT_BITS);
                    written++;
                }
            } else {
                fw.write_bits(0, 1);
            }
        } else {
            fw.write_bits(0, 1);
        }
    }

    std::vector<uint8_t> FrameEncoder::build_container_header(uint64_t total_samples_override) const {
        uint64_t const ts = (total_samples_override > 0) ? total_samples_override : total_samples_;
        int const profile = std::clamp(cfg_.preset, 0, 5);
        BitStreamWriter si_gb;
        takdecomp::CodecType const codec =
            (channels_ > 2) ? takdecomp::CodecType::MultiChannel : takdecomp::CodecType::MonoStereo;
        si_gb.write_bits(static_cast<uint32_t>(codec), takdecomp::constants::ENCODER_CODEC_BITS);
        si_gb.write_bits(static_cast<uint32_t>(profile), takdecomp::constants::ENCODER_PROFILE_BITS);
        si_gb.write_bits(static_cast<uint32_t>(frame_size_type_), takdecomp::constants::SIZE_FRAME_DURATION_BITS);
        si_gb.write_bits64(ts, takdecomp::constants::SIZE_SAMPLES_NUM_BITS);
        si_gb.write_bits(0, takdecomp::constants::FORMAT_DATA_TYPE_BITS);
        si_gb.write_bits(static_cast<uint32_t>(sample_rate_ - takdecomp::constants::SAMPLE_RATE_MIN),
                         takdecomp::constants::FORMAT_SAMPLE_RATE_BITS);
        si_gb.write_bits(static_cast<uint32_t>(bps_ - takdecomp::constants::BPS_MIN),
                         takdecomp::constants::FORMAT_BPS_BITS);
        si_gb.write_bits(static_cast<uint32_t>(channels_ - takdecomp::constants::CHANNELS_MIN),
                         takdecomp::constants::FORMAT_CHANNEL_BITS);
        write_format_info_bits(si_gb, channels_, bps_, channel_mask_);
        si_gb.align_write_bits();

        std::vector<uint8_t> si_payload = si_gb.get_data();
        uint32_t const si_crc = takdecomp::compute_crc24(si_payload.data(), si_payload.size());
        si_payload.push_back(static_cast<uint8_t>((si_crc >> 16) & 0xFFu));
        si_payload.push_back(static_cast<uint8_t>((si_crc >> 8) & 0xFFu));
        si_payload.push_back(static_cast<uint8_t>(si_crc & 0xFFu));

        uint8_t const enc_preset_byte =
            static_cast<uint8_t>(((std::clamp(cfg_.eval_level, 0, 2) & 0x0F) << 4) | (profile & 0x0F));
        uint8_t enc_info[7] = {0x03, 0x03, 0x02, enc_preset_byte, 0, 0, 0};
        uint32_t const enc_crc = takdecomp::compute_crc24(enc_info, 4);
        enc_info[4] = static_cast<uint8_t>((enc_crc >> 16) & 0xFFu);
        enc_info[5] = static_cast<uint8_t>((enc_crc >> 8) & 0xFFu);
        enc_info[6] = static_cast<uint8_t>(enc_crc & 0xFFu);

        std::vector<uint8_t> out;
        out.reserve(64);
        out.insert(out.end(), {'t', 'B', 'a', 'K'});
        auto push_block = [&](uint8_t tag, const uint8_t *p, size_t sz) {
            out.push_back(tag);
            out.push_back(static_cast<uint8_t>(sz & 0xFFu));
            out.push_back(static_cast<uint8_t>((sz >> 8) & 0xFFu));
            out.push_back(static_cast<uint8_t>((sz >> 16) & 0xFFu));
            if (sz > 0) out.insert(out.end(), p, p + sz);
        };
        push_block(0x01, si_payload.data(), si_payload.size());
        push_block(0x04, enc_info, 7);
        push_block(0x00, nullptr, 0);
        return out;
    }

    std::vector<uint8_t> FrameEncoder::encode_planar_frame(const std::vector<std::vector<int32_t>> &planar,
                                                           int n_samples, uint32_t frame_num, bool is_last,
                                                           bool embed_info) const {
        if (static_cast<int>(planar.size()) != channels_ || n_samples <= 0 || n_samples > frame_samples_) {
            throw std::invalid_argument("Invalid planar PCM frame dimensions");
        }
        if (!is_last && n_samples < frame_samples_) {
            throw std::invalid_argument("Non-last TAK frame shorter than frame_samples()");
        }
        bool need_slice = false;
        for (int ch = 0; ch < channels_; ++ch) {
            if (static_cast<int>(planar[static_cast<size_t>(ch)].size()) < n_samples) {
                throw std::invalid_argument("Planar PCM channel buffer shorter than n_samples");
            }
            if (static_cast<int>(planar[static_cast<size_t>(ch)].size()) != n_samples) {
                need_slice = true;
            }
        }
        if (frame_num > static_cast<uint32_t>(kMaxFrameNum)) {
            throw std::invalid_argument("Frame number exceeds TAK 21-bit limit");
        }

        std::vector<std::vector<int32_t>> sliced_storage;
        const std::vector<std::vector<int32_t>> *src_planar = &planar;
        if (need_slice) {
            sliced_storage.resize(static_cast<size_t>(channels_));
            for (int ch = 0; ch < channels_; ++ch) {
                const auto &in_ch = planar[static_cast<size_t>(ch)];
                sliced_storage[static_cast<size_t>(ch)].assign(in_ch.begin(), in_ch.begin() + n_samples);
            }
            src_planar = &sliced_storage;
        }
        const auto &frame_pcm = *src_planar;

        Encoder::ScopedEntropyOptions const entropy_guard(cfg_.max_lpc_mode, cfg_.exact_entropy_search);
        int const profile = std::clamp(cfg_.preset, 0, 5);
        BitStreamWriter fw;
        fw.reserve(static_cast<size_t>(n_samples) * static_cast<size_t>(channels_) * static_cast<size_t>(bps_ / 8) +
                   64u);
        fw.write_bits(takdecomp::constants::FRAME_HEADER_SYNC_ID, takdecomp::constants::FRAME_HEADER_SYNC_ID_BITS);
        uint32_t flags = 0;
        if (is_last) flags |= takdecomp::constants::FRAME_FLAG_IS_LAST;
        if (frame_num == 0 || embed_info) flags |= takdecomp::constants::FRAME_FLAG_HAS_INFO;
        fw.write_bits(flags, takdecomp::constants::FRAME_HEADER_FLAGS_BITS);
        fw.write_bits(frame_num, takdecomp::constants::FRAME_HEADER_NO_BITS);
        if (is_last) {
            fw.write_bits(static_cast<uint32_t>(n_samples - 1), takdecomp::constants::FRAME_HEADER_SAMPLE_COUNT_BITS);
            fw.write_bits(0, 2);
        }
        if (frame_num == 0 || embed_info) {
            fw.write_bits(static_cast<uint32_t>(channels_ > 2 ? takdecomp::CodecType::MultiChannel
                                                              : takdecomp::CodecType::MonoStereo),
                          takdecomp::constants::ENCODER_CODEC_BITS);
            fw.write_bits(static_cast<uint32_t>(profile), takdecomp::constants::ENCODER_PROFILE_BITS);
            fw.write_bits(static_cast<uint32_t>(frame_size_type_), takdecomp::constants::SIZE_FRAME_DURATION_BITS);
            fw.write_bits64(total_samples_, takdecomp::constants::SIZE_SAMPLES_NUM_BITS);
            fw.write_bits(0, takdecomp::constants::FORMAT_DATA_TYPE_BITS);
            fw.write_bits(static_cast<uint32_t>(sample_rate_ - takdecomp::constants::SAMPLE_RATE_MIN),
                          takdecomp::constants::FORMAT_SAMPLE_RATE_BITS);
            fw.write_bits(static_cast<uint32_t>(bps_ - takdecomp::constants::BPS_MIN),
                          takdecomp::constants::FORMAT_BPS_BITS);
            fw.write_bits(static_cast<uint32_t>(channels_ - takdecomp::constants::CHANNELS_MIN),
                          takdecomp::constants::FORMAT_CHANNEL_BITS);
            write_format_info_bits(fw, channels_, bps_, channel_mask_);
            fw.write_bits(0, 6);
        }
        fw.align_write_bits();
        size_t const header_bytes = fw.get_position_bytes();
        uint32_t const header_crc = takdecomp::compute_crc24(fw.get_data().data(), header_bytes);
        fw.write_bits((header_crc >> 16) & 0xffu, 8);
        fw.write_bits((header_crc >> 8) & 0xffu, 8);
        fw.write_bits(header_crc & 0xffu, 8);

        if (n_samples < 16) {
            for (int ch = 0; ch < channels_; ch++) {
                for (int i = 0; i < n_samples; i++) {
                    fw.write_bits(static_cast<uint32_t>(frame_pcm[static_cast<size_t>(ch)][static_cast<size_t>(i)]),
                                  bps_);
                }
            }
        } else if (channels_ == 1) {
            int const sh = detect_trailing_zero_shift(frame_pcm[0].data(), n_samples, bps_);
            BitStreamWriter ch_bw = encode_single_channel_best(frame_pcm[0], bps_, sh, sample_rate_, cfg_);
            size_t const total = ch_bw.get_pos();
            size_t const full_b = total / 8;
            int const rem_b = static_cast<int>(total % 8);
            ch_bw.align_write_bits();
            const auto &bytes = ch_bw.get_data();
            for (size_t bi = 0; bi < full_b; bi++) fw.write_bits(bytes[bi], 8);
            if (rem_b > 0) fw.write_bits(bytes[full_b], rem_b);
        } else if (channels_ == 2) {
            encode_stereo_payload(frame_pcm, n_samples, bps_, sample_rate_, cfg_, fw);
        } else {
            encode_multichannel_payload(frame_pcm, channels_, n_samples, bps_, sample_rate_, cfg_, fw);
        }

        fw.align_write_bits();
        size_t const frame_size = fw.get_position_bytes();
        size_t const payload_size = frame_size - (header_bytes + 3u);
        uint32_t const frame_crc = takdecomp::compute_crc24(fw.get_data().data() + header_bytes + 3u, payload_size);
        fw.write_bits((frame_crc >> 16) & 0xffu, 8);
        fw.write_bits((frame_crc >> 8) & 0xffu, 8);
        fw.write_bits(frame_crc & 0xffu, 8);
        return std::move(fw.get_data());
    }

    std::vector<uint8_t> FrameEncoder::encode_interleaved_frame(std::span<const int32_t> interleaved, int n_samples,
                                                                uint32_t frame_num, bool is_last,
                                                                bool embed_info) const {
        if (n_samples <= 0 || interleaved.size() < static_cast<size_t>(n_samples) * static_cast<size_t>(channels_)) {
            throw std::invalid_argument("Interleaved PCM span shorter than n_samples * channels");
        }
        std::vector<std::vector<int32_t>> planar(static_cast<size_t>(channels_),
                                                 std::vector<int32_t>(static_cast<size_t>(n_samples)));
        size_t idx = 0;
        for (int i = 0; i < n_samples; ++i) {
            for (int ch = 0; ch < channels_; ++ch) {
                planar[static_cast<size_t>(ch)][static_cast<size_t>(i)] = interleaved[idx++];
            }
        }
        return encode_planar_frame(planar, n_samples, frame_num, is_last, embed_info);
    }
} // namespace takenc
