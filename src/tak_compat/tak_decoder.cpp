// SPDX-License-Identifier: LGPL-2.1-or-later
// derived from FFmpeg libavcodec/takdec.c, tak.c, tak.h and takdsp.c, Copyright (c) 2012, 2015 Paul B Mahol
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/tak_decoder.cpp
#include "tak_decoder/constants.hpp"
#include "tak_decoder/decoder.hpp"
#include "tak_decoder/bitstream.hpp"
#include "tak_decoder/streaminfo.hpp"
#include "tak_decoder/tak_crc.hpp"
#include "tak_decoder/trace.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace takdecomp {
    namespace {
        constexpr std::array<int64_t, 19> tak_channel_layouts = {
            0,
            0x00000001, // AV_CH_FRONT_LEFT
            0x00000002, // AV_CH_FRONT_RIGHT
            0x00000004, // AV_CH_FRONT_CENTER
            0x00000008, // AV_CH_LOW_FREQUENCY
            0x00000010, // AV_CH_BACK_LEFT
            0x00000020, // AV_CH_BACK_RIGHT
            0x00000040, // AV_CH_FRONT_LEFT_OF_CENTER
            0x00000080, // AV_CH_FRONT_RIGHT_OF_CENTER
            0x00000100, // AV_CH_BACK_CENTER
            0x00000200, // AV_CH_SIDE_LEFT
            0x00000400, // AV_CH_SIDE_RIGHT
            0x00000800, // AV_CH_TOP_CENTER
            0x00001000, // AV_CH_TOP_FRONT_LEFT
            0x00002000, // AV_CH_TOP_FRONT_CENTER
            0x00004000, // AV_CH_TOP_FRONT_RIGHT
            0x00008000, // AV_CH_TOP_BACK_LEFT
            0x00010000, // AV_CH_TOP_BACK_CENTER
            0x00020000, // AV_CH_TOP_BACK_RIGHT
        };

        constexpr std::array<uint16_t, 10> frame_duration_type_quants = {
            3, 4, 6, 8, 4096, 8192, 16384, 512, 1024, 2048,
        };
    } // namespace

    int Decoder::get_nb_samples(const int sample_rate, FrameSizeType type) {
        int nb_samples = 0;
        int max_nb_samples = 0;
        auto const type_val = static_cast<uint8_t>(type);

        if (type_val <= static_cast<uint8_t>(FrameSizeType::Fs250ms)) {
            nb_samples = (sample_rate * frame_duration_type_quants[type_val]) >> constants::FRAME_DURATION_QUANT_SHIFT;
            max_nb_samples = 16384;
        } else if (type_val < frame_duration_type_quants.size()) {
            nb_samples = frame_duration_type_quants[type_val];
            max_nb_samples = (sample_rate * frame_duration_type_quants[static_cast<uint8_t>(FrameSizeType::Fs250ms)]) >>
                             constants::FRAME_DURATION_QUANT_SHIFT;
        } else {
            throw std::runtime_error("Invalid frame size type");
        }

        if (nb_samples <= 0 || nb_samples > max_nb_samples) {
            throw std::runtime_error("Invalid number of samples");
        }

        return nb_samples;
    }

    StreamInfo Decoder::parse_streaminfo(BitStreamReader &gb) {
        if (gb.get_bits_left() < 72) {
            throw std::runtime_error("Truncated stream info");
        }

        StreamInfo s;

        s.codec = static_cast<CodecType>(gb.get_bits(constants::ENCODER_CODEC_BITS));
        s.preset = static_cast<int>(gb.get_bits(constants::ENCODER_PROFILE_BITS));

        const auto frame_type = static_cast<FrameSizeType>(gb.get_bits(constants::SIZE_FRAME_DURATION_BITS));
        s.samples = static_cast<int64_t>(gb.get_bits64(constants::SIZE_SAMPLES_NUM_BITS));

        s.data_type = static_cast<int>(gb.get_bits(constants::FORMAT_DATA_TYPE_BITS));
        s.sample_rate = static_cast<int>(gb.get_bits(constants::FORMAT_SAMPLE_RATE_BITS)) + constants::SAMPLE_RATE_MIN;
        s.bps = static_cast<int>(gb.get_bits(constants::FORMAT_BPS_BITS)) + constants::BPS_MIN;
        s.channels = static_cast<int>(gb.get_bits(constants::FORMAT_CHANNEL_BITS)) + constants::CHANNELS_MIN;

        if (s.codec != CodecType::MonoStereo && s.codec != CodecType::MultiChannel) {
            throw std::runtime_error("Unsupported codec type");
        }
        if (s.data_type != 0) {
            throw std::runtime_error("Unsupported data type");
        }
        if (s.bps != 8 && s.bps != 16 && s.bps != 24) {
            throw std::runtime_error("Unsupported bit depth");
        }
        if (s.channels < constants::CHANNELS_MIN || s.channels > constants::MAX_CHANNELS) {
            throw std::runtime_error("Unsupported channel count");
        }
        if (s.codec == CodecType::MonoStereo && s.channels > 2) {
            throw std::runtime_error("MonoStereo codec supports at most 2 channels");
        }
        if (s.sample_rate < constants::SAMPLE_RATE_MIN || s.sample_rate > 192000) {
            throw std::runtime_error("Unsupported sample rate");
        }

        uint64_t channel_mask = 0;
        if (gb.get_bits1() != 0u) {
            gb.skip_bits(constants::FORMAT_VALID_BITS);
            if (gb.get_bits1() != 0u) {
                if (gb.get_bits_left() < static_cast<size_t>(s.channels) * constants::FORMAT_CH_LAYOUT_BITS) {
                    throw std::runtime_error("Truncated channel layout in stream info");
                }
                for (int i = 0; i < s.channels; i++) {
                    int const value = static_cast<int>(gb.get_bits(constants::FORMAT_CH_LAYOUT_BITS));
                    if (std::cmp_less(value, tak_channel_layouts.size())) {
                        channel_mask |= static_cast<uint64_t>(tak_channel_layouts[static_cast<size_t>(value)]);
                    }
                }
            }
        }

        if (gb.has_overrun()) {
            throw std::runtime_error("Truncated stream info");
        }

        s.ch_layout = channel_mask;
        s.frame_samples = get_nb_samples(s.sample_rate, frame_type);

        return s;
    }

    void Decoder::decode_frame_header(BitStreamReader &gb, StreamInfo &info) {
        if (gb.get_bits_left() < 40) {
            throw std::runtime_error("Truncated frame header");
        }
        if (gb.get_bits(constants::FRAME_HEADER_SYNC_ID_BITS) != constants::FRAME_HEADER_SYNC_ID) {
            throw std::runtime_error("Missing sync id");
        }

        info.flags = static_cast<int>(gb.get_bits(constants::FRAME_HEADER_FLAGS_BITS));
        info.frame_num = static_cast<int>(gb.get_bits(constants::FRAME_HEADER_NO_BITS));

        if ((info.flags & constants::FRAME_FLAG_IS_LAST) != 0) {
            if (gb.get_bits_left() < 16) {
                throw std::runtime_error("Truncated last-frame header");
            }
            info.last_frame_samples = static_cast<int>(gb.get_bits(constants::FRAME_HEADER_SAMPLE_COUNT_BITS)) + 1;
            gb.skip_bits(2);
        } else {
            info.last_frame_samples = 0;
        }

        if ((info.flags & constants::FRAME_FLAG_HAS_INFO) != 0) {
            // The frame repeats the stream format; keep the frame-level fields
            // and a sample count the embedded copy omits.
            StreamInfo const frame_info = info;
            info = parse_streaminfo(gb);
            info.flags = frame_info.flags;
            info.frame_num = frame_info.frame_num;
            info.last_frame_samples = frame_info.last_frame_samples;
            if (info.samples == 0) info.samples = frame_info.samples;

            if (gb.get_bits_left() < 6) {
                throw std::runtime_error("Truncated embedded stream info");
            }
            if (gb.get_bits(6) != 0u) {
                if (gb.get_bits_left() < 25) {
                    throw std::runtime_error("Truncated embedded frame info extension");
                }
                gb.skip_bits(25);
            }
            gb.align_get_bits();
        }

        // TAK 2.x reserves bit 2 (FRAME_FLAG_HAS_METADATA) without defining an
        // in-frame metadata layout; FFmpeg's takdec.c likewise rejects it as invalid.
        if ((info.flags & constants::FRAME_FLAG_HAS_METADATA) != 0) {
            throw std::runtime_error("Unsupported reserved TAK frame metadata flag");
        }

        if (gb.has_overrun() || gb.get_bit_idx() != 0 || gb.get_bits_left() < 24) {
            throw std::runtime_error("Not enough bits for CRC");
        }

        size_t const header_len = gb.get_position_bytes();

        // Read the expected CRC as a 24-bit big-endian integer from the aligned byte position
        const uint8_t *buf = gb.get_data().data();
        uint32_t const expected_crc = (static_cast<uint32_t>(buf[header_len]) << 16) |
                                      (static_cast<uint32_t>(buf[header_len + 1]) << 8) |
                                      static_cast<uint32_t>(buf[header_len + 2]);

        gb.skip_bits(24);

        const uint32_t crc = compute_crc24(buf, header_len);

        if (crc != expected_crc) {
            throw std::runtime_error("CRC mismatch in frame header");
        }
    }

    size_t Decoder::decode_frame(const std::span<const uint8_t> data, StreamInfo &info,
                                 std::vector<std::vector<int32_t> > &output) {
        size_t const consumed = decode_frame_in_place(data, info);
        output = decoded_;
        return consumed;
    }

    size_t Decoder::decode_frame_in_place(const std::span<const uint8_t> data, StreamInfo &info) {
        BitStreamReader gb(data);
        decode_frame_header(gb, info);
        auto &tr = trace::state();
        ++tr.frame;
        tr.chan = 0;
        tr.sub = 0;
        tr.kind = 0;

        // A stream's format comes from its header; validate it before any of it
        // is used for buffer sizes, sample reads or timing arithmetic.
        if (info.data_type != 0) {
            throw std::runtime_error("Unsupported data type");
        }
        if (info.bps != 8 && info.bps != 16 && info.bps != 24) {
            throw std::runtime_error("Unsupported bit depth");
        }
        if (info.channels < constants::CHANNELS_MIN || info.channels > constants::MAX_CHANNELS) {
            throw std::runtime_error("Unsupported channel count");
        }
        if (info.sample_rate < constants::SAMPLE_RATE_MIN || info.sample_rate > 192000) {
            throw std::runtime_error("Unsupported sample rate");
        }
        if (info.frame_samples <= 0 || info.frame_samples > 16384) {
            throw std::runtime_error("Invalid frame size");
        }

        // The header CRC has just been consumed; the frame payload runs from
        // here to the aligned position of the trailing data CRC.
        size_t const payload_start = gb.get_position_bytes();

        bps_ = info.bps;
        channels_ = info.channels;
        sample_rate_ = info.sample_rate;

        if (info.codec != CodecType::MonoStereo && info.codec != CodecType::MultiChannel) {
            throw std::runtime_error("Unsupported codec type");
        }
        if (info.codec == CodecType::MonoStereo && info.channels > 2) {
            throw std::runtime_error("MonoStereo codec supports at most 2 channels");
        }

        int shift = 0;
        if (sample_rate_ < 11025) {
            shift = 3;
        } else if (sample_rate_ < 22050) {
            shift = 2;
        } else if (sample_rate_ < 44100) {
            shift = 1;
        } else {
            shift = 0;
        }

        int64_t const base_align = (((sample_rate_ + 511LL) >> 9) + 3) & ~3LL;
        uval_ = static_cast<int>(base_align << shift);
        subframe_scale_ = static_cast<int>(base_align << 1);

        nb_samples_ = (info.last_frame_samples != 0) ? info.last_frame_samples : info.frame_samples;
        if (nb_samples_ <= 0 || nb_samples_ > info.frame_samples) {
            throw std::runtime_error("Invalid frame sample count");
        }

        if (trace::on()) {
            std::fprintf(stderr, "FRAME f=%d n=%d bps=%d ch=%d uval=%d sscale=%d\n", tr.frame,
                         nb_samples_, bps_, channels_, uval_, subframe_scale_);
        }

        decoded_.resize(static_cast<size_t>(channels_));
        for (int i = 0; i < channels_; ++i) {
            decoded_[static_cast<size_t>(i)].resize(static_cast<size_t>(nb_samples_));
        }

        if (nb_samples_ < 16) {
            if (gb.get_bits_left() < static_cast<size_t>(channels_) * static_cast<size_t>(nb_samples_) * static_cast<size_t>(bps_)) {
                throw std::runtime_error("Truncated short PCM frame");
            }
            for (int chan = 0; chan < channels_; chan++) {
                for (int i = 0; i < nb_samples_; i++) {
                    decoded_[static_cast<size_t>(chan)][static_cast<size_t>(i)] = gb.get_sbits(bps_);
                }
            }
        } else {
            if (info.codec == CodecType::MonoStereo) {
                for (int chan = 0; chan < channels_; chan++) {
                    decode_channel(chan, gb);
                }

                if (channels_ == 2) {
                    nb_subframes_ = static_cast<int>(gb.get_bits1()) + 1;

                    if (nb_subframes_ > 1) {
                        int const split_idx = static_cast<int>(gb.get_bits(6));
                        int const split_len = split_idx * subframe_scale_;
                        if (split_len <= 0 || split_len >= nb_samples_ - 1) {
                            throw std::runtime_error("Invalid stereo decorrelation split");
                        }
                        subframe_len_[1] = split_len;

                        dmode_ = static_cast<int8_t>(gb.get_bits(3));
                        if (trace::on()) {
                            std::fprintf(stderr, "DEC f=%d mode=%d c1=%d c2=%d\n", tr.frame, dmode_, 0, 1);
                        }
                        decorrelate(0, 1, 1, split_len, gb);

                        dmode_ = static_cast<int8_t>(gb.get_bits(3));
                        if (trace::on()) {
                            std::fprintf(stderr, "DEC f=%d mode=%d c1=%d c2=%d\n", tr.frame, dmode_, 0, 1);
                        }
                        decorrelate(0, 1, 1 + split_len, (nb_samples_ - 1) - split_len, gb);
                    } else {
                        dmode_ = static_cast<int8_t>(gb.get_bits(3));
                        if (trace::on()) {
                            std::fprintf(stderr, "DEC f=%d mode=%d c1=%d c2=%d\n", tr.frame, dmode_, 0, 1);
                        }
                        decorrelate(0, 1, 1, nb_samples_ - 1, gb);
                    }
                }
            } else if (info.codec == CodecType::MultiChannel) {
                // chan counts coded entries, which is fewer than the channel
                // count when pairwise (index 1) entries are used.
                int chan = channels_;
                if (gb.get_bits1() != 0u) {
                    uint32_t ch_mask = 0;
                    chan = static_cast<int>(gb.get_bits(4)) + 1;
                    if (chan > channels_) {
                        throw std::runtime_error("Invalid multichannel chan");
                    }

                    for (int i = 0; i < chan; i++) {
                        int const nbit = static_cast<int>(gb.get_bits(4));
                        if (nbit >= channels_ || ((ch_mask & (1u << nbit)) != 0)) {
                            throw std::runtime_error("Invalid channel mask");
                        }

                        mcdparams_[static_cast<size_t>(i)].present = static_cast<int8_t>(gb.get_bits1());
                        if (mcdparams_[static_cast<size_t>(i)].present != 0) {
                            mcdparams_[static_cast<size_t>(i)].index = static_cast<int8_t>(gb.get_bits(2));
                            mcdparams_[static_cast<size_t>(i)].chan2 = static_cast<int8_t>(gb.get_bits(4));
                            if (mcdparams_[static_cast<size_t>(i)].chan2 >= channels_) {
                                throw std::runtime_error("Invalid chan2");
                            }
                            if (mcdparams_[static_cast<size_t>(i)].index == 1) {
                                if (nbit == mcdparams_[static_cast<size_t>(i)].chan2 ||
                                    ((ch_mask & (1u << mcdparams_[static_cast<size_t>(i)].chan2)) != 0)) {
                                    throw std::runtime_error("Invalid multichannel config");
                                }
                                ch_mask |= 1u << mcdparams_[static_cast<size_t>(i)].chan2;
                            } else if ((ch_mask & (1u << mcdparams_[static_cast<size_t>(i)].chan2)) == 0) {
                                throw std::runtime_error("Invalid multichannel config");
                            }
                        }
                        mcdparams_[static_cast<size_t>(i)].chan1 = static_cast<int8_t>(nbit);
                        ch_mask |= 1u << nbit;
                    }

                    if (ch_mask != (1u << channels_) - 1u) {
                        throw std::runtime_error("Incomplete multichannel channel map");
                    }
                } else {
                    for (int i = 0; i < channels_; i++) {
                        mcdparams_[static_cast<size_t>(i)].present = 0;
                        mcdparams_[static_cast<size_t>(i)].chan1 = static_cast<int8_t>(i);
                    }
                }

                for (int i = 0; i < chan; i++) {
                    auto const &mc = mcdparams_[static_cast<size_t>(i)];
                    if ((mc.present != 0) && mc.index == 1) {
                        decode_channel(mc.chan2, gb);
                    }

                    decode_channel(mc.chan1, gb);

                    if (mc.present != 0) {
                        dmode_ = constants::MC_DMODES[static_cast<size_t>(mc.index)];
                        if (trace::on()) {
                            std::fprintf(stderr, "DEC f=%d mode=%d c1=%d c2=%d\n", tr.frame, dmode_,
                                         mc.chan2, mc.chan1);
                        }
                        decorrelate(mc.chan2, mc.chan1, 1, nb_samples_ - 1, gb);
                    }
                }
            }

            for (int chan = 0; chan < channels_; chan++) {
                if (lpc_mode_[static_cast<size_t>(chan)] != 0) {
                    decode_lpc(decoded_[static_cast<size_t>(chan)].data(),
                               lpc_mode_[static_cast<size_t>(chan)], nb_samples_);
                }

                if (sample_shift_[static_cast<size_t>(chan)] > 0) {
                    int const sh = sample_shift_[static_cast<size_t>(chan)];
                    int32_t *__restrict ch_ptr = decoded_[static_cast<size_t>(chan)].data();
                    for (int i = 0; i < nb_samples_; i++) {
                        // Unsigned shift: bit-exact left shift; hoisted raw pointer auto-vectorizes cleanly.
                        ch_ptr[i] = static_cast<int32_t>(static_cast<uint32_t>(ch_ptr[i]) << sh);
                    }
                }
            }
        }

        if (gb.has_overrun()) {
            throw std::runtime_error("Unexpected end of frame bitstream");
        }

        // The frame footer holds a CRC-24 over the encoded payload (everything
        // between the header CRC and the footer itself).
        gb.align_get_bits();
        size_t const payload_end = gb.get_position_bytes();
        if (payload_end + 3 > data.size()) {
            throw std::runtime_error("Truncated frame (missing data CRC)");
        }

        std::span<const uint8_t> const payload =
            data.subspan(payload_start, payload_end - payload_start + 3);
        if (!check_crc24(payload)) {
            throw std::runtime_error("CRC mismatch in frame data");
        }
        gb.skip_bits(24);

        gb.align_get_bits();
        return gb.get_position_bytes();
    }
} // namespace takdecomp

bool takdecomp::Decoder::check_crc24(const std::span<const uint8_t> data) {
    if (data.size() < 3) {
        return false;
    }

    size_t const len = data.size() - 3;
    const uint32_t crc = compute_crc24(data.data(), len);

    // The stream stores CRCs big-endian, like the frame header CRC.
    uint32_t const expected_crc = (static_cast<uint32_t>(data[len]) << 16) |
                                  (static_cast<uint32_t>(data[len + 1]) << 8) |
                                  static_cast<uint32_t>(data[len + 2]);
    return crc == expected_crc;
}
