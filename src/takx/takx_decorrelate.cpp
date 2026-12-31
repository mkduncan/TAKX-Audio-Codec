#include <cstdlib>
// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx_predictor_internal.hpp"

namespace takx::detail {

    namespace {
#if TAK_X86_SIMD
        template <bool IsAdd>
#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void apply_edge_fir_body_avx2(const int64_t *__restrict pp, int64_t *__restrict cp, int lo_in, int hi_in, int d,
                                      int half_w, int nt, const std::array<int16_t, kMaxDecorrTaps> &taps) {
            int const count = hi_in - lo_in;
            int const p_lo = lo_in - d - half_w;
            int const p_len = count + nt - 1;

            bool taps_ok_i16 = true;
            for (int t = 0; t < nt; ++t) {
                if (taps[static_cast<size_t>(t)] == -32768) {
                    taps_ok_i16 = false;
                    break;
                }
            }

            bool all_i16 = taps_ok_i16;
            bool all_i32 = true;
            for (int k = 0; k < p_len; ++k) {
                int64_t const v = pp[p_lo + k];
                if (static_cast<uint64_t>(v + 32768LL) > 65535ULL) {
                    all_i16 = false;
                    if (static_cast<uint64_t>(v + 2147483648LL) > 4294967295ULL) {
                        all_i32 = false;
                        break;
                    }
                }
            }

            uint64_t ovf_acc = 0ULL;

            if (all_i16) {
                thread_local std::vector<int16_t> tl_p16;
                size_t const need = static_cast<size_t>(p_len) + size_t{32};
                if (tl_p16.size() < need) tl_p16.resize(need, 0);
                int16_t *__restrict p16 = tl_p16.data();
                for (int k = 0; k < p_len; ++k) p16[k] = static_cast<int16_t>(pp[p_lo + k]);
                std::memset(p16 + p_len, 0, 32u * sizeof(int16_t));

                alignas(32) int16_t tpad[32]{};
                for (int t = 0; t < nt; ++t) tpad[t] = taps[static_cast<size_t>(t)];
                __m256i const vt0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(tpad));

                int k = 0;
                if (nt <= 16) {
                    for (; k + 7 < count; k += 8) {
                        const int16_t *r0 = p16 + k;
                        int64_t p0 = 4096LL, p1 = 4096LL, p2 = 4096LL, p3 = 4096LL;
                        int64_t p4 = 4096LL, p5 = 4096LL, p6 = 4096LL, p7 = 4096LL;
                        hsum4_madd_i64_regs_avx2(
                            _mm256_madd_epi16(vt0, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 0))),
                            _mm256_madd_epi16(vt0, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 1))),
                            _mm256_madd_epi16(vt0, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 2))),
                            _mm256_madd_epi16(vt0, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 3))), p0,
                            p1, p2, p3);
                        hsum4_madd_i64_regs_avx2(
                            _mm256_madd_epi16(vt0, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 4))),
                            _mm256_madd_epi16(vt0, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 5))),
                            _mm256_madd_epi16(vt0, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 6))),
                            _mm256_madd_epi16(vt0, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 7))), p4,
                            p5, p6, p7);
                        int64_t *c = cp + lo_in + k;
                        auto upd = [&](int j, int64_t pj) noexcept {
                            int64_t const v = IsAdd ? (c[j] + (pj >> 13)) : (c[j] - (pj >> 13));
                            ovf_acc |= static_cast<uint64_t>(exceeds_safety_limit(v, kSampleSafetyLimit));
                            c[j] = v;
                        };
                        upd(0, p0);
                        upd(1, p1);
                        upd(2, p2);
                        upd(3, p3);
                        upd(4, p4);
                        upd(5, p5);
                        upd(6, p6);
                        upd(7, p7);
                    }
                } else {
                    __m256i const vt1 = _mm256_load_si256(reinterpret_cast<const __m256i *>(tpad + 16));
                    for (; k + 3 < count; k += 4) {
                        const int16_t *r0 = p16 + k;
                        int64_t p0 = 4096LL, p1 = 4096LL, p2 = 4096LL, p3 = 4096LL;
                        hsum4_madd_i64_regs_avx2(
                            _mm256_madd_epi16(vt0, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 0))),
                            _mm256_madd_epi16(vt0, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 1))),
                            _mm256_madd_epi16(vt0, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 2))),
                            _mm256_madd_epi16(vt0, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 3))), p0,
                            p1, p2, p3);
                        hsum4_madd_i64_regs_avx2(
                            _mm256_madd_epi16(vt1, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 16))),
                            _mm256_madd_epi16(vt1, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 17))),
                            _mm256_madd_epi16(vt1, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 18))),
                            _mm256_madd_epi16(vt1, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 19))), p0,
                            p1, p2, p3);
                        int64_t *c = cp + lo_in + k;
                        auto upd = [&](int j, int64_t pj) noexcept {
                            int64_t const v = IsAdd ? (c[j] + (pj >> 13)) : (c[j] - (pj >> 13));
                            ovf_acc |= static_cast<uint64_t>(exceeds_safety_limit(v, kSampleSafetyLimit));
                            c[j] = v;
                        };
                        upd(0, p0);
                        upd(1, p1);
                        upd(2, p2);
                        upd(3, p3);
                    }
                }
                for (; k < count; ++k) {
                    int64_t sum = 4096LL;
                    const int16_t *r0 = p16 + k;
                    for (int t = 0; t < nt; ++t)
                        sum += static_cast<int64_t>(taps[static_cast<size_t>(t)]) * static_cast<int64_t>(r0[t]);
                    int64_t const v = IsAdd ? (cp[lo_in + k] + (sum >> 13)) : (cp[lo_in + k] - (sum >> 13));
                    ovf_acc |= static_cast<uint64_t>(exceeds_safety_limit(v, kSampleSafetyLimit));
                    cp[lo_in + k] = v;
                }
                if (ovf_acc != 0ULL) [[unlikely]] {
                    throw std::runtime_error(IsAdd ? "TAK-X decorr FIR add overflow" : "TAK-X decorr FIR sub overflow");
                }
                return;
            }

            if (all_i32) {
                thread_local std::vector<int32_t> tl_p32;
                size_t const need = static_cast<size_t>(p_len) + size_t{8};
                if (tl_p32.size() < need) tl_p32.resize(need, 0);
                int32_t *__restrict p32 = tl_p32.data();
                for (int k = 0; k < p_len; ++k) p32[k] = static_cast<int32_t>(pp[p_lo + k]);
                std::memset(p32 + p_len, 0, 8u * sizeof(int32_t));

                __m256i const vbias = _mm256_set1_epi64x(4096LL);
                int k = 0;
                for (; k + 3 < count; k += 4) {
                    __m256i vsum = vbias;
                    const int32_t *r0 = p32 + k;
                    for (int t = 0; t < nt; ++t) {
                        __m256i const vp =
                            _mm256_cvtepi32_epi64(_mm_loadu_si128(reinterpret_cast<const __m128i *>(r0 + t)));
                        __m256i const vt = _mm256_set1_epi64x(static_cast<int64_t>(taps[static_cast<size_t>(t)]));
                        vsum = _mm256_add_epi64(vsum, _mm256_mul_epi32(vp, vt));
                    }
                    alignas(32) int64_t s4[4];
                    _mm256_store_si256(reinterpret_cast<__m256i *>(s4), vsum);
                    int64_t *c = cp + lo_in + k;
                    for (int j = 0; j < 4; ++j) {
                        int64_t const v = IsAdd ? (c[j] + (s4[j] >> 13)) : (c[j] - (s4[j] >> 13));
                        ovf_acc |= static_cast<uint64_t>(exceeds_safety_limit(v, kSampleSafetyLimit));
                        c[j] = v;
                    }
                }
                for (; k < count; ++k) {
                    int64_t sum = 4096LL;
                    const int32_t *r0 = p32 + k;
                    for (int t = 0; t < nt; ++t)
                        sum += static_cast<int64_t>(taps[static_cast<size_t>(t)]) * static_cast<int64_t>(r0[t]);
                    int64_t const v = IsAdd ? (cp[lo_in + k] + (sum >> 13)) : (cp[lo_in + k] - (sum >> 13));
                    ovf_acc |= static_cast<uint64_t>(exceeds_safety_limit(v, kSampleSafetyLimit));
                    cp[lo_in + k] = v;
                }
                if (ovf_acc != 0ULL) [[unlikely]] {
                    throw std::runtime_error(IsAdd ? "TAK-X decorr FIR add overflow" : "TAK-X decorr FIR sub overflow");
                }
                return;
            }

            // Full 64-bit fallback
            for (int i = lo_in; i < hi_in; ++i) {
                int64_t sum = 4096LL;
                const int64_t *pi = pp + (i - d - half_w);
                for (int t = 0; t < nt; ++t) sum += static_cast<int64_t>(taps[static_cast<size_t>(t)]) * pi[t];
                int64_t const v = IsAdd ? (cp[i] + (sum >> 13)) : (cp[i] - (sum >> 13));
                if (exceeds_safety_limit(v, kSampleSafetyLimit)) {
                    throw std::runtime_error(IsAdd ? "TAK-X decorr FIR add overflow" : "TAK-X decorr FIR sub overflow");
                }
                cp[i] = v;
            }
        }
#elif TAK_ARM_NEON
        template <bool IsAdd>
        void apply_edge_fir_body_neon(const int64_t *__restrict pp, int64_t *__restrict cp, int lo_in, int hi_in, int d,
                                      int half_w, int nt, const std::array<int16_t, kMaxDecorrTaps> &taps) {
            int const count = hi_in - lo_in;
            int const p_lo = lo_in - d - half_w;
            int const p_len = count + nt - 1;

            bool taps_ok_i16 = true;
            for (int t = 0; t < nt; ++t) {
                if (taps[static_cast<size_t>(t)] == -32768) {
                    taps_ok_i16 = false;
                    break;
                }
            }

            bool all_i16 = taps_ok_i16;
            bool all_i32 = true;
            for (int k = 0; k < p_len; ++k) {
                int64_t const v = pp[p_lo + k];
                if (static_cast<uint64_t>(v + 32768LL) > 65535ULL) {
                    all_i16 = false;
                    if (static_cast<uint64_t>(v + 2147483648LL) > 4294967295ULL) {
                        all_i32 = false;
                        break;
                    }
                }
            }

            uint64_t ovf_acc = 0ULL;

            if (all_i16) {
                thread_local std::vector<int16_t> tl_p16;
                size_t const need = static_cast<size_t>(p_len) + size_t{32};
                if (tl_p16.size() < need) tl_p16.resize(need, 0);
                int16_t *__restrict p16 = tl_p16.data();
                for (int k = 0; k < p_len; ++k) p16[k] = static_cast<int16_t>(pp[p_lo + k]);
                std::memset(p16 + p_len, 0, 32u * sizeof(int16_t));

                alignas(16) int16_t tpad[32]{};
                for (int t = 0; t < nt; ++t) tpad[t] = taps[static_cast<size_t>(t)];
                int const nt_pad = (nt + 7) & ~7;

                int k = 0;
                for (; k + 7 < count; k += 8) {
                    int64x2_t s0 = vdupq_n_s64(0);
                    int64x2_t s1 = vdupq_n_s64(0);
                    int64x2_t s2 = vdupq_n_s64(0);
                    int64x2_t s3 = vdupq_n_s64(0);
                    int64x2_t s4 = vdupq_n_s64(0);
                    int64x2_t s5 = vdupq_n_s64(0);
                    int64x2_t s6 = vdupq_n_s64(0);
                    int64x2_t s7 = vdupq_n_s64(0);
                    for (int t = 0; t < nt_pad; t += 8) {
                        int16x8_t const vt = vld1q_s16(tpad + t);
                        int16x4_t const vt_lo = vget_low_s16(vt);
                        int16x8_t const vx0 = vld1q_s16(p16 + k + t);
                        int16x8_t const vx8 = vld1q_s16(p16 + k + t + 8);
                        int16x8_t const vx1 = vextq_s16(vx0, vx8, 1);
                        int16x8_t const vx2 = vextq_s16(vx0, vx8, 2);
                        int16x8_t const vx3 = vextq_s16(vx0, vx8, 3);
                        int16x8_t const vx4 = vextq_s16(vx0, vx8, 4);
                        int16x8_t const vx5 = vextq_s16(vx0, vx8, 5);
                        int16x8_t const vx6 = vextq_s16(vx0, vx8, 6);
                        int16x8_t const vx7 = vextq_s16(vx0, vx8, 7);
                        s0 = vpadalq_s32(s0, vmlal_high_s16(vmull_s16(vt_lo, vget_low_s16(vx0)), vt, vx0));
                        s1 = vpadalq_s32(s1, vmlal_high_s16(vmull_s16(vt_lo, vget_low_s16(vx1)), vt, vx1));
                        s2 = vpadalq_s32(s2, vmlal_high_s16(vmull_s16(vt_lo, vget_low_s16(vx2)), vt, vx2));
                        s3 = vpadalq_s32(s3, vmlal_high_s16(vmull_s16(vt_lo, vget_low_s16(vx3)), vt, vx3));
                        s4 = vpadalq_s32(s4, vmlal_high_s16(vmull_s16(vt_lo, vget_low_s16(vx4)), vt, vx4));
                        s5 = vpadalq_s32(s5, vmlal_high_s16(vmull_s16(vt_lo, vget_low_s16(vx5)), vt, vx5));
                        s6 = vpadalq_s32(s6, vmlal_high_s16(vmull_s16(vt_lo, vget_low_s16(vx6)), vt, vx6));
                        s7 = vpadalq_s32(s7, vmlal_high_s16(vmull_s16(vt_lo, vget_low_s16(vx7)), vt, vx7));
                    }
                    int64_t *c = cp + lo_in + k;
                    auto upd = [&](int j, int64x2_t sj) noexcept {
                        int64_t const pj = 4096LL + vaddvq_s64(sj);
                        int64_t const v = IsAdd ? (c[j] + (pj >> 13)) : (c[j] - (pj >> 13));
                        ovf_acc |= static_cast<uint64_t>(exceeds_safety_limit(v, kSampleSafetyLimit));
                        c[j] = v;
                    };
                    upd(0, s0);
                    upd(1, s1);
                    upd(2, s2);
                    upd(3, s3);
                    upd(4, s4);
                    upd(5, s5);
                    upd(6, s6);
                    upd(7, s7);
                }
                for (; k < count; ++k) {
                    int64_t sum = 4096LL;
                    const int16_t *r0 = p16 + k;
                    for (int t = 0; t < nt; ++t)
                        sum += static_cast<int64_t>(taps[static_cast<size_t>(t)]) * static_cast<int64_t>(r0[t]);
                    int64_t const v = IsAdd ? (cp[lo_in + k] + (sum >> 13)) : (cp[lo_in + k] - (sum >> 13));
                    ovf_acc |= static_cast<uint64_t>(exceeds_safety_limit(v, kSampleSafetyLimit));
                    cp[lo_in + k] = v;
                }
                if (ovf_acc != 0ULL) [[unlikely]] {
                    throw std::runtime_error(IsAdd ? "TAK-X decorr FIR add overflow" : "TAK-X decorr FIR sub overflow");
                }
                return;
            }

            if (all_i32) {
                thread_local std::vector<int32_t> tl_p32;
                size_t const need = static_cast<size_t>(p_len) + size_t{8};
                if (tl_p32.size() < need) tl_p32.resize(need, 0);
                int32_t *__restrict p32 = tl_p32.data();
                for (int k = 0; k < p_len; ++k) p32[k] = static_cast<int32_t>(pp[p_lo + k]);
                std::memset(p32 + p_len, 0, 8u * sizeof(int32_t));

                int64x2_t const vbias = vdupq_n_s64(4096LL);
                int k = 0;
                for (; k + 3 < count; k += 4) {
                    int64x2_t sum_lo = vbias;
                    int64x2_t sum_hi = vbias;
                    const int32_t *r0 = p32 + k;
                    for (int t = 0; t < nt; ++t) {
                        int32x4_t const vp = vld1q_s32(r0 + t);
                        int32x4_t const vt = vdupq_n_s32(static_cast<int32_t>(taps[static_cast<size_t>(t)]));
                        sum_lo = vmlal_s32(sum_lo, vget_low_s32(vp), vget_low_s32(vt));
                        sum_hi = vmlal_high_s32(sum_hi, vp, vt);
                    }
                    alignas(16) int64_t s4[4];
                    vst1q_s64(s4, sum_lo);
                    vst1q_s64(s4 + 2, sum_hi);
                    int64_t *c = cp + lo_in + k;
                    for (int j = 0; j < 4; ++j) {
                        int64_t const v = IsAdd ? (c[j] + (s4[j] >> 13)) : (c[j] - (s4[j] >> 13));
                        ovf_acc |= static_cast<uint64_t>(exceeds_safety_limit(v, kSampleSafetyLimit));
                        c[j] = v;
                    }
                }
                for (; k < count; ++k) {
                    int64_t sum = 4096LL;
                    const int32_t *r0 = p32 + k;
                    for (int t = 0; t < nt; ++t)
                        sum += static_cast<int64_t>(taps[static_cast<size_t>(t)]) * static_cast<int64_t>(r0[t]);
                    int64_t const v = IsAdd ? (cp[lo_in + k] + (sum >> 13)) : (cp[lo_in + k] - (sum >> 13));
                    ovf_acc |= static_cast<uint64_t>(exceeds_safety_limit(v, kSampleSafetyLimit));
                    cp[lo_in + k] = v;
                }
                if (ovf_acc != 0ULL) [[unlikely]] {
                    throw std::runtime_error(IsAdd ? "TAK-X decorr FIR add overflow" : "TAK-X decorr FIR sub overflow");
                }
                return;
            }

            // Full 64-bit fallback
            for (int i = lo_in; i < hi_in; ++i) {
                int64_t sum = 4096LL;
                const int64_t *pi = pp + (i - d - half_w);
                for (int t = 0; t < nt; ++t) sum += static_cast<int64_t>(taps[static_cast<size_t>(t)]) * pi[t];
                int64_t const v = IsAdd ? (cp[i] + (sum >> 13)) : (cp[i] - (sum >> 13));
                if (exceeds_safety_limit(v, kSampleSafetyLimit)) {
                    throw std::runtime_error(IsAdd ? "TAK-X decorr FIR add overflow" : "TAK-X decorr FIR sub overflow");
                }
                cp[i] = v;
            }
        }
