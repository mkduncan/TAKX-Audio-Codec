// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/tak_encoder_entropy.cpp
#include "tak_decoder/simd_dot.hpp"
#include "tak_encoder/encoder.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <climits>
#include <stdexcept>
#include <vector>

namespace takenc {
    // The format defines 50 entropy modes; kInf marks a mode that cannot encode.
    constexpr int kMaxResidueMode = 50;
    constexpr int kInf = INT_MAX / 4;

    // global lookup table for the segmented golomb-rice entropy coder.
    // contains escape thresholds, scaling factors, and bias for up to 50 modes.
    // historically, mode 20 (index 19) had a typo in the bias parameter (0x0000180 instead of 0x0001800),
    // which caused the encoded bitstream to drift for 24-bit audio segments when mode 20 was optimal.
    const CParam xcodes[50] = {
        {0x01, 0x0000001, 0x0000001, 0x0000003, 0x0000008}, {0x02, 0x0000003, 0x0000001, 0x0000007, 0x0000006},
        {0x03, 0x0000005, 0x0000002, 0x000000E, 0x000000D}, {0x03, 0x0000003, 0x0000003, 0x000000D, 0x0000018},
        {0x04, 0x000000B, 0x0000004, 0x000001C, 0x0000019}, {0x04, 0x0000006, 0x0000006, 0x000001A, 0x0000030},
        {0x05, 0x0000016, 0x0000008, 0x0000038, 0x0000032}, {0x05, 0x000000C, 0x000000C, 0x0000034, 0x0000060},
        {0x06, 0x000002C, 0x0000010, 0x0000070, 0x0000064}, {0x06, 0x0000018, 0x0000018, 0x0000068, 0x00000C0},
        {0x07, 0x0000058, 0x0000020, 0x00000E0, 0x00000C8}, {0x07, 0x0000030, 0x0000030, 0x00000D0, 0x0000180},
        {0x08, 0x00000B0, 0x0000040, 0x00001C0, 0x0000190}, {0x08, 0x0000060, 0x0000060, 0x00001A0, 0x0000300},
        {0x09, 0x0000160, 0x0000080, 0x0000380, 0x0000320}, {0x09, 0x00000C0, 0x00000C0, 0x0000340, 0x0000600},
        {0x0A, 0x00002C0, 0x0000100, 0x0000700, 0x0000640}, {0x0A, 0x0000180, 0x0000180, 0x0000680, 0x0000C00},
        {0x0B, 0x0000580, 0x0000200, 0x0000E00, 0x0000C80}, {0x0B, 0x0000300, 0x0000300, 0x0000D00, 0x0001800},
        {0x0C, 0x0000B00, 0x0000400, 0x0001C00, 0x0001900}, {0x0C, 0x0000600, 0x0000600, 0x0001A00, 0x0003000},
        {0x0D, 0x0001600, 0x0000800, 0x0003800, 0x0003200}, {0x0D, 0x0000C00, 0x0000C00, 0x0003400, 0x0006000},
        {0x0E, 0x0002C00, 0x0001000, 0x0007000, 0x0006400}, {0x0E, 0x0001800, 0x0001800, 0x0006800, 0x000C000},
        {0x0F, 0x0005800, 0x0002000, 0x000E000, 0x000C800}, {0x0F, 0x0003000, 0x0003000, 0x000D000, 0x0018000},
        {0x10, 0x000B000, 0x0004000, 0x001C000, 0x0019000}, {0x10, 0x0006000, 0x0006000, 0x001A000, 0x0030000},
        {0x11, 0x0016000, 0x0008000, 0x0038000, 0x0032000}, {0x11, 0x000C000, 0x000C000, 0x0034000, 0x0060000},
        {0x12, 0x002C000, 0x0010000, 0x0070000, 0x0064000}, {0x12, 0x0018000, 0x0018000, 0x0068000, 0x00C0000},
        {0x13, 0x0058000, 0x0020000, 0x00E0000, 0x00C8000}, {0x13, 0x0030000, 0x0030000, 0x00D0000, 0x0180000},
        {0x14, 0x00B0000, 0x0040000, 0x01C0000, 0x0190000}, {0x14, 0x0060000, 0x0060000, 0x01A0000, 0x0300000},
        {0x15, 0x0160000, 0x0080000, 0x0380000, 0x0320000}, {0x15, 0x00C0000, 0x00C0000, 0x0340000, 0x0600000},
        {0x16, 0x02C0000, 0x0100000, 0x0700000, 0x0640000}, {0x16, 0x0180000, 0x0180000, 0x0680000, 0x0C00000},
        {0x17, 0x0580000, 0x0200000, 0x0E00000, 0x0C80000}, {0x17, 0x0300000, 0x0300000, 0x0D00000, 0x1800000},
        {0x18, 0x0B00000, 0x0400000, 0x1C00000, 0x1900000}, {0x18, 0x0600000, 0x0600000, 0x1A00000, 0x3000000},
        {0x19, 0x1600000, 0x0800000, 0x3800000, 0x3200000}, {0x19, 0x0C00000, 0x0C00000, 0x3400000, 0x6000000},
        {0x1A, 0x2C00000, 0x1000000, 0x7000000, 0x6400000}, {0x1A, 0x1800000, 0x1800000, 0x6800000, 0xC000000},
    };

