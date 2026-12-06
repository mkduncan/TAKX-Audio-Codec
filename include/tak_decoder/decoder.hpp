// SPDX-License-Identifier: LGPL-2.1-or-later
// derived from FFmpeg libavcodec/takdec.c, tak.c, tak.h and takdsp.c, Copyright (c) 2012, 2015 Paul B Mahol
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/include/tak_decoder/decoder.hpp
#ifndef TAK_DECODER_DECODER_HPP
#define TAK_DECODER_DECODER_HPP

#include "streaminfo.hpp"
#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace takdecomp {
    class BitStreamReader;

    /**
     * @brief main decoder class for TAK audio files.
     * parses and decodes TAK bitstreams into raw PCM audio samples.
     */
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324) // structure was padded due to alignas(32) member
#endif
    class Decoder {
    public:
        Decoder() = default;

        /**
         * @brief parses the stream info block from the bitstream.
         * @param gb bitstream reader initialized with stream info data.
         * @return parsed stream metadata.
         * @throws std::runtime_error on invalid data.
         */
        static StreamInfo parse_streaminfo(BitStreamReader &gb);


        /**
         * @brief decodes the header of an audio frame.
         * @param gb bitstream reader pointing to the start of the frame.
         * @param info stream information context.
         */
        static void decode_frame_header(BitStreamReader &gb, StreamInfo &info);

        /**
         * @brief decodes the current audio frame into PCM samples.
         * @param data raw bitstream data of the frame.
         * @param info stream information context.
         * @param output multi-channel output buffer for decoded samples.
         * @return number of bytes consumed from the data span.
         */
        size_t decode_frame(std::span<const uint8_t> data, StreamInfo &info,
                            std::vector<std::vector<int32_t> > &output);

        // Zero-copy variant: decodes into the decoder's internal channel buffers,
        // accessible via decoded_channels() until the next decode_frame call.
        size_t decode_frame_in_place(std::span<const uint8_t> data, StreamInfo &info);

        [[nodiscard]] const std::vector<std::vector<int32_t> > &decoded_channels() const {
            return decoded_;
        }

    private:
        static void decode_lpc(int32_t *coeffs, int mode, int length);

        static void decode_segment(int8_t mode, int32_t *decoded, int len, BitStreamReader &gb);

        void decode_residues(int32_t *decoded, int length, BitStreamReader &gb);

        static int get_unary(BitStreamReader &gb, int step, int max);

        void decode_subframe(int32_t *decoded, int subframe_size, int prev_subframe_size, BitStreamReader &gb);

        void decode_channel(int chan, BitStreamReader &gb);

        void decorrelate(int c1, int c2, int offset, int length, BitStreamReader &gb);

        static int get_nb_samples(int sample_rate, FrameSizeType type);

        static bool check_crc24(std::span<const uint8_t> data);

        int uval_ = 0;
        int subframe_scale_ = 0;
        int nb_samples_ = 0;
        int bps_ = 0;
        int channels_ = 0;
        int sample_rate_ = 0;

        std::vector<std::vector<int32_t> > decoded_;

        std::array<int8_t, constants::MAX_CHANNELS> lpc_mode_{};
        std::array<int8_t, constants::MAX_CHANNELS> sample_shift_{};
        std::array<int16_t, 256> predictors_{};
        int nb_subframes_ = 0;
        std::array<int32_t, 8> subframe_len_{};

        struct MCDParam {
            int8_t present = 0;
            int8_t index = 0;
            int8_t chan1 = 0;
            int8_t chan2 = 0;
        };

        std::array<MCDParam, constants::MAX_CHANNELS> mcdparams_{};

        int8_t dmode_ = 0;
        std::array<int8_t, 128> coding_mode_{};
        alignas(32) std::array<int16_t, 256> filter_{};
        alignas(32) std::array<int16_t, 4096> residues_{};
    };
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
} // namespace takdecomp
#endif // TAK_DECODER_DECODER_HPP