#endif
    } // namespace

    template <bool IsAdd>
    void apply_edge_fir_range(const int64_t *__restrict pp, int64_t *__restrict cp, int n, int s0, int s1,
                              const DecorrEdge &e) {
        if (e.n_taps == 0) {
            for (int i = s0; i < s1; ++i) {
                int64_t const v = IsAdd ? (cp[i] + pp[i]) : (cp[i] - pp[i]);
                if (exceeds_safety_limit(v, kSampleSafetyLimit)) {
                    throw std::runtime_error(IsAdd ? "TAK-X decorr add overflow" : "TAK-X decorr sub overflow");
                }
                cp[i] = v;
            }
            return;
        }
        int const nt = static_cast<int>(e.n_taps);
        int const half_w = nt / 2;
        int const d = static_cast<int>(e.delay);
        int const lo_in = std::clamp(d + half_w, s0, s1);
        int const hi_in = std::clamp(n + d - (nt - 1 - half_w), lo_in, s1);
        for (int i = s0; i < lo_in; ++i) {
            int64_t sum = 4096LL;
            for (int t = 0; t < nt; ++t) {
                int const idx = i - d + (t - half_w);
                if (idx >= 0 && idx < n) sum += static_cast<int64_t>(e.taps[static_cast<size_t>(t)]) * pp[idx];
            }
            int64_t const v = IsAdd ? (cp[i] + (sum >> 13)) : (cp[i] - (sum >> 13));
            if (exceeds_safety_limit(v, kSampleSafetyLimit)) {
                throw std::runtime_error(IsAdd ? "TAK-X decorr FIR add overflow" : "TAK-X decorr FIR sub overflow");
            }
            cp[i] = v;
        }
        if (nt == 1) {
            int64_t const t0 = e.taps[0];
            for (int i = lo_in; i < hi_in; ++i) {
                int64_t const p = (4096LL + t0 * pp[i - d]) >> 13;
                int64_t const v = IsAdd ? (cp[i] + p) : (cp[i] - p);
                if (exceeds_safety_limit(v, kSampleSafetyLimit)) {
                    throw std::runtime_error(IsAdd ? "TAK-X decorr FIR add overflow" : "TAK-X decorr FIR sub overflow");
                }
                cp[i] = v;
            }
        } else if (lo_in < hi_in) {
#if TAK_X86_SIMD
            if (takx::simd::cpu_supports_avx2() && (hi_in - lo_in) >= 16) {
                apply_edge_fir_body_avx2<IsAdd>(pp, cp, lo_in, hi_in, d, half_w, nt, e.taps);
            } else
#elif TAK_ARM_NEON
            if (!takx::simd::simd_disabled() && (hi_in - lo_in) >= 16) {
                apply_edge_fir_body_neon<IsAdd>(pp, cp, lo_in, hi_in, d, half_w, nt, e.taps);
            } else
#endif
            {
                for (int i = lo_in; i < hi_in; ++i) {
                    int64_t sum = 4096LL;
                    const int64_t *pi = pp + (i - d - half_w);
                    for (int t = 0; t < nt; ++t) sum += static_cast<int64_t>(e.taps[static_cast<size_t>(t)]) * pi[t];
                    int64_t const v = IsAdd ? (cp[i] + (sum >> 13)) : (cp[i] - (sum >> 13));
                    if (exceeds_safety_limit(v, kSampleSafetyLimit)) {
                        throw std::runtime_error(IsAdd ? "TAK-X decorr FIR add overflow"
                                                       : "TAK-X decorr FIR sub overflow");
                    }
                    cp[i] = v;
                }
            }
        }
        for (int i = hi_in; i < s1; ++i) {
            int64_t sum = 4096LL;
            for (int t = 0; t < nt; ++t) {
                int const idx = i - d + (t - half_w);
                if (idx >= 0 && idx < n) sum += static_cast<int64_t>(e.taps[static_cast<size_t>(t)]) * pp[idx];
            }
            int64_t const v = IsAdd ? (cp[i] + (sum >> 13)) : (cp[i] - (sum >> 13));
            if (exceeds_safety_limit(v, kSampleSafetyLimit)) {
                throw std::runtime_error(IsAdd ? "TAK-X decorr FIR add overflow" : "TAK-X decorr FIR sub overflow");
            }
            cp[i] = v;
        }
    }

    template void apply_edge_fir_range<false>(const int64_t *__restrict, int64_t *__restrict, int, int, int,
                                              const DecorrEdge &);
    template void apply_edge_fir_range<true>(const int64_t *__restrict, int64_t *__restrict, int, int, int,
                                             const DecorrEdge &);

    void apply_edge_sub(const std::vector<int64_t> &parent, std::vector<int64_t> &child, const DecorrEdge &e) {
        int const n = static_cast<int>(child.size());
        apply_edge_fir_range<false>(parent.data(), child.data(), n, 0, n, e);
    }

    void apply_edge_add(const std::vector<int64_t> &parent, std::vector<int64_t> &child, const DecorrEdge &e) {
        int const n = static_cast<int>(child.size());
        apply_edge_fir_range<true>(parent.data(), child.data(), n, 0, n, e);
    }

    void prewhiten_stereo_pair(const std::vector<int64_t> &parent, const std::vector<int64_t> &child,
                               WhitenedPair &out) {
        int const n = static_cast<int>(child.size());
        out.cached_max_delay = -1;
        out.delay_scores.clear();
        std::vector<int32_t> wq;
        compute_closed_loop_burg(parent.data(), n, 10, 1u, nullptr, wq, nullptr, nullptr);
        ExpandedLpc wlpc;
        if (!try_expand_parcor_levinson(wq, 1u, false, wlpc)) wlpc.order = 0;
        int const hp = wlpc.order;
        out.hp = hp;
        out.pw.assign(static_cast<size_t>(n), 0.0);
        out.cw.assign(static_cast<size_t>(n), 0.0);
        if (hp > 0) {
            double cs[16]{};
            for (int j = 0; j < hp; ++j) {
                cs[j] = static_cast<double>(wlpc.c_rev32[static_cast<size_t>(hp - 1 - j)]) / 8192.0;
            }
            for (int i = hp; i < n; ++i) {
                double sp = 0.0, sc = 0.0;
                for (int j = 0; j < hp; ++j) {
                    sp += cs[j] * static_cast<double>(parent[static_cast<size_t>(i - 1 - j)]);
                    sc += cs[j] * static_cast<double>(child[static_cast<size_t>(i - 1 - j)]);
                }
                out.pw[static_cast<size_t>(i)] = static_cast<double>(parent[static_cast<size_t>(i)]) - sp;
                out.cw[static_cast<size_t>(i)] = static_cast<double>(child[static_cast<size_t>(i)]) - sc;
            }
        } else {
            for (int i = 0; i < n; ++i) {
                out.pw[static_cast<size_t>(i)] = static_cast<double>(parent[static_cast<size_t>(i)]);
                out.cw[static_cast<size_t>(i)] = static_cast<double>(child[static_cast<size_t>(i)]);
            }
        }
        count_decorr_macs(2ULL * ((n > hp) ? (static_cast<uint64_t>(n) - static_cast<uint64_t>(hp)) : 0ULL) *
                          static_cast<uint64_t>(hp));
    }

    namespace {
#if TAK_X86_SIMD
#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void fir_stage1_fused_avx2(const double *__restrict pw0, const double *__restrict cw0, double sign_mul,
                                   int n_taps, int n_rows, double *__restrict G, double *__restrict rhs) noexcept {
            size_t const nt_sz = static_cast<size_t>(n_taps);
            __m256d const vsign = _mm256_set1_pd(sign_mul);
            int c = 0;
            for (; c + 3 < n_taps; c += 4) {
                __m256d sg = _mm256_setzero_pd();
                __m256d sr = _mm256_setzero_pd();
                const double *__restrict pc = pw0 + static_cast<size_t>(c);
                for (int t = 0; t < n_rows; ++t) {
                    __m256d const vp = _mm256_loadu_pd(pc + t);
                    __m256d const vp0 = _mm256_set1_pd(pw0[t]);
                    __m256d const vy = _mm256_mul_pd(vsign, _mm256_set1_pd(cw0[t]));
                    sg = _mm256_add_pd(sg, _mm256_mul_pd(vp0, vp));
                    sr = _mm256_add_pd(sr, _mm256_mul_pd(vy, vp));
                }
                alignas(32) double ga[4];
                _mm256_store_pd(ga, sg);
                _mm256_storeu_pd(G + c, sg);
                _mm256_storeu_pd(rhs + c, sr);
                for (int k = 0; k < 4; ++k) {
                    G[(static_cast<size_t>(c) + static_cast<size_t>(k)) * nt_sz] = ga[k];
                }
            }
            for (; c < n_taps; ++c) {
                size_t const cu = static_cast<size_t>(c);
                double ag = 0.0, ar = 0.0;
                for (int t = 0; t < n_rows; ++t) {
                    size_t const tu = static_cast<size_t>(t);
                    double const vpc = pw0[tu + cu];
                    ag += pw0[tu] * vpc;
                    ar += (sign_mul * cw0[tu]) * vpc;
                }
                G[cu] = ag;
                G[cu * nt_sz] = ag;
                rhs[cu] = ar;
            }
        }
#elif TAK_ARM_NEON
        void fir_stage1_fused_neon(const double *__restrict pw0, const double *__restrict cw0, double sign_mul,
                                   int n_taps, int n_rows, double *__restrict G, double *__restrict rhs) noexcept {
            size_t const nt_sz = static_cast<size_t>(n_taps);
            int c = 0;
            for (; c + 1 < n_taps; c += 2) {
                float64x2_t sg = vdupq_n_f64(0.0);
                float64x2_t sr = vdupq_n_f64(0.0);
                const double *__restrict pc = pw0 + static_cast<size_t>(c);
                for (int t = 0; t < n_rows; ++t) {
                    float64x2_t const vp = vld1q_f64(pc + t);
                    float64x2_t const vp0 = vdupq_n_f64(pw0[t]);
                    float64x2_t const vy = vdupq_n_f64(sign_mul * cw0[t]);
                    sg = vaddq_f64(sg, vmulq_f64(vp0, vp));
                    sr = vaddq_f64(sr, vmulq_f64(vy, vp));
                }
                alignas(16) double ga[2];
                vst1q_f64(ga, sg);
                vst1q_f64(G + c, sg);
                vst1q_f64(rhs + c, sr);
                G[static_cast<size_t>(c) * nt_sz] = ga[0];
                G[(static_cast<size_t>(c) + size_t{1}) * nt_sz] = ga[1];
            }
            for (; c < n_taps; ++c) {
                size_t const cu = static_cast<size_t>(c);
                double ag = 0.0, ar = 0.0;
                for (int t = 0; t < n_rows; ++t) {
                    size_t const tu = static_cast<size_t>(t);
                    double const vpc = pw0[tu + cu];
                    ag += pw0[tu] * vpc;
                    ar += (sign_mul * cw0[tu]) * vpc;
                }
                G[cu] = ag;
                G[cu * nt_sz] = ag;
                rhs[cu] = ar;
            }
        }