    namespace {
        // Exact division by xcodes[mode - 1].scale without hardware DIV.
        // Modes 1..2 have scale 1; odd modes >= 3 have scale 1 << ((mode - 1) / 2);
        // even modes >= 4 have scale 3 << ((mode - 4) / 2).
        inline uint32_t div_by_scale(uint32_t val, int shift, bool is_div3) {
            uint32_t const shifted = val >> shift;
            if (!is_div3) return shifted;
            // Exact floor(shifted / 3) for every 32-bit unsigned integer.
            return static_cast<uint32_t>((static_cast<uint64_t>(shifted) * 0xAAAAAAABull) >> 33);
        }

        inline void scale_div_params(int mode, int &shift, bool &is_div3) {
            if (mode <= 2) {
                is_div3 = false;
                shift = 0;
            } else if ((mode & 1) != 0) {
                is_div3 = false;
                shift = (mode - 1) >> 1;
            } else {
                is_div3 = true;
                shift = (mode - 4) >> 1;
            }
        }

        inline uint32_t zigzag(int32_t v) {
            return (static_cast<uint32_t>(v) << 1) ^ (v < 0 ? ~0u : 0u);
        }

        // Estimate the center entropy mode (1..50) from the mean zigzag magnitude.
        int estimate_center_mode(const int32_t *data, int len, bool &all_zero_out) {
            uint64_t sum = 0;
            for (int i = 0; i < len; i++) {
                sum += zigzag(data[i]);
            }
            if (sum == 0) {
                all_zero_out = true;
                return 0;
            }
            all_zero_out = false;
            uint64_t const mean =
                std::max<uint64_t>(1u, (sum + static_cast<uint64_t>(len) / 2u) / static_cast<uint64_t>(len));
            int const bw = static_cast<int>(std::bit_width(mean));
            // mode ~ 2 * log2(mean) + 1; refine by checking the second-highest bit.
            int m = (bw <= 1) ? 1 : (2 * (bw - 1));
            if (bw >= 2 && ((mean >> (bw - 2)) & 1u) != 0u) {
                m += 1;
            }
            return std::clamp(m, 1, kMaxResidueMode);
        }

        void write_unary(BitStreamWriter &bw, uint32_t val, uint32_t stop) {
            for (uint32_t i = 0; i < val; i++) {
                bw.write_bit(stop == 1u ? 0u : 1u);
            }
            if (val < 9u) {
                bw.write_bit(stop);
            }
        }

        // Bits the decoder spends reading one mode change (get_unary(step 1, max 6),
        // then a sign bit for deltas of 2..4, or a 6-bit absolute mode).
        int transition_bits(int prev, int cur) {
            int const d = cur - prev;
            if (d == 0) return 1;
            if (d == -1) return 2;
            if (d == 1) return 3;
            if (d == 2 || d == -2) return 5;
            if (d == 3 || d == -3) return 6;
            if (d == 4 || d == -4) return 7;
            return 12;
        }

