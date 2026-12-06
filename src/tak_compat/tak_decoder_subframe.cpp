// SPDX-License-Identifier: LGPL-2.1-or-later
// derived from FFmpeg libavcodec/takdec.c, tak.c, tak.h and takdsp.c, Copyright (c) 2012, 2015 Paul B Mahol
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/tak_decoder_subframe.cpp
#include "tak_decoder/decoder.hpp"
#include "tak_decoder/bitstream.hpp"
#include "tak_decoder/simd_dot.hpp"
#include "tak_decoder/trace.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <stdexcept>

namespace takdecomp {
    namespace {
        constexpr std::array<uint16_t, 16> predictor_sizes = {
            4, 8, 12, 16, 24, 32, 48, 64, 80, 96, 128, 160, 192, 224, 256, 0,
        };
    } // namespace

    void Decoder::decode_subframe(int32_t *decoded, int subframe_size, int prev_subframe_size, BitStreamReader &gb) {
        auto &tr = trace::state();
        int const t_start = trace::on() ? trace::bits(gb) : 0;
        int const size_in = subframe_size;
        int t_after_warmup = t_start;

        if (gb.get_bits1() == 0u) {
            decode_residues(decoded, subframe_size, gb);
            if (trace::on()) {
                std::fprintf(stderr, "SF f=%d c=%d s=%d len=%d filt=0 ord=0 dshift=0 size=0 fq=0 warm=0 desc=0 resid=%d\n",
                             tr.frame, tr.chan, tr.sub, size_in,
                             trace::bits(gb) - t_start);
            }
            return;
        }

        int const filter_order = predictor_sizes[gb.get_bits(4)];
        // predictor_sizes[15] is 0, and a zero-tap filter would write garbage.
        if (filter_order == 0) {
            throw std::runtime_error("Invalid filter order");
        }

        if (prev_subframe_size > 0 && (gb.get_bits1() != 0u)) {
            if (filter_order > prev_subframe_size) {
                throw std::runtime_error("Filter order > prev_subframe_size");
            }

            decoded -= filter_order;
            subframe_size += filter_order;

            if (filter_order > subframe_size) {
                throw std::runtime_error("Filter order > subframe_size");
            }
        } else {
            if (filter_order > subframe_size) {
                throw std::runtime_error("Filter order > subframe_size");
            }

            int const lpc_mode = static_cast<int>(gb.get_bits(2));
            if (lpc_mode > 2) {
                throw std::runtime_error("Invalid lpc_mode");
            }

            tr.kind = 1;
            decode_residues(decoded, filter_order, gb);
            tr.kind = 0;

            if (lpc_mode != 0) {
                decode_lpc(decoded, lpc_mode, filter_order);
            }

            t_after_warmup = trace::on() ? trace::bits(gb) : 0;
        }

        int const dshift = (gb.get_bits1() != 0u) ? static_cast<int>(gb.get_bits(4)) + 1 : 0;
        int const size = static_cast<int>(gb.get_bits1()) + 6;

        int filter_quant = 10;
        if (gb.get_bits1() != 0u) {
            filter_quant -= static_cast<int>(gb.get_bits(3)) + 1;
            if (filter_quant < 3) {
                throw std::runtime_error("Invalid filter_quant");
            }
        }

        if (gb.get_bits_left() < static_cast<size_t>((2 * 10) + (2 * size))) {
            throw std::runtime_error("Not enough bits");
        }

        predictors_[0] = static_cast<int16_t>(gb.get_sbits(10));
        predictors_[1] = static_cast<int16_t>(gb.get_sbits(10));
        predictors_[2] = static_cast<int16_t>(gb.get_sbits(size) * (1 << (10 - size)));
        predictors_[3] = static_cast<int16_t>(gb.get_sbits(size) * (1 << (10 - size)));

        if (filter_order > 4) {
            int const tmp = size - static_cast<int>(gb.get_bits1());
            int x = tmp;
            for (int i = 4; i < filter_order; i++) {
                if ((i & 3) == 0) {
                    x = tmp - static_cast<int>(gb.get_bits(2));
                }
                predictors_[static_cast<size_t>(i)] = static_cast<int16_t>(gb.get_sbits(x) * (1 << (10 - size)));
            }
            if (gb.has_overrun()) {
                throw std::runtime_error("Truncated filter predictors");
            }
        }

        // Unsigned arithmetic keeps FFmpeg's int32 wrap defined, with the same
        // resulting bits.
        std::array<uint32_t, 256> tfilter{};
        tfilter[0] = static_cast<uint32_t>(static_cast<int32_t>(predictors_[0]) * 64);
        auto scale_by_predictor = [](const uint32_t p, const uint32_t v) -> int32_t {
            return static_cast<int32_t>(p * v + 256u) >> 9;
        };
        for (int i = 1; i < filter_order; i++) {
            uint32_t const p = static_cast<uint32_t>(static_cast<int32_t>(predictors_[static_cast<size_t>(i)]));
            for (int j = 0; j < (i + 1) / 2; j++) {
                uint32_t const v1 = tfilter[static_cast<size_t>(j)];
                uint32_t const v2 = tfilter[static_cast<size_t>(i - 1 - j)];
                uint32_t const x = v1 + static_cast<uint32_t>(scale_by_predictor(p, v2));
                tfilter[static_cast<size_t>(i - 1 - j)] = v2 + static_cast<uint32_t>(scale_by_predictor(p, v1));
                tfilter[static_cast<size_t>(j)] = x;
            }

            tfilter[static_cast<size_t>(i)] = static_cast<uint32_t>(static_cast<int32_t>(predictors_[static_cast<size_t>(i)]) * 64);
        }

        uint32_t const tap_bias = 1u << (32 - (15 - filter_quant));
        uint32_t const tap_round = 1u << ((15 - filter_quant) - 1);
        auto const make_tap = [&](const uint32_t t) -> int16_t {
            int32_t const quantized = static_cast<int32_t>(t + tap_round) >> (15 - filter_quant);
            return static_cast<int16_t>(static_cast<int32_t>(tap_bias -
                                                             static_cast<uint32_t>(quantized)));
        };
        for (int i = 0, j = filter_order - 1; i < filter_order / 2; i++, j--) {
            filter_[static_cast<size_t>(j)] = make_tap(tfilter[static_cast<size_t>(i)]);
            filter_[static_cast<size_t>(i)] = make_tap(tfilter[static_cast<size_t>(j)]);
        }

        int const t_after_desc = trace::on() ? trace::bits(gb) : 0;
        decode_residues(&decoded[filter_order], subframe_size - filter_order, gb);

        if (trace::on()) {
            int const t_end = trace::bits(gb);
            std::fprintf(stderr,
                         "SF f=%d c=%d s=%d len=%d filt=1 ord=%d dshift=%d size=%d fq=%d warm=%d desc=%d resid=%d\n",
                         tr.frame, tr.chan, tr.sub, size_in, filter_order,
                         dshift, size, filter_quant, t_after_warmup - t_start, t_after_desc - t_after_warmup,
                         t_end - t_after_desc);
        }

        for (int i = 0; i < filter_order; i++) {
            residues_[static_cast<size_t>(i)] = static_cast<int16_t>(decoded[i] >> dshift);
        }

        simd::reconstruct_subframe(decoded + filter_order, residues_.data(),
                                   static_cast<int>(residues_.size()), filter_.data(),
                                   filter_order, filter_quant, dshift,
                                   subframe_size - filter_order);
    }

