// SPDX-License-Identifier: LGPL-2.1-or-later
// derived from FFmpeg libavcodec/takdec.c, tak.c, tak.h and takdsp.c, Copyright (c) 2012, 2015 Paul B Mahol
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/tak_decoder_decorrelate.cpp
#include "tak_decoder/decoder.hpp"
#include "tak_decoder/bitstream.hpp"
#include "tak_decoder/simd_dot.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <stdexcept>

namespace takdecomp {
    // takc.exe saturates the modes 6/7 history to int16 (FFmpeg wraps it)
    static int16_t saturate_int16(int32_t x) {
        return static_cast<int16_t>(std::clamp(x, -32768, 32767));
    }

    void Decoder::decorrelate(const int c1, const int c2, const int offset, const int length, BitStreamReader &gb) {
        int32_t *__restrict p1 = decoded_[static_cast<size_t>(c1)].data() + offset;
        int32_t *__restrict p2 = decoded_[static_cast<size_t>(c2)].data() + offset;

        int dshift = 0;
        int dfactor = 0;

        switch (dmode_) {
            case 0:
                break;
            case 1: /* left/side: p2 = p1 + p2 */
                for (int i = 0; i < length; i++) {
                    uint32_t const a = static_cast<uint32_t>(p1[i]);
                    uint32_t const b = static_cast<uint32_t>(p2[i]);
                    p2[i] = static_cast<int32_t>(a + b);
                }
                break;
            case 2: /* side/right: p1 = p2 - p1 */
                for (int i = 0; i < length; i++) {
                    uint32_t const a = static_cast<uint32_t>(p1[i]);
                    uint32_t const b = static_cast<uint32_t>(p2[i]);
                    p1[i] = static_cast<int32_t>(b - a);
                }
                break;
            case 3: /* side/mid */
                for (int i = 0; i < length; i++) {
                    uint32_t a = static_cast<uint32_t>(p1[i]);
                    int32_t const b = p2[i];
                    a -= static_cast<uint32_t>(b >> 1); // arithmetic right shift, not division
                    p1[i] = static_cast<int32_t>(a);
                    p2[i] = static_cast<int32_t>(a + static_cast<uint32_t>(b));
                }
                break;
            case 4: /* side/left with scale factor */
                std::swap(p1, p2);
                [[fallthrough]];
            case 5: /* side/right with scale factor */
                dshift = (gb.get_bits1() != 0u) ? static_cast<int>(gb.get_bits(4)) + 1 : 0;
                dfactor = gb.get_sbits(10);
                if (gb.has_overrun()) {
                    throw std::runtime_error("Truncated decorrelation parameters");
                }
                for (int i = 0; i < length; i++) {
                    uint32_t const a = static_cast<uint32_t>(p1[i]);
                    // takc.exe wraps the source to int16 before scaling it (FFmpeg keeps 32 bits)
                    int32_t const s = static_cast<int16_t>(p2[i] >> dshift);
                    uint32_t const b = static_cast<uint32_t>((dfactor * s + 128) >> 8) << dshift;
                    p1[i] = static_cast<int32_t>(b - a);
                }
                break;
            case 6:
                std::swap(p1, p2);
                [[fallthrough]];
            case 7: {
                if (length < 256) {
                    throw std::runtime_error("Invalid decorrelate length");
                }

                dshift = (gb.get_bits1() != 0u) ? static_cast<int>(gb.get_bits(4)) + 1 : 0;

                int const filter_order = 8 << gb.get_bits1();
                int const dval1 = static_cast<int>(gb.get_bits1());
                int const dval2 = static_cast<int>(gb.get_bits1());

                int code_size = 0;
                for (int i = 0; i < filter_order; i++) {
                    if ((i & 3) == 0) {
                        code_size = 14 - static_cast<int>(gb.get_bits(3));
                    }
                    filter_[static_cast<size_t>(i)] = static_cast<int16_t>(gb.get_sbits(code_size));
                }
                if (gb.has_overrun()) {
                    throw std::runtime_error("Truncated cross-FIR decorrelation parameters");
                }

                int const order_half = filter_order / 2;
                int length2 = length - (filter_order - 1);

                /* decorrelate beginning samples */
                if (dval1 != 0) {
                    for (int i = 0; i < order_half; i++) {
                        uint32_t const a = static_cast<uint32_t>(p1[i]);
                        uint32_t const b = static_cast<uint32_t>(p2[i]);
                        p1[i] = static_cast<int32_t>(a + b);
                    }
                }

                for (int i = 0; i < filter_order; i++) {
                    residues_[static_cast<size_t>(i)] = saturate_int16(*p2++ >> dshift);
                }

                p1 += order_half;
#if TAK_X86_SIMD
                if ((filter_order == 8 || filter_order == 16) && simd::cpu_supports_avx2()) {
                    simd::decorrelate_fir_avx2(p1, p2, residues_.data(), static_cast<int>(residues_.size()),
                                               filter_.data(), filter_order, dshift, length2);
                } else
#endif
                {
                    int const x = static_cast<int>(residues_.size()) - filter_order;
                    int tmp = 0;
                    for (; length2 > 0; length2 -= tmp) {
                        tmp = std::min(length2, x);

                        for (int i = 0; i < tmp - (tmp == length2 ? 1 : 0); i++) {
                            residues_[static_cast<size_t>(filter_order + i)] = saturate_int16(*p2++ >> dshift);
                        }

                        for (int i = 0; i < tmp; i++) {
                            uint32_t v = (1u << 9) + simd::dot_i16_fast(residues_.data() + i, filter_.data(), filter_order);
                            int32_t const hist = static_cast<int32_t>(v) >> 10;
                            v = (static_cast<uint32_t>(simd::clip_intp2_13(hist)) << dshift) -
                                static_cast<uint32_t>(*p1);
                            *p1++ = static_cast<int32_t>(v);
                        }

                        if (length2 > tmp) {
                            std::memmove(residues_.data(), &residues_[static_cast<size_t>(tmp)],
                                         static_cast<size_t>(2 * filter_order));
                        }
                    }
                }

                p1 = decoded_[static_cast<size_t>(c1)].data() + offset;
                p2 = decoded_[static_cast<size_t>(c2)].data() + offset;
                if (dmode_ == 6) std::swap(p1, p2);

                if (dval2 != 0) {
                    for (int i = length - order_half + 1; i < length; i++) {
                        uint32_t const a = static_cast<uint32_t>(p1[i]);
                        uint32_t const b = static_cast<uint32_t>(p2[i]);
                        p1[i] = static_cast<int32_t>(a + b);
                    }
                }
                break;
            }
            default:
                throw std::runtime_error("Invalid decorrelation mode");
        }
    }
} // namespace takdecomp