        void write_transition(BitStreamWriter &bw, int prev, int cur) {
            int const d = cur - prev;
            auto zeros = [&bw](int n) {
                for (int i = 0; i < n; i++) bw.write_bit(0);
            };
            if (d == 0) {
                bw.write_bit(1);
                return;
            } // c = 0
            if (d == -1) {
                zeros(1);
                bw.write_bit(1);
                return;
            } // c = 1: mode--
            if (d == 1) {
                zeros(2);
                bw.write_bit(1);
                return;
            } // c = 2: mode++
            if (d == 2 || d == -2) {
                zeros(3);
                bw.write_bit(1);
                bw.write_bit(d < 0 ? 1u : 0u);
                return;
            }
            if (d == 3 || d == -3) {
                zeros(4);
                bw.write_bit(1);
                bw.write_bit(d < 0 ? 1u : 0u);
                return;
            }
            if (d == 4 || d == -4) {
                zeros(5);
                bw.write_bit(1);
                bw.write_bit(d < 0 ? 1u : 0u);
                return;
            }
            zeros(6); // c = 6: 6-bit absolute
            bw.write_bits(static_cast<uint32_t>(cur) & 0x3Fu, 6);
        }
    } // namespace

    void Encoder::encode_segment(int mode, const int32_t *data, int len, BitStreamWriter &bw) {
        if (mode == 0) return;
        if (mode < 0 || mode > kMaxResidueMode) throw std::runtime_error("Invalid encode_segment mode");

        const auto &code = xcodes[mode - 1];
        int shift = 0;
        bool is_div3 = false;
        scale_div_params(mode, shift, is_div3);
        uint32_t const init_limit = 1u << code.init;
        uint32_t const init_mask = init_limit - 1u;
        uint32_t const bias_thresh = code.aescape + code.bias;

        for (int i = 0; i < len; i++) {
            uint32_t const x = zigzag(data[i]);

            if (x < code.escape) {
                bw.write_bits(x, code.init);
                continue;
            }
            if (x < init_limit) {
                bw.write_bits(x, code.init);
                bw.write_bit(0);
                continue;
            }

            // 64-bit: x + escape exceeds 32 bits for the largest residuals, and
            // a wrapped base would take the wrong escape branch.
            uint64_t const v_base_test = static_cast<uint64_t>(x) + code.escape;
            if (v_base_test < code.aescape) {
                bw.write_bits(static_cast<uint32_t>(v_base_test) & init_mask, code.init);
                bw.write_bit(1);
                continue;
            }

            if (x >= bias_thresh) {
                uint32_t const val = x - bias_thresh;
                uint32_t const scale = div_by_scale(val, shift, is_div3);
                uint32_t const rem = val - scale * code.scale;
                uint32_t const v_base = code.aescape + rem;

                bw.write_bits(v_base & init_mask, code.init);
                bw.write_bit(1);
                bw.write_bits(0, 9);

                if (scale > 0u) {
                    const uint32_t s = scale - 1u;
                    const int scale_bits = std::max(1, static_cast<int>(std::bit_width(s)));

                    // The decoder rejects a scale wider than 29 bits.
                    if (scale_bits > 29) {
                        throw std::overflow_error("Residual too large for this entropy mode");
                    }

                    if (scale_bits >= 7) {
                        bw.write_bits(7, 3);
                        bw.write_bits(static_cast<uint32_t>(scale_bits - 7), 5);
                    } else {
                        bw.write_bits(static_cast<uint32_t>(scale_bits), 3);
                    }
                    bw.write_bits(s, scale_bits);
                } else {
                    bw.write_bits(0, 3);
                }
            } else {
                uint32_t const val = x + code.escape - code.aescape;
                uint32_t const scale = div_by_scale(val, shift, is_div3);
                uint32_t const rem = val - scale * code.scale;
                uint32_t const v_base = code.aescape + rem;

                bw.write_bits(v_base & init_mask, code.init);
                bw.write_bit(1);
                write_unary(bw, scale, 1);
            }
        }
    }