    void Decoder::decode_channel(int chan, BitStreamReader &gb) {
        int32_t *decoded = decoded_[static_cast<size_t>(chan)].data();
        int left = nb_samples_ - 1;
        int prev = 0;

        auto &tr = trace::state();
        int const t_start = trace::on() ? trace::bits(gb) : 0;
        tr.chan = chan;

        sample_shift_[static_cast<size_t>(chan)] =
            static_cast<int8_t>((gb.get_bits1() != 0u) ? gb.get_bits(4) + 1 : 0);
        if (sample_shift_[static_cast<size_t>(chan)] >= bps_) {
            throw std::runtime_error("Invalid sample shift");
        }

        *decoded++ = gb.get_sbits(bps_ - sample_shift_[static_cast<size_t>(chan)]);
        lpc_mode_[static_cast<size_t>(chan)] = static_cast<int8_t>(gb.get_bits(2));

        nb_subframes_ = static_cast<int>(gb.get_bits(3)) + 1;

        int i = 0;
        if (nb_subframes_ > 1) {
            if (gb.get_bits_left() < static_cast<size_t>((nb_subframes_ - 1) * 6)) {
                throw std::runtime_error("Not enough bits");
            }

            for (; i < nb_subframes_ - 1; i++) {
                int const v = static_cast<int>(gb.get_bits(6));

                subframe_len_[static_cast<size_t>(i)] = (v - prev) * subframe_scale_;
                if (subframe_len_[static_cast<size_t>(i)] <= 0) {
                    throw std::runtime_error("Invalid subframe_len");
                }

                left -= subframe_len_[static_cast<size_t>(i)];
                prev = v;
            }

            if (left <= 0) {
                throw std::runtime_error("Invalid left samples");
            }
        }
        subframe_len_[static_cast<size_t>(i)] = left;

        prev = 0;
        for (i = 0; i < nb_subframes_; i++) {
            tr.sub = i;
            decode_subframe(decoded, subframe_len_[static_cast<size_t>(i)], prev, gb);
            decoded += subframe_len_[static_cast<size_t>(i)];

            prev = subframe_len_[static_cast<size_t>(i)];
        }

        if (trace::on()) {
            std::fprintf(stderr, "CHN f=%d c=%d lpc=%d shift=%d nsub=%d bits=%d lens=", tr.frame, chan,
                         static_cast<int>(lpc_mode_[static_cast<size_t>(chan)]),
                         static_cast<int>(sample_shift_[static_cast<size_t>(chan)]),
                         nb_subframes_, trace::bits(gb) - t_start);
            for (int k = 0; k < nb_subframes_; k++) {
                std::fprintf(stderr, "%s%d", k == 0 ? "" : ",", subframe_len_[static_cast<size_t>(k)]);
            }
            std::fputc('\n', stderr);
        }
    }
} // namespace takdecomp
