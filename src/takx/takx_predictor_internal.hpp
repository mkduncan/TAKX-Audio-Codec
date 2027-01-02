// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#ifndef TAKX_PREDICTOR_INTERNAL_HPP
#define TAKX_PREDICTOR_INTERNAL_HPP

#include "takx/byte_reader.hpp"
#include "takx/det_math.hpp"
#include "takx/simd_primitives.hpp"
#include "takx/takx_codec.hpp"
#include "takx/takx_rans.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <numeric>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace takx::detail {

    constexpr int kMaxLpcOrder = 252;
    constexpr int kMaxPitchLag = 2048;
    constexpr int kMinPitchLag = 32;
    constexpr int kMaxSparseTaps = 8;
    constexpr int kMaxSparseLag = 512;
    constexpr int kMaxDecorrDelay = 12;
    constexpr int kMaxDecorrTaps = 31;
    constexpr int kMaxSubframes = 16;
    constexpr int kNlmsTaps = 64;
    constexpr int kMaxHuberStages = 4;
    constexpr int64_t kSampleSafetyLimit = (1LL << 42);
    constexpr int64_t kLevinsonSafetyLimit = (1LL << 48);

    inline EncoderWorkCounter *&active_enc_work_slot() noexcept {
        thread_local EncoderWorkCounter *slot = nullptr;
        return slot;
    }

    class ScopedEncWork {
      public:
        explicit ScopedEncWork(EncoderWorkCounter *w) noexcept
            : prev_(active_enc_work_slot()), prev_rans_(rans::active_plan_work_slot()) {
            active_enc_work_slot() = w;
            if (w != nullptr) {
                rans_slot_ = {&w->rans_plan_calls, &w->rans_plan_ops};
                rans::active_plan_work_slot() = &rans_slot_;
            } else {
                rans::active_plan_work_slot() = nullptr;
            }
        }
        ~ScopedEncWork() noexcept {
            rans::active_plan_work_slot() = prev_rans_;
            active_enc_work_slot() = prev_;
        }
        ScopedEncWork(const ScopedEncWork &) = delete;
        ScopedEncWork &operator=(const ScopedEncWork &) = delete;

      private:
        EncoderWorkCounter *prev_;
        rans::PlanWorkSlot *prev_rans_;
        rans::PlanWorkSlot rans_slot_{};
    };

    inline void count_lpc_search_macs(uint64_t m) noexcept {
        if (auto *w = active_enc_work_slot()) w->lpc_search_macs += m;
    }

    inline void count_lpc_cand(uint64_t macs) noexcept {
        if (auto *w = active_enc_work_slot()) {
            w->lpc_candidates += 1ULL;
            w->lpc_search_macs += macs;
        }
    }

    inline void count_parcor_polish_cand(uint64_t macs) noexcept {
        if (auto *w = active_enc_work_slot()) {
            w->parcor_polish_candidates += 1ULL;
            w->parcor_polish_macs += macs;
        }
    }

    inline void add_parcor_polish_macs(uint64_t m) noexcept {
        if (auto *w = active_enc_work_slot()) w->parcor_polish_macs += m;
    }

    inline void add_nlms_macs(uint64_t m) noexcept {
        if (auto *w = active_enc_work_slot()) w->nlms_macs += m;
    }

    inline void count_nlms_cand(uint64_t macs) noexcept {
        if (auto *w = active_enc_work_slot()) {
            w->nlms_candidates += 1ULL;
            w->nlms_macs += macs;
        }
    }

    inline void count_decorr_macs(uint64_t m) noexcept {
        if (auto *w = active_enc_work_slot()) w->decorr_macs += m;
    }

    struct RangeClamp {
        bool active = false;
        int64_t lo = -32768LL;
        int64_t hi = 32767LL;
    };

    // Exact 128-bit LPC prediction extraction: right-shifts `sum`, applies optional RangeClamp,
    // adds residual `res`, and checks the 2^42 safety limit with zero signed overflow UB.
    template <bool HasClamp>
    inline int64_t lpc_finish_sample_i128(int64_t res, const Int128 &sum, int rshift, const RangeClamp &clamp,
                                          const char *err_msg = "TAK-X dense LPC IIR overflow") {
        Int128 const pred128 = sum.shr(rshift);
        int64_t pred = 0;
        if constexpr (HasClamp) {
            pred = pred128.clamp_to_i64(clamp.lo, clamp.hi);
        } else {
            if (pred128.exceeds_abs_limit(kSampleSafetyLimit * 2LL)) {
                throw std::runtime_error(err_msg);
            }
            pred = pred128.to_i64();
        }
        int64_t const v = res + pred;
        if (exceeds_safety_limit(v, kSampleSafetyLimit)) throw std::runtime_error(err_msg);
        return v;
    }

    inline uint16_t read_u16_le(const uint8_t *p) noexcept {
        return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
    }

    inline int16_t read_i16_le(const uint8_t *p) noexcept {
        return static_cast<int16_t>(read_u16_le(p));
    }

    inline void push_i16_le(std::vector<uint8_t> &out, int16_t v) {
        rans::push_u16_le(out, static_cast<uint16_t>(v));
    }

    inline int req_signed_bits(int32_t v) noexcept {
        if (v == 0) return 0;
        if (v == -1) return 2;
        uint32_t const mag = static_cast<uint32_t>(v < 0 ? ~v : v);
        return std::max(2, static_cast<int>(std::bit_width(mag)) + 1);
    }

    // 3-Tier Companded PARCOR Reflection Coefficient Quantization & Levinson
    // =====================================================================
    // grid_mode 0: Compact grid (1/64 on m>=4, 1/2048 near +-1 on m<2; ~4 bits/tap).
    // grid_mode 1: Balanced grid (1/128..1/256 on m>=2, 1/4096 near +-1 on m<2).
    // grid_mode 2: Fine grid (Q11/Q10.4 on m>=2, 1/8192 near +-1 on m<2).
    // grid_mode 3: Compact high-order grid (1/32 on m>=4, ~3.2 bits/tap for 192..252 taps).
    inline int32_t parcor_code_limit(int m, uint8_t grid_mode) noexcept {
        if (grid_mode == 3u) {
            if (m < 2) return 511;
            if (m < 4) return 63;
            return 31;
        }
        if (grid_mode == 0u) {
            if (m < 2) return 511;
            if (m < 4) return 127;
            return 63;
        }
        if (grid_mode == 1u) {
            if (m < 2) return 1023;
            if (m < 8) return 255;
            return 127;
        }
        if (m < 2) return 2047;
        if (m < 32) return 2047;
        return 1365;
    }

    inline int32_t dequant_parcor_q15(int m, int32_t q, uint8_t grid_mode) noexcept {
        int32_t const a = (q < 0) ? -q : q;
        int32_t mag = 0;
        if (grid_mode == 3u) {
            if (m < 2) {
                int32_t const ac = std::min<int32_t>(a, 511);
                if (ac <= 256)
                    mag = ac * 96;
                else if (ac <= 384)
                    mag = 24576 + (ac - 256) * 48;
                else
                    mag = 30720 + (ac - 384) * 16;
            } else if (m < 4) {
                mag = std::min<int32_t>(a, 63) * 512;
            } else {
                mag = std::min<int32_t>(a, 31) * 1024;
            }
        } else if (grid_mode == 0u) {
            if (m < 2) {
                int32_t const ac = std::min<int32_t>(a, 511);
                if (ac <= 256)
                    mag = ac * 96;
                else if (ac <= 384)
                    mag = 24576 + (ac - 256) * 48;
                else
                    mag = 30720 + (ac - 384) * 16;
            } else if (m < 4) {
                mag = std::min<int32_t>(a, 127) * 256;
            } else {
                mag = std::min<int32_t>(a, 63) * 512;
            }
        } else if (grid_mode == 1u) {
            if (m < 2) {
                int32_t const ac = std::min<int32_t>(a, 1023);
                if (ac <= 512)
                    mag = ac * 48;
                else if (ac <= 768)
                    mag = 24576 + (ac - 512) * 24;
                else
                    mag = 30720 + (ac - 768) * 8;
            } else if (m < 8) {
                mag = std::min<int32_t>(a, 255) * 128;
            } else {
                mag = std::min<int32_t>(a, 127) * 256;
            }
        } else {
            if (m < 2) {
                int32_t const ac = std::min<int32_t>(a, 2047);
                if (ac <= 1024)
                    mag = ac * 24;
                else if (ac <= 1536)
                    mag = 24576 + (ac - 1024) * 12;
                else
                    mag = 30720 + (ac - 1536) * 4;
            } else if (m < 8) {
                int32_t const ac = std::min<int32_t>(a, 2047);
                if (ac <= 1536)
                    mag = ac * 18;
                else
                    mag = 27648 + (ac - 1536) * 10;
            } else if (m < 32) {
                mag = std::min<int32_t>(a, 2047) * 16;
            } else {
                mag = std::min<int32_t>(a, 1365) * 24;
            }
        }
        mag = std::min<int32_t>(mag, 32764);
        return (q < 0) ? -mag : mag;
    }

    inline int32_t quant_parcor_code(int m, double k, uint8_t grid_mode) noexcept {
        double const kc = std::clamp(k, -0.99985, 0.99985);
        double const target = std::abs(kc) * 32768.0;
        int32_t a = 0;
        if (grid_mode == 3u) {
            if (m < 2) {
                if (target <= 24576.0)
                    a = static_cast<int32_t>(std::llround(target / 96.0));
                else if (target <= 30720.0)
                    a = 256 + static_cast<int32_t>(std::llround((target - 24576.0) / 48.0));
                else
                    a = 384 + static_cast<int32_t>(std::llround((target - 30720.0) / 16.0));
                a = std::clamp<int32_t>(a, 0, 511);
            } else if (m < 4) {
                a = std::clamp<int32_t>(static_cast<int32_t>(std::llround(target / 512.0)), 0, 63);
            } else {
                a = std::clamp<int32_t>(static_cast<int32_t>(std::llround(target / 1024.0)), 0, 31);
            }
        } else if (grid_mode == 0u) {
            if (m < 2) {
                if (target <= 24576.0)
                    a = static_cast<int32_t>(std::llround(target / 96.0));
                else if (target <= 30720.0)
                    a = 256 + static_cast<int32_t>(std::llround((target - 24576.0) / 48.0));
                else
                    a = 384 + static_cast<int32_t>(std::llround((target - 30720.0) / 16.0));
                a = std::clamp<int32_t>(a, 0, 511);
            } else if (m < 4) {
                a = std::clamp<int32_t>(static_cast<int32_t>(std::llround(target / 256.0)), 0, 127);
            } else {
                a = std::clamp<int32_t>(static_cast<int32_t>(std::llround(target / 512.0)), 0, 63);
            }
        } else if (grid_mode == 1u) {
            if (m < 2) {
                if (target <= 24576.0)
                    a = static_cast<int32_t>(std::llround(target / 48.0));
                else if (target <= 30720.0)
                    a = 512 + static_cast<int32_t>(std::llround((target - 24576.0) / 24.0));
                else
                    a = 768 + static_cast<int32_t>(std::llround((target - 30720.0) / 8.0));
                a = std::clamp<int32_t>(a, 0, 1023);
            } else if (m < 8) {
                a = std::clamp<int32_t>(static_cast<int32_t>(std::llround(target / 128.0)), 0, 255);
            } else {
                a = std::clamp<int32_t>(static_cast<int32_t>(std::llround(target / 256.0)), 0, 127);
            }
        } else {
            if (m < 2) {
                if (target <= 24576.0)
                    a = static_cast<int32_t>(std::llround(target / 24.0));
                else if (target <= 30720.0)
                    a = 1024 + static_cast<int32_t>(std::llround((target - 24576.0) / 12.0));
                else
                    a = 1536 + static_cast<int32_t>(std::llround((target - 30720.0) / 4.0));
                a = std::clamp<int32_t>(a, 0, 2047);
            } else if (m < 8) {
                if (target <= 27648.0)
                    a = static_cast<int32_t>(std::llround(target / 18.0));
                else
                    a = 1536 + static_cast<int32_t>(std::llround((target - 27648.0) / 10.0));
                a = std::clamp<int32_t>(a, 0, 2047);
            } else if (m < 32) {
                a = std::clamp<int32_t>(static_cast<int32_t>(std::llround(target / 16.0)), 0, 2047);
            } else {
                a = std::clamp<int32_t>(static_cast<int32_t>(std::llround(target / 24.0)), 0, 1365);
            }
        }
        return (kc < 0.0) ? -a : a;
    }

    struct LpcChunk {
        int j0 = 0;
        int j1 = 0;
        bool wide64 = false; // true only if a single 16-tap block has sum_abs > 65500
    };

    struct LpcLaneChunk {
        int j0 = 0;
        int j1 = 0;
    };

    inline int build_lpc_i16_chunks(const int16_t *fpad, int p_pad, LpcChunk *chunks_out) noexcept {
        int nc = 0;
        int j = 0;
        while (j < p_pad) {
            int64_t bsum = 0;
            for (int t = 0; t < 16; ++t) bsum += std::abs(static_cast<int64_t>(fpad[j + t]));
            if (bsum > 65500LL) {
                chunks_out[nc++] = {j, j + 16, true};
                j += 16;
                continue;
            }
            int const j0 = j;
            int64_t csum = bsum;
            j += 16;
            while (j < p_pad) {
                int64_t nsum = 0;
                for (int t = 0; t < 16; ++t) nsum += std::abs(static_cast<int64_t>(fpad[j + t]));
                if (csum + nsum > 65500LL) break;
                csum += nsum;
                j += 16;
            }
            chunks_out[nc++] = {j0, j, false};
        }
        return nc;
    }

    inline int build_lpc_i16_lane_chunks(const int16_t *fpad, int p_pad, LpcLaneChunk *chunks_out) noexcept {
        int nc = 0;
        int j = 0;
        while (j < p_pad) {
            int const j0 = j;
            int64_t lane_acc[8]{};
            for (int l = 0; l < 8; ++l) {
                lane_acc[l] = std::abs(static_cast<int64_t>(fpad[j + 2 * l])) +
                              std::abs(static_cast<int64_t>(fpad[j + 2 * l + 1]));
            }
            j += 16;
            while (j < p_pad) {
                bool fits = true;
                int64_t pair_sum[8]{};
                for (int l = 0; l < 8; ++l) {
                    pair_sum[l] = std::abs(static_cast<int64_t>(fpad[j + 2 * l])) +
                                  std::abs(static_cast<int64_t>(fpad[j + 2 * l + 1]));
                    if (lane_acc[l] + pair_sum[l] > 65500LL) {
                        fits = false;
                        break;
                    }
                }
                if (!fits) break;
                for (int l = 0; l < 8; ++l) lane_acc[l] += pair_sum[l];
                j += 16;
            }
            chunks_out[nc++] = {j0, j};
        }
        return nc;
    }

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324) // structure was padded due to alignas(32) member
#endif
    struct ExpandedLpc {
        static constexpr int kMaxLpcOvf = 32;
        int order = 0;
        int qbits = 13; // 13 (Q13, TAK-X v2) or 15 (Q15, TAK-X v2.1 high-precision)
        bool fits_i16 = true;
        bool fits_c_split = true;
        uint16_t c_hi_blk_mask = 0u;
        int n_ovf = 0; // <= 32 taps with |c_rev32[j]| > 32767 split into c_rev16 + ovf_rem.
        int n_chunks = 0;
        int n_lane_chunks = 0;
        int n_clo_lane_chunks = 0;
        int64_t sum_abs = 0;
        int64_t max_abs = 0;
        int64_t sum_abs_c16 = 0;
        int64_t sum_abs_clo16 = 0;
        int64_t sum_abs_chi16 = 0;
        int64_t max_lane_sum_clo16 = 0;
        int64_t max_lane_sum_chi16 = 0;
        int64_t max_pos_neg_c16 = 0;
        alignas(32) std::array<int16_t, 256> c_rev16{};
        alignas(32) std::array<int16_t, 256> c_lo16{};
        alignas(32) std::array<int16_t, 256> c_hi16{};
        alignas(32) std::array<int32_t, kMaxLpcOrder> c_rev32{};
        std::array<LpcChunk, 16> chunks{};
        std::array<LpcLaneChunk, 16> lane_chunks{};
        std::array<LpcLaneChunk, 16> clo_lane_chunks{};
        std::array<int16_t, kMaxLpcOvf> ovf_idx{};
        std::array<int32_t, kMaxLpcOvf> ovf_rem{};
        // Progressive predictors for gi = 1 .. order-1 when pos == 0.
        // Stored only when need_progressive == true.
        std::vector<std::array<int32_t, kMaxLpcOrder>> prog_rev;
        int prog_len = 0; // Active progressive rows are [1 .. prog_len - 1]
        const std::array<int32_t, kMaxLpcOrder> *prog_rev_base = nullptr;
        int prog_rev_base_end = 0; // Rows [1 .. prog_rev_base_end] come from prog_rev_base when non-null
        inline const int32_t *prog_rev_row(int gi) const noexcept {
            return (gi <= prog_rev_base_end && prog_rev_base != nullptr) ? prog_rev_base[gi].data()
                                                                         : prog_rev[static_cast<size_t>(gi)].data();
        }
    };
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

    inline bool residual_exceeds_38(int64_t r) noexcept {
        return (static_cast<uint64_t>(r) + (1ULL << 38)) > (2ULL << 38);
    }

    inline void build_lpc_i16_split(ExpandedLpc &out, bool build_inv_chunks = false) noexcept {
        int const P = out.order;
        int const p_pad = (P + 15) & ~15;
        int n_ovf = 0;
        int64_t sum_abs_c16 = 0;
        int64_t sum_pos_c16 = 0;
        int64_t sum_neg_c16 = 0;
        bool ok_i16 = true;
        bool ok_c_split = true;
        uint16_t hi_mask = 0u;
        int64_t sum_abs_clo16 = 0;
        int64_t sum_abs_chi16 = 0;
        int64_t c16_lane[8]{};
        int64_t clo_lane[8]{};
        int64_t chi_lane[8]{};
        for (int j = 0; j < P; ++j) {
            int const lane = (j & 15) >> 1;
            int32_t const c32 = out.c_rev32[static_cast<size_t>(j)];
            int32_t c16 = 0;
            if (c32 >= -32767 && c32 <= 32767) {
                c16 = c32;
                out.c_rev16[static_cast<size_t>(j)] = static_cast<int16_t>(c16);
                out.c_lo16[static_cast<size_t>(j)] = static_cast<int16_t>(c16);
                out.c_hi16[static_cast<size_t>(j)] = 0;
                int64_t const ac = (c16 < 0) ? -static_cast<int64_t>(c16) : static_cast<int64_t>(c16);
                sum_abs_c16 += ac;
                sum_abs_clo16 += ac;
                c16_lane[lane] += ac;
                clo_lane[lane] += ac;
            } else {
                if (n_ovf < ExpandedLpc::kMaxLpcOvf) {
                    c16 = std::clamp<int32_t>(c32, -32767, 32767);
                    out.c_rev16[static_cast<size_t>(j)] = static_cast<int16_t>(c16);
                    sum_abs_c16 += 32767LL;
                    c16_lane[lane] += 32767LL;
                    out.ovf_idx[static_cast<size_t>(n_ovf)] = static_cast<int16_t>(j);
                    out.ovf_rem[static_cast<size_t>(n_ovf)] = c32 - c16;
                    ++n_ovf;
                } else {
                    ok_i16 = false;
                }
                if (c32 >= -1073709055 && c32 <= 1073709055) {
                    int32_t const cl = static_cast<int32_t>(((static_cast<uint32_t>(c32) + 16384u) & 32767u)) - 16384;
                    int32_t const ch = (c32 - cl) >> 15;
                    out.c_lo16[static_cast<size_t>(j)] = static_cast<int16_t>(cl);
                    out.c_hi16[static_cast<size_t>(j)] = static_cast<int16_t>(ch);
                    hi_mask |= static_cast<uint16_t>(1u << (j >> 4));
                    int64_t const acl = (cl < 0) ? -static_cast<int64_t>(cl) : static_cast<int64_t>(cl);
                    int64_t const ach = (ch < 0) ? -static_cast<int64_t>(ch) : static_cast<int64_t>(ch);
                    sum_abs_clo16 += acl;
                    sum_abs_chi16 += ach;
                    clo_lane[lane] += acl;
                    chi_lane[lane] += ach;
                } else {
                    ok_c_split = false;
                }
            }
            if (c16 > 0)
                sum_pos_c16 += static_cast<int64_t>(c16);
            else if (c16 < 0)
                sum_neg_c16 -= static_cast<int64_t>(c16);
        }
        for (int j = P; j < p_pad; ++j) {
            out.c_rev16[static_cast<size_t>(j)] = 0;
            out.c_lo16[static_cast<size_t>(j)] = 0;
            out.c_hi16[static_cast<size_t>(j)] = 0;
        }
        int64_t max_c16_l = 0;
        int64_t max_clo_l = 0;
        int64_t max_chi_l = 0;
        for (int l = 0; l < 8; ++l) {
            if (c16_lane[l] > max_c16_l) max_c16_l = c16_lane[l];
            if (clo_lane[l] > max_clo_l) max_clo_l = clo_lane[l];
            if (chi_lane[l] > max_chi_l) max_chi_l = chi_lane[l];
        }
        out.fits_i16 = ok_i16;
        out.fits_c_split = ok_c_split;
        out.c_hi_blk_mask = ok_c_split ? hi_mask : uint16_t{0u};
        out.n_ovf = ok_i16 ? n_ovf : 0;
        out.sum_abs_c16 = ok_i16 ? sum_abs_c16 : 0;
        out.sum_abs_clo16 = ok_c_split ? sum_abs_clo16 : 0;
        out.sum_abs_chi16 = ok_c_split ? sum_abs_chi16 : 0;
        out.max_lane_sum_clo16 = ok_c_split ? max_clo_l : 0;
        out.max_lane_sum_chi16 = ok_c_split ? max_chi_l : 0;
        out.max_pos_neg_c16 = ok_i16 ? std::max(sum_pos_c16, sum_neg_c16) : 0;
        if (ok_i16 && P > 0) {
            out.n_chunks = build_inv_chunks ? build_lpc_i16_chunks(out.c_rev16.data(), p_pad, out.chunks.data()) : 0;
            if (max_c16_l <= 65500LL) {
                out.n_lane_chunks = 1;
                out.lane_chunks[0] = {0, p_pad};
            } else {
                out.n_lane_chunks = build_lpc_i16_lane_chunks(out.c_rev16.data(), p_pad, out.lane_chunks.data());
            }
        } else {
            out.n_chunks = 0;
            out.n_lane_chunks = 0;
        }
        if (ok_c_split && P > 0) {
            if (hi_mask == 0u && ok_i16) {
                out.n_clo_lane_chunks = out.n_lane_chunks;
                std::copy_n(out.lane_chunks.data(), static_cast<size_t>(out.n_lane_chunks), out.clo_lane_chunks.data());
            } else if (max_clo_l <= 65500LL) {
                out.n_clo_lane_chunks = 1;
                out.clo_lane_chunks[0] = {0, p_pad};
            } else {
                out.n_clo_lane_chunks = build_lpc_i16_lane_chunks(out.c_lo16.data(), p_pad, out.clo_lane_chunks.data());
            }
        } else {
            out.n_clo_lane_chunks = 0;
        }
    }

    // Packs direct Q15 LPC taps c[0..P-1] (in lag order 1..P) in 4-tap bit-width groups (0 = 4 zero taps).

    inline int64_t lpc_round_bias(int qbits, int dshift) noexcept {
        // Preserve exact 4096LL for legacy Q13 TAK-X v2 streams; unbiased rounding for Q15 v2.1.
        return (qbits == 13) ? 4096LL : (1LL << (qbits - dshift - 1));
    }

    // Fast register-only inverse LPC for tiny orders P = 1..4 (zero store-forwarding stalls).
    template <bool HasClamp>
    inline void lpc_inv_small_ord(int64_t *__restrict full_dst, int start_gi, int end_gi, const int32_t *__restrict cr,
                                  int P, int qbits, int dshift, const RangeClamp &clamp) {
        int const rshift = qbits - dshift;
        int64_t const bias = lpc_round_bias(qbits, dshift);
        auto apply_pred = [&](int64_t raw_pred) noexcept -> int64_t {
            if constexpr (HasClamp) return std::clamp(raw_pred, clamp.lo, clamp.hi);
            return raw_pred;
        };
        constexpr int64_t kFastHistMax = (1LL << 31) - 1LL;
        auto finish_wide = [&](int64_t res, const Int128 &sum) -> int64_t {
            return lpc_finish_sample_i128<HasClamp>(res, sum, rshift, clamp);
        };
        if (P == 1) {
            int64_t const c0 = cr[0];
            int64_t h0 = full_dst[start_gi - 1] >> dshift;
            for (int gi = start_gi; gi < end_gi; ++gi) {
                int64_t v = 0;
                if (!exceeds_safety_limit(h0, kFastHistMax)) [[likely]] {
                    v = full_dst[gi] + apply_pred((bias + c0 * h0) >> rshift);
                    if (exceeds_safety_limit(v, kSampleSafetyLimit)) {
                        throw std::runtime_error("TAK-X dense LPC IIR overflow");
                    }
                } else {
                    Int128 sum(bias);
                    sum.add_mul(c0, h0);
                    v = finish_wide(full_dst[gi], sum);
                }
                full_dst[gi] = v;
                h0 = v >> dshift;
            }
            return;
        }
        if (P == 2) {
            int64_t const c0 = cr[0], c1 = cr[1];
            int64_t h0 = full_dst[start_gi - 2] >> dshift;
            int64_t h1 = full_dst[start_gi - 1] >> dshift;
            for (int gi = start_gi; gi < end_gi; ++gi) {
                int64_t v = 0;
                if (!exceeds_safety_limit(h0, kFastHistMax) && !exceeds_safety_limit(h1, kFastHistMax)) [[likely]] {
                    v = full_dst[gi] + apply_pred(((bias + c0 * h0) + c1 * h1) >> rshift);
                    if (exceeds_safety_limit(v, kSampleSafetyLimit)) {
                        throw std::runtime_error("TAK-X dense LPC IIR overflow");
                    }
                } else {
                    Int128 sum(bias);
                    sum.add_mul(c0, h0);
                    sum.add_mul(c1, h1);
                    v = finish_wide(full_dst[gi], sum);
                }
                full_dst[gi] = v;
                h0 = h1;
                h1 = v >> dshift;
            }
            return;
        }
        if (P == 3) {
            int64_t const c0 = cr[0], c1 = cr[1], c2 = cr[2];
            int64_t h0 = full_dst[start_gi - 3] >> dshift;
            int64_t h1 = full_dst[start_gi - 2] >> dshift;
            int64_t h2 = full_dst[start_gi - 1] >> dshift;
            for (int gi = start_gi; gi < end_gi; ++gi) {
                int64_t v = 0;
                if (!exceeds_safety_limit(h0, kFastHistMax) && !exceeds_safety_limit(h1, kFastHistMax) &&
                    !exceeds_safety_limit(h2, kFastHistMax)) [[likely]] {
                    v = full_dst[gi] + apply_pred(((bias + c0 * h0 + c1 * h1) + c2 * h2) >> rshift);
                    if (exceeds_safety_limit(v, kSampleSafetyLimit)) {
                        throw std::runtime_error("TAK-X dense LPC IIR overflow");
                    }
                } else {
                    Int128 sum(bias);
                    sum.add_mul(c0, h0);
                    sum.add_mul(c1, h1);
                    sum.add_mul(c2, h2);
                    v = finish_wide(full_dst[gi], sum);
                }
                full_dst[gi] = v;
                h0 = h1;
                h1 = h2;
                h2 = v >> dshift;
            }
            return;
        }
        // P == 4
        int64_t const c0 = cr[0], c1 = cr[1], c2 = cr[2], c3 = cr[3];
        int64_t h0 = full_dst[start_gi - 4] >> dshift;
        int64_t h1 = full_dst[start_gi - 3] >> dshift;
        int64_t h2 = full_dst[start_gi - 2] >> dshift;
        int64_t h3 = full_dst[start_gi - 1] >> dshift;
        for (int gi = start_gi; gi < end_gi; ++gi) {
            int64_t v = 0;
            if (!exceeds_safety_limit(h0, kFastHistMax) && !exceeds_safety_limit(h1, kFastHistMax) &&
                !exceeds_safety_limit(h2, kFastHistMax) && !exceeds_safety_limit(h3, kFastHistMax)) [[likely]] {
                v = full_dst[gi] + apply_pred(((bias + c0 * h0 + c1 * h1 + c2 * h2) + c3 * h3) >> rshift);
                if (exceeds_safety_limit(v, kSampleSafetyLimit)) {
                    throw std::runtime_error("TAK-X dense LPC IIR overflow");
                }
            } else {
                Int128 sum(bias);
                sum.add_mul(c0, h0);
                sum.add_mul(c1, h1);
                sum.add_mul(c2, h2);
                sum.add_mul(c3, h3);
                v = finish_wide(full_dst[gi], sum);
            }
            full_dst[gi] = v;
            h0 = h1;
            h1 = h2;
            h2 = h3;
            h3 = v >> dshift;
        }
    }