    int Encoder::calc_bits_needed(int mode, const int32_t *data, int len) {
        if (mode == 0) {
            for (int i = 0; i < len; i++) {
                if (data[i] != 0) return kInf;
            }
            return 0;
        }
        if (mode < 0 || mode > kMaxResidueMode) return kInf;

        const auto &code = xcodes[mode - 1];
        int shift = 0;
        bool is_div3 = false;
        scale_div_params(mode, shift, is_div3);

        int const init = code.init;
        uint32_t const escape = code.escape;
        uint32_t const aescape = code.aescape;
        uint32_t const aescape_minus_escape = aescape - escape;
        uint32_t const bias_thresh = aescape + code.bias;

#if TAK_X86_SIMD
        if (len >= 16 && takdecomp::simd::cpu_supports_avx2()) {
            return takdecomp::simd::calc_bits_needed_avx2(data, len, init, escape, aescape_minus_escape, bias_thresh,
                                                          shift, is_div3, kInf);
        }
#endif

        int bits = 0;
        for (int i = 0; i < len; i++) {
            uint32_t const x = zigzag(data[i]);

            if (x < escape) {
                bits += init;
                continue;
            }
            if (x < aescape_minus_escape) {
                bits += init + 1;
                continue;
            }

            if (x >= bias_thresh) {
                uint32_t const val = x - bias_thresh;
                uint32_t const scale = div_by_scale(val, shift, is_div3);
                bits += init + 10; // v_base + flag + 9 unary zeros

                if (scale > 0u) {
                    const int scale_bits = std::max(1, static_cast<int>(std::bit_width(scale - 1u)));
                    if (scale_bits > 29) return kInf; // the decoder rejects this scale
                    bits += (scale_bits >= 7 ? 8 : 3) + scale_bits;
                } else {
                    bits += 3;
                }
            } else {
                uint32_t const val = x - aescape_minus_escape;
                uint32_t const scale = div_by_scale(val, shift, is_div3);
                bits += init + 2 + static_cast<int>(scale);
            }
        }
        return bits;
    }

    namespace {
        thread_local int g_entropy_max_mode = kMaxResidueMode;
        thread_local bool g_entropy_exhaustive = false;
    } // namespace

    Encoder::ScopedEntropyOptions::ScopedEntropyOptions(int max_mode, bool exhaustive) noexcept
        : prev_max_mode(g_entropy_max_mode), prev_exhaustive(g_entropy_exhaustive) {
        g_entropy_max_mode = std::clamp(max_mode, 1, kMaxResidueMode);
        g_entropy_exhaustive = exhaustive;
    }

    Encoder::ScopedEntropyOptions::~ScopedEntropyOptions() noexcept {
        g_entropy_max_mode = prev_max_mode;
        g_entropy_exhaustive = prev_exhaustive;
    }

    int Encoder::best_single_mode(const int32_t *data, int len, int &best_mode_out) {
        if (len <= 0) {
            best_mode_out = 0;
            return 0;
        }
        int const max_m = std::clamp(g_entropy_max_mode, 1, kMaxResidueMode);
        bool all_zero = false;
        int const center = std::min(estimate_center_mode(data, len, all_zero), max_m);
        if (all_zero) {
            best_mode_out = 0;
            return 0;
        }

        if (g_entropy_exhaustive) {
            int best_m = 1;
            int best_c = kInf;
            for (int m = 1; m <= max_m; m++) {
                int const c = calc_bits_needed(m, data, len);
                if (c < best_c) {
                    best_c = c;
                    best_m = m;
                }
            }
            best_mode_out = best_m;
            return best_c;
        }

        int best_m = center;
        int best_c = calc_bits_needed(center, data, len);

        // If the estimated mode overflowed (extreme outlier in a mostly quiet
        // block), walk right until we find a valid mode.
        if (best_c >= kInf) {
            for (int m = center + 1; m <= max_m; m++) {
                int const c = calc_bits_needed(m, data, len);
                if (c < best_c) {
                    best_c = c;
                    best_m = m;
                    break;
                }
            }
        }

        // Walk down while improving (tolerance of 3 steps handles odd/even 2^k vs 3*2^k pairing and bimodal shoulders).
        int stall = 0;
        for (int m = best_m - 1; m >= 1 && stall < 3; m--) {
            int const c = calc_bits_needed(m, data, len);
            if (c < best_c) {
                best_c = c;
                best_m = m;
                stall = 0;
            } else {
                stall++;
            }
        }

        // Walk up while improving (tolerance of 3 steps).
        stall = 0;
        for (int m = best_m + 1; m <= max_m && stall < 3; m++) {
            int const c = calc_bits_needed(m, data, len);
            if (c < best_c) {
                best_c = c;
                best_m = m;
                stall = 0;
            } else {
                stall++;
            }
        }

        best_mode_out = best_m;
        return best_c;
    }