#endif
    } // namespace

    // Fits an optimal IRLS pre-whitened Q13 cross-channel FIR predicting `child` from `parent`.
    bool fit_cross_channel_fir(const std::vector<int64_t> &parent, const std::vector<int64_t> &child, int max_delay,
                               int n_taps, DecorrEdge &edge_out, std::vector<int64_t> &residual_out, bool add_sign,
                               const WhitenedPair *pre) {
        int const n = static_cast<int>(child.size());
        if (n < 64 || n_taps < 1 || n_taps > kMaxDecorrTaps) return false;

        WhitenedPair local_wp;
        const WhitenedPair *wp = pre;
        if (wp == nullptr) {
            prewhiten_stereo_pair(parent, child, local_wp);
            wp = &local_wp;
        }
        int const hp = wp->hp;
        const auto &pw = wp->pw;
        const auto &cw = wp->cw;

        int const step = (n > 4096) ? 2 : 1;
        if (max_delay > wp->cached_max_delay) {
            int const old_md = wp->cached_max_delay;
            std::vector<double> next_scores(static_cast<size_t>(max_delay) * size_t{2} + size_t{1}, 0.0);
            if (old_md >= 0) {
                for (int d = -old_md; d <= old_md; ++d) {
                    int const s_old = d + old_md;
                    int const s_new = d + max_delay;
                    next_scores[static_cast<size_t>(s_new)] = wp->delay_scores[static_cast<size_t>(s_old)];
                }
            }
            uint64_t delay_macs = 0;
            for (int d = -max_delay; d <= max_delay; ++d) {
                if (old_md >= 0 && d >= -old_md && d <= old_md) continue;
                double num = 0.0, ep = 0.0, ec = 0.0;
                int const lo = std::max(hp, d + hp);
                int const hi = std::min(n, n + d);
                if (hi > lo) {
                    delay_macs +=
                        3ULL *
                        ((static_cast<uint64_t>(hi) - static_cast<uint64_t>(lo) + static_cast<uint64_t>(step) - 1ULL) /
                         static_cast<uint64_t>(step));
                }
                for (int i = lo; i < hi; i += step) {
                    double const p = pw[static_cast<size_t>(i - d)];
                    double const c = cw[static_cast<size_t>(i)];
                    num += p * c;
                    ep += p * p;
                    ec += c * c;
                }
                double const denom = std::sqrt(ep * ec);
                double const sc = (denom > 1e-9) ? (std::abs(num) / denom) : 0.0;
                int const s_new = d + max_delay;
                next_scores[static_cast<size_t>(s_new)] = sc;
            }
            count_decorr_macs(delay_macs);
            wp->delay_scores = std::move(next_scores);
            wp->cached_max_delay = max_delay;
        }

        int best_d = 0;
        double best_score = 0.0;
        for (int d = -max_delay; d <= max_delay; ++d) {
            int const s_idx = d + wp->cached_max_delay;
            double const sc = wp->delay_scores[static_cast<size_t>(s_idx)];
            if (sc > best_score) {
                best_score = sc;
                best_d = d;
            }
        }
        if (best_score < 0.05) return false;

        int const half_w = n_taps / 2;
        int const lo = std::max(hp, best_d + half_w + hp);
        int const hi = std::min(n, n + best_d - half_w);
        if (hi - lo < 32) return false;

        thread_local std::vector<double> tl_G;
        thread_local std::vector<double> tl_rhs;
        size_t const nt_sz = static_cast<size_t>(n_taps);
        tl_G.assign(nt_sz * nt_sz, 0.0);
        tl_rhs.assign(nt_sz, 0.0);
        double *G = tl_G.data();
        double *rhs = tl_rhs.data();
        int const n_rows = hi - lo;
        int const base = lo - best_d - half_w;
        size_t const base_u = static_cast<size_t>(base);
        size_t const n_rows_u = static_cast<size_t>(n_rows);
        double const sign_mul = add_sign ? -1.0 : 1.0;

#if TAK_X86_SIMD
        if (takx::simd::cpu_supports_avx2() && n_taps >= 4) {
            fir_stage1_fused_avx2(pw.data() + base_u, cw.data() + static_cast<size_t>(lo), sign_mul, n_taps, n_rows, G,
                                  rhs);
        } else
#elif TAK_ARM_NEON
        if (!takx::simd::simd_disabled() && n_taps >= 2) {
            fir_stage1_fused_neon(pw.data() + base_u, cw.data() + static_cast<size_t>(lo), sign_mul, n_taps, n_rows, G,
                                  rhs);
        } else
#endif
        {
            for (int c = 0; c < n_taps; ++c) {
                size_t const cu = static_cast<size_t>(c);
                double acc = 0.0;
                double acc_r = 0.0;
                for (int t = 0; t < n_rows; ++t) {
                    size_t const tu = static_cast<size_t>(t);
                    double const pvc = pw[base_u + tu + cu];
                    acc += pw[base_u + tu] * pvc;
                    acc_r += (sign_mul * cw[static_cast<size_t>(lo) + tu]) * pvc;
                }
                G[cu] = acc;
                G[cu * nt_sz] = acc;
                rhs[cu] = acc_r;
            }
        }
        for (int r = 0; r + 1 < n_taps; ++r) {
            size_t const ru = static_cast<size_t>(r);
            for (int c = r; c + 1 < n_taps; ++c) {
                size_t const cu = static_cast<size_t>(c);
                double const val = G[ru * nt_sz + cu] + pw[base_u + n_rows_u + ru] * pw[base_u + n_rows_u + cu] -
                                   pw[base_u + ru] * pw[base_u + cu];
                G[(ru + size_t{1}) * nt_sz + (cu + size_t{1})] = val;
                G[(cu + size_t{1}) * nt_sz + (ru + size_t{1})] = val;
            }
        }
        uint64_t const nt_u = static_cast<uint64_t>(n_taps);
        count_decorr_macs(2ULL * nt_u * static_cast<uint64_t>(n_rows));
        double trace = 0.0;
        for (int r = 0; r < n_taps; ++r) {
            size_t const ru = static_cast<size_t>(r);
            trace += G[ru * nt_sz + ru];
        }
        double const ridge = 2e-4 * (trace / static_cast<double>(n_taps) + 1.0);
        for (int r = 0; r < n_taps; ++r)
            G[static_cast<size_t>(r) * static_cast<size_t>(n_taps) + static_cast<size_t>(r)] += ridge;

        std::vector<double> sol;
        if (!cholesky_solve_spd(tl_G, tl_rhs, n_taps, sol)) return false;

        // 1-step IRLS L1 refinement.
        {
            int const irls_step = (n > 6144 && n_taps >= 9) ? 2 : 1;
            int const n_rows_irls = hi - lo;
            thread_local std::vector<double> tl_err;
            thread_local std::vector<double> tl_Gw;
            thread_local std::vector<double> tl_rw;
            tl_err.assign(static_cast<size_t>(n_rows_irls), 0.0);
            int cnt_e = 0;
            const double *p_base = pw.data() + (lo - best_d - half_w);
            double const sum_abs = irls_eval_err_f64(p_base, cw.data() + lo, sign_mul, n_rows_irls, irls_step, n_taps,
                                                     sol.data(), tl_err.data(), cnt_e);
            double const eps = std::max(1.0, 0.25 * (sum_abs / static_cast<double>(std::max(1, cnt_e))));
            tl_Gw.assign(nt_sz * nt_sz, 0.0);
            tl_rw.assign(nt_sz, 0.0);
            irls_accum_gram_f64(p_base, cw.data() + lo, sign_mul, tl_err.data(), n_rows_irls, irls_step, n_taps, eps,
                                tl_Gw.data(), tl_rw.data());
            double tr_w = 0.0;
            for (int r = 0; r < n_taps; ++r) {
                for (int c = 0; c < r; ++c)
                    tl_Gw[static_cast<size_t>(r) * nt_sz + static_cast<size_t>(c)] =
                        tl_Gw[static_cast<size_t>(c) * nt_sz + static_cast<size_t>(r)];
                tr_w += tl_Gw[static_cast<size_t>(r) * nt_sz + static_cast<size_t>(r)];
            }
            double const rw_ridge = 2e-4 * (tr_w / static_cast<double>(n_taps) + 1.0);
            for (int r = 0; r < n_taps; ++r) tl_Gw[static_cast<size_t>(r) * nt_sz + static_cast<size_t>(r)] += rw_ridge;
            std::vector<double> sol_w;
            if (cholesky_solve_spd(tl_Gw, tl_rw, n_taps, sol_w)) sol = std::move(sol_w);
            uint64_t const n_irls =
                (static_cast<uint64_t>(hi) - static_cast<uint64_t>(lo) + static_cast<uint64_t>(irls_step) - 1ULL) /
                static_cast<uint64_t>(irls_step);
            count_decorr_macs(n_irls * (nt_u + nt_u * (nt_u + 3ULL) / 2ULL));
        }

        edge_out.delay = static_cast<int8_t>(best_d);
        edge_out.n_taps = static_cast<uint8_t>(n_taps);
        edge_out.taps.fill(0);
        bool any_nz = false;
        for (int t = 0; t < n_taps; ++t) {
            long long const q = std::llround(sol[static_cast<size_t>(t)] * 8192.0);
            edge_out.taps[static_cast<size_t>(t)] = static_cast<int16_t>(std::clamp(q, -32767LL, 32767LL));
            if (edge_out.taps[static_cast<size_t>(t)] != 0) any_nz = true;
        }
        if (!any_nz) return false;

        residual_out = child;
        count_decorr_macs(static_cast<uint64_t>(n) * nt_u);
        if (add_sign) {
            apply_edge_add(parent, residual_out, edge_out);
        } else {
            apply_edge_sub(parent, residual_out, edge_out);
        }
        for (int64_t const v : residual_out) {
            if (std::abs(v) > (1LL << 38)) return false;
        }
        return true;
    }

    // Deterministic topological channel order & parent mapping shared by Encoder and Decoder.
    void compute_channel_topology(int channels, uint8_t decorr_type, const std::vector<DecorrEdge> &edges,
                                  std::vector<int> &ch_order, std::vector<int> &parent_of) {
        ch_order.clear();
        ch_order.reserve(static_cast<size_t>(channels));
        parent_of.assign(static_cast<size_t>(channels), -1);

        if (decorr_type == 1u) {
            // [0]=L, [1]=R-L -> 0 is root, 1 depends on 0
            parent_of[1] = 0;
            ch_order = {0, 1};
        } else if (decorr_type == 2u) {
            // [0]=L-R, [1]=R -> 1 is root, 0 depends on 1.
            parent_of[0] = 1;
            ch_order = {1, 0};
        } else if (decorr_type == 3u || decorr_type == 6u || decorr_type == 7u) {
            // [0]=M, [1]=S -> 0 is root, 1 depends on 0
            parent_of[1] = 0;
            ch_order = {0, 1};
        } else if (decorr_type == 4u || decorr_type == 5u) {
            std::vector<bool> is_child(static_cast<size_t>(channels), false);
            for (const auto &e : edges) {
                is_child[e.child] = true;
                parent_of[e.child] = static_cast<int>(e.parent);
            }
            for (int ch = 0; ch < channels; ++ch) {
                if (!is_child[static_cast<size_t>(ch)]) ch_order.push_back(ch);
            }
            for (const auto &e : edges) {
                ch_order.push_back(static_cast<int>(e.child));
            }
        } else {
            for (int ch = 0; ch < channels; ++ch) ch_order.push_back(ch);
        }
    }

    uint8_t count_trailing_zeros_channel(const std::vector<int64_t> &ch, bool &all_zero) {
        uint64_t mask = 0;
        for (int64_t const v : ch) mask |= static_cast<uint64_t>(v);
        if (mask == 0ULL) {
            all_zero = true;
            return 0;
        }
        all_zero = false;
        return static_cast<uint8_t>(std::min<int>(31, std::countr_zero(mask)));
    }

    namespace {
        uint64_t hash_i64_buf(const int64_t *p, int n) noexcept {
            constexpr uint64_t kC0 = 0x9E3779B97F4A7C15ULL;
            constexpr uint64_t kC1 = 0xBF58476D1CE4E5B9ULL;
            constexpr uint64_t kC2 = 0x94D049BB133111EBULL;
            constexpr uint64_t kC3 = 0xD6E8FEB86659FD93ULL;
            uint64_t h0 = kC0 ^ static_cast<uint64_t>(n);
            uint64_t h1 = kC1 + static_cast<uint64_t>(n);
            uint64_t h2 = kC2 ^ (static_cast<uint64_t>(n) * kC0);
            uint64_t h3 = kC3 + (static_cast<uint64_t>(n) * kC1);
            int i = 0;
            for (; i + 3 < n; i += 4) {
                h0 = (h0 ^ static_cast<uint64_t>(p[i + 0])) * kC0;
                h1 = (h1 ^ static_cast<uint64_t>(p[i + 1])) * kC1;
                h2 = (h2 ^ static_cast<uint64_t>(p[i + 2])) * kC2;
                h3 = (h3 ^ static_cast<uint64_t>(p[i + 3])) * kC3;
            }
            uint64_t h = h0 ^ ((h1 << 13u) | (h1 >> 51u)) ^ ((h2 << 29u) | (h2 >> 35u)) ^ ((h3 << 43u) | (h3 >> 21u));
            for (; i < n; ++i) {
                h = (h ^ static_cast<uint64_t>(p[i])) * kC0;
            }
            h ^= h >> 30u;
            h *= kC1;
            h ^= h >> 27u;
            h *= kC2;
            h ^= h >> 31u;
            return h;
        }
        uint64_t hash_i64_vec(const std::vector<int64_t> &v) noexcept {
            return hash_i64_buf(v.data(), static_cast<int>(v.size()));
        }
        size_t clamp_hdr_bytes_fn(const RangeClamp &rc) noexcept {
            if (!rc.active) return 0u;
            if (rc.lo == -32768LL && rc.hi == 32767LL) return 1u;
            if (rc.lo >= -32768LL && rc.hi <= 32767LL) return 5u;
            return 9u;
        }

        std::vector<uint8_t> serialize_frame_plans(uint8_t common_wb, uint8_t frame_diff, uint8_t decorr_type,
                                                   const std::vector<DecorrEdge> &edges, bool has_post_fir,
                                                   const DecorrEdge &post_edge, const std::vector<int> &ch_order,
                                                   const std::vector<int> &parent_of,
                                                   const std::vector<ChannelPlan> &plans, int n_samples, int preset,
                                                   double decorr_macs, bool used_delay_fir, FrameStats &stats_out,
                                                   ChannelPlanCache *cache, size_t reserve_bytes) {
            int const channels = static_cast<int>(plans.size());
            std::vector<uint8_t> out;
            out.reserve(reserve_bytes);
            uint8_t const hdr0 = static_cast<uint8_t>((common_wb & 0x1Fu) | ((frame_diff & 0x03u) << 5));
            out.push_back(hdr0);
            out.push_back(decorr_type);
            if (decorr_type == 4u || decorr_type == 5u || decorr_type == 6u || decorr_type == 7u) {
                out.push_back(static_cast<uint8_t>(edges.size()));
                for (const auto &e : edges) {
                    out.push_back(e.parent);
                    out.push_back(e.child);
                    out.push_back(static_cast<uint8_t>(e.delay));
                    out.push_back(e.n_taps);
                    for (int t = 0; t < static_cast<int>(e.n_taps); ++t) {
                        push_i16_le(out, e.taps[static_cast<size_t>(t)]);
                    }
                }
            }
            out.push_back(has_post_fir ? 1u : 0u);
            if (has_post_fir) {
                out.push_back(post_edge.parent);
                out.push_back(post_edge.child);
                out.push_back(static_cast<uint8_t>(post_edge.delay));
                out.push_back(post_edge.n_taps);
                for (int t = 0; t < static_cast<int>(post_edge.n_taps); ++t) {
                    push_i16_le(out, post_edge.taps[static_cast<size_t>(t)]);
                }
            }

            double total_macs = decorr_macs;
            uint32_t pitch_sf_cnt = 0;
            uint32_t sparse_sf_cnt = 0;
            uint32_t nlms_ch_cnt = 0;

            for (int ch : ch_order) {
                const auto &pl = plans[static_cast<size_t>(ch)];
                if (pl.all_zero) {
                    out.push_back(0x01u);
                    continue;
                }
                if (!pl.huber_stages.empty()) {
                    nlms_ch_cnt++;
                }
                bool const multi = (pl.sf_lens.size() > 1u);
                uint8_t const ch_hdr = static_cast<uint8_t>(((pl.extra_wb & 0x1Fu) << 1) | (pl.pre_diff ? 0x40u : 0u) |
                                                            (multi ? 0x80u : 0u));
                out.push_back(ch_hdr);

                if (pl.huber_stages.empty() && !pl.range_clamp.active) {
                    out.push_back(0x00u); // compact 1-byte v2-compatible header when neither is active.
                } else {
                    uint8_t const ext_hdr =
                        static_cast<uint8_t>(0x80u | (static_cast<uint8_t>(pl.huber_stages.size()) & 0x07u) |
                                             (pl.range_clamp.active ? 0x08u : 0u));
                    out.push_back(ext_hdr);
                    for (const auto &st : pl.huber_stages) {
                        serialize_huber_stage(st, out);
                    }
                    if (pl.range_clamp.active) {
                        if (pl.range_clamp.lo == -32768LL && pl.range_clamp.hi == 32767LL) {
                            out.push_back(0u);
                        } else if (pl.range_clamp.lo >= -32768LL && pl.range_clamp.hi <= 32767LL) {
                            out.push_back(1u);
                            push_i16_le(out, static_cast<int16_t>(pl.range_clamp.lo));
                            push_i16_le(out, static_cast<int16_t>(pl.range_clamp.hi));
                        } else {
                            out.push_back(2u);
                            rans::push_u32_le(out, static_cast<uint32_t>(static_cast<int32_t>(pl.range_clamp.lo)));
                            rans::push_u32_le(out, static_cast<uint32_t>(static_cast<int32_t>(pl.range_clamp.hi)));
                        }
                    }
                }

                if (multi) {
                    out.push_back(static_cast<uint8_t>(pl.sf_lens.size()));
                    for (size_t i = 0; i + 1u < pl.sf_lens.size(); ++i) {
                        rans::push_u16_le(out, static_cast<uint16_t>(pl.sf_lens[i]));
                    }
                }
                out.insert(out.end(), pl.sf_headers.begin(), pl.sf_headers.end());

                int const p_ch = parent_of[static_cast<size_t>(ch)];
                const int64_t *par_final = (p_ch >= 0 && !plans[static_cast<size_t>(p_ch)].all_zero)
                                               ? plans[static_cast<size_t>(p_ch)].final_residuals.data()
                                               : nullptr;
                EncoderWorkCounter *ew = active_enc_work_slot();
                std::vector<uint8_t> res_bytes;
                bool rans_hit = false;
                uint64_t fh = 0ULL;
                if (cache != nullptr && par_final == nullptr) {
                    fh = hash_i64_vec(pl.final_residuals);
                    for (const auto &re : cache->root_rans) {
                        if (re.final_hash == fh && re.final_res == pl.final_residuals) {
                            res_bytes = re.encoded_bytes;
                            rans_hit = true;
                            break;
                        }
                    }
                }
                if (!rans_hit) {
                    res_bytes = rans::encode_residuals(pl.final_residuals.data(), n_samples, preset, par_final,
                                                       ew ? &ew->rans_candidates : nullptr,
                                                       ew ? &ew->rans_eval_samples : nullptr);
                    if (cache != nullptr && par_final == nullptr) {
                        cache->root_rans.push_back(ChannelPlanCache::RootRansEntry{fh, pl.final_residuals, res_bytes});
                    }
                }
                rans::push_u32_le(out, static_cast<uint32_t>(res_bytes.size()));
                out.insert(out.end(), res_bytes.begin(), res_bytes.end());

                total_macs += pl.macs / static_cast<double>(channels);
                pitch_sf_cnt += pl.pitch_cnt;
                sparse_sf_cnt += pl.sparse_cnt;
            }

            stats_out.decode_macs = total_macs;
            stats_out.pitch_subframes = pitch_sf_cnt;
            stats_out.sparse_subframes = sparse_sf_cnt;
            stats_out.nlms_channels = nlms_ch_cnt;
            stats_out.used_delay_fir = used_delay_fir;
            return out;
        }
    } // namespace

    int intern_channel_sig(ChannelPlanCache &cache, const std::vector<int64_t> &sig) {
        uint64_t const h = hash_i64_vec(sig);
        for (size_t i = 0; i < cache.interned_sigs.size(); ++i) {
            const auto &e = cache.interned_sigs[i];
            if (e.hash == h && e.data == sig) return static_cast<int>(i);
        }
        int const id = static_cast<int>(cache.interned_sigs.size());
        cache.interned_sigs.push_back(ChannelPlanCache::InternedSig{h, sig});
        return id;
    }

    double quick_channel_cost_cached(ChannelPlanCache *cache, const std::vector<int64_t> &sig, int *sig_id_io) {
        if (cache == nullptr) return quick_channel_cost(sig.data(), static_cast<int>(sig.size()));
        int id = (sig_id_io != nullptr && *sig_id_io >= 0) ? *sig_id_io : intern_channel_sig(*cache, sig);
        if (sig_id_io != nullptr) *sig_id_io = id;
        for (const auto &qc : cache->quick_costs) {
            if (qc.sig_id == id) return qc.cost;
        }
        double const cost = quick_channel_cost(sig.data(), static_cast<int>(sig.size()));
        cache->quick_costs.push_back(ChannelPlanCache::QuickCostCacheEntry{id, cost});
        return cost;
    }

    // Encodes (or fast-screens when screen_bytes_out != nullptr) a candidate decorrelated frame topology.
    std::vector<uint8_t> encode_candidate_topology(uint8_t common_wb, uint8_t frame_diff, uint8_t decorr_type,
                                                   const std::vector<DecorrEdge> &edges,
                                                   std::vector<std::vector<int64_t>> work, int n_samples,
                                                   const TakxConfig &cfg, double decorr_macs, bool used_delay_fir,
                                                   FrameStats &stats_out, size_t *screen_bytes_out,
                                                   ChannelPlanCache *cache, WinnerFrameState *winner_out) {
        bool const fast_screen = (screen_bytes_out != nullptr);
        int const channels = static_cast<int>(work.size());
        int const preset = std::clamp(cfg.preset, 0, 4);
        int const max_dp_sf = (RX(SF, 0) > 0) ? RX(SF, 0) : ((preset == 0) ? 1 : ((preset == 1) ? 4 : ((preset == 2) ? 6 : 16)));

        std::vector<int> ch_order, parent_of;
        compute_channel_topology(channels, decorr_type, edges, ch_order, parent_of);

        auto clamp_hdr_bytes = [](const RangeClamp &rc) noexcept -> size_t {
            if (!rc.active) return 0u;
            if (rc.lo == -32768LL && rc.hi == 32767LL) return 1u;
            if (rc.lo >= -32768LL && rc.hi <= 32767LL) return 5u;
            return 9u;
        };

        std::vector<ChannelPlan> plans(static_cast<size_t>(channels));
        std::vector<ChannelPlan> short_plans(static_cast<size_t>(channels));
        std::vector<bool> has_short_plan(static_cast<size_t>(channels), false);

        // 1. Fit temporal predictors per channel in topological order.
        for (int ch : ch_order) {
            auto &pl = plans[static_cast<size_t>(ch)];
            auto &vec = work[static_cast<size_t>(ch)];
            bool const fd_le1 = (frame_diff <= 1u);
            uint64_t sig_hash = 0ULL;
            if (cache != nullptr) {
                sig_hash = hash_i64_vec(vec);
                bool cache_hit = false;
                for (const auto &e : cache->stage1) {
                    if (e.fast_screen == fast_screen && e.frame_diff_le1 == fd_le1 && e.sig_hash == sig_hash &&
                        e.raw_sig == vec) {
                        pl = e.plan;
                        has_short_plan[static_cast<size_t>(ch)] = e.has_short_plan;
                        if (e.has_short_plan) {
                            short_plans[static_cast<size_t>(ch)] = e.short_plan;
                        }
                        cache_hit = true;
                        break;
                    }
                }
                if (cache_hit) continue;
            }
            std::vector<int64_t> raw_sig_copy;
            if (cache != nullptr) raw_sig_copy = vec;

            pl.extra_wb = count_trailing_zeros_channel(vec, pl.all_zero);
            if (pl.all_zero) {
                if (cache != nullptr) {
                    cache->stage1.push_back(ChannelPlanCache::Stage1Entry{
                        fast_screen, fd_le1, sig_hash, std::move(raw_sig_copy), pl, false, {}});
                }
                continue;
            }
            if (pl.extra_wb > 0) {
                for (int i = 0; i < n_samples; ++i) vec[static_cast<size_t>(i)] >>= pl.extra_wb;
            }
            int vec_sig_id = (cache != nullptr) ? intern_channel_sig(*cache, vec) : -1;

            // Detect strictly hard-clipped / brickwalled channels eligible for v2.1 RangeClamp.
            RangeClamp cand_clamp{};
            if (!fast_screen && preset >= 2 && n_samples >= 128) {
                int64_t lo = vec[0], hi = vec[0];
                for (int i = 1; i < n_samples; ++i) {
                    int64_t const v = vec[static_cast<size_t>(i)];
                    if (v < lo) lo = v;
                    if (v > hi) hi = v;
                }
                int64_t const span = hi - lo;
                if (span >= 8192LL && lo >= std::numeric_limits<int32_t>::min() &&
                    hi <= std::numeric_limits<int32_t>::max()) {
                    int exact_hits = 0;
                    for (int i = 0; i < n_samples; ++i) {
                        int64_t const v = vec[static_cast<size_t>(i)];
                        if (v == lo || v == hi) ++exact_hits;
                    }
                    if (exact_hits >= 8) {
                        cand_clamp.active = true;
                        cand_clamp.lo = lo;
                        cand_clamp.hi = hi;
                    }
                }
            }

            std::vector<int64_t> diff_vec;
            int diff_sig_id = -1;
            bool try_diff = (!fast_screen && RX(NODIFF, 0) == 0 && preset >= 1 && n_samples >= 64 && frame_diff <= 1u);
            bool p4_allow_diff = true;
            if (try_diff) {
                diff_vec.resize(static_cast<size_t>(n_samples));
                diff_vec[0] = vec[0];
                bool safe = true;
                for (int i = 1; i < n_samples; ++i) {
                    int64_t const d = vec[static_cast<size_t>(i)] - vec[static_cast<size_t>(i - 1)];
                    if (std::abs(d) > (1LL << 38)) {
                        safe = false;
                        break;
                    }
                    diff_vec[static_cast<size_t>(i)] = d;
                }
                if (!safe) {
                    try_diff = false;
                } else {
                    if (cache != nullptr) diff_sig_id = intern_channel_sig(*cache, diff_vec);
                    double const cv = quick_channel_cost_cached(cache, vec, &vec_sig_id);
                    double const cd = quick_channel_cost_cached(cache, diff_vec, &diff_sig_id);
                    if (cd > cv * 1.03) {
                        p4_allow_diff = false;
                        if (!cfg.max_compression) try_diff = false;
                    }
                }
            }

            struct SubframeFitEntry {
                bool is_diff = false;
                bool clamp_active = false;
                int64_t clamp_lo = 0;
                int64_t clamp_hi = 0;
                int pos = 0;
                int sf_len = 0;
                bool screen_mode = false;
                SubframeModel model;
                std::vector<int64_t> sf_res;
            };
            std::vector<SubframeFitEntry> sf_cache;

            double best_ch_cost = std::numeric_limits<double>::infinity();
            auto eval_channel_variant = [&](const std::vector<int64_t> &sig, int sig_id, bool is_diff,
                                            const RangeClamp &rc, const std::vector<int> &sf_lens, bool screen_mode,
                                            double *cost_out = nullptr) {
                std::vector<int64_t> res_buf(static_cast<size_t>(n_samples));
                std::vector<uint8_t> hdr_buf;
                double sum_hdr_pen = static_cast<double>((sf_lens.size() > 1 ? (1 + 2 * (sf_lens.size() - 1)) : 0) +
                                                         clamp_hdr_bytes(rc)) *
                                     8.0;
                double sum_macs = 0.0;
                uint32_t sum_p = 0, sum_s = 0;
                int pos = 0;
                int64_t const rc_lo = rc.active ? rc.lo : 0LL;
                int64_t const rc_hi = rc.active ? rc.hi : 0LL;
                for (int sf_len : sf_lens) {
                    SubframeModel m;
                    bool hit = false;
                    if (cache != nullptr) {
                        for (const auto &se : cache->subframe_fits) {
                            if (se.sig_id == sig_id && se.clamp_active == rc.active && se.clamp_lo == rc_lo &&
                                se.clamp_hi == rc_hi && se.pos == pos && se.sf_len == sf_len &&
                                se.screen_mode == screen_mode && se.max_order_override == 0) {
                                m = se.model;
                                std::memcpy(res_buf.data() + pos, se.sf_res.data(),
                                            static_cast<size_t>(sf_len) * sizeof(int64_t));
                                hit = true;
                                break;
                            }
                        }
                    } else {
                        for (const auto &se : sf_cache) {
                            if (se.is_diff == is_diff && se.clamp_active == rc.active && se.clamp_lo == rc.lo &&
                                se.clamp_hi == rc.hi && se.pos == pos && se.sf_len == sf_len &&
                                se.screen_mode == screen_mode) {
                                m = se.model;
                                std::memcpy(res_buf.data() + pos, se.sf_res.data(),
                                            static_cast<size_t>(sf_len) * sizeof(int64_t));
                                hit = true;
                                break;
                            }
                        }
                    }
                    if (!hit) {
                        m = fit_subframe_model(sig.data(), pos, sf_len, cfg, rc, res_buf.data() + pos, screen_mode);
                        std::vector<int64_t> sf_r(res_buf.data() + pos, res_buf.data() + pos + sf_len);
                        if (cache != nullptr) {
                            cache->subframe_fits.push_back(ChannelPlanCache::SubframeFitCacheEntry{
                                sig_id, rc.active, rc_lo, rc_hi, pos, sf_len, screen_mode, 0, m, std::move(sf_r)});
                        } else {
                            sf_cache.push_back(SubframeFitEntry{is_diff, rc.active, rc.lo, rc.hi, pos, sf_len,
                                                                screen_mode, m, std::move(sf_r)});
                        }
                    }
                    hdr_buf.insert(hdr_buf.end(), m.hdr_bytes.begin(), m.hdr_bytes.end());
                    sum_hdr_pen += static_cast<double>(m.hdr_bytes.size()) * 8.0 +
                                   std::max(0.0, cfg.decode_complexity_lambda) * static_cast<double>(m.total_taps) *
                                       (static_cast<double>(sf_len) / 1024.0);
                    sum_macs += static_cast<double>(m.total_taps) *
                                (static_cast<double>(sf_len) / static_cast<double>(n_samples));
                    if (m.used_pitch) sum_p++;
                    if (m.used_sparse) sum_s++;
                    pos += sf_len;
                }
                double const res_bits =
                    (!screen_mode && preset >= 2)
                        ? (static_cast<double>(rans::quick_ggd_bytes(res_buf.data(), n_samples)) * 8.0)
                        : rans::estimate_residual_bits(res_buf.data(), n_samples);
                double const total_c = res_bits + sum_hdr_pen;
                if (cost_out != nullptr) *cost_out = total_c;
                if (!screen_mode || fast_screen) {
                    if (total_c < best_ch_cost) {
                        best_ch_cost = total_c;
                        pl.pre_diff = is_diff;
                        pl.range_clamp = rc;
                        pl.sf_lens = sf_lens;
                        pl.sf_headers = std::move(hdr_buf);
                        pl.lpc_residuals = std::move(res_buf);
                        pl.macs = sum_macs;
                        pl.pitch_cnt = sum_p;
                        pl.sparse_cnt = sum_s;
                    }
                }
            };

            struct ChCandSpec {
                const std::vector<int64_t> *sig = nullptr;
                int sig_id = -1;
                bool is_diff = false;
                std::vector<int> sf_lens;
                double sc_cost = 0.0;
            };
            auto dp_splits_cached = [&](const std::vector<int64_t> &sig, int sig_id) -> std::vector<std::vector<int>> {
                if (cache != nullptr) {
                    for (const auto &de : cache->dp_splits) {
                        if (de.sig_id == sig_id && de.max_dp_sf == max_dp_sf && de.fast_mode == fast_screen) {
                            return de.splits;
                        }
                    }
                    auto res = dp_choose_subframe_candidates(sig.data(), n_samples, max_dp_sf, fast_screen);
                    cache->dp_splits.push_back(
                        ChannelPlanCache::DpSplitsCacheEntry{sig_id, max_dp_sf, fast_screen, res});
                    return res;
                }
                return dp_choose_subframe_candidates(sig.data(), n_samples, max_dp_sf, fast_screen);
            };
            std::vector<ChCandSpec> ch_specs;
            auto raw_splits = dp_splits_cached(vec, vec_sig_id);
            if (preset <= 1) {
                ch_specs.push_back({&vec, vec_sig_id, false, std::move(raw_splits[0]), 0.0});
            } else {
                for (auto &sp : raw_splits) {
                    ch_specs.push_back({&vec, vec_sig_id, false, std::move(sp), 0.0});
                    if (fast_screen && ch_specs.size() >= 2u) break;
                }
            }
            if (try_diff) {
                auto diff_splits = dp_splits_cached(diff_vec, diff_sig_id);
                if (preset <= 1) {
                    ch_specs.push_back({&diff_vec, diff_sig_id, true, std::move(diff_splits[0]), 0.0});
                } else {
                    for (auto &sp : diff_splits) {
                        ch_specs.push_back({&diff_vec, diff_sig_id, true, std::move(sp), 0.0});
                    }
                }
            }

            RangeClamp const no_clamp{};
            std::vector<int> best_raw_sf;
            for (const auto &cs : ch_specs) {
                if (!cs.is_diff) {
                    best_raw_sf = cs.sf_lens;
                    break;
                }
            }
            if (fast_screen) {
                for (const auto &cs : ch_specs) {
                    eval_channel_variant(*cs.sig, cs.sig_id, cs.is_diff, no_clamp, cs.sf_lens, true);
                }
            } else if (ch_specs.size() == 1u) {
                eval_channel_variant(*ch_specs[0].sig, ch_specs[0].sig_id, ch_specs[0].is_diff, no_clamp,
                                     ch_specs[0].sf_lens, false);
            } else {
                for (auto &cs : ch_specs) {
                    eval_channel_variant(*cs.sig, cs.sig_id, cs.is_diff, no_clamp, cs.sf_lens, true, &cs.sc_cost);
                }
                std::stable_sort(ch_specs.begin(), ch_specs.end(),
                                 [](const ChCandSpec &a, const ChCandSpec &b) { return a.sc_cost < b.sc_cost; });
                for (const auto &cs : ch_specs) {
                    if (!cs.is_diff) {
                        best_raw_sf = cs.sf_lens;
                        break;
                    }
                }
                int const n_deep =
                    (preset >= 4 && cfg.max_compression) ? std::min<int>(2, static_cast<int>(ch_specs.size())) : 1;
                bool evaluated_raw = false;
                for (int k = 0; k < n_deep; ++k) {
                    if (!ch_specs[static_cast<size_t>(k)].is_diff) evaluated_raw = true;
                    eval_channel_variant(*ch_specs[static_cast<size_t>(k)].sig, ch_specs[static_cast<size_t>(k)].sig_id,
                                         ch_specs[static_cast<size_t>(k)].is_diff, no_clamp,
                                         ch_specs[static_cast<size_t>(k)].sf_lens, false);
                }
                if (!evaluated_raw && (cand_clamp.active || !p4_allow_diff) && !best_raw_sf.empty()) {
                    eval_channel_variant(vec, vec_sig_id, false, no_clamp, best_raw_sf, false);
                }
            }

            // If channel is strictly hard-clipped, test RangeClamp on the winning non-diff subframe plan.
            if (!fast_screen && !pl.pre_diff) best_raw_sf = pl.sf_lens;
            if (!fast_screen && cand_clamp.active && !best_raw_sf.empty()) {
                eval_channel_variant(vec, vec_sig_id, false, cand_clamp, best_raw_sf, false);
            }

            // Short-LPC (P <= 24) competitor to pair with Deep Cascaded Huber-NLMS on non-stationary frames.
            if (!fast_screen && cfg.enable_nlms && RX(NOSHORT, 0) == 0 && preset >= 2 && n_samples >= 2048 &&
                pl.macs > (preset >= 3 ? 36.0 : 48.0)) {
                auto &sp = short_plans[static_cast<size_t>(ch)];
                sp.all_zero = false;
                sp.extra_wb = pl.extra_wb;
                sp.pre_diff = false;
                sp.range_clamp = pl.range_clamp;
                sp.sf_lens = {n_samples};
                sp.lpc_residuals.resize(static_cast<size_t>(n_samples));
                int64_t const sp_lo = sp.range_clamp.active ? sp.range_clamp.lo : 0LL;
                int64_t const sp_hi = sp.range_clamp.active ? sp.range_clamp.hi : 0LL;
                SubframeModel sm;
                bool hit = false;
                if (cache != nullptr) {
                    for (const auto &se : cache->subframe_fits) {
                        if (se.sig_id == vec_sig_id && se.clamp_active == sp.range_clamp.active &&
                            se.clamp_lo == sp_lo && se.clamp_hi == sp_hi && se.pos == 0 && se.sf_len == n_samples &&
                            !se.screen_mode && se.max_order_override == 24) {
                            sm = se.model;
                            std::memcpy(sp.lpc_residuals.data(), se.sf_res.data(),
                                        static_cast<size_t>(n_samples) * sizeof(int64_t));
                            hit = true;
                            break;
                        }
                    }
                }
                if (!hit) {
                    sm = fit_subframe_model(vec.data(), 0, n_samples, cfg, sp.range_clamp, sp.lpc_residuals.data(),
                                            false, 24);
                    if (cache != nullptr) {
                        cache->subframe_fits.push_back(
                            ChannelPlanCache::SubframeFitCacheEntry{vec_sig_id, sp.range_clamp.active, sp_lo, sp_hi, 0,
                                                                    n_samples, false, 24, sm, sp.lpc_residuals});
                    }
                }
                sp.sf_headers = std::move(sm.hdr_bytes);
                sp.macs = static_cast<double>(sm.total_taps);
                sp.pitch_cnt = sm.used_pitch ? 1u : 0u;
                sp.sparse_cnt = sm.used_sparse ? 1u : 0u;
                has_short_plan[static_cast<size_t>(ch)] = true;
            }

            if (cache != nullptr) {
                cache->stage1.push_back(ChannelPlanCache::Stage1Entry{
                    fast_screen, fd_le1, sig_hash, std::move(raw_sig_copy), pl, has_short_plan[static_cast<size_t>(ch)],
                    has_short_plan[static_cast<size_t>(ch)] ? short_plans[static_cast<size_t>(ch)] : ChannelPlan{}});
            }
        }

        if (fast_screen) {
            size_t est_bytes = 3u; // hdr0 + decorr_type + post_fir_flag
            if (decorr_type == 4u || decorr_type == 5u || decorr_type == 6u || decorr_type == 7u) {
                est_bytes += 1u;
                for (const auto &e : edges) est_bytes += 4u + static_cast<size_t>(e.n_taps) * 2u;
            }
            double sum_macs = decorr_macs;
            for (int ch : ch_order) {
                const auto &pl = plans[static_cast<size_t>(ch)];
                if (pl.all_zero) {
                    est_bytes += 1u;
                    continue;
                }
                est_bytes += 2u + (pl.sf_lens.size() > 1u ? (1u + (pl.sf_lens.size() - 1u) * 2u) : 0u);
                est_bytes += pl.sf_headers.size() + 4u;
                est_bytes +=
                    static_cast<size_t>((rans::estimate_residual_bits(pl.lpc_residuals.data(), n_samples) + 7.0) / 8.0);
                sum_macs += pl.macs / static_cast<double>(channels);
            }
            if (cfg.decode_complexity_lambda > 0.0) {
                est_bytes += static_cast<size_t>(
                    std::llround(cfg.decode_complexity_lambda * sum_macs * (static_cast<double>(n_samples) / 8192.0)));
            }
            *screen_bytes_out = est_bytes;
            return {};
        }

        // 2. Optional Post-LPC Residual Cross-Channel Delay-FIR (exact-byte gated).
        bool has_post_fir = false;
        DecorrEdge post_edge;
        if (channels == 2 && preset >= 2 && RX(NOPOST, 0) == 0 && n_samples >= 128 && !plans[0].all_zero && !plans[1].all_zero &&
            (cfg.max_decode_taps == 0 || cfg.max_decode_taps >= 16)) {
            int const p_ch = ch_order[0];
            int const c_ch = ch_order[1];
            std::vector<int> post_taps_list;
            if (preset >= 4 && cfg.max_compression) {
                post_taps_list = {23, 31};
            } else if (preset >= 4) {
                post_taps_list = {23};
            } else if (preset == 3) {
                post_taps_list = {15};
            } else {
                post_taps_list = {9};
            }
            int const max_d = (preset >= 3) ? kMaxDecorrDelay : 8;
            size_t const base_bytes =
                rans::quick_ggd_bytes(plans[static_cast<size_t>(c_ch)].lpc_residuals.data(), n_samples);
            WhitenedPair wp_post;
            if (post_taps_list.size() > 1u) {
                prewhiten_stereo_pair(plans[static_cast<size_t>(p_ch)].lpc_residuals,
                                      plans[static_cast<size_t>(c_ch)].lpc_residuals, wp_post);
            }
            size_t best_post_cost = base_bytes;
            DecorrEdge best_post_edge;
            std::vector<int64_t> best_post_r;
            for (int const post_taps : post_taps_list) {
                size_t const fir_hdr_bytes =
                    static_cast<size_t>(4 + post_taps * 2) +
                    static_cast<size_t>(
                        std::llround(std::max(0.0, cfg.decode_complexity_lambda) * static_cast<double>(post_taps) *
                                     (static_cast<double>(n_samples) / 8192.0)));
                DecorrEdge cand_e;
                cand_e.parent = static_cast<uint8_t>(p_ch);
                cand_e.child = static_cast<uint8_t>(c_ch);
                std::vector<int64_t> cand_r;
                if (fit_cross_channel_fir(plans[static_cast<size_t>(p_ch)].lpc_residuals,
                                          plans[static_cast<size_t>(c_ch)].lpc_residuals, max_d, post_taps, cand_e,
                                          cand_r, false, post_taps_list.size() > 1u ? &wp_post : nullptr)) {
                    size_t const new_bytes = rans::quick_ggd_bytes(cand_r.data(), n_samples);
                    size_t const cand_cost = new_bytes + fir_hdr_bytes;
                    if (cand_cost + 2u < base_bytes && (!has_post_fir || cand_cost < best_post_cost)) {
                        has_post_fir = true;
                        best_post_cost = cand_cost;
                        best_post_edge = cand_e;
                        best_post_r = std::move(cand_r);
                    }
                }
            }
            if (has_post_fir) {
                post_edge = best_post_edge;
                plans[static_cast<size_t>(c_ch)].lpc_residuals = std::move(best_post_r);
                used_delay_fir = true;
                decorr_macs += static_cast<double>(post_edge.n_taps) / 2.0;
            }
        }

        // 3. Stage 4 (v2.1): Per-Channel Monotonic Exact-Byte Gated Cascaded Block-Tiled Huber-NLMS.
        auto fit_huber_cascade = [&](const std::vector<int64_t> &base_res, const int64_t *par_ptr,
                                     const int64_t *par_final, double base_macs, bool allow_both_dirs,
                                     std::vector<HuberNlmsStage> &stages_out, std::vector<int64_t> &final_out,
                                     double &added_macs_out, size_t &final_ggd_bytes_out) {
            stages_out.clear();
            final_out = base_res;
            added_macs_out = 0.0;
            final_ggd_bytes_out = rans::quick_ggd_bytes(final_out.data(), n_samples);

            if (!cfg.enable_nlms || (preset == 0 && RX(NLMS0, 0) == 0) || n_samples < 128) return;

            double const lam = std::max(0.0, cfg.decode_complexity_lambda);
            auto exact_res_bytes = [&](const std::vector<int64_t> &r) -> size_t {
                if (cache != nullptr && par_final == nullptr) {
                    uint64_t const fh = hash_i64_vec(r);
                    for (const auto &re : cache->root_rans) {
                        if (re.final_hash == fh && re.final_res == r) return re.encoded_bytes.size();
                    }
                    EncoderWorkCounter *ew = active_enc_work_slot();
                    auto enc = rans::encode_residuals(r.data(), n_samples, preset, nullptr,
                                                      ew ? &ew->rans_candidates : nullptr,
                                                      ew ? &ew->rans_eval_samples : nullptr);
                    size_t const sz = enc.size();
                    cache->root_rans.push_back(ChannelPlanCache::RootRansEntry{fh, r, std::move(enc)});
                    return sz;
                }
                EncoderWorkCounter *ew = active_enc_work_slot();
                return rans::encode_residuals(r.data(), n_samples, preset, par_final,
                                              ew ? &ew->rans_candidates : nullptr,
                                              ew ? &ew->rans_eval_samples : nullptr)
                    .size();
            };
            std::vector<int64_t> cand_buf(static_cast<size_t>(n_samples));
            std::vector<int64_t> best_stage_buf(static_cast<size_t>(n_samples));

            auto cascade_cost_bytes = [&](const std::vector<HuberNlmsStage> &sts, size_t ggd_b) -> size_t {
                size_t c = ggd_b + sts.size() * size_t{3};
                if (lam > 0.0) {
                    for (const auto &s : sts) {
                        int const T = kHuberTaps[s.tap_code & 7u];
                        c += static_cast<size_t>(
                            std::llround(lam * static_cast<double>(T) * (static_cast<double>(n_samples) / 8192.0)));
                    }
                }
                return c;
            };

            struct HoistedRegKey {
                const int64_t *src = nullptr;
                uint64_t gen = 0ULL;
                int T = 0;
                bool is_cross = false;
                int8_t shift_s = 0;
                bool operator==(const HoistedRegKey &) const = default;
            };
            struct HoistedRegEntry {
                HoistedRegKey key;
                std::vector<int16_t> reg;
                uint64_t init_E = 0ULL;
            };
            std::vector<HoistedRegEntry> reg_cache;
            uint64_t buf_gen = 0ULL;
            uint64_t next_gen = 1ULL;
            thread_local std::vector<std::vector<int64_t>> tl_nlms_outs;

            auto huber_stages_eq = [](const std::vector<HuberNlmsStage> &a,
                                      const std::vector<HuberNlmsStage> &b) noexcept -> bool {
                if (a.size() != b.size()) return false;
                for (size_t i = 0; i < a.size(); ++i) {
                    if (a[i].tap_code != b[i].tap_code || a[i].mu_code != b[i].mu_code ||
                        a[i].batch_code != b[i].batch_code || a[i].leak != b[i].leak || a[i].shift_s != b[i].shift_s ||
                        a[i].huber_code != b[i].huber_code || a[i].init_reg_code != b[i].init_reg_code) {
                        return false;
                    }
                }
                return true;
            };
            struct StageSearchMemo {
                uint64_t in_hash = 0ULL;
                std::vector<int64_t> in_buf;
                std::vector<HuberNlmsStage> elig;
                bool improved = false;
                HuberNlmsStage best_st{};
                std::vector<int64_t> best_buf;
                double added_macs = 0.0;
                size_t new_ggd = 0;
            };
            std::vector<StageSearchMemo> stage_memos;

            auto run_cascade = [&](bool long_to_short, std::vector<HuberNlmsStage> &st_out,
                                   std::vector<int64_t> &buf_out, double &macs_out, size_t &ggd_out,
                                   bool skip_stl_long = false, size_t *stage1_gain_out = nullptr) {
                st_out.clear();
                buf_out = base_res;
                buf_gen = 0ULL;
                macs_out = 0.0;
                ggd_out = rans::quick_ggd_bytes(buf_out.data(), n_samples);

                auto run_stage_search = [&](const std::vector<HuberNlmsStage> &cands) -> bool {
                    std::vector<HuberNlmsStage> elig;
                    elig.reserve(cands.size());
                    unsigned rx_i = 0;
                    unsigned rx_mask = (preset == 2) ? static_cast<unsigned>(cands.size() == 8u ? RX(NC1, 255) : (cands.size() == 4u ? RX(NC2, 15) : RX(NC3, 3)))
                                                           : ((preset == 1) ? static_cast<unsigned>(RX(NL1, 7)) : ~0u);
                    if (cands.size() == 1u) rx_mask = ~0u;
                    for (const auto &st : cands) {
                        if (((rx_mask >> (rx_i++)) & 1u) == 0u) continue;
                        int const T = kHuberTaps[st.tap_code & 7u];
                        if (kHuberIsCross[st.tap_code & 7u] && par_ptr == nullptr) continue;
                        if (cfg.max_decode_taps > 0 &&
                            static_cast<int>(base_macs + macs_out) + T > cfg.max_decode_taps) {
                            continue;
                        }
                        elig.push_back(st);
                    }
                    if (elig.empty()) return false;

                    uint64_t const cur_in_hash = hash_i64_vec(buf_out);
                    for (const auto &sm : stage_memos) {
                        if (sm.in_hash == cur_in_hash && huber_stages_eq(sm.elig, elig) && sm.in_buf == buf_out) {
                            if (!sm.improved) return false;
                            st_out.push_back(sm.best_st);
                            buf_out = sm.best_buf;
                            buf_gen = next_gen++;
                            macs_out += sm.added_macs;
                            ggd_out = sm.new_ggd;
                            return true;
                        }
                    }

                    double best_est = rans::estimate_residual_bits(buf_out.data(), n_samples);
                    bool found = false;
                    HuberNlmsStage best_st{};

                    auto get_reg = [&](const HuberNlmsStage &st) -> const HoistedRegEntry & {
                        int const T = kHuberTaps[st.tap_code & 7u];
                        bool const is_cross = kHuberIsCross[st.tap_code & 7u];
                        const int64_t *src = is_cross ? par_ptr : buf_out.data();
                        const int64_t *key_src = is_cross ? par_ptr : ((buf_gen == 0ULL) ? base_res.data() : nullptr);
                        HoistedRegKey const key{key_src, is_cross ? 0ULL : buf_gen, T, is_cross, st.shift_s};
                        for (const auto &re : reg_cache) {
                            if (re.key == key) return re;
                        }
                        reg_cache.emplace_back();
                        auto &entry = reg_cache.back();
                        entry.key = key;
                        prepare_huber_nlms_reg(src, n_samples, T, is_cross, static_cast<int>(st.shift_s), entry.reg,
                                               entry.init_E);
                        return entry;
                    };

                    if (elig.size() >= 3u && n_samples >= 512) {
                        // Exact causal prefix racing: race on [0, p1), skip initial cold-start warmup for scoring,
                        // keep upper half of candidates, and continue survivors without restarting.
                        int const p1 = std::max(64, (n_samples / 8) & ~7);
                        size_t const m = elig.size();
                        std::vector<HuberNlmsState> states(m);
                        if (tl_nlms_outs.size() < m) tl_nlms_outs.resize(m);
                        auto &outs = tl_nlms_outs;
                        std::vector<size_t> active(m);
                        for (size_t i = 0; i < m; ++i) active[i] = i;

                        auto rank_active = [&](int end_pos) {
                            int max_t = 0;
                            for (size_t idx : active) max_t = std::max(max_t, kHuberTaps[elig[idx].tap_code & 7u]);
                            int const warm_cap = (preset == 3 && max_t >= 256) ? 512 : 128;
                            int const warm = std::min(end_pos / 4, warm_cap);
                            int const eval_len = end_pos - warm;
                            std::vector<std::pair<double, size_t>> scores;
                            scores.reserve(active.size());
                            for (size_t idx : active) {
                                int const T = kHuberTaps[elig[idx].tap_code & 7u];
                                double const frac = static_cast<double>(eval_len) / static_cast<double>(n_samples);
                                double const pen_p = 24.0 * frac + lam * static_cast<double>(T) *
                                                                       (static_cast<double>(eval_len) / 1024.0);
                                double const psc =
                                    rans::estimate_residual_bits(outs[idx].data() + warm, eval_len) + pen_p;
                                scores.push_back({psc, idx});
                            }
                            std::stable_sort(scores.begin(), scores.end(), [](const auto &a, const auto &b) {
                                return (a.first != b.first) ? (a.first < b.first) : (a.second < b.second);
                            });
                            return scores;
                        };

                        for (size_t idx : active) {
                            const auto &st = elig[idx];
                            int const T = kHuberTaps[st.tap_code & 7u];
                            const auto &re = get_reg(st);
                            outs[idx].resize(static_cast<size_t>(p1));
                            states[idx].E = re.init_E;
                            count_nlms_cand(2ULL * static_cast<uint64_t>(T) * static_cast<uint64_t>(p1));
                            run_huber_nlms_encode_range(buf_out.data(), re.reg.data(), outs[idx].data(), 0, p1,
                                                        n_samples, st, states[idx]);
                        }
                        {
                            auto scores = rank_active(p1);
                            int max_t = 0;
                            for (size_t idx : active) max_t = std::max(max_t, kHuberTaps[elig[idx].tap_code & 7u]);
                            size_t const n_keep =
                                (preset == 3 && active.size() >= size_t{6})
                                    ? ((max_t >= 256)
                                           ? std::max<size_t>(size_t{2}, active.size() / size_t{3})
                                           : std::max<size_t>(size_t{3},
                                                              (active.size() + size_t{1}) / size_t{2} - size_t{1}))
                                    : ((active.size() + size_t{1}) / size_t{2});
                            active.resize(n_keep);
                            for (size_t r = 0; r < n_keep; ++r) active[r] = scores[r].second;
                        }
                        for (size_t idx : active) outs[idx].resize(static_cast<size_t>(n_samples));

                        uint64_t const rem_samples = static_cast<uint64_t>(n_samples) - static_cast<uint64_t>(p1);
                        for (size_t idx : active) {
                            const auto &st = elig[idx];
                            int const T = kHuberTaps[st.tap_code & 7u];
                            const auto &re = get_reg(st);
                            add_nlms_macs(2ULL * static_cast<uint64_t>(T) * rem_samples);
                            run_huber_nlms_encode_range(buf_out.data(), re.reg.data(), outs[idx].data(), p1, n_samples,
                                                        n_samples, st, states[idx]);
                            double const pen_bits =
                                24.0 + lam * static_cast<double>(T) * (static_cast<double>(n_samples) / 1024.0);
                            double const eb = rans::estimate_residual_bits(outs[idx].data(), n_samples) + pen_bits;
                            if (eb + 4.0 < best_est) {
                                best_est = eb;
                                best_st = st;
                                best_stage_buf.assign(outs[idx].data(), outs[idx].data() + n_samples);
                                found = true;
                            }
                        }
                    } else {
                        for (const auto &st : elig) {
                            int const T = kHuberTaps[st.tap_code & 7u];
                            const auto &re = get_reg(st);
                            HuberNlmsState state{};
                            state.E = re.init_E;
                            count_nlms_cand(2ULL * static_cast<uint64_t>(T) * static_cast<uint64_t>(n_samples));
                            run_huber_nlms_encode_range(buf_out.data(), re.reg.data(), cand_buf.data(), 0, n_samples,
                                                        n_samples, st, state);
                            double const pen_bits =
                                24.0 + lam * static_cast<double>(T) * (static_cast<double>(n_samples) / 1024.0);
                            double const eb = rans::estimate_residual_bits(cand_buf.data(), n_samples) + pen_bits;
                            if (eb + 4.0 < best_est) {
                                best_est = eb;
                                best_st = st;
                                best_stage_buf = cand_buf;
                                found = true;
                            }
                        }
                    }
                    if (!found) {
                        stage_memos.push_back(
                            StageSearchMemo{cur_in_hash, buf_out, std::move(elig), false, {}, {}, 0.0, 0});
                        return false;
                    }

                    // Monotonic exact-byte gate via quick_ggd_bytes (3-byte stage header + optional complexity
                    // penalty).
                    int const T = kHuberTaps[best_st.tap_code & 7u];
                    size_t const new_bytes = rans::quick_ggd_bytes(best_stage_buf.data(), n_samples);
                    size_t const pen_bytes =
                        3u + static_cast<size_t>(std::llround(lam * static_cast<double>(T) *
                                                              (static_cast<double>(n_samples) / 8192.0)));
                    if (new_bytes + pen_bytes < ggd_out) {
                        double const dm = static_cast<double>(T) * ((best_st.batch_code == 0u) ? 0.55 : 0.35);
                        stage_memos.push_back(StageSearchMemo{cur_in_hash, buf_out, std::move(elig), true, best_st,
                                                              best_stage_buf, dm, new_bytes});
                        st_out.push_back(best_st);
                        buf_out = best_stage_buf;
                        buf_gen = next_gen++;
                        macs_out += dm;
                        ggd_out = new_bytes;
                        return true;
                    }
                    stage_memos.push_back(
                        StageSearchMemo{cur_in_hash, buf_out, std::move(elig), false, {}, {}, 0.0, 0});
                    return false;
                };

                bool used_cross = false;
                static char const *const rx_fixc = std::getenv("RX_FIXC");
                if (rx_fixc != nullptr) {
                    for (const char *p = rx_fixc; *p != 0;) {
                        int v[4] = {0, 3, 1, 4};
                        for (int k = 0; k < 4 && *p != 0 && *p != ','; ++k) {
                            char *e = nullptr;
                            v[k] = static_cast<int>(std::strtol(p, &e, 10));
                            p = (*e == ':') ? e + 1 : e;
                        }
                        if (*p == ',') ++p;
                        bool const cross = kHuberIsCross[v[0] & 7];
                        if (cross && par_ptr == nullptr) continue;
                        int8_t const sh = choose_huber_shift_s(buf_out.data(), n_samples, cross ? par_ptr : nullptr);
                        (void)run_stage_search({HuberNlmsStage{static_cast<uint8_t>(v[0]), static_cast<uint8_t>(v[1]), static_cast<uint8_t>(v[2]), false, sh, 4u,
                                                               static_cast<uint8_t>(v[3])}});
                    }
                } else if (preset <= 1) {
                    int8_t const sh = choose_huber_shift_s(buf_out.data(), n_samples, nullptr);
                    std::vector<HuberNlmsStage> c1 = {
                        {1u, 3u, 1u, false, sh, 4u, 3u},
                        {2u, 3u, 1u, false, sh, 4u, 3u},
                        {2u, 5u, 1u, false, sh, 4u, 3u},
                    };
                    (void)run_stage_search(c1);
                } else if (preset == 2) {
                    // Stage 1: Zero-lag 16t B=1 (single YMM register) + fast B=8 (16t/32t/64t)
                    {
                        int8_t const sh = choose_huber_shift_s(buf_out.data(), n_samples, nullptr);
                        std::vector<HuberNlmsStage> c1;
                        for (uint8_t mc : {uint8_t{3u}, uint8_t{5u}}) {
                            c1.push_back({0u, mc, 0u, false, sh, 4u, 2u}); // 16t B=1.
                            c1.push_back({0u, mc, 1u, false, sh, 4u, 2u});
                            c1.push_back({1u, mc, 1u, false, sh, 4u, 3u});
                            c1.push_back({2u, mc, 1u, false, sh, 4u, 3u});
                        }
                        (void)run_stage_search(c1);
                    }
                    // Stage 2: Stacked B=8 longer tracker (64t/128t)
                    {
                        int8_t const sh = choose_huber_shift_s(buf_out.data(), n_samples, nullptr);
                        std::vector<HuberNlmsStage> c2;
                        for (uint8_t tc : {uint8_t{2u}, uint8_t{3u}}) {
                            for (uint8_t mc : {uint8_t{2u}, uint8_t{4u}}) {
                                c2.push_back({tc, mc, 1u, false, sh, 4u, 3u});
                            }
                        }
                        (void)run_stage_search(c2);
                    }
                    // Stage 3 (child channel only, no triangular feedback dependency): 32-tap cross-channel.
                    if (par_ptr != nullptr) {
                        int8_t const sh_c = choose_huber_shift_s(buf_out.data(), n_samples, par_ptr);
                        std::vector<HuberNlmsStage> cc;
                        for (uint8_t mc : {uint8_t{2u}, uint8_t{4u}}) {
                            cc.push_back({6u, mc, 1u, false, sh_c, 4u, 3u});
                        }
                        (void)run_stage_search(cc);
                    }
                } else if (preset == 3) {
                    auto run_p3_short = [&](bool with_fallback_cross) {
                        int8_t const sh = choose_huber_shift_s(buf_out.data(), n_samples, nullptr);
                        int8_t const sh_c =
                            (par_ptr != nullptr) ? choose_huber_shift_s(buf_out.data(), n_samples, par_ptr) : sh;
                        std::vector<HuberNlmsStage> cs;
                        for (uint8_t mc : {uint8_t{3u}, uint8_t{5u}, uint8_t{6u}}) {
                            cs.push_back({0u, mc, 0u, false, sh, 4u, 4u});
                            cs.push_back({0u, mc, 1u, false, sh, 4u, 4u});
                            cs.push_back({1u, mc, 1u, false, sh, 4u, 4u});
                        }
                        if (with_fallback_cross && par_ptr != nullptr && !used_cross) {
                            for (uint8_t mc : {uint8_t{2u}, uint8_t{4u}}) {
                                cs.push_back({7u, mc, 1u, false, sh_c, 4u, 4u});
                            }
                        }
                        (void)run_stage_search(cs);
                    };
                    auto run_p3_mid = [&]() {
                        int8_t const sh = choose_huber_shift_s(buf_out.data(), n_samples, nullptr);
                        int8_t const sh_c =
                            (par_ptr != nullptr) ? choose_huber_shift_s(buf_out.data(), n_samples, par_ptr) : sh;
                        std::vector<HuberNlmsStage> c2;
                        for (uint8_t tc : {uint8_t{2u}, uint8_t{3u}}) {
                            for (uint8_t mc : {uint8_t{2u}, uint8_t{4u}}) {
                                c2.push_back({tc, mc, 1u, false, sh, 4u, 4u});
                            }
                        }
                        if (par_ptr != nullptr) {
                            for (uint8_t tc : {uint8_t{6u}, uint8_t{7u}}) {
                                for (uint8_t mc : {uint8_t{2u}, uint8_t{4u}}) {
                                    c2.push_back({tc, mc, 1u, false, sh_c, 4u, 4u});
                                }
                            }
                        }
                        if (run_stage_search(c2) && kHuberIsCross[st_out.back().tap_code & 7u]) {
                            used_cross = true;
                        }
                    };
                    auto run_p3_stage4 = [&]() {
                        int8_t const sh = choose_huber_shift_s(buf_out.data(), n_samples, nullptr);
                        int8_t const sh_c =
                            (par_ptr != nullptr) ? choose_huber_shift_s(buf_out.data(), n_samples, par_ptr) : sh;
                        std::vector<HuberNlmsStage> c4;
                        if (par_ptr != nullptr && !used_cross) {
                            for (uint8_t mc : {uint8_t{2u}, uint8_t{4u}}) {
                                c4.push_back({7u, mc, 1u, false, sh_c, 4u, 4u});
                            }
                            if (run_stage_search(c4) && kHuberIsCross[st_out.back().tap_code & 7u]) {
                                used_cross = true;
                            }
                        } else if (par_ptr == nullptr) {
                            for (uint8_t mc : {uint8_t{2u}, uint8_t{4u}}) {
                                c4.push_back({0u, mc, 0u, false, sh, 0u, 4u});
                            }
                            (void)run_stage_search(c4);
                        }
                    };
                    if (long_to_short) {
                        size_t const pre_s1_ggd = ggd_out;
                        // Stage 1: Long harmonic tracker (256t/512t B=8)
                        {
                            int8_t const sh = choose_huber_shift_s(buf_out.data(), n_samples, nullptr);
                            std::vector<HuberNlmsStage> c1;
                            for (uint8_t tc : {uint8_t{4u}, uint8_t{5u}}) {
                                for (uint8_t mc : {uint8_t{1u}, uint8_t{3u}}) {
                                    c1.push_back({tc, mc, 1u, false, sh, 4u, 5u});
                                    c1.push_back({tc, mc, 1u, true, sh, 4u, 5u});
                                }
                            }
                            (void)run_stage_search(c1);
                        }
                        if (stage1_gain_out != nullptr) {
                            *stage1_gain_out = (ggd_out < pre_s1_ggd) ? (pre_s1_ggd - ggd_out) : size_t{0};
                        }
                        // Stage 2: Mid/long tracker (64t/128t) + optional cross-channel (32c/64c)
                        run_p3_mid();
                        // Stage 3: Fast short tracker (16t/32t)
                        run_p3_short(false);
                        // Stage 4: Cross-channel 64c fallback or fine 16t B=1 root polish (primary plan only)
                        if (allow_both_dirs) run_p3_stage4();
                    } else {
                        // Stage 1: Fast short tracker (16t B=4/8, 32t B=8)
                        run_p3_short(false);
                        // Stage 2: Mid/long tracker (64t/128t B=8) + optional cross-channel (32c/64c B=8)
                        run_p3_mid();
                        // Stage 3: Long harmonic tracker (256t B=8) when not skipped
                        if (!skip_stl_long) {
                            int8_t const sh = choose_huber_shift_s(buf_out.data(), n_samples, nullptr);
                            std::vector<HuberNlmsStage> c3;
                            for (uint8_t mc : {uint8_t{1u}, uint8_t{3u}}) {
                                c3.push_back({4u, mc, 1u, false, sh, 4u, 5u});
                                c3.push_back({4u, mc, 1u, true, sh, 4u, 5u});
                            }
                            (void)run_stage_search(c3);
                        }
                    }
                } else {
                    // preset == 4 / -p4m: Up to 4 stages with deep hyperparameter tuning.
                    auto run_p4_short = [&]() {
                        int8_t const sh = choose_huber_shift_s(buf_out.data(), n_samples, nullptr);
                        std::vector<HuberNlmsStage> c1;
                        for (uint8_t tc : {uint8_t{0u}, uint8_t{1u}}) {
                            for (uint8_t mc : {uint8_t{3u}, uint8_t{5u}, uint8_t{6u}}) {
                                c1.push_back({tc, mc, 0u, false, sh, 4u, 4u});
                                c1.push_back({tc, mc, 1u, false, sh, 4u, 4u});
                            }
                        }
                        (void)run_stage_search(c1);
                    };
                    auto run_p4_mid = [&]() {
                        int8_t const sh = choose_huber_shift_s(buf_out.data(), n_samples, nullptr);
                        int8_t const sh_c =
                            (par_ptr != nullptr) ? choose_huber_shift_s(buf_out.data(), n_samples, par_ptr) : sh;
                        std::vector<HuberNlmsStage> c2;
                        for (uint8_t tc : {uint8_t{2u}, uint8_t{3u}}) {
                            for (uint8_t mc : {uint8_t{2u}, uint8_t{4u}, uint8_t{5u}}) {
                                c2.push_back({tc, mc, 1u, false, sh, 4u, 4u});
                            }
                        }
                        if (par_ptr != nullptr) {
                            for (uint8_t tc : {uint8_t{6u}, uint8_t{7u}}) {
                                for (uint8_t mc : {uint8_t{2u}, uint8_t{4u}}) {
                                    c2.push_back({tc, mc, 1u, false, sh_c, 4u, 4u});
                                }
                            }
                        }
                        if (run_stage_search(c2) && kHuberIsCross[st_out.back().tap_code & 7u]) {
                            used_cross = true;
                        }
                    };
                    auto run_p4_long = [&]() {
                        int8_t const sh = choose_huber_shift_s(buf_out.data(), n_samples, nullptr);
                        std::vector<HuberNlmsStage> c3;
                        for (uint8_t tc : {uint8_t{4u}, uint8_t{5u}}) {
                            for (uint8_t mc : {uint8_t{1u}, uint8_t{2u}, uint8_t{3u}}) {
                                c3.push_back({tc, mc, 1u, false, sh, 4u, 5u});
                                c3.push_back({tc, mc, 1u, true, sh, 4u, 5u});
                            }
                        }
                        (void)run_stage_search(c3);
                    };
                    if (long_to_short) {
                        run_p4_long();
                        run_p4_mid();
                        run_p4_short();
                    } else {
                        run_p4_short();
                        run_p4_mid();
                        run_p4_long();
                    }
                    // Stage 4: Cross-channel (32c/64c) on child, or fine residual polish (16t/64t) on root.
                    {
                        int8_t const sh = choose_huber_shift_s(buf_out.data(), n_samples, nullptr);
                        int8_t const sh_c =
                            (par_ptr != nullptr) ? choose_huber_shift_s(buf_out.data(), n_samples, par_ptr) : sh;
                        std::vector<HuberNlmsStage> c4;
                        if (par_ptr != nullptr && !used_cross) {
                            for (uint8_t tc : {uint8_t{6u}, uint8_t{7u}}) {
                                for (uint8_t mc : {uint8_t{2u}, uint8_t{4u}, uint8_t{6u}}) {
                                    c4.push_back({tc, mc, 1u, false, sh_c, 4u, 4u});
                                }
                            }
                        } else {
                            for (uint8_t tc : {uint8_t{0u}, uint8_t{2u}}) {
                                for (uint8_t mc : {uint8_t{2u}, uint8_t{4u}}) {
                                    c4.push_back({tc, mc, 0u, false, sh, 0u, 4u});
                                    c4.push_back({tc, mc, 1u, true, sh, 3u, 5u});
                                }
                            }
                        }
                        (void)run_stage_search(c4);
                    }
                }
            };

            if (std::getenv("RX_FIXC") != nullptr) {
                run_cascade(true, stages_out, final_out, added_macs_out, final_ggd_bytes_out);
            } else if (preset == 3) {
                size_t s1_gain = 0;
                run_cascade(true, stages_out, final_out, added_macs_out, final_ggd_bytes_out, false, &s1_gain);
                if (allow_both_dirs) {
                    std::vector<HuberNlmsStage> stl_stages;
                    std::vector<int64_t> stl_out;
                    double stl_macs = 0.0;
                    size_t stl_ggd = 0;
                    run_cascade(false, stl_stages, stl_out, stl_macs, stl_ggd, s1_gain == 0u, nullptr);
                    size_t const c_stl = cascade_cost_bytes(stl_stages, stl_ggd);
                    size_t const c_best = cascade_cost_bytes(stages_out, final_ggd_bytes_out);
                    bool take_stl = (c_stl < c_best);
                    if (lam == 0.0 && std::abs(static_cast<int64_t>(c_stl) - static_cast<int64_t>(c_best)) <= 64LL) {
                        if (huber_stages_eq(stl_stages, stages_out)) {
                            take_stl = false;
                        } else {
                            size_t const ex_stl = exact_res_bytes(stl_out) + stl_stages.size() * size_t{3};
                            size_t const ex_best = exact_res_bytes(final_out) + stages_out.size() * size_t{3};
                            take_stl = (ex_stl < ex_best);
                        }
                    }
                    if (take_stl) {
                        stages_out = std::move(stl_stages);
                        final_out = std::move(stl_out);
                        added_macs_out = stl_macs;
                        final_ggd_bytes_out = stl_ggd;
                    }
                }
            } else {
                run_cascade(false, stages_out, final_out, added_macs_out, final_ggd_bytes_out);
                if (preset >= 4) {
                    std::vector<HuberNlmsStage> lts_stages;
                    std::vector<int64_t> lts_out;
                    double lts_macs = 0.0;
                    size_t lts_ggd = 0;
                    run_cascade(true, lts_stages, lts_out, lts_macs, lts_ggd);
                    size_t const c_lts = cascade_cost_bytes(lts_stages, lts_ggd);
                    size_t const c_best = cascade_cost_bytes(stages_out, final_ggd_bytes_out);
                    bool take_lts = (c_lts < c_best);
                    if (lam == 0.0 && std::abs(static_cast<int64_t>(c_lts) - static_cast<int64_t>(c_best)) <= 64LL) {
                        if (huber_stages_eq(lts_stages, stages_out)) {
                            take_lts = false;
                        } else {
                            size_t const ex_lts = exact_res_bytes(lts_out) + lts_stages.size() * size_t{3};
                            size_t const ex_best = exact_res_bytes(final_out) + stages_out.size() * size_t{3};
                            take_lts = (ex_lts < ex_best);
                        }
                    }
                    if (take_lts) {
                        stages_out = std::move(lts_stages);
                        final_out = std::move(lts_out);
                        added_macs_out = lts_macs;
                        final_ggd_bytes_out = lts_ggd;
                    }
                }
            }
        };

        auto run_huber_cached = [&](const std::vector<int64_t> &base_res, const int64_t *par_ptr,
                                    const int64_t *par_final, double base_macs, bool allow_both_dirs,
                                    std::vector<HuberNlmsStage> &stages_out, std::vector<int64_t> &final_out,
                                    double &added_macs_out, size_t &final_ggd_out) {
            if (cache != nullptr && par_ptr == nullptr) {
                uint64_t const rh = hash_i64_vec(base_res);
                for (const auto &ne : cache->root_nlms) {
                    if (ne.res_hash == rh && ne.base_macs == base_macs && ne.allow_both_dirs == allow_both_dirs &&
                        ne.lpc_res == base_res) {
                        stages_out = ne.stages;
                        final_out = ne.final_res;
                        added_macs_out = ne.added_macs;
                        final_ggd_out = ne.final_ggd;
                        return;
                    }
                }
                fit_huber_cascade(base_res, nullptr, nullptr, base_macs, allow_both_dirs, stages_out, final_out,
                                  added_macs_out, final_ggd_out);
                cache->root_nlms.push_back(ChannelPlanCache::RootNlmsEntry{
                    rh, base_res, base_macs, allow_both_dirs, stages_out, final_out, added_macs_out, final_ggd_out});
                return;
            }
            if (cache != nullptr && par_ptr != nullptr) {
                uint64_t const rh = hash_i64_vec(base_res);
                uint64_t const ph = hash_i64_buf(par_ptr, n_samples);
                bool const has_pf = (par_final != nullptr);
                uint64_t const pfh = has_pf ? hash_i64_buf(par_final, n_samples) : 0ULL;
                size_t const bytes_n = static_cast<size_t>(n_samples) * sizeof(int64_t);
                for (const auto &ce : cache->child_nlms) {
                    if (ce.res_hash == rh && ce.par_lpc_hash == ph && ce.has_par_final == has_pf &&
                        ce.par_final_hash == pfh && ce.base_macs == base_macs &&
                        ce.allow_both_dirs == allow_both_dirs && ce.lpc_res == base_res &&
                        ce.par_lpc.size() == static_cast<size_t>(n_samples) &&
                        std::memcmp(ce.par_lpc.data(), par_ptr, bytes_n) == 0 &&
                        (!has_pf || (ce.par_final.size() == static_cast<size_t>(n_samples) &&
                                     std::memcmp(ce.par_final.data(), par_final, bytes_n) == 0))) {
                        stages_out = ce.stages;
                        final_out = ce.final_res;
                        added_macs_out = ce.added_macs;
                        final_ggd_out = ce.final_ggd;
                        return;
                    }
                }
                fit_huber_cascade(base_res, par_ptr, par_final, base_macs, allow_both_dirs, stages_out, final_out,
                                  added_macs_out, final_ggd_out);
                ChannelPlanCache::ChildNlmsEntry ce{};
                ce.res_hash = rh;
                ce.par_lpc_hash = ph;
                ce.par_final_hash = pfh;
                ce.has_par_final = has_pf;
                ce.lpc_res = base_res;
                ce.par_lpc.assign(par_ptr, par_ptr + n_samples);
                if (has_pf) ce.par_final.assign(par_final, par_final + n_samples);
                ce.base_macs = base_macs;
                ce.allow_both_dirs = allow_both_dirs;
                ce.stages = stages_out;
                ce.final_res = final_out;
                ce.added_macs = added_macs_out;
                ce.final_ggd = final_ggd_out;
                cache->child_nlms.push_back(std::move(ce));
                return;
            }
            fit_huber_cascade(base_res, par_ptr, par_final, base_macs, allow_both_dirs, stages_out, final_out,
                              added_macs_out, final_ggd_out);
        };

        std::vector<bool> saved_has_alt(static_cast<size_t>(channels), false);
        std::vector<ChannelPlan> saved_alt(static_cast<size_t>(channels));
        bool const save_alt = (winner_out != nullptr && screen_bytes_out == nullptr && !has_post_fir);
        for (int ch : ch_order) {
            auto &pl = plans[static_cast<size_t>(ch)];
            if (pl.all_zero) continue;

            int const p_ch = parent_of[static_cast<size_t>(ch)];
            const int64_t *par_ptr = (p_ch >= 0 && !plans[static_cast<size_t>(p_ch)].all_zero)
                                         ? plans[static_cast<size_t>(p_ch)].lpc_residuals.data()
                                         : nullptr;
            const int64_t *par_final = (p_ch >= 0 && !plans[static_cast<size_t>(p_ch)].all_zero)
                                           ? plans[static_cast<size_t>(p_ch)].final_residuals.data()
                                           : nullptr;

            double added_macs = 0.0;
            size_t primary_ggd = 0;
            run_huber_cached(pl.lpc_residuals, par_ptr, par_final, pl.macs, true, pl.huber_stages, pl.final_residuals,
                             added_macs, primary_ggd);
            pl.macs += added_macs;

            // Compare against Short-LPC + Deep Cascaded Huber-NLMS competitor when safe (!has_post_fir).
            if (!has_post_fir && has_short_plan[static_cast<size_t>(ch)]) {
                auto &sp = short_plans[static_cast<size_t>(ch)];
                double sp_added = 0.0;
                size_t sp_ggd = 0;
                run_huber_cached(sp.lpc_residuals, par_ptr, par_final, sp.macs, preset != 3, sp.huber_stages,
                                 sp.final_residuals, sp_added, sp_ggd);
                sp.macs += sp_added;

                size_t const pl_hdr = pl.sf_headers.size() +
                                      (pl.sf_lens.size() > 1u ? (1u + 2u * (pl.sf_lens.size() - 1u)) : 0u) +
                                      pl.huber_stages.size() * 3u + clamp_hdr_bytes(pl.range_clamp);
                size_t const sp_hdr =
                    sp.sf_headers.size() + sp.huber_stages.size() * 3u + clamp_hdr_bytes(sp.range_clamp);
                size_t const c_sp = sp_ggd + sp_hdr;
                size_t const c_pl = primary_ggd + pl_hdr;
                bool take_sp = (c_sp < c_pl);
                if (preset >= 3 && cfg.decode_complexity_lambda <= 0.0 &&
                    std::abs(static_cast<int64_t>(c_sp) - static_cast<int64_t>(c_pl)) <= 64LL) {
                    EncoderWorkCounter *ew = active_enc_work_slot();
                    size_t const ex_sp = rans::encode_residuals(sp.final_residuals.data(), n_samples, preset, par_final,
                                                                ew ? &ew->rans_candidates : nullptr,
                                                                ew ? &ew->rans_eval_samples : nullptr)
                                             .size() +
                                         sp_hdr;
                    size_t const ex_pl = rans::encode_residuals(pl.final_residuals.data(), n_samples, preset, par_final,
                                                                ew ? &ew->rans_candidates : nullptr,
                                                                ew ? &ew->rans_eval_samples : nullptr)
                                             .size() +
                                         pl_hdr;
                    take_sp = (ex_sp < ex_pl);
                }
                if (take_sp) {
                    if (save_alt) {
                        saved_has_alt[static_cast<size_t>(ch)] = true;
                        saved_alt[static_cast<size_t>(ch)] = std::move(pl);
                    }
                    pl = std::move(sp);
                } else if (save_alt) {
                    saved_has_alt[static_cast<size_t>(ch)] = true;
                    saved_alt[static_cast<size_t>(ch)] = std::move(sp);
                }
            }
        }

        // 4. Serialize frame header, decorrelation, post-LPC FIR, and channels in topological order.
        std::vector<uint8_t> out =
            serialize_frame_plans(common_wb, frame_diff, decorr_type, edges, has_post_fir, post_edge, ch_order,
                                  parent_of, plans, n_samples, preset, decorr_macs, used_delay_fir, stats_out, cache,
                                  static_cast<size_t>(channels) * static_cast<size_t>(n_samples));

        if (winner_out != nullptr && screen_bytes_out == nullptr) {
            winner_out->common_wb = common_wb;
            winner_out->frame_diff = frame_diff;
            winner_out->decorr_type = decorr_type;
            winner_out->channels = channels;
            winner_out->n_samples = n_samples;
            winner_out->decorr_macs = decorr_macs;
            winner_out->used_delay_fir = used_delay_fir;
            winner_out->has_post_fir = has_post_fir;
            winner_out->post_edge = post_edge;
            winner_out->edges = edges;
            winner_out->ch_order = std::move(ch_order);
            winner_out->parent_of = std::move(parent_of);
            winner_out->plans = std::move(plans);
            winner_out->has_alt_plan = std::move(saved_has_alt);
            winner_out->alt_plans = std::move(saved_alt);
        }
        return out;
    }

    // Post-winner -p4m Huber-NLMS sequential coordinate polish (probe-then-single-commit, byte-gated).
    bool polish_winner_huber_p4m(WinnerFrameState &w, const TakxConfig &cfg, std::vector<uint8_t> &best_bytes,
                                 FrameStats &best_stats, ChannelPlanCache *cache) {
        int const n = w.n_samples;
        int const preset = std::clamp(cfg.preset, 0, 4);
        if (n < 64 || !cfg.enable_nlms || preset < 4 || !cfg.max_compression || cfg.decode_complexity_lambda > 0.0) {
            return false;
        }

        int const n_probe = (n > 10240) ? 8192 : n;
        bool const use_probe = (n_probe < n);

        // Reusable thread-local scratch buffers (zero per-trial heap allocations).
        // 8-slot LRU regressor cache keyed by (src, len, T, is_cross, shift_s, gen).
        constexpr int kRegSlots = 8;
        thread_local std::vector<int16_t> tl_reg[kRegSlots];
        struct PolishRegKey {
            const int64_t *src = nullptr;
            int len = 0;
            int T = 0;
            bool is_cross = false;
            int8_t shift_s = 0;
            uint64_t gen = 0ULL;
            bool operator==(const PolishRegKey &) const = default;
        };
        PolishRegKey cached_reg_key[kRegSlots]{};
        uint64_t cached_init_e[kRegSlots]{};
        uint64_t cached_reg_stamp[kRegSlots]{};
        uint64_t reg_lru_clock = 0ULL;
        uint64_t stage_gen = 1ULL;
        uint64_t primary_gen = 1ULL;
        thread_local std::vector<int64_t> tl_cur;
        thread_local std::vector<int64_t> tl_nxt;
        thread_local std::vector<int64_t> tl_stage_in[4];
        thread_local std::vector<int64_t> tl_cand_stage_in[4];
        thread_local std::vector<int64_t> tl_best_stage_in[4];
        thread_local std::vector<int64_t> tl_best_ch;

        auto ensure_len = [](std::vector<int64_t> &v, int len) {
            if (v.size() < static_cast<size_t>(len)) v.resize(static_cast<size_t>(len));
        };

        auto run_one_stage_len = [&](const int64_t *in_sig, const int64_t *par_lpc, const HuberNlmsStage &st, int len,
                                     int64_t *out_sig, bool is_cand, bool is_primary_stage) -> bool {
            bool const is_c = kHuberIsCross[st.tap_code & 7u];
            if (is_c && par_lpc == nullptr) return false;
            const int64_t *src = is_c ? par_lpc : in_sig;
            int const T = kHuberTaps[st.tap_code & 7u];
            uint64_t const cur_gen = is_c ? 0ULL : (is_primary_stage ? primary_gen : stage_gen);
            PolishRegKey const rkey{src, len, T, is_c, st.shift_s, cur_gen};
            uint64_t init_e = 0ULL;
            int slot = -1;
            int evict = 0;
            uint64_t oldest = cached_reg_stamp[0];
            for (int s = 0; s < kRegSlots; ++s) {
                if (cached_reg_key[s] == rkey) {
                    slot = s;
                    break;
                }
                if (cached_reg_stamp[s] < oldest) {
                    oldest = cached_reg_stamp[s];
                    evict = s;
                }
            }
            if (slot >= 0) {
                init_e = cached_init_e[slot];
                cached_reg_stamp[slot] = ++reg_lru_clock;
            } else {
                slot = evict;
                size_t const need_reg = static_cast<size_t>(len) + static_cast<size_t>(T) + size_t{16};
                if (tl_reg[slot].size() < need_reg) tl_reg[slot].resize(need_reg);
                prepare_huber_nlms_reg(src, len, T, is_c, static_cast<int>(st.shift_s), tl_reg[slot], init_e);
                cached_reg_key[slot] = rkey;
                cached_init_e[slot] = init_e;
                cached_reg_stamp[slot] = ++reg_lru_clock;
            }
            HuberNlmsState state{};
            state.E = init_e;
            uint64_t const macs = 2ULL * static_cast<uint64_t>(T) * static_cast<uint64_t>(len);
            if (is_cand) {
                count_nlms_cand(macs);
            } else {
                add_nlms_macs(macs);
            }
            run_huber_nlms_encode_range(in_sig, tl_reg[slot].data(), out_sig, 0, len, len, st, state);
            return true;
        };

        auto run_suffix_len = [&](const int64_t *start_sig, const int64_t *par_lpc,
                                  const std::vector<HuberNlmsStage> &sts, size_t from_idx, int len, int64_t *&out_ptr,
                                  bool is_cand, bool capture_downstream = false) -> bool {
            ensure_len(tl_cur, len);
            ensure_len(tl_nxt, len);
            const int64_t *cur_p = start_sig;
            bool cur_is_tl_cur = false;
            for (size_t s = from_idx; s < sts.size(); ++s) {
                int64_t *dst_p = nullptr;
                if (capture_downstream && s + 1u < sts.size()) {
                    ensure_len(tl_cand_stage_in[s + 1u], len);
                    dst_p = tl_cand_stage_in[s + 1u].data();
                } else {
                    dst_p = cur_is_tl_cur ? tl_nxt.data() : tl_cur.data();
                    cur_is_tl_cur = !cur_is_tl_cur;
                }
                if (s > from_idx) ++stage_gen;
                if (!run_one_stage_len(cur_p, par_lpc, sts[s], len, dst_p, is_cand, s == from_idx)) return false;
                cur_p = dst_p;
            }
            out_ptr = const_cast<int64_t *>(cur_p);
            return true;
        };

        auto plan_hdr_bytes = [](const ChannelPlan &pl) noexcept -> size_t {
            return pl.sf_headers.size() + (pl.sf_lens.size() > 1u ? (1u + 2u * (pl.sf_lens.size() - 1u)) : 0u) +
                   pl.huber_stages.size() * 3u + clamp_hdr_bytes_fn(pl.range_clamp);
        };

        auto has_cross_stage = [](const ChannelPlan &pl) noexcept -> bool {
            for (const auto &st : pl.huber_stages) {
                if (kHuberIsCross[st.tap_code & 7u]) return true;
            }
            return false;
        };

        auto polish_channel_plan = [&](ChannelPlan &pl, const int64_t *par_lpc) -> bool {
            if (pl.all_zero || pl.huber_stages.empty() || pl.huber_stages.size() > 4u) return false;

            std::vector<HuberNlmsStage> cur_sts = pl.huber_stages;
            auto rebuild_probe_stage_ins = [&](const std::vector<HuberNlmsStage> &sts, size_t start_si) -> bool {
                ++stage_gen;
                ++primary_gen;
                for (int s = 0; s < kRegSlots; ++s) {
                    if (!cached_reg_key[s].is_cross) cached_reg_key[s].src = nullptr;
                }
                for (size_t si = start_si; si < sts.size(); ++si) {
                    ensure_len(tl_stage_in[si], n_probe);
                    if (si == 0u) {
                        std::memcpy(tl_stage_in[0].data(), pl.lpc_residuals.data(),
                                    static_cast<size_t>(n_probe) * sizeof(int64_t));
                    } else if (!run_one_stage_len(tl_stage_in[si - 1u].data(), par_lpc, sts[si - 1u], n_probe,
                                                  tl_stage_in[si].data(), false, false)) {
                        return false;
                    }
                }
                return true;
            };

            if (!rebuild_probe_stage_ins(cur_sts, 0u)) return false;

            size_t const last_si = cur_sts.size() - 1u;
            int64_t *init_p = nullptr;
            if (!run_suffix_len(tl_stage_in[last_si].data(), par_lpc, cur_sts, last_si, n_probe, init_p, false)) {
                return false;
            }
            double cur_probe_eb = rans::estimate_residual_bits(init_p, n_probe);
            if (!use_probe) {
                ensure_len(tl_best_ch, n);
                std::memcpy(tl_best_ch.data(), init_p, static_cast<size_t>(n) * sizeof(int64_t));
            }

            auto huber_stage_eq = [](const HuberNlmsStage &a, const HuberNlmsStage &b) noexcept -> bool {
                return a.tap_code == b.tap_code && a.mu_code == b.mu_code && a.batch_code == b.batch_code &&
                       a.leak == b.leak && a.shift_s == b.shift_s && a.huber_code == b.huber_code &&
                       a.init_reg_code == b.init_reg_code;
            };
            HuberNlmsStage tested[4][64]{};
            int n_tested[4]{};
            for (size_t k = 0u; k < cur_sts.size(); ++k) {
                tested[k][0] = cur_sts[k];
                n_tested[k] = 1;
            }

            bool any_stage_changed = false;
            int const max_passes = 2;
            for (int pass = 0; pass < max_passes; ++pass) {
                bool pass_changed = false;
                for (size_t si = 0u; si < cur_sts.size(); ++si) {
                    bool si_changed = false;

                    bool const cap_down = (si + 1u < cur_sts.size());
                    auto try_cand = [&](const HuberNlmsStage &cand) -> bool {
                        for (int ti = 0; ti < n_tested[si]; ++ti) {
                            if (huber_stage_eq(tested[si][ti], cand)) return false;
                        }
                        if (n_tested[si] < 64) tested[si][n_tested[si]++] = cand;
                        HuberNlmsStage const saved = cur_sts[si];
                        cur_sts[si] = cand;
                        int64_t *pp = nullptr;
                        if (!run_suffix_len(tl_stage_in[si].data(), par_lpc, cur_sts, si, n_probe, pp, true,
                                            cap_down)) {
                            cur_sts[si] = saved;
                            return false;
                        }
                        double const eb_p = rans::estimate_residual_bits(pp, n_probe);
                        if (eb_p + 0.5 < cur_probe_eb) {
                            cur_probe_eb = eb_p;
                            si_changed = true;
                            if (cap_down) {
                                for (size_t k = si + 1u; k < cur_sts.size(); ++k) {
                                    tl_best_stage_in[k].swap(tl_cand_stage_in[k]);
                                }
                            }
                            if (!use_probe) {
                                std::memcpy(tl_best_ch.data(), pp, static_cast<size_t>(n) * sizeof(int64_t));
                            }
                            return true;
                        }
                        cur_sts[si] = saved;
                        return false;
                    };

                    // Directional Group 1: shift_s ({-3, -2, -1}; extend to {-4, -5} if -3 won, else {+1} if none
                    // won).
                    {
                        HuberNlmsStage const base = cur_sts[si];
                        bool any_neg_won = false;
                        bool minus3_won = false;
                        for (int ds : {-3, -2, -1}) {
                            int const ns = static_cast<int>(base.shift_s) + ds;
                            if (ns >= -8 && ns <= 24) {
                                HuberNlmsStage c = base;
                                c.shift_s = static_cast<int8_t>(ns);
                                if (try_cand(c)) {
                                    any_neg_won = true;
                                    if (ds == -3) minus3_won = true;
                                }
                            }
                        }
                        if (minus3_won) {
                            for (int ds : {-4, -5}) {
                                int const ns = static_cast<int>(base.shift_s) + ds;
                                if (ns >= -8 && ns <= 24) {
                                    HuberNlmsStage c = base;
                                    c.shift_s = static_cast<int8_t>(ns);
                                    (void)try_cand(c);
                                }
                            }
                        } else if (!any_neg_won) {
                            int const ns = static_cast<int>(base.shift_s) + 1;
                            if (ns >= -8 && ns <= 24) {
                                HuberNlmsStage c = base;
                                c.shift_s = static_cast<int8_t>(ns);
                                (void)try_cand(c);
                            }
                        }
                    }

                    // Directional Group 2: mu_code ({-1, +1}; extend in winning direction to -2 or +2).
                    {
                        HuberNlmsStage const base = cur_sts[si];
                        int won_dir = 0;
                        for (int dm : {-1, 1}) {
                            int const nm = static_cast<int>(base.mu_code) + dm;
                            if (nm >= 0 && nm <= 7) {
                                HuberNlmsStage c = base;
                                c.mu_code = static_cast<uint8_t>(nm);
                                if (try_cand(c)) won_dir = dm;
                            }
                        }
                        if (won_dir != 0) {
                            int const nm = static_cast<int>(base.mu_code) + 2 * won_dir;
                            if (nm >= 0 && nm <= 7) {
                                HuberNlmsStage c = base;
                                c.mu_code = static_cast<uint8_t>(nm);
                                (void)try_cand(c);
                            }
                        }
                    }

                    // Group 3: init_reg_code ({0, 2, 4, 6, 8}).
                    {
                        HuberNlmsStage const base = cur_sts[si];
                        for (uint8_t rc : {uint8_t{0u}, uint8_t{2u}, uint8_t{4u}, uint8_t{6u}, uint8_t{8u}}) {
                            if (rc != base.init_reg_code) {
                                HuberNlmsStage c = base;
                                c.init_reg_code = rc;
                                (void)try_cand(c);
                            }
                        }
                    }

                    // Decode-safe Group 4: leak, huber_code ({0, 2, 8}), and batch_code only when T <= 64.
                    {
                        HuberNlmsStage const base = cur_sts[si];
                        {
                            HuberNlmsStage c = base;
                            c.leak = !c.leak;
                            (void)try_cand(c);
                        }
                        for (uint8_t hc : {uint8_t{0u}, uint8_t{2u}, uint8_t{8u}}) {
                            if (hc != base.huber_code) {
                                HuberNlmsStage c = base;
                                c.huber_code = hc;
                                (void)try_cand(c);
                            }
                        }
                        uint8_t const tc = base.tap_code & 7u;
                        if (tc == 1u || tc == 2u || tc == 6u || tc == 7u) {
                            HuberNlmsStage c = base;
                            c.batch_code = static_cast<uint8_t>(1u - c.batch_code);
                            (void)try_cand(c);
                        }
                    }

                    if (si_changed) {
                        if (cap_down) {
                            for (size_t k = si + 1u; k < cur_sts.size(); ++k) {
                                tl_stage_in[k].swap(tl_best_stage_in[k]);
                            }
                            ++stage_gen;
                            ++primary_gen;
                            for (int s = 0; s < kRegSlots; ++s) {
                                if (!cached_reg_key[s].is_cross) cached_reg_key[s].src = nullptr;
                            }
                        }
                        for (size_t k = 0u; k < cur_sts.size(); ++k) {
                            if (k != si) {
                                tested[k][0] = cur_sts[k];
                                n_tested[k] = 1;
                            }
                        }
                        any_stage_changed = true;
                        pass_changed = true;
                    }
                }
                if (!pass_changed) break;
            }

            if (!any_stage_changed) return false;

            size_t const orig_ggd = rans::quick_ggd_bytes(pl.final_residuals.data(), n);
            int64_t *commit_p = nullptr;
            if (!use_probe) {
                commit_p = tl_best_ch.data();
            } else {
                if (!run_suffix_len(pl.lpc_residuals.data(), par_lpc, cur_sts, 0u, n, commit_p, true)) {
                    return false;
                }
            }

            size_t const new_ggd = rans::quick_ggd_bytes(commit_p, n);
            if (new_ggd < orig_ggd) {
                double old_hm = 0.0, new_hm = 0.0;
                for (const auto &st : pl.huber_stages) {
                    old_hm += static_cast<double>(kHuberTaps[st.tap_code & 7u]) * (st.batch_code == 0u ? 0.55 : 0.35);
                }
                for (const auto &st : cur_sts) {
                    new_hm += static_cast<double>(kHuberTaps[st.tap_code & 7u]) * (st.batch_code == 0u ? 0.55 : 0.35);
                }
                pl.macs = std::max(0.0, pl.macs - old_hm + new_hm);
                pl.huber_stages = std::move(cur_sts);
                std::memcpy(pl.final_residuals.data(), commit_p, static_cast<size_t>(n) * sizeof(int64_t));
                return true;
            }
            return false;
        };

        auto recompute_child_cross = [&](int parent_ch) {
            const int64_t *new_par = w.plans[static_cast<size_t>(parent_ch)].lpc_residuals.data();
            auto recompute_one = [&](ChannelPlan &cpl) {
                if (cpl.all_zero || !has_cross_stage(cpl)) return;
                int64_t *out_p = nullptr;
                if (run_suffix_len(cpl.lpc_residuals.data(), new_par, cpl.huber_stages, 0u, n, out_p, false)) {
                    std::memcpy(cpl.final_residuals.data(), out_p, static_cast<size_t>(n) * sizeof(int64_t));
                }
            };
            for (int och : w.ch_order) {
                if (w.parent_of[static_cast<size_t>(och)] != parent_ch) continue;
                recompute_one(w.plans[static_cast<size_t>(och)]);
                if (w.has_alt_plan[static_cast<size_t>(och)]) {
                    recompute_one(w.alt_plans[static_cast<size_t>(och)]);
                }
            }
        };

        bool any_improved = false;
        for (int ch : w.ch_order) {
            auto &pl = w.plans[static_cast<size_t>(ch)];
            if (pl.all_zero) continue;
            int const p_ch = w.parent_of[static_cast<size_t>(ch)];
            const int64_t *par_lpc = (p_ch >= 0 && !w.plans[static_cast<size_t>(p_ch)].all_zero)
                                         ? w.plans[static_cast<size_t>(p_ch)].lpc_residuals.data()
                                         : nullptr;
            if (polish_channel_plan(pl, par_lpc)) {
                any_improved = true;
            }

            if (w.has_alt_plan[static_cast<size_t>(ch)]) {
                auto &alt = w.alt_plans[static_cast<size_t>(ch)];
                if (!alt.huber_stages.empty()) {
                    size_t const pl_ggd = rans::quick_ggd_bytes(pl.final_residuals.data(), n);
                    size_t const alt_ggd = rans::quick_ggd_bytes(alt.final_residuals.data(), n);
                    size_t const pl_hdr = plan_hdr_bytes(pl);
                    size_t const alt_hdr = plan_hdr_bytes(alt);
                    if (alt_ggd + alt_hdr <= pl_ggd + pl_hdr + (pl_ggd / 40u) + size_t{128}) {
                        if (polish_channel_plan(alt, par_lpc)) {
                            size_t const c_pl = pl_ggd + pl_hdr;
                            size_t const c_alt = rans::quick_ggd_bytes(alt.final_residuals.data(), n) + alt_hdr;
                            if (c_alt < c_pl) {
                                pl = std::move(alt);
                                recompute_child_cross(ch);
                                any_improved = true;
                            }
                        }
                    }
                }
            }
        }
        if (!any_improved) return false;

        FrameStats cand_stats{};
        std::vector<uint8_t> out = serialize_frame_plans(
            w.common_wb, w.frame_diff, w.decorr_type, w.edges, w.has_post_fir, w.post_edge, w.ch_order, w.parent_of,
            w.plans, n, preset, w.decorr_macs, w.used_delay_fir, cand_stats, cache, best_bytes.size() + size_t{64});
        if (out.size() < best_bytes.size()) {
            best_bytes = std::move(out);
            best_stats = cand_stats;
            return true;
        }
        return false;
    }

} // namespace takx::detail