#if TAK_X86_SIMD
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    inline int64_t extract_lo_i64_avx2(__m128i v) noexcept {
#if defined(__x86_64__) || defined(_M_X64)
        return _mm_cvtsi128_si64(v);
#else
        alignas(16) int64_t a[2];
        _mm_store_si128(reinterpret_cast<__m128i *>(a), v);
        return a[0];
#endif
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    inline int64_t hsum256_i64_avx2(__m256i v) noexcept {
        __m128i const s128 = _mm_add_epi64(_mm256_castsi256_si128(v), _mm256_extracti128_si256(v, 1));
        alignas(16) int64_t a[2];
        _mm_store_si128(reinterpret_cast<__m128i *>(a), s128);
        return a[0] + a[1];
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    inline int64_t hsum_madd_i64_avx2(__m256i m) noexcept {
        __m256i const lo = _mm256_cvtepi32_epi64(_mm256_castsi256_si128(m));
        __m256i const hi = _mm256_cvtepi32_epi64(_mm256_extracti128_si256(m, 1));
        __m256i const s256 = _mm256_add_epi64(lo, hi);
        __m128i const s128 = _mm_add_epi64(_mm256_castsi256_si128(s256), _mm256_extracti128_si256(s256, 1));
        __m128i const s64 = _mm_add_epi64(s128, _mm_unpackhi_epi64(s128, s128));
#if defined(__x86_64__) || defined(_M_X64)
        return _mm_cvtsi128_si64(s64);
#else
        alignas(16) int64_t a[2];
        _mm_store_si128(reinterpret_cast<__m128i *>(a), s64);
        return a[0];
#endif
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    inline void hsum4_madd_i64_regs_avx2(__m256i a0, __m256i a1, __m256i a2, __m256i a3, int64_t &p0, int64_t &p1,
                                         int64_t &p2, int64_t &p3) noexcept {
        __m256i const s0 = _mm256_add_epi64(_mm256_cvtepi32_epi64(_mm256_castsi256_si128(a0)),
                                            _mm256_cvtepi32_epi64(_mm256_extracti128_si256(a0, 1)));
        __m256i const s1 = _mm256_add_epi64(_mm256_cvtepi32_epi64(_mm256_castsi256_si128(a1)),
                                            _mm256_cvtepi32_epi64(_mm256_extracti128_si256(a1, 1)));
        __m256i const s2 = _mm256_add_epi64(_mm256_cvtepi32_epi64(_mm256_castsi256_si128(a2)),
                                            _mm256_cvtepi32_epi64(_mm256_extracti128_si256(a2, 1)));
        __m256i const s3 = _mm256_add_epi64(_mm256_cvtepi32_epi64(_mm256_castsi256_si128(a3)),
                                            _mm256_cvtepi32_epi64(_mm256_extracti128_si256(a3, 1)));
        __m256i const u01 = _mm256_add_epi64(_mm256_unpacklo_epi64(s0, s1), _mm256_unpackhi_epi64(s0, s1));
        __m256i const u23 = _mm256_add_epi64(_mm256_unpacklo_epi64(s2, s3), _mm256_unpackhi_epi64(s2, s3));
        __m128i const r01 = _mm_add_epi64(_mm256_castsi256_si128(u01), _mm256_extracti128_si256(u01, 1));
        __m128i const r23 = _mm_add_epi64(_mm256_castsi256_si128(u23), _mm256_extracti128_si256(u23, 1));
#if defined(__x86_64__) || defined(_M_X64)
        p0 += _mm_cvtsi128_si64(r01);
        p1 += _mm_extract_epi64(r01, 1);
        p2 += _mm_cvtsi128_si64(r23);
        p3 += _mm_extract_epi64(r23, 1);
#else
        alignas(16) int64_t a[2];
        alignas(16) int64_t b[2];
        _mm_store_si128(reinterpret_cast<__m128i *>(a), r01);
        _mm_store_si128(reinterpret_cast<__m128i *>(b), r23);
        p0 += a[0];
        p1 += a[1];
        p2 += b[0];
        p3 += b[1];
#endif
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    inline void hsum4_madd_i64_add_avx2(__m256i a0, __m256i a1, __m256i a2, __m256i a3,
                                        int64_t *__restrict dst) noexcept {
        hsum4_madd_i64_regs_avx2(a0, a1, a2, a3, dst[0], dst[1], dst[2], dst[3]);
    }
#endif

    struct PitchParams {
        bool active = false;
        uint16_t lag = 0;
        std::array<int16_t, 3> taps{0, 0, 0};
    };

    struct SparseParams {
        std::vector<uint16_t> lags;
        std::vector<int16_t> taps;
    };

    struct HuberNlmsStage {
        uint8_t tap_code = 2u;      // 0..7 -> {16, 32, 64, 128, 256, 512, 32_cross, 64_cross}
        uint8_t mu_code = 3u;       // 0..7 -> kHuberMu
        uint8_t batch_code = 1u;    // 0 -> B=4, 1 -> B=8
        bool leak = false;          // w -= (w >> 10) per block
        int8_t shift_s = 0;         // -8 .. +24
        uint8_t huber_code = 4u;    // 0 = off, 1..15 -> (6 + 2*(code-1)) / 4 * err_ema
        uint8_t init_reg_code = 4u; // 0..15 -> reg_eps = 16ULL << code
    };

    inline constexpr int kHuberTaps[8] = {16, 32, 64, 128, 256, 512, 32, 64};
    inline constexpr bool kHuberIsCross[8] = {false, false, false, false, false, false, true, true};
    inline constexpr int64_t kHuberMu[8] = {16, 28, 48, 80, 128, 192, 288, 416};
    // Exact Q15 reciprocal LUT: round(524288.0 / (16.5 + idx)) for idx in 0..15.
    inline constexpr uint16_t kRecipQ15[16] = {31775, 29959, 28340, 26887, 25575, 24385, 23302, 22310,
                                               21400, 20560, 19784, 19065, 18396, 17772, 17190, 16644};

    inline int16_t scale_reg16_bi(int64_t v, int shift_s) noexcept {
        int64_t sv = 0;
        if (shift_s >= 0) {
            sv = v >> shift_s;
        } else {
            int const lsh = -shift_s; // 1..8
            int64_t const vc = std::clamp<int64_t>(v, -(1LL << 30), (1LL << 30));
            sv = static_cast<int64_t>(static_cast<uint64_t>(vc) << lsh);
        }
        return static_cast<int16_t>(std::clamp<int64_t>(sv, -16383LL, 16383LL));
    }

    inline int64_t scale_pred_q15_bi(int64_t dot_q15, int shift_s) noexcept {
        if (shift_s >= 15) {
            int const lsh = shift_s - 15; // 0..9
            int64_t const dc = std::clamp<int64_t>(dot_q15, -(1LL << 38), (1LL << 38));
            return static_cast<int64_t>(static_cast<uint64_t>(dc) << lsh);
        }
        int const rsh = 15 - shift_s; // 1..23
        return (dot_q15 + (1LL << (rsh - 1))) >> rsh;
    }

    inline int64_t scale_err_bi(int64_t r_val, int shift_s) noexcept {
        if (shift_s >= 0) {
            return std::clamp<int64_t>(r_val >> shift_s, -65535LL, 65535LL);
        }
        int const lsh = -shift_s; // 1..8
        int64_t const rc = std::clamp<int64_t>(r_val, -65535LL, 65535LL);
        return std::clamp<int64_t>(static_cast<int64_t>(static_cast<uint64_t>(rc) << lsh), -65535LL, 65535LL);
    }

    inline int huber_stage_block_size(const HuberNlmsStage &st) noexcept {
        // T=16 with batch_code=0 uses zero-lag sample-by-sample B=1 (single YMM register);
        // all other stages use B=4 (batch_code=0) or B=8 (batch_code=1).
        if ((st.tap_code & 7u) == 0u && st.batch_code == 0u) return 1;
        return (st.batch_code == 0u) ? 4 : 8;
    }

    inline void serialize_huber_stage(const HuberNlmsStage &st, std::vector<uint8_t> &out) {
        uint8_t const b0 = static_cast<uint8_t>((st.tap_code & 0x07u) | ((st.mu_code & 0x07u) << 3) |
                                                ((st.batch_code & 0x01u) << 6) | (st.leak ? 0x80u : 0u));
        uint8_t const b1 = static_cast<uint8_t>(st.shift_s);
        uint8_t const b2 = static_cast<uint8_t>((st.huber_code & 0x0Fu) | ((st.init_reg_code & 0x0Fu) << 4));
        out.push_back(b0);
        out.push_back(b1);
        out.push_back(b2);
    }

    inline HuberNlmsStage parse_huber_stage(const uint8_t *p) {
        HuberNlmsStage st;
        uint8_t const b0 = p[0];
        st.tap_code = b0 & 0x07u;
        st.mu_code = (b0 >> 3) & 0x07u;
        st.batch_code = (b0 >> 6) & 0x01u;
        st.leak = (b0 & 0x80u) != 0u;
        st.shift_s = static_cast<int8_t>(p[1]);
        if (st.shift_s < -8 || st.shift_s > 24) {
            throw std::runtime_error("TAK-X invalid Huber-NLMS shift");
        }
        uint8_t const b2 = p[2];
        st.huber_code = b2 & 0x0Fu;
        st.init_reg_code = (b2 >> 4) & 0x0Fu;
        return st;
    }

    inline int8_t choose_huber_shift_s(const int64_t *sig, int len, const int64_t *par = nullptr) noexcept {
        double sum_abs = 0.0;
        int64_t peak = 0;
        int const step = (len > 4096) ? 2 : 1;
        int cnt = 0;
        for (int i = 0; i < len; i += step) {
            int64_t a = std::abs(sig[i]);
            if (par != nullptr) a = std::max(a, std::abs(par[i]));
            sum_abs += static_cast<double>(a);
            peak = std::max(peak, a);
            ++cnt;
        }
        double const ma = sum_abs / static_cast<double>(std::max(1, cnt));
        double const target = std::max(ma * 8.0, static_cast<double>(peak) * 0.25);
        if (target <= 1.0) return -6;
        int const sh = std::clamp(takx::det::ceil_log2_pos(target) - 12, -8, 24);
        return static_cast<int8_t>(sh);
    }

    struct SubframeModel {
        std::vector<uint8_t> hdr_bytes;
        double est_rd_bits = 0.0;
        int total_taps = 0;
        bool used_pitch = false;
        bool used_sparse = false;
    };

    struct DecodedSubframeParams {
        uint8_t grid_mode = 0u;
        int dshift = 0;
        bool has_ltp = false;
        bool has_sparse = false;
        ExpandedLpc lpc;
        uint16_t pitch_lag = 0;
        std::array<int64_t, 3> pitch_taps{};
        int k_sparse = 0;
        std::array<uint16_t, kMaxSparseTaps> sp_lags{};
        std::array<int64_t, kMaxSparseTaps> sp_taps{};
    };

    struct DecorrEdge {
        uint8_t parent = 0;
        uint8_t child = 0;
        int8_t delay = 0;
        uint8_t n_taps = 0; // 0 = direct diff, or 1, 3, 5, 9, 15
        std::array<int16_t, kMaxDecorrTaps> taps{};
    };

    struct WhitenedPair {
        int hp = 0;
        std::vector<double> pw;
        std::vector<double> cw;
        mutable int cached_max_delay = -1;
        mutable std::vector<double> delay_scores;
    };

    // --- takx_lpc.cpp ---
    uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len) noexcept;
    void pack_parcor_codes(const std::vector<int32_t> &q, uint8_t grid_mode, std::vector<uint8_t> &out);
    size_t unpack_parcor_codes(std::span<const uint8_t> data, size_t off, uint8_t grid_mode,
                               std::vector<int32_t> &q_out);
    int estimate_parcor_pack_bits(const std::vector<int32_t> &q, uint8_t grid_mode) noexcept;
    void pack_direct_lpc_q15(const std::vector<int32_t> &c_lag, std::vector<uint8_t> &out);
    size_t unpack_direct_lpc_q15(std::span<const uint8_t> data, size_t off, std::vector<int32_t> &c_lag_out);
    int estimate_direct_lpc_pack_bits(const std::vector<int32_t> &c_lag) noexcept;
    void expand_direct_lpc_q15(const std::vector<int32_t> &c_lag, ExpandedLpc &out);
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324) // structure was padded due to alignas(32) member
#endif
    struct LevinsonState {
        alignas(32) std::array<int64_t, kMaxLpcOrder> a{};
        int64_t max_bound = 0;
        int stage = 0;
    };
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
    bool advance_levinson_state(const int32_t *q, int target_stage, uint8_t grid_mode, LevinsonState &st) noexcept;
    bool try_expand_parcor_levinson_with_prefix(const std::vector<int32_t> &q, uint8_t grid_mode, bool need_progressive,
                                                ExpandedLpc &out, int qbits, const LevinsonState *prefix);
    bool try_expand_parcor_levinson(const std::vector<int32_t> &q, uint8_t grid_mode, bool need_progressive,
                                    ExpandedLpc &out, int qbits = 13);
    void expand_parcor_levinson(const std::vector<int32_t> &q, uint8_t grid_mode, bool need_progressive,
                                ExpandedLpc &out, int qbits = 13);
#if TAK_X86_SIMD
    template <bool HasClamp>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    bool lpc_inv_i16_avx2(int64_t *__restrict full_dst, int start_gi, int end_gi, const ExpandedLpc &lpc, int qbits,
                          int dshift, const RangeClamp &clamp);
    template <bool HasClamp>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    bool lpc_inv_i32_avx2(int64_t *__restrict full_dst, int start_gi, int end_gi, const ExpandedLpc &lpc, int qbits,
                          int dshift, const RangeClamp &clamp);
#endif
#if TAK_ARM_NEON
    template <bool HasClamp>
    bool lpc_inv_i16_neon(int64_t *__restrict full_dst, int start_gi, int end_gi, const ExpandedLpc &lpc, int qbits,
                          int dshift, const RangeClamp &clamp);
    template <bool HasClamp>
    bool lpc_inv_i32_neon(int64_t *__restrict full_dst, int start_gi, int end_gi, const ExpandedLpc &lpc, int qbits,
                          int dshift, const RangeClamp &clamp);
#endif
    struct PreparedLpcInput {
        int base = 0;
        int end = 0;
        int dshift = 0;
        int64_t max_ab = 0;
        int32_t max_hi = 0;
        int split_shift = 15;
        bool has_i16 = false;
        bool has_split15 = false;
        bool has_split12 = false;
        std::vector<int32_t> x32;
        std::vector<int16_t> x16;
        std::vector<int16_t> x16_hi;
        std::vector<int16_t> x16_lo;
    };
    void fill_prepared_lpc_input(const int64_t *full_x, int base, int end, int dshift, PreparedLpcInput &out);
    PreparedLpcInput prepare_lpc_input(const int64_t *full_x, int base, int end, int dshift);
    bool apply_expanded_lpc_fwd_at(const int64_t *full_x, int pos, int sf_len, const ExpandedLpc &lpc, int dshift,
                                   const RangeClamp &clamp, int64_t *e1_out, const PreparedLpcInput *prep = nullptr);

    struct LpcProbeLayout {
        static constexpr int kMaxBlocks = 16;
        int n_blocks = 0;
        int block_len = 0;
        int total_samples = 0;
        double scale = 1.0;
        std::array<int, kMaxBlocks> offsets{};
    };

    inline LpcProbeLayout make_lpc_probe_layout(int sf_len, int max_blocks = 16, bool allow_2k = false) noexcept {
        LpcProbeLayout lay{};
        if (allow_2k && sf_len >= 2048 && sf_len < 4096) {
            int const nb = 4;
            int const bl = 128;
            lay.n_blocks = nb;
            lay.block_len = bl;
            lay.total_samples = nb * bl;
            lay.scale = static_cast<double>(sf_len) / static_cast<double>(lay.total_samples);
            int const span = sf_len - bl;
            for (int b = 0; b < nb; ++b) {
                lay.offsets[static_cast<size_t>(b)] = (b * span) / (nb - 1);
            }
            return lay;
        }
        if (sf_len < 4096) return lay;
        int const nb = std::min(max_blocks, (sf_len >= 24576) ? 16 : 8);
        int const bl = std::clamp(((sf_len / (nb * 4)) / 64) * 64, 128, 256);
        if (nb * bl * 2 > sf_len) return lay;
        lay.n_blocks = nb;
        lay.block_len = bl;
        lay.total_samples = nb * bl;
        lay.scale = static_cast<double>(sf_len) / static_cast<double>(lay.total_samples);
        int const span = sf_len - bl;
        for (int b = 0; b < nb; ++b) {
            lay.offsets[static_cast<size_t>(b)] = (b * span) / (nb - 1);
        }
        return lay;
    }

    inline void extract_probe_from_full(const int64_t *full_e1, const LpcProbeLayout &lay,
                                        int64_t *probe_out) noexcept {
        for (int b = 0; b < lay.n_blocks; ++b) {
            std::ptrdiff_t const dst_off = static_cast<std::ptrdiff_t>(b) * static_cast<std::ptrdiff_t>(lay.block_len);
            std::memcpy(probe_out + dst_off, full_e1 + lay.offsets[static_cast<size_t>(b)],
                        static_cast<size_t>(lay.block_len) * sizeof(int64_t));
        }
    }

    bool apply_expanded_lpc_fwd_probe(const int64_t *full_x, int pos, const LpcProbeLayout &lay, const ExpandedLpc &lpc,
                                      int dshift, const RangeClamp &clamp, int64_t *probe_out,
                                      const PreparedLpcInput *prep = nullptr);
    bool eval_expanded_lpc_fwd_probe_bits(const int64_t *full_x, int pos, const LpcProbeLayout &lay,
                                          const ExpandedLpc &lpc, int dshift, const RangeClamp &clamp,
                                          const PreparedLpcInput *prep, double &bits_out);
    void eval_expanded_lpc_fwd_probe_bits_pair(const int64_t *full_x, int pos, const LpcProbeLayout &lay,
                                               const ExpandedLpc &lpc_a, const ExpandedLpc &lpc_b, int dshift,
                                               const RangeClamp &clamp, const PreparedLpcInput *prep, bool &ok_a_out,
                                               double &bits_a_out, bool &ok_b_out, double &bits_b_out);
    bool eval_expanded_lpc_fwd_full_bits(const int64_t *full_x, int pos, int sf_len, const ExpandedLpc &lpc, int dshift,
                                         const RangeClamp &clamp, const PreparedLpcInput *prep, double &bits_out);
    void eval_expanded_lpc_fwd_full_bits_pair(const int64_t *full_x, int pos, int sf_len, const ExpandedLpc &lpc_a,
                                              const ExpandedLpc &lpc_b, int dshift, const RangeClamp &clamp,
                                              const PreparedLpcInput *prep, bool &ok_a, double &bits_a_out, bool &ok_b,
                                              double &bits_b_out);
    void compute_closed_loop_burg(const int64_t *x, int len, int max_order, uint8_t grid_mode, const double *weights,
                                  std::vector<int32_t> &q_out, std::vector<double> *E_by_order_out,
                                  std::vector<double> *guide_err_out = nullptr);
    void compute_closed_loop_burg(const int64_t *x, int len, int max_order, uint8_t grid_mode, const double *weights,
                                  std::vector<int32_t> &q_out, std::vector<double> &E_by_order,
                                  std::vector<double> *guide_err_out = nullptr);
    void compute_closed_loop_burg_multi(const int64_t *x, int len, int max_order, uint8_t drive_grid,
                                        std::span<const uint8_t> out_grids, const double *weights,
                                        std::vector<std::vector<int32_t>> &qs_out, std::vector<double> *E_by_order_out,
                                        std::vector<double> *guide_err_out = nullptr);
    void compute_closed_loop_burg_multi(const int64_t *x, int len, int max_order, uint8_t drive_grid,
                                        std::span<const uint8_t> out_grids, const double *weights,
                                        std::vector<std::vector<int32_t>> &qs_out, std::vector<double> &E_by_order,
                                        std::vector<double> *guide_err_out = nullptr);
    void compute_autocorr_fft(const double *x, int len, int max_lag, double *r_out);
    void compute_windowed_parcor(const int64_t *x, int len, int max_order, int win_mode, uint8_t grid_mode,
                                 std::vector<int32_t> &q_out);
    void compute_windowed_parcor_multi(const int64_t *x, int len, int max_order, int win_mode,
                                       std::span<const uint8_t> grids, std::vector<std::vector<int32_t>> &qs_out,
                                       std::vector<double> *E_by_order_out = nullptr);
    bool solve_linear_system(std::vector<double> A, std::vector<double> b, int n, std::vector<double> &x);
    bool cholesky_solve_spd(const std::vector<double> &A, const std::vector<double> &b, int n, std::vector<double> &x);
    bool direct_to_parcor(const std::vector<double> &c_lag, std::vector<double> &k_out);
    bool compute_cov_irls_lpc(const int64_t *x, int len, int P, int irls_iters, std::vector<double> &c_lag_out,
                              std::vector<double> *c_lag_pass1_out = nullptr);
    double irls_eval_err_f64(const double *x_base, const double *y_base, double y_scale, int n_rows, int step, int P,
                             const double *a_rev, double *err_out, int &cnt_out) noexcept;
    void irls_accum_gram_f64(const double *x_base, const double *y_base, double y_scale, const double *err, int n_rows,
                             int step, int P, double eps, double *Gw, double *rw) noexcept;
    void polish_parcor_codes(const int64_t *full_x, int pos, int sf_len, std::vector<int32_t> &q, uint8_t grid_mode,
                             int qbits, int dshift, const RangeClamp &clamp, int max_polish_taps, int passes,
                             bool use_ggd_cost, std::vector<int64_t> &best_e1, double &best_rd, double tap_weight,
                             const PreparedLpcInput *prep = nullptr, bool defer_initial_e1 = false);

    // --- takx_nlms.cpp ---
    bool fit_ltp_pitch(const std::vector<int64_t> &e1, int preset, PitchParams &out_p, std::vector<int64_t> &e2,
                       std::vector<double> *autocorr_out = nullptr);
    bool fit_sparse_lpc(const std::vector<int64_t> &e2, int min_lag, int max_k, const PitchParams &ltp,
                        SparseParams &out_s, std::vector<int64_t> &e3,
                        const std::vector<double> *precomp_autocorr = nullptr);
    // Legacy 64-tap NLMS decoder (decode-only in takx_core; encoder emits v2.1 Cascaded Huber-NLMS).
    void run_nlms_decode(const int64_t *in_sig, int64_t *out_sig, int len, uint8_t mode, int nlms_shift,
                         const int64_t *parent_e = nullptr);
    struct HuberNlmsState {
        alignas(32) int16_t w[512]{};
        uint64_t E = 0ULL;
        uint64_t err_ema = 256ULL;
        int pos = 0;
    };

    void prepare_huber_nlms_reg(const int64_t *src_sig, int len, int T, bool is_cross, int shift_s,
                                std::vector<int16_t> &reg_out, uint64_t &init_E_out);
    // Precondition: reg entries produced by prepare_huber_nlms_reg satisfy |reg[j]| <= 16383.
    void run_huber_nlms_encode_range(const int64_t *in_sig, const int16_t *reg, int64_t *out_sig, int start_i,
                                     int end_i, int total_len, const HuberNlmsStage &st, HuberNlmsState &state);
    void run_huber_nlms(bool is_encode, const int64_t *in_sig, int64_t *out_sig, int len, const HuberNlmsStage &st,
                        const int64_t *parent_e);

    // --- takx_subframe.cpp ---
    // `short_search` is the search that the presets from 1 upwards use for most frames: see FrameQueue.
    SubframeModel fit_subframe_model(const int64_t *full_x, int pos, int len, const TakxConfig &cfg,
                                     const RangeClamp &clamp, int64_t *res_out, bool fast_screen = false,
                                     int max_order_override = 0, bool short_search = false);
    size_t parse_subframe_params(std::span<const uint8_t> data, size_t off, int pos, int len, DecodedSubframeParams &p);
    void invert_subframe_predictor(int64_t *full_dst, int pos, int len, const DecodedSubframeParams &p,
                                   const RangeClamp &clamp);
    std::vector<std::vector<int>> dp_choose_subframe_candidates(const int64_t *x, int n_samples, int max_sf,
                                                                bool fast_mode = false);
    double quick_channel_cost(const int64_t *x, int len);

    // --- takx_predictor.cpp ---
    // encode_int_frame() of the public header, with the choice between the full search and the short one.
    std::vector<uint8_t> search_int_frame(const std::vector<std::vector<int64_t>> &planar, int n_samples,
                                          const TakxConfig &cfg, bool short_search, FrameStats *stats_out);

    // --- takx_encode_fast.cpp: preset 0 ---
    constexpr int kFastFitMaxOrder = 16;
    struct FastFit {
        std::array<int32_t, static_cast<size_t>(kFastFitMaxOrder)> q{}; // PARCOR codes of grid 0
        int order = 0;
        double bits = 0.0;       // estimate for the prediction error and the codes
        double mean_error = 0.0; // smallest mean squared prediction error over all orders
    };
    FastFit fit_fast_parcor(const int64_t *x, int len, int max_order);
    double fast_channel_cost(const int64_t *x, int len);
    inline double channel_cost(const int64_t *x, int len, bool fast) {
        return fast ? fast_channel_cost(x, len) : quick_channel_cost(x, len);
    }
    // A frame of 16- or 24-bit stereo. Empty when it is left to encode_int_frame(): short, silent, or out of range.
    std::vector<uint8_t> encode_fast_stereo_frame(const uint8_t *pcm, int n_samples, int bytes_per_sample,
                                                  FrameStats *stats_out);

    // --- takx_decorrelate.cpp ---
    template <bool IsAdd>
    void apply_edge_fir_range(const int64_t *__restrict pp, int64_t *__restrict cp, int n, int s0, int s1,
                              const DecorrEdge &e);
    void apply_edge_sub(const std::vector<int64_t> &parent, std::vector<int64_t> &child, const DecorrEdge &e);
    void apply_edge_add(const std::vector<int64_t> &parent, std::vector<int64_t> &child, const DecorrEdge &e);

    // --- takx_codec.cpp internal container helpers (exposed for unit tests) ---
    constexpr uint32_t kMaxSeekTableEntries = 11184808u;
    std::vector<uint8_t> serialize_seek_table_payload_internal(const std::vector<SeekEntry> &entries);
    void parse_seek_table_payload_internal(std::span<const uint8_t> payload, std::vector<SeekEntry> &entries);
    std::vector<uint8_t> serialize_tags_payload_internal(const std::map<std::string, std::string> &tags);
    void parse_tags_payload_internal(std::span<const uint8_t> payload, std::map<std::string, std::string> &tags);
    void write_chunk_internal(std::ostream &os, uint8_t type, std::span<const uint8_t> payload,
                              uint64_t &bytes_written);
    void prewhiten_stereo_pair(const std::vector<int64_t> &parent, const std::vector<int64_t> &child,
                               WhitenedPair &out);
    bool fit_cross_channel_fir(const std::vector<int64_t> &parent, const std::vector<int64_t> &child, int max_delay,
                               int n_taps, DecorrEdge &edge_out, std::vector<int64_t> &residual_out,
                               bool add_sign = false, const WhitenedPair *pre = nullptr);
    void compute_channel_topology(int channels, uint8_t decorr_type, const std::vector<DecorrEdge> &edges,
                                  std::vector<int> &ch_order, std::vector<int> &parent_of);
    uint8_t count_trailing_zeros_channel(const std::vector<int64_t> &ch, bool &all_zero);

    struct ChannelPlan {
        bool all_zero = false;
        uint8_t extra_wb = 0;
        bool pre_diff = false;
        RangeClamp range_clamp{};
        std::vector<HuberNlmsStage> huber_stages;
        std::vector<int> sf_lens;
        std::vector<uint8_t> sf_headers;
        std::vector<int64_t> lpc_residuals;
        std::vector<int64_t> final_residuals;
        double macs = 0.0;
        uint32_t pitch_cnt = 0;
        uint32_t sparse_cnt = 0;
    };

    struct ChannelPlanCache {
        bool fast_costs = false; // preset 0
        bool short_search = false;
        struct Stage1Entry {
            bool fast_screen = false;
            bool frame_diff_le1 = false;
            uint64_t sig_hash = 0;
            std::vector<int64_t> raw_sig;
            ChannelPlan plan;
            bool has_short_plan = false;
            ChannelPlan short_plan;
        };
        struct RootNlmsEntry {
            uint64_t res_hash = 0;
            std::vector<int64_t> lpc_res;
            double base_macs = 0.0;
            bool allow_both_dirs = true;
            std::vector<HuberNlmsStage> stages;
            std::vector<int64_t> final_res;
            double added_macs = 0.0;
            size_t final_ggd = 0;
        };
        struct ChildNlmsEntry {
            uint64_t res_hash = 0;
            uint64_t par_lpc_hash = 0;
            uint64_t par_final_hash = 0;
            bool has_par_final = false;
            std::vector<int64_t> lpc_res;
            std::vector<int64_t> par_lpc;
            std::vector<int64_t> par_final;
            double base_macs = 0.0;
            bool allow_both_dirs = true;
            std::vector<HuberNlmsStage> stages;
            std::vector<int64_t> final_res;
            double added_macs = 0.0;
            size_t final_ggd = 0;
        };
        struct RootRansEntry {
            uint64_t final_hash = 0;
            std::vector<int64_t> final_res;
            std::vector<uint8_t> encoded_bytes;
        };
        struct InternedSig {
            uint64_t hash = 0;
            std::vector<int64_t> data;
        };
        struct SubframeFitCacheEntry {
            int sig_id = -1;
            bool clamp_active = false;
            int64_t clamp_lo = 0;
            int64_t clamp_hi = 0;
            int pos = 0;
            int sf_len = 0;
            bool screen_mode = false;
            int max_order_override = 0;
            SubframeModel model;
            std::vector<int64_t> sf_res;
        };
        struct DpSplitsCacheEntry {
            int sig_id = -1;
            int max_dp_sf = 0;
            bool fast_mode = false;
            std::vector<std::vector<int>> splits;
        };
        struct QuickCostCacheEntry {
            int sig_id = -1;
            double cost = 0.0;
        };
        std::vector<Stage1Entry> stage1;
        std::vector<RootNlmsEntry> root_nlms;
        std::vector<ChildNlmsEntry> child_nlms;
        std::vector<RootRansEntry> root_rans;
        std::vector<InternedSig> interned_sigs;
        std::vector<SubframeFitCacheEntry> subframe_fits;
        std::vector<DpSplitsCacheEntry> dp_splits;
        std::vector<QuickCostCacheEntry> quick_costs;
    };

    int intern_channel_sig(ChannelPlanCache &cache, const std::vector<int64_t> &sig);
    double quick_channel_cost_cached(ChannelPlanCache *cache, const std::vector<int64_t> &sig,
                                     int *sig_id_io = nullptr);

    struct WinnerFrameState {
        uint8_t common_wb = 0;
        uint8_t frame_diff = 0;
        uint8_t decorr_type = 0;
        int channels = 0;
        int n_samples = 0;
        double decorr_macs = 0.0;
        bool used_delay_fir = false;
        bool has_post_fir = false;
        DecorrEdge post_edge{};
        std::vector<DecorrEdge> edges;
        std::vector<int> ch_order;
        std::vector<int> parent_of;
        std::vector<ChannelPlan> plans;
        std::vector<bool> has_alt_plan;
        std::vector<ChannelPlan> alt_plans;
    };

    std::vector<uint8_t> encode_candidate_topology(uint8_t common_wb, uint8_t frame_diff, uint8_t decorr_type,
                                                   const std::vector<DecorrEdge> &edges,
                                                   std::vector<std::vector<int64_t>> work, int n_samples,
                                                   const TakxConfig &cfg, double decorr_macs, bool used_delay_fir,
                                                   FrameStats &stats_out, size_t *screen_bytes_out = nullptr,
                                                   ChannelPlanCache *cache = nullptr,
                                                   WinnerFrameState *winner_out = nullptr);

    bool polish_winner_huber_p4m(WinnerFrameState &winner, const TakxConfig &cfg, std::vector<uint8_t> &best_bytes,
                                 FrameStats &best_stats, ChannelPlanCache *cache = nullptr);

} // namespace takx::detail

#endif // TAKX_PREDICTOR_INTERNAL_HPP
