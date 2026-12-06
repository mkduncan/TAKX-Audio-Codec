// SPDX-License-Identifier: LGPL-2.1-or-later
// derived from FFmpeg libavcodec/takdec.c, tak.c, tak.h and takdsp.c, Copyright (c) 2012, 2015 Paul B Mahol
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/tak_decoder_entropy.cpp
#include <cstdint>
#include "tak_decoder/decoder.hpp"
#include "tak_decoder/bitstream.hpp"
#include "tak_decoder/trace.hpp"
#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace takdecomp {
    namespace {
        struct CParam {
            int8_t init;
            uint32_t escape;
            uint32_t scale;
            uint32_t aescape;
            uint32_t bias;
        };

        constexpr std::array<CParam, 50> xcodes = {
            {
                {.init = 0x01, .escape = 0x0000001, .scale = 0x0000001, .aescape = 0x0000003, .bias = 0x0000008},
                {.init = 0x02, .escape = 0x0000003, .scale = 0x0000001, .aescape = 0x0000007, .bias = 0x0000006},
                {.init = 0x03, .escape = 0x0000005, .scale = 0x0000002, .aescape = 0x000000E, .bias = 0x000000D},
                {.init = 0x03, .escape = 0x0000003, .scale = 0x0000003, .aescape = 0x000000D, .bias = 0x0000018},
                {.init = 0x04, .escape = 0x000000B, .scale = 0x0000004, .aescape = 0x000001C, .bias = 0x0000019},
                {.init = 0x04, .escape = 0x0000006, .scale = 0x0000006, .aescape = 0x000001A, .bias = 0x0000030},
                {.init = 0x05, .escape = 0x0000016, .scale = 0x0000008, .aescape = 0x0000038, .bias = 0x0000032},
                {.init = 0x05, .escape = 0x000000C, .scale = 0x000000C, .aescape = 0x0000034, .bias = 0x0000060},
                {.init = 0x06, .escape = 0x000002C, .scale = 0x0000010, .aescape = 0x0000070, .bias = 0x0000064},
                {.init = 0x06, .escape = 0x0000018, .scale = 0x0000018, .aescape = 0x0000068, .bias = 0x00000C0},
                {.init = 0x07, .escape = 0x0000058, .scale = 0x0000020, .aescape = 0x00000E0, .bias = 0x00000C8},
                {.init = 0x07, .escape = 0x0000030, .scale = 0x0000030, .aescape = 0x00000D0, .bias = 0x0000180},
                {.init = 0x08, .escape = 0x00000B0, .scale = 0x0000040, .aescape = 0x00001C0, .bias = 0x0000190},
                {.init = 0x08, .escape = 0x0000060, .scale = 0x0000060, .aescape = 0x00001A0, .bias = 0x0000300},
                {.init = 0x09, .escape = 0x0000160, .scale = 0x0000080, .aescape = 0x0000380, .bias = 0x0000320},
                {.init = 0x09, .escape = 0x00000C0, .scale = 0x00000C0, .aescape = 0x0000340, .bias = 0x0000600},
                {.init = 0x0A, .escape = 0x00002C0, .scale = 0x0000100, .aescape = 0x0000700, .bias = 0x0000640},
                {.init = 0x0A, .escape = 0x0000180, .scale = 0x0000180, .aescape = 0x0000680, .bias = 0x0000C00},
                {.init = 0x0B, .escape = 0x0000580, .scale = 0x0000200, .aescape = 0x0000E00, .bias = 0x0000C80},
                {.init = 0x0B, .escape = 0x0000300, .scale = 0x0000300, .aescape = 0x0000D00, .bias = 0x0001800},
                {.init = 0x0C, .escape = 0x0000B00, .scale = 0x0000400, .aescape = 0x0001C00, .bias = 0x0001900},
                {.init = 0x0C, .escape = 0x0000600, .scale = 0x0000600, .aescape = 0x0001A00, .bias = 0x0003000},
                {.init = 0x0D, .escape = 0x0001600, .scale = 0x0000800, .aescape = 0x0003800, .bias = 0x0003200},
                {.init = 0x0D, .escape = 0x0000C00, .scale = 0x0000C00, .aescape = 0x0003400, .bias = 0x0006000},
                {.init = 0x0E, .escape = 0x0002C00, .scale = 0x0001000, .aescape = 0x0007000, .bias = 0x0006400},
                {.init = 0x0E, .escape = 0x0001800, .scale = 0x0001800, .aescape = 0x0006800, .bias = 0x000C000},
                {.init = 0x0F, .escape = 0x0005800, .scale = 0x0002000, .aescape = 0x000E000, .bias = 0x000C800},
                {.init = 0x0F, .escape = 0x0003000, .scale = 0x0003000, .aescape = 0x000D000, .bias = 0x0018000},
                {.init = 0x10, .escape = 0x000B000, .scale = 0x0004000, .aescape = 0x001C000, .bias = 0x0019000},
                {.init = 0x10, .escape = 0x0006000, .scale = 0x0006000, .aescape = 0x001A000, .bias = 0x0030000},
                {.init = 0x11, .escape = 0x0016000, .scale = 0x0008000, .aescape = 0x0038000, .bias = 0x0032000},
                {.init = 0x11, .escape = 0x000C000, .scale = 0x000C000, .aescape = 0x0034000, .bias = 0x0060000},
                {.init = 0x12, .escape = 0x002C000, .scale = 0x0010000, .aescape = 0x0070000, .bias = 0x0064000},
                {.init = 0x12, .escape = 0x0018000, .scale = 0x0018000, .aescape = 0x0068000, .bias = 0x00C0000},
                {.init = 0x13, .escape = 0x0058000, .scale = 0x0020000, .aescape = 0x00E0000, .bias = 0x00C8000},
                {.init = 0x13, .escape = 0x0030000, .scale = 0x0030000, .aescape = 0x00D0000, .bias = 0x0180000},
                {.init = 0x14, .escape = 0x00B0000, .scale = 0x0040000, .aescape = 0x01C0000, .bias = 0x0190000},
                {.init = 0x14, .escape = 0x0060000, .scale = 0x0060000, .aescape = 0x01A0000, .bias = 0x0300000},
                {.init = 0x15, .escape = 0x0160000, .scale = 0x0080000, .aescape = 0x0380000, .bias = 0x0320000},
                {.init = 0x15, .escape = 0x00C0000, .scale = 0x00C0000, .aescape = 0x0340000, .bias = 0x0600000},
                {.init = 0x16, .escape = 0x02C0000, .scale = 0x0100000, .aescape = 0x0700000, .bias = 0x0640000},
                {.init = 0x16, .escape = 0x0180000, .scale = 0x0180000, .aescape = 0x0680000, .bias = 0x0C00000},
                {.init = 0x17, .escape = 0x0580000, .scale = 0x0200000, .aescape = 0x0E00000, .bias = 0x0C80000},
                {.init = 0x17, .escape = 0x0300000, .scale = 0x0300000, .aescape = 0x0D00000, .bias = 0x1800000},
                {.init = 0x18, .escape = 0x0B00000, .scale = 0x0400000, .aescape = 0x1C00000, .bias = 0x1900000},
                {.init = 0x18, .escape = 0x0600000, .scale = 0x0600000, .aescape = 0x1A00000, .bias = 0x3000000},
                {.init = 0x19, .escape = 0x1600000, .scale = 0x0800000, .aescape = 0x3800000, .bias = 0x3200000},
                {.init = 0x19, .escape = 0x0C00000, .scale = 0x0C00000, .aescape = 0x3400000, .bias = 0x6000000},
                {.init = 0x1A, .escape = 0x2C00000, .scale = 0x1000000, .aescape = 0x7000000, .bias = 0x6400000},
                {.init = 0x1A, .escape = 0x1800000, .scale = 0x1800000, .aescape = 0x6800000, .bias = 0xC000000},
            }
        };
    } // namespace

    int Decoder::get_unary(BitStreamReader &gb, const int step, const int max) {
        int i = 0;
        while (i < max && std::cmp_not_equal(gb.get_bits1(), step)) {
            ++i;
        }
        return i;
    }

    void Decoder::decode_segment(const int8_t mode, int32_t *decoded, const int len, BitStreamReader &gb) {
        if (mode == 0) {
            if (len > 0) {
                std::memset(decoded, 0, static_cast<size_t>(len) * sizeof(int32_t));
            }
            return;
        }
        if (mode < 0 || mode > static_cast<int8_t>(xcodes.size())) {
            throw std::runtime_error("Invalid decode_segment mode");
        }
        const auto &code = xcodes[static_cast<size_t>(mode - 1)];
        const uint8_t *base = gb.get_data().data();
        size_t const data_size = gb.get_data().size();
        size_t bit_pos = gb.get_bit_offset();
        int const init_bits = code.init;
        uint32_t const init_limit = 1u << init_bits;
        uint32_t const init_mask = init_limit - 1u;
        uint32_t const escape = code.escape;
        uint32_t const aescape = code.aescape;
        uint32_t const aesc_low = aescape - init_limit;
        uint32_t const mid_add = init_limit - escape;
        uint32_t const cscale = code.scale;
        uint32_t const cbias = code.bias;

        int i = 0;
        // Persistent 64-bit register bit cache with branchless 3-case fast path:
        // handles ~88% of samples (x < escape, esc_bit == 0, and mid-range escape)
        // with zero branch mispredictions, entering the unary path only when needed.
        size_t byte_pos = bit_pos >> 3;
        int const init_bit_rem = static_cast<int>(bit_pos & 7u);
        if (byte_pos + 8u <= data_size) {
            uint64_t bit_buf = load_le64(base + byte_pos);
            bit_buf >>= init_bit_rem;
            int avail = 64 - init_bit_rem;
            byte_pos += 8u;

            auto refill = [&]() -> bool {
                int const unread_bytes = avail >> 3;
                byte_pos -= static_cast<size_t>(unread_bytes);
                int const rem_bits = avail & 7;
                if (byte_pos + 8u > data_size) {
                    byte_pos += static_cast<size_t>(unread_bytes);
                    return false;
                }
                uint64_t const next_word = load_le64(base + byte_pos);
                bit_buf = (bit_buf & ((1ULL << rem_bits) - 1ULL)) | (next_word << rem_bits);
                avail = 56 + rem_bits;
                byte_pos += 7u;
                return true;
            };

            for (; i < len; ++i) {
                if (avail < 40 && !refill()) [[unlikely]] {
                    break;
                }
                uint32_t const raw = static_cast<uint32_t>(bit_buf);
                uint32_t x = raw & init_mask;
                uint32_t const is_esc = static_cast<uint32_t>(x >= escape);
                uint32_t const esc_bit = (raw >> init_bits) & is_esc;
                int const base_consume = init_bits + static_cast<int>(is_esc);
                bit_buf >>= base_consume;
                avail -= base_consume;

                if (esc_bit != 0u && x >= aesc_low) [[unlikely]] {
                    x |= init_limit;
                    uint32_t scale = static_cast<uint32_t>(std::countr_zero(bit_buf | (1ULL << 9)));
                    if (scale == 9u) [[unlikely]] {
                        bit_buf >>= 9;
                        avail -= 9;
                        if (avail < 40 && !refill()) {
                            size_t const cur_bits = (byte_pos << 3) - static_cast<size_t>(avail);
                            gb.set_bit_offset(cur_bits);
                            int scale_bits = static_cast<int>(gb.get_bits(3));
                            if (scale_bits > 0) {
                                if (scale_bits == 7) {
                                    scale_bits += static_cast<int>(gb.get_bits(5));
                                    if (scale_bits > 29) {
                                        throw std::runtime_error("Invalid scale bits");
                                    }
                                }
                                scale = gb.get_bits(scale_bits) + 1u;
                                x += cscale * scale;
                            }
                            x += cbias;
                            if (gb.has_overrun()) {
                                throw std::runtime_error("Unexpected end of frame bitstream");
                            }
                            decoded[i] = static_cast<int32_t>((x >> 1) ^ (0u - (x & 1u)));
                            ++i;
                            byte_pos = gb.get_position_bytes();
                            avail = -gb.get_bit_idx();
                            break;
                        }
                        int scale_bits = static_cast<int>(bit_buf & 7u);
                        bit_buf >>= 3;
                        avail -= 3;
                        if (scale_bits > 0) {
                            if (scale_bits == 7) {
                                scale_bits += static_cast<int>(bit_buf & 31u);
                                bit_buf >>= 5;
                                avail -= 5;
                                if (scale_bits > 29) {
                                    gb.set_bit_offset((byte_pos << 3) - static_cast<size_t>(avail));
                                    throw std::runtime_error("Invalid scale bits");
                                }
                            }
                            uint32_t const smask = (1u << scale_bits) - 1u;
                            scale = (static_cast<uint32_t>(bit_buf) & smask) + 1u;
                            bit_buf >>= scale_bits;
                            avail -= scale_bits;
                            x += cscale * scale;
                        }
                        x += cbias;
                    } else {
                        int const consume = static_cast<int>(scale + 1u);
                        bit_buf >>= consume;
                        avail -= consume;
                        x += (cscale * scale) - escape;
                    }
                } else {
                    x += (esc_bit != 0u) ? mid_add : 0u;
                }
                decoded[i] = static_cast<int32_t>((x >> 1) ^ (0u - (x & 1u)));
            }
            gb.set_bit_offset(static_cast<size_t>(static_cast<int64_t>(byte_pos << 3) - static_cast<int64_t>(avail)));
        }

        // Tail fallback for the final < 8 bytes of the frame (exact overrun_ tracking).
        for (; i < len; ++i) {
            uint32_t x = gb.get_bits(init_bits);
            if (x >= escape && (gb.get_bits1() != 0u)) {
                x |= 1u << init_bits;
                if (x >= aescape) {
                    uint32_t scale = static_cast<uint32_t>(get_unary(gb, 1, 9));
                    if (scale == 9u) {
                        int scale_bits = static_cast<int>(gb.get_bits(3));
                        if (scale_bits > 0) {
                            if (scale_bits == 7) {
                                scale_bits += static_cast<int>(gb.get_bits(5));
                                if (scale_bits > 29) {
                                    throw std::runtime_error("Invalid scale bits");
                                }
                            }
                            scale = gb.get_bits(scale_bits) + 1u;
                            x += cscale * scale;
                        }
                        x += cbias;
                    } else {
                        x += (cscale * scale) - escape;
                    }
                } else {
                    x -= escape;
                }
            }
            if (gb.has_overrun()) {
                throw std::runtime_error("Unexpected end of frame bitstream");
            }
            decoded[i] = static_cast<int32_t>((x >> 1) ^ (0u - (x & 1u)));
        }
    }

    void Decoder::decode_lpc(int32_t *coeffs, const int mode, const int length) {
        if (length < 2) {
            return;
        }

        if (mode == 1) {
            uint32_t a1 = static_cast<uint32_t>(*coeffs++);
            for (int i = 0; i < (length - 1) >> 1; i++) {
                uint32_t const c0 = static_cast<uint32_t>(coeffs[0]) + a1;
                coeffs[0] = static_cast<int32_t>(c0);
                a1 = static_cast<uint32_t>(coeffs[1]) + c0;
                coeffs[1] = static_cast<int32_t>(a1);
                coeffs += 2;
            }
            if (((length - 1) & 1) != 0) {
                coeffs[0] = static_cast<int32_t>(static_cast<uint32_t>(coeffs[0]) + a1);
            }
        } else if (mode == 2) {
            uint32_t a1 = static_cast<uint32_t>(coeffs[1]);
            uint32_t a2 = a1 + static_cast<uint32_t>(coeffs[0]);
            coeffs[1] = static_cast<int32_t>(a2);
            if (length > 2) {
                coeffs += 2;
                for (int i = 0; i < (length - 2) >> 1; i++) {
                    uint32_t const a3 = static_cast<uint32_t>(coeffs[0]) + a1;
                    uint32_t const a4 = a3 + a2;
                    coeffs[0] = static_cast<int32_t>(a4);
                    a1 = static_cast<uint32_t>(coeffs[1]) + a3;
                    a2 = a1 + a4;
                    coeffs[1] = static_cast<int32_t>(a2);
                    coeffs += 2;
                }
                if ((length & 1) != 0) {
                    coeffs[0] = static_cast<int32_t>(static_cast<uint32_t>(coeffs[0]) + a1 + a2);
                }
            }
        } else if (mode == 3) {
            uint32_t const a1 = static_cast<uint32_t>(coeffs[1]);
            uint32_t const a2 = a1 + static_cast<uint32_t>(coeffs[0]);
            coeffs[1] = static_cast<int32_t>(a2);
            if (length > 2) {
                uint32_t a3 = static_cast<uint32_t>(coeffs[2]);
                uint32_t a4 = a3 + a1;
                uint32_t a5 = a4 + a2;
                coeffs[2] = static_cast<int32_t>(a5);
                coeffs += 3;
                for (int i = 0; i < length - 3; i++) {
                    a3 += static_cast<uint32_t>(*coeffs);
                    a4 += a3;
                    a5 += a4;
                    *coeffs = static_cast<int32_t>(a5);
                    coeffs++;
                }
            }
        }
    }

    void Decoder::decode_residues(int32_t *decoded, const int length, BitStreamReader &gb) {
        if (length < 0 || length > nb_samples_) {
            throw std::runtime_error("Residue length out of range");
        }

        auto const &tr = trace::state();
        int const t_start = trace::on() ? trace::bits(gb) : 0;

        if (gb.get_bits1() != 0u) {
            int wlength = length / uval_;
            int rval = length - (wlength * uval_);

            if (rval < uval_ / 2) {
                rval += uval_;
            } else {
                wlength++;
            }

            if (wlength <= 1 || wlength > 128) {
                throw std::runtime_error("Invalid wlength");
            }

            int mode = static_cast<int>(gb.get_bits(6));
            if (mode < 0 || mode > static_cast<int>(xcodes.size())) {
                throw std::runtime_error("Invalid coding mode");
            }
            coding_mode_[0] = static_cast<int8_t>(mode);

            for (int i = 1; i < wlength; i++) {
                switch (const int c = get_unary(gb, 1, 6)) {
                    case 6:
                        mode = static_cast<int>(gb.get_bits(6));
                        break;
                    case 5:
                    case 4:
                    case 3: {
                        int const sign = static_cast<int>(gb.get_bits1());
                        mode += (-sign ^ (c - 1)) + sign;
                        break;
                    }
                    case 2:
                        mode++;
                        break;
                    case 1:
                        mode--;
                        break;
                    default:
                        break;
                }
                if (mode < 0 || mode > static_cast<int>(xcodes.size())) {
                    throw std::runtime_error("Invalid coding mode");
                }
                coding_mode_[static_cast<size_t>(i)] = static_cast<int8_t>(mode);
            }
            if (gb.has_overrun()) {
                throw std::runtime_error("Unexpected end of frame bitstream");
            }

            int i = 0;
            while (i < wlength) {
                int len = 0;
                int8_t const run_mode = coding_mode_[static_cast<size_t>(i)];
                do {
                    if (i >= wlength - 1) {
                        len += rval;
                    } else {
                        len += uval_;
                    }
                    i++;
                    if (i == wlength) {
                        break;
                    }
                } while (coding_mode_[static_cast<size_t>(i)] == run_mode);

                decode_segment(run_mode, decoded, len, gb);
                decoded += len;
            }

            if (trace::on()) {
                char chain[512];
                int off = 0;
                chain[0] = '\0';
                for (int k = 0; k < wlength && off < 480; k++) {
                    off += std::snprintf(chain + off, sizeof(chain) - static_cast<size_t>(off),
                                         k == 0 ? "%d" : ",%d",
                                         static_cast<int>(coding_mode_[static_cast<size_t>(k)]));
                }
                std::fprintf(stderr, "RES f=%d c=%d s=%d k=%d part=1 len=%d nwin=%d bits=%d modes=%s\n",
                             tr.frame, tr.chan, tr.sub, tr.kind,
                             length, wlength, trace::bits(gb) - t_start, chain);
            }
        } else {
            int const mode = static_cast<int>(gb.get_bits(6));
            if (mode < 0 || mode > static_cast<int>(xcodes.size())) {
                throw std::runtime_error("Invalid coding mode");
            }
            decode_segment(static_cast<int8_t>(mode), decoded, length, gb);
            if (trace::on()) {
                std::fprintf(stderr, "RES f=%d c=%d s=%d k=%d part=0 len=%d nwin=1 bits=%d modes=%d\n",
                             tr.frame, tr.chan, tr.sub, tr.kind,
                             length, trace::bits(gb) - t_start, mode);
            }
        }
    }
} // namespace takdecomp