    Encoder::ResiduesPlan Encoder::plan_residues(const int32_t *data, int length, int uval) {
        ResiduesPlan plan;
        plan.partitioned = false;
        plan.modes.assign(1, 1);

        int const max_m = std::clamp(g_entropy_max_mode, 1, kMaxResidueMode);
        bool const exhaustive = g_entropy_exhaustive;

        int best_mode = 0;
        int const best_bits = best_single_mode(data, length, best_mode);
        if (best_mode == 0) {
            plan.modes[0] = 0; // mode 0 reconstructs a block of zeros at no data cost
            plan.cost = 1 + 6;
            return plan;
        }
        plan.modes[0] = best_mode;
        plan.cost = 1 + 6 + best_bits;

        // The partitioned path needs at least two windows; the decoder rejects
        // wlength <= 1 or > 128. Match decode_residues exact threshold (length >= uval + uval/2).
        if (uval <= 0 || length < uval) return plan;
        int wlength = length / uval;
        int rval = length - wlength * uval;
        if (rval < uval / 2)
            rval += uval;
        else
            wlength++;
        if (wlength <= 1 || wlength > 128) return plan;

        constexpr int states = kMaxResidueMode + 1;
        int const active_states = max_m + 1;
        std::array<int, states> dp_prev{};
        std::array<int, states> dp_cur{};
        std::array<uint8_t, size_t{128} * static_cast<size_t>(states)> parents{};

        auto eval_window = [&](int win_idx, std::array<int, states> &costs) {
            costs.fill(kInf);
            int const off = win_idx * uval;
            int const len = (win_idx == wlength - 1) ? rval : uval;
            bool zero = false;
            int const center = std::min(estimate_center_mode(data + off, len, zero), max_m);
            if (exhaustive) {
                if (zero) costs[0] = 0;
                for (int m = 1; m <= max_m; m++) {
                    costs[static_cast<size_t>(m)] = calc_bits_needed(m, data + off, len);
                }
                return;
            }
            if (zero) {
                costs[0] = 0;
                // Also evaluate low modes in case staying on a small non-zero mode
                // saves transition bits over jumping to mode 0 and back.
                int const low_cap = std::min(8, max_m);
                for (int m = 1; m <= low_cap; m++) {
                    costs[static_cast<size_t>(m)] = calc_bits_needed(m, data + off, len);
                }
                if (best_mode > low_cap && best_mode <= max_m) {
                    costs[static_cast<size_t>(best_mode)] = calc_bits_needed(best_mode, data + off, len);
                }
                return;
            }
            int const lo = std::max(1, center - 5);
            int const hi = std::min(max_m, center + 6);
            bool any_valid = false;
            for (int m = lo; m <= hi; m++) {
                int const c = calc_bits_needed(m, data + off, len);
                costs[static_cast<size_t>(m)] = c;
                if (c < kInf) any_valid = true;
            }
            if (!any_valid) {
                for (int m = hi + 1; m <= max_m; m++) {
                    int const c = calc_bits_needed(m, data + off, len);
                    costs[static_cast<size_t>(m)] = c;
                    if (c < kInf) {
                        for (int m2 = m + 1; m2 <= std::min(max_m, m + 4); m2++) {
                            costs[static_cast<size_t>(m2)] = calc_bits_needed(m2, data + off, len);
                        }
                        break;
                    }
                }
            }
            if (best_mode >= 1 && best_mode <= max_m && costs[static_cast<size_t>(best_mode)] >= kInf) {
                costs[static_cast<size_t>(best_mode)] = calc_bits_needed(best_mode, data + off, len);
            }
        };

        eval_window(0, dp_prev);

        std::array<int, states> win_cost{};
        for (int i = 1; i < wlength; i++) {
            eval_window(i, win_cost);

            // Global minimum over dp_prev covers every jump |m - p| > 4 (cost 12).
            int g_min = kInf;
            int g_arg = 0;
            for (int p = 0; p < active_states; p++) {
                if (dp_prev[static_cast<size_t>(p)] < g_min) {
                    g_min = dp_prev[static_cast<size_t>(p)];
                    g_arg = p;
                }
            }

            dp_cur.fill(kInf);
            for (int m = 0; m < active_states; m++) {
                int const dc = win_cost[static_cast<size_t>(m)];
                if (dc >= kInf) continue;

                int best = (g_min < kInf) ? (g_min + 12) : kInf;
                int best_prev = g_arg;
                int const p_lo = std::max(0, m - 4);
                int const p_hi = std::min(active_states - 1, m + 4);
                for (int p = p_lo; p <= p_hi; p++) {
                    int const pv = dp_prev[static_cast<size_t>(p)];
                    if (pv >= kInf) continue;
                    int const c = pv + transition_bits(p, m);
                    if (c < best) {
                        best = c;
                        best_prev = p;
                    }
                }
                if (best < kInf) {
                    dp_cur[static_cast<size_t>(m)] = best + dc;
                    parents[static_cast<size_t>(i) * static_cast<size_t>(states) + static_cast<size_t>(m)] =
                        static_cast<uint8_t>(best_prev);
                }
            }
            dp_prev = dp_cur;
        }

        int last_mode = 0;
        int best_total = kInf;
        for (int m = 0; m < active_states; m++) {
            if (dp_prev[static_cast<size_t>(m)] < best_total) {
                best_total = dp_prev[static_cast<size_t>(m)];
                last_mode = m;
            }
        }
        if (best_total + 7 >= plan.cost) return plan;

        plan.partitioned = true;
        plan.cost = best_total + 7; // partition flag + first mode
        plan.modes.assign(static_cast<size_t>(wlength), 0);
        int m = last_mode;
        for (int i = wlength - 1; i >= 0; i--) {
            plan.modes[static_cast<size_t>(i)] = m;
            m = parents[static_cast<size_t>(i) * static_cast<size_t>(states) + static_cast<size_t>(m)];
        }
        return plan;
    }

    void Encoder::write_residues(const int32_t *data, int length, int uval, BitStreamWriter &bw) {
        ResiduesPlan const plan = plan_residues(data, length, uval);
        if (!plan.partitioned) {
            bw.write_bit(0);
            bw.write_bits(static_cast<uint32_t>(plan.modes[0]), 6);
            encode_segment(plan.modes[0], data, length, bw);
            return;
        }

        int const wlength = static_cast<int>(plan.modes.size());
        int const rval = length - (wlength - 1) * uval;
        bw.write_bit(1);
        bw.write_bits(static_cast<uint32_t>(plan.modes[0]), 6);
        for (int i = 1; i < wlength; i++) {
            write_transition(bw, plan.modes[static_cast<size_t>(i - 1)], plan.modes[static_cast<size_t>(i)]);
        }

        int off = 0;
        int i = 0;
        while (i < wlength) {
            int const mode = plan.modes[static_cast<size_t>(i)];
            int len = 0;
            do {
                len += (i == wlength - 1) ? rval : uval;
                i++;
            } while (i < wlength && plan.modes[static_cast<size_t>(i)] == mode);
            encode_segment(mode, data + off, len, bw);
            off += len;
        }
    }
} // namespace takenc
