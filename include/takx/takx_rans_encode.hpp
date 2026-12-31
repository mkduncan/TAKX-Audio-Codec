// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#ifndef TAKX_RANS_ENCODE_HPP
#define TAKX_RANS_ENCODE_HPP

#include "takx/det_math.hpp"
#include "takx/simd_primitives.hpp"
#include "takx/takx_rans_models.hpp"
#include "takx/rx.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace takx {
    namespace rans {

        struct PlanWorkSlot {
            uint64_t *calls = nullptr;
            uint64_t *ops = nullptr;
        };

        inline PlanWorkSlot *&active_plan_work_slot() noexcept {
            thread_local PlanWorkSlot *slot = nullptr;
            return slot;
        }

        class ScopedPlanWork {
          public:
            explicit ScopedPlanWork(PlanWorkSlot *s) noexcept : prev_(active_plan_work_slot()) {
                active_plan_work_slot() = s;
            }
            ~ScopedPlanWork() noexcept { active_plan_work_slot() = prev_; }
            ScopedPlanWork(const ScopedPlanWork &) = delete;
            ScopedPlanWork &operator=(const ScopedPlanWork &) = delete;

          private:
            PlanWorkSlot *prev_;
        };

        inline void record_plan_work(uint64_t ops, uint64_t calls = 1ULL) noexcept {
            if (auto *s = active_plan_work_slot()) {
                if (s->calls != nullptr) *s->calls += calls;
                if (s->ops != nullptr) *s->ops += ops;
            }
        }

        struct FastRansHist24 {
            uint32_t h[24][kFastSyms]{};
            uint64_t fixed_q6 = 0ULL;
            uint64_t esc_bw_sum = 0ULL;
            uint64_t esc_cnt = 0ULL;
            uint64_t header_q6 = 0ULL;
            uint32_t li_mask = 0u;
        };

        struct FastRansMod0SegCache {
            struct alignas(32) SegHistBlock {
                alignas(32) uint16_t kb_hist[3][32]{};
                uint64_t kb_esc_q6[3]{};
                uint64_t nz_seg = 0ULL;
            };
            bool valid = false;
            bool wide_dp = false;
            int len = 0;
            std::vector<int> center_m;
            std::vector<uint8_t> kb_lo;
            std::vector<uint8_t> n_kb;
            std::vector<SegHistBlock> segs;

            void reset(int new_len) noexcept {
                valid = false;
                wide_dp = false;
                len = new_len;
            }
        };

#if TAK_X86_SIMD
#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        inline uint64_t dot_u16_32_avx2(const uint16_t *h, const uint16_t *cq) noexcept {
            // Safe for slen <= 128 and cost_q6 <= 1856: max pair sum = 475,136, max total = 5.94M << INT32_MAX.
            __m256i const p0 = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(h)),
                                                 _mm256_loadu_si256(reinterpret_cast<const __m256i *>(cq)));
            __m256i const p1 = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(h + 16)),
                                                 _mm256_loadu_si256(reinterpret_cast<const __m256i *>(cq + 16)));
            __m256i const s8 = _mm256_add_epi32(p0, p1);
            __m128i const s4 = _mm_add_epi32(_mm256_castsi256_si128(s8), _mm256_extracti128_si256(s8, 1));
            __m128i const s2 = _mm_add_epi32(s4, _mm_srli_si128(s4, 8));
            __m128i const s1 = _mm_add_epi32(s2, _mm_srli_si128(s2, 4));
            return static_cast<uint64_t>(static_cast<uint32_t>(_mm_cvtsi128_si32(s1)));
        }

#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        inline uint64_t dot_u32_u16_24_avx2(const uint32_t *h, const uint16_t *cq) noexcept {
            __m256i acc0 = _mm256_setzero_si256();
            __m256i acc1 = _mm256_setzero_si256();
            for (int off = 0; off < 24; off += 8) {
                __m256i const vh = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(h + off));
                __m256i const vc = _mm256_cvtepu16_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i *>(cq + off)));
                acc0 = _mm256_add_epi64(acc0, _mm256_mul_epu32(vh, vc));
                acc1 = _mm256_add_epi64(acc1, _mm256_mul_epu32(_mm256_srli_epi64(vh, 32), _mm256_srli_epi64(vc, 32)));
            }
            __m256i const sum4 = _mm256_add_epi64(acc0, acc1);
            __m128i const sum2 = _mm_add_epi64(_mm256_castsi256_si128(sum4), _mm256_extracti128_si256(sum4, 1));
            __m128i const sum1 = _mm_add_epi64(sum2, _mm_unpackhi_epi64(sum2, sum2));
#if defined(__x86_64__) || defined(_M_X64)
            return static_cast<uint64_t>(_mm_cvtsi128_si64(sum1));
#else
            alignas(16) uint64_t tmp[2];
            _mm_store_si128(reinterpret_cast<__m128i *>(tmp), sum1);
            return tmp[0];
#endif
        }

#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        inline uint64_t dot_u32_u16_25_avx2(const uint32_t *h, const uint16_t *cq) noexcept {
            return dot_u32_u16_24_avx2(h, cq) + static_cast<uint64_t>(h[24]) * static_cast<uint64_t>(cq[24]);
        }

#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        inline void seg64_abs_sum_nz_avx2(const int64_t *__restrict p, uint64_t *__restrict abs_out, uint64_t &or_out,
                                          uint64_t &sum_out, uint64_t &nz_out) noexcept {
            __m256i const vzero = _mm256_setzero_si256();
            __m256i vor0 = _mm256_setzero_si256(), vor1 = _mm256_setzero_si256();
            __m256i vsum0 = _mm256_setzero_si256(), vsum1 = _mm256_setzero_si256();
            __m256i vzc = _mm256_setzero_si256();
            for (int i = 0; i < 64; i += 8) {
                __m256i const v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i));
                __m256i const v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i + 4));
                __m256i const m0 = _mm256_cmpgt_epi64(vzero, v0);
                __m256i const m1 = _mm256_cmpgt_epi64(vzero, v1);
                __m256i const ab0 = _mm256_sub_epi64(_mm256_xor_si256(v0, m0), m0);
                __m256i const ab1 = _mm256_sub_epi64(_mm256_xor_si256(v1, m1), m1);
                _mm256_storeu_si256(reinterpret_cast<__m256i *>(abs_out + i), ab0);
                _mm256_storeu_si256(reinterpret_cast<__m256i *>(abs_out + i + 4), ab1);
                vor0 = _mm256_or_si256(vor0, ab0);
                vor1 = _mm256_or_si256(vor1, ab1);
                vsum0 = _mm256_add_epi64(vsum0, ab0);
                vsum1 = _mm256_add_epi64(vsum1, ab1);
                vzc = _mm256_add_epi64(
                    vzc, _mm256_add_epi64(_mm256_cmpeq_epi64(ab0, vzero), _mm256_cmpeq_epi64(ab1, vzero)));
            }
            __m256i const vor = _mm256_or_si256(vor0, vor1);
            __m256i const vsum = _mm256_add_epi64(vsum0, vsum1);
            __m128i const or128 = _mm_or_si128(_mm256_castsi256_si128(vor), _mm256_extracti128_si256(vor, 1));
            __m128i const sm128 = _mm_add_epi64(_mm256_castsi256_si128(vsum), _mm256_extracti128_si256(vsum, 1));
            __m128i const zc128 = _mm_add_epi64(_mm256_castsi256_si128(vzc), _mm256_extracti128_si256(vzc, 1));
            __m128i const or64 = _mm_or_si128(or128, _mm_unpackhi_epi64(or128, or128));
            __m128i const sm64 = _mm_add_epi64(sm128, _mm_unpackhi_epi64(sm128, sm128));
            __m128i const zc64 = _mm_add_epi64(zc128, _mm_unpackhi_epi64(zc128, zc128));
#if defined(__x86_64__) || defined(_M_X64)
            or_out = static_cast<uint64_t>(_mm_cvtsi128_si64(or64));
            sum_out = static_cast<uint64_t>(_mm_cvtsi128_si64(sm64));
            uint64_t const z_neg = static_cast<uint64_t>(_mm_cvtsi128_si64(zc64));
#else
            alignas(16) uint64_t oa[2], sa[2], za[2];
            _mm_store_si128(reinterpret_cast<__m128i *>(oa), or64);
            _mm_store_si128(reinterpret_cast<__m128i *>(sa), sm64);
            _mm_store_si128(reinterpret_cast<__m128i *>(za), zc64);
            or_out = oa[0];
            sum_out = sa[0];
            uint64_t const z_neg = za[0];
#endif
            // Each zero lane added -1 (all-1s), so z_neg == -zero_cnt, hence nz_cnt == 64 + z_neg.
            nz_out = 64ULL + z_neg;
        }

#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        inline int plan_fast_rans16_score_seg_avx2(int lo, int hi, int slen, int kb_lo,
                                                   const FastRansMod0SegCache::SegHistBlock &sb,
                                                   const std::array<FastGgdModel, 24> &bank_sh,
                                                   int *__restrict c_mode_out, uint64_t *__restrict dp_out) noexcept {
            uint64_t const slen64 = static_cast<uint64_t>(slen) * 64ULL;
            int cnt = 0;
            int cached_ks = -1;
            __m256i h0 = _mm256_setzero_si256();
            __m256i h1 = _mm256_setzero_si256();
            uint64_t base_cost = 0ULL;
            for (int m = lo; m <= hi; ++m) {
                int kb = 0, li = 0;
                fast_mode_to_kb_lut(m, kb, li);
                int const ks = kb - kb_lo;
                if (ks != cached_ks) {
                    cached_ks = ks;
                    const uint16_t *hp = sb.kb_hist[ks];
                    h0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(hp));
                    h1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(hp + 16));
                    base_cost = slen64 * static_cast<uint64_t>(kb) + sb.kb_esc_q6[ks];
                }
                const uint16_t *cq = bank_sh[static_cast<size_t>(li)].cost_q6.data();
                __m256i const p0 = _mm256_madd_epi16(h0, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(cq)));
                __m256i const p1 =
                    _mm256_madd_epi16(h1, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(cq + 16)));
                __m256i const s8 = _mm256_add_epi32(p0, p1);
                __m128i const s4 = _mm_add_epi32(_mm256_castsi256_si128(s8), _mm256_extracti128_si256(s8, 1));
                __m128i const s2 = _mm_add_epi32(s4, _mm_srli_si128(s4, 8));
                __m128i const s1 = _mm_add_epi32(s2, _mm_srli_si128(s2, 4));
                uint64_t const cost = base_cost + static_cast<uint64_t>(static_cast<uint32_t>(_mm_cvtsi128_si32(s1)));
                c_mode_out[cnt] = m;
                dp_out[cnt] = cost;
                ++cnt;
            }
            return cnt;
        }

#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        inline void plan_fast_rans16_mod0_dp_cached_avx2(int len, int num_segs, int seg_shift, int seg_len,
                                                         bool wide_dp, const FastRansMod0SegCache &cache,
                                                         const std::array<FastGgdModel, 24> &bank_sh,
                                                         std::vector<int> &c_mode, std::vector<int> &c_cnt,
                                                         std::vector<uint64_t> &dp, std::vector<int> &par,
                                                         uint64_t &plan_ops_out) noexcept {
            constexpr int kMaxCand = 11;
            static constexpr uint32_t kTransQ6Abs[8] = {64u, 192u, 256u, 448u, 448u, 448u, 448u, 768u};
            int const lo_pad = wide_dp ? 6 : 4;
            uint64_t prev_dp[kMaxCand]{};
            int prev_cnt = 0;
            int prev_lo = 0;
            uint64_t ops = 0ULL;
            for (int b = 0; b < num_segs; ++b) {
                int const s0 = b << seg_shift;
                int const s1 = std::min(len, s0 + seg_len);
                int const slen = s1 - s0;
                int const cm = cache.center_m[static_cast<size_t>(b)];
                int const lo = std::max(0, cm - lo_pad);
                int const hi = std::min(255, cm + 4);
                int const base_off = b * kMaxCand;
                int *cm_out = c_mode.data() + base_off;
                uint64_t *dp_out = dp.data() + base_off;
                int const kb_lo = static_cast<int>(cache.kb_lo[static_cast<size_t>(b)]);
                int const cnt = plan_fast_rans16_score_seg_avx2(lo, hi, slen, kb_lo, cache.segs[static_cast<size_t>(b)],
                                                                bank_sh, cm_out, dp_out);
                c_cnt[static_cast<size_t>(b)] = cnt;
                ops += static_cast<uint64_t>(cnt) * 25ULL;
                if (b > 0) {
                    int const shift = lo - prev_lo;
                    int *par_out = par.data() + base_off;
                    for (int j = 0; j < cnt; ++j) {
                        uint64_t best_v = UINT64_MAX;
                        int best_p = 0;
                        int const j_sh = j + shift;
                        for (int p = 0; p < prev_cnt; ++p) {
                            int const d = (j_sh >= p) ? (j_sh - p) : (p - j_sh);
                            uint64_t const v = prev_dp[p] + kTransQ6Abs[d < 7 ? d : 7];
                            if (v < best_v) {
                                best_v = v;
                                best_p = p;
                            }
                        }
                        dp_out[j] += best_v;
                        par_out[j] = best_p;
                    }
                    ops += static_cast<uint64_t>(cnt) * static_cast<uint64_t>(prev_cnt);
                }
                for (int j = 0; j < cnt; ++j) prev_dp[j] = dp_out[j];
                prev_cnt = cnt;
                prev_lo = lo;
            }
            plan_ops_out += ops;
        }
#endif

        inline bool build_fast_rans_hist24_from_mod0_cache(int len, int seg_idx, const std::vector<uint8_t> &seg_m,
                                                           const FastRansMod0SegCache &cache,
                                                           FastRansHist24 &out) noexcept {
            if (!cache.valid || cache.len != len) return false;
            int const num_segs = static_cast<int>(seg_m.size());
            if (static_cast<int>(cache.segs.size()) != num_segs) return false;
            int const seg_shift = 4 + (seg_idx & 3);
            int const seg_len = 1 << seg_shift;
            std::memset(out.h, 0, sizeof(out.h));
            out.fixed_q6 = 0ULL;
            out.esc_bw_sum = 0ULL;
            out.esc_cnt = 0ULL;
            out.li_mask = 0u;
            for (int b = 0; b < num_segs; ++b) {
                int const s0 = b << seg_shift;
                int const s1 = std::min(len, s0 + seg_len);
                int kb = 0, li = 0;
                fast_mode_to_kb_lut(static_cast<int>(seg_m[static_cast<size_t>(b)]), kb, li);
                out.li_mask |= (1u << li);
                int const ks = kb - static_cast<int>(cache.kb_lo[static_cast<size_t>(b)]);
                if (ks < 0 || ks >= static_cast<int>(cache.n_kb[static_cast<size_t>(b)])) return false;
                const auto &sb = cache.segs[static_cast<size_t>(b)];
                const uint16_t *sh = sb.kb_hist[ks];
                uint32_t *dh = out.h[static_cast<size_t>(li)];
                for (int s = 0; s < kFastSyms; ++s) dh[s] += static_cast<uint32_t>(sh[s]);
                out.fixed_q6 +=
                    (static_cast<uint64_t>(s1 - s0) * static_cast<uint64_t>(kb) + sb.nz_seg) * 64ULL + sb.kb_esc_q6[ks];
            }
            record_plan_work(static_cast<uint64_t>(num_segs) * 25ULL, 1ULL);
            return true;
        }

        inline void build_fast_rans_hist24(int len, int seg_idx, uint8_t mod_mode, uint8_t par_gain,
                                           const std::vector<uint8_t> &seg_m, const uint64_t *abs_r,
                                           const int64_t *parent_res, const uint64_t *precomp_scaled_pe,
                                           FastRansHist24 &out) noexcept {
            std::memset(out.h, 0, sizeof(out.h));
            out.fixed_q6 = 0ULL;
            out.esc_bw_sum = 0ULL;
            out.esc_cnt = 0ULL;
            out.li_mask = 0u;
            int const seg_shift = 4 + (seg_idx & 3);
            if (mod_mode == 0u) {
                int const num_segs = static_cast<int>(seg_m.size());
                int const seg_len = 1 << seg_shift;
                for (int b = 0; b < num_segs; ++b) {
                    int const s0 = b << seg_shift;
                    int const s1 = std::min(len, s0 + seg_len);
                    int kb = 0, li = 0;
                    fast_mode_to_kb_lut(static_cast<int>(seg_m[static_cast<size_t>(b)]), kb, li);
                    out.li_mask |= (1u << li);
                    uint32_t *h = out.h[static_cast<size_t>(li)];
                    uint64_t nz_seg = 0ULL;
                    for (int i = s0; i < s1; ++i) {
                        uint64_t const a = abs_r[i];
                        if (a != 0ULL) ++nz_seg;
                        uint64_t const q = a >> kb;
                        if (q < 256ULL) [[likely]] {
                            h[kFTokenSym256[static_cast<size_t>(q)]]++;
                        } else {
                            h[24]++;
                            out.esc_bw_sum += static_cast<uint64_t>(std::bit_width(q));
                            out.esc_cnt++;
                        }
                    }
                    out.fixed_q6 += (static_cast<uint64_t>(s1 - s0) * static_cast<uint64_t>(kb) + nz_seg) * 64ULL;
                }
            } else if (mod_mode == 2u) {
                int const num_segs = static_cast<int>(seg_m.size());
                int const seg_len = 1 << seg_shift;
                for (int b = 0; b < num_segs; ++b) {
                    int const s0 = b << seg_shift;
                    int const s1 = std::min(len, s0 + seg_len);
                    int const m = static_cast<int>(seg_m[static_cast<size_t>(b)]);
                    uint64_t const ref_q4 = fast_mode_mu_q4(m);
                    int d_kb[7];
                    uint32_t *d_h[7];
                    for (int di = 0; di < 7; ++di) {
                        int em = m;
                        if (di == 1)
                            em = std::min(255, m + 1);
                        else if (di == 2)
                            em = std::min(255, m + 2);
                        else if (di == 3)
                            em = std::min(255, m + 4);
                        else if (di == 4 && m >= 4)
                            em = std::max(0, m - 1);
                        else if (di == 5 && m >= 6)
                            em = std::max(0, m - 2);
                        else if (di == 6 && m >= 8)
                            em = std::max(0, m - 3);
                        int kb = 0, li = 0;
                        fast_mode_to_kb_lut(em, kb, li);
                        out.li_mask |= (1u << li);
                        d_kb[di] = kb;
                        d_h[di] = out.h[static_cast<size_t>(li)];
                    }
                    uint64_t const thr_p4 = ref_q4 << 1;
                    uint64_t const thr_p2 = ref_q4 + (ref_q4 >> 1);
                    uint64_t const thr_p1 = ref_q4 + (ref_q4 >> 2);
                    uint64_t const thr_m1_eff = (m >= 4) ? (ref_q4 << 1) : 0ULL;
                    uint64_t const ref_q4_m6 = (m >= 6) ? ref_q4 : 0ULL;
                    uint64_t const ref_q4_m8 = (m >= 8) ? ref_q4 : 0ULL;
                    uint64_t seg_fixed = 0ULL;
                    for (int i = s0; i < s1; ++i) {
                        uint64_t const spe =
                            (precomp_scaled_pe != nullptr)
                                ? precomp_scaled_pe[i]
                                : ((fast_parent_env_q4_at(parent_res, len, i) * static_cast<uint64_t>(par_gain) +
                                    32ULL) >>
                                   6);
                        int di = 0;
                        if (spe > thr_p1) {
                            di = (spe > thr_p4) ? 3 : ((spe > thr_p2) ? 2 : 1);
                        } else if (spe * 3ULL < thr_m1_eff) {
                            di = ((spe << 2) < ref_q4_m8) ? 6 : (((spe << 1) < ref_q4_m6) ? 5 : 4);
                        }
                        int const kb = d_kb[di];
                        uint32_t *h = d_h[di];
                        uint64_t const a = abs_r[i];
                        uint64_t const q = a >> kb;
                        if (q < 256ULL) [[likely]] {
                            h[kFTokenSym256[static_cast<size_t>(q)]]++;
                        } else {
                            h[24]++;
                            out.esc_bw_sum += static_cast<uint64_t>(std::bit_width(q));
                            out.esc_cnt++;
                        }
                        seg_fixed += static_cast<uint64_t>(kb) + (a != 0ULL ? 1ULL : 0ULL);
                    }
                    out.fixed_q6 += seg_fixed * 64ULL;
                }
            } else {
                int const num_segs = static_cast<int>(seg_m.size());
                int const seg_len = 1 << seg_shift;
                uint32_t e0 = 4u, e1 = 4u, e2 = 4u, e3 = 4u;
                static constexpr uint8_t kMod1EmaDi[13] = {0, 0, 1, 2, 2, 2, 3, 3, 4, 4, 4, 4, 5};
                for (int b = 0; b < num_segs; ++b) {
                    int const s0 = b << seg_shift;
                    int const s1 = std::min(len, s0 + seg_len);
                    int const base_m = static_cast<int>(seg_m[static_cast<size_t>(b)]);
                    int const em_tab[6] = {
                        (base_m >= 8) ? (base_m - 2) : ((base_m >= 6) ? (base_m - 1) : base_m),
                        (base_m >= 6) ? (base_m - 1) : base_m,
                        base_m,
                        std::min(255, base_m + 1),
                        std::min(255, base_m + 2),
                        std::min(255, base_m + 3),
                    };
                    int d_kb[6];
                    uint32_t *d_h[6];
                    for (int di = 0; di < 6; ++di) {
                        int kb = 0, li = 0;
                        fast_mode_to_kb_lut(em_tab[di], kb, li);
                        out.li_mask |= (1u << li);
                        d_kb[di] = kb;
                        d_h[di] = out.h[static_cast<size_t>(li)];
                    }
                    auto step_mod1 = [&](uint32_t &ema, uint64_t a, uint64_t &seg_fixed) noexcept {
                        int const di = kMod1EmaDi[ema < 12u ? ema : 12u];
                        int const kb = d_kb[di];
                        uint32_t *h = d_h[di];
                        uint64_t const q = a >> kb;
                        if (q < 256ULL) [[likely]] {
                            h[kFTokenSym256[static_cast<size_t>(q)]]++;
                        } else {
                            h[24]++;
                            out.esc_bw_sum += static_cast<uint64_t>(std::bit_width(q));
                            out.esc_cnt++;
                        }
                        seg_fixed += static_cast<uint64_t>(kb) + (a != 0ULL ? 1ULL : 0ULL);
                        ema = (ema + static_cast<uint32_t>(std::min<uint64_t>(q, 512ULL)) + 1u) >> 1;
                    };
                    uint64_t seg_fixed = 0ULL;
                    int i = s0;
                    for (; i + 3 < s1; i += 4) {
                        step_mod1(e0, abs_r[i], seg_fixed);
                        step_mod1(e1, abs_r[i + 1], seg_fixed);
                        step_mod1(e2, abs_r[i + 2], seg_fixed);
                        step_mod1(e3, abs_r[i + 3], seg_fixed);
                    }
                    for (; i < s1; ++i) {
                        int const lane = i & 3;
                        uint32_t &ema = (lane == 0) ? e0 : ((lane == 1) ? e1 : ((lane == 2) ? e2 : e3));
                        step_mod1(ema, abs_r[i], seg_fixed);
                    }
                    out.fixed_q6 += seg_fixed * 64ULL;
                }
            }
            record_plan_work(static_cast<uint64_t>(len), 1ULL);
        }

        inline uint64_t score_fast_rans_hist24(const FastRansHist24 &hist, int shape) noexcept {
            const auto &bank_sh = get_fast_ggd_bank()[static_cast<size_t>(shape & 7)];
            uint64_t sym_q6 = hist.fixed_q6 + (hist.esc_bw_sum - hist.esc_cnt * 12ULL) * 64ULL;
            uint32_t mask = (hist.li_mask != 0u) ? hist.li_mask : 0xFFFFFFu;
#if TAK_X86_SIMD
            if (takx::simd::cpu_supports_avx2()) {
                while (mask != 0u) {
                    int const li = std::countr_zero(mask);
                    mask &= mask - 1u;
                    sym_q6 += dot_u32_u16_25_avx2(hist.h[static_cast<size_t>(li)],
                                                  bank_sh[static_cast<size_t>(li)].cost_q6.data());
                }
                record_plan_work(24ULL * 25ULL, 0ULL);
                return hist.header_q6 + sym_q6;
            }
#endif
            while (mask != 0u) {
                int const li = std::countr_zero(mask);
                mask &= mask - 1u;
                const uint32_t *h = hist.h[static_cast<size_t>(li)];
                const auto &cq = bank_sh[static_cast<size_t>(li)].cost_q6;
                for (int s = 0; s < 25; ++s) {
                    sym_q6 += static_cast<uint64_t>(h[static_cast<size_t>(s)]) *
                              static_cast<uint64_t>(cq[static_cast<size_t>(s)]);
                }
            }
            record_plan_work(24ULL * 25ULL, 0ULL);
            return hist.header_q6 + sym_q6;
        }

        inline std::vector<uint8_t> encode_rice(const int64_t *res, int len) {
            uint64_t sum_u = 0;
            for (int i = 0; i < len; ++i) sum_u += zigzag_encode(res[i]);
            uint64_t const mean_u = sum_u / static_cast<uint64_t>(std::max(1, len));
            int est_k = (mean_u > 0) ? (63 - static_cast<int>(std::countl_zero(mean_u))) : 0;
            est_k = std::clamp(est_k, 0, 31);

            int best_k = est_k;
            uint64_t best_bits = UINT64_MAX;
            for (int k = std::max(0, est_k - 2); k <= std::min(31, est_k + 2); ++k) {
                uint64_t bits = 0;
                bool ok = true;
                for (int i = 0; i < len; ++i) {
                    uint64_t const q = zigzag_encode(res[i]) >> k;
                    if (q > 4096ULL) {
                        ok = false;
                        break;
                    }
                    bits += q + 1ULL + static_cast<uint64_t>(k);
                }
                if (ok && bits < best_bits) {
                    best_bits = bits;
                    best_k = k;
                }
            }
            if (best_bits == UINT64_MAX) return {};

            std::vector<uint8_t> out;
            out.push_back(static_cast<uint8_t>(ResidualMode::GolombRice));
            out.push_back(static_cast<uint8_t>(best_k));
            FastBitWriter bw;
            bw.reserve_bytes(static_cast<size_t>((best_bits + 7ULL) / 8ULL) + 4u);
            for (int i = 0; i < len; ++i) {
                uint64_t const u = zigzag_encode(res[i]);
                uint64_t const q = u >> best_k;
                for (uint64_t z = 0; z < q; ++z) bw.write_bits(0, 1);
                bw.write_bits(1, 1);
                bw.write_bits(u, best_k);
            }
            bw.flush();
            out.insert(out.end(), bw.data().begin(), bw.data().end());
            return out;
        }

        // Empirical 1-context rANS (Mode 3: optimal for non-GGD discrete/sparse layers).
        inline std::vector<uint8_t> encode_rans_1ctx(const int64_t *res, int len) {
            int const base_len = len / 4;
            int const rem = len - 4 * base_len;

            std::vector<uint8_t> syms(static_cast<size_t>(len));
            std::vector<uint8_t> nbits(static_cast<size_t>(len));
            std::vector<uint64_t> extras(static_cast<size_t>(len));
            std::array<uint32_t, kNumSyms> counts{};

            for (int i = 0; i < len; ++i) {
                encode_token(zigzag_encode(res[i]), syms[static_cast<size_t>(i)], nbits[static_cast<size_t>(i)],
                             extras[static_cast<size_t>(i)]);
                counts[syms[static_cast<size_t>(i)]]++;
            }

            std::array<uint16_t, kNumSyms> freqs{};
            std::array<uint16_t, kNumSyms> cdfs{};
            normalize_freqs(counts, freqs, cdfs);

            FastBitWriter extra_bw;
            extra_bw.reserve_bytes(static_cast<size_t>(len));
            for (int k = 0; k < base_len; ++k) {
                for (int l = 0; l < 4; ++l) {
                    int const idx = l * base_len + k;
                    extra_bw.write_bits(extras[static_cast<size_t>(idx)], nbits[static_cast<size_t>(idx)]);
                }
            }
            for (int r = 0; r < rem; ++r) {
                int const idx = 4 * base_len + r;
                extra_bw.write_bits(extras[static_cast<size_t>(idx)], nbits[static_cast<size_t>(idx)]);
            }
            extra_bw.flush();

            std::array<uint32_t, 4> state{kRansL, kRansL, kRansL, kRansL};
            std::vector<uint8_t> rans_rev;
            rans_rev.reserve(static_cast<size_t>(len));

            auto rans_put = [&](uint32_t &st, uint8_t s) {
                uint32_t const f = freqs[s];
                uint32_t const b = cdfs[s];
                uint32_t const x_max = ((kRansL >> kProbBits) << 8) * f;
                while (st >= x_max) {
                    rans_rev.push_back(static_cast<uint8_t>(st & 0xFFu));
                    st >>= 8;
                }
                st = ((st / f) << kProbBits) + b + (st % f);
            };

            for (int r = rem - 1; r >= 0; --r) {
                rans_put(state[3], syms[size_t{4} * static_cast<size_t>(base_len) + static_cast<size_t>(r)]);
            }
            for (int k = base_len - 1; k >= 0; --k) {
                for (int l = 3; l >= 0; --l) {
                    rans_put(state[static_cast<size_t>(l)],
                             syms[static_cast<size_t>(l) * static_cast<size_t>(base_len) + static_cast<size_t>(k)]);
                }
            }

            std::vector<uint8_t> out;
            out.reserve(48u + rans_rev.size() + extra_bw.data().size());
            out.push_back(static_cast<uint8_t>(ResidualMode::Rans1Ctx));
            write_freq_table(out, freqs);
            push_u24_le(out, static_cast<uint32_t>(rans_rev.size()));
            for (int l = 0; l < 4; ++l) push_u32_le(out, state[static_cast<size_t>(l)]);
            for (auto it = rans_rev.rbegin(); it != rans_rev.rend(); ++it) out.push_back(*it);
            out.insert(out.end(), extra_bw.data().begin(), extra_bw.data().end());
            return out;
        }

        // Mode 4: Scale-Mixture-of-Gaussians Parametric GGD 116-Mode Viterbi + Causal/Cross-Ch rANS.
        inline std::vector<uint8_t> encode_param_ggd_rans(const int64_t *res, int len, int seg_idx, int shape,
                                                          uint8_t mod_mode, const std::vector<uint64_t> &us,
                                                          const int64_t *parent_res = nullptr) {
            if (parent_res == nullptr && mod_mode == 2u) mod_mode = 0u;
            int const seg_shift = 5 + (seg_idx & 3);
            int const seg_len = 1 << seg_shift;
            int const num_segs = (len + seg_len - 1) >> seg_shift;
            int const base_len = len / 4;
            int const rem = len - 4 * base_len;
            const auto &bank_sh = get_param_ggd_bank()[static_cast<size_t>(shape & 3)];

            uint8_t par_gain = 64u;
            if (mod_mode == 2u) {
                double sum_c = 0.0, sum_p = 0.0;
                for (int i = 0; i < len; ++i) {
                    sum_c += static_cast<double>(std::min<uint64_t>(us[static_cast<size_t>(i)], 1ULL << 36));
                    sum_p += static_cast<double>(std::min<uint64_t>(zigzag_encode(parent_res[i]), 1ULL << 36));
                }
                double const ratio = (sum_p > 1e-6) ? (sum_c / sum_p) : 1.0;
                par_gain = static_cast<uint8_t>(std::clamp(static_cast<int>(std::llround(ratio * 64.0)), 1, 255));
            }

            std::vector<int> center_m(static_cast<size_t>(num_segs), 0);
            for (int b = 0; b < num_segs; ++b) {
                int const s0 = b * seg_len;
                int const s1 = std::min(len, s0 + seg_len);
                double sum_u = 0.0;
                for (int i = s0; i < s1; ++i) sum_u += static_cast<double>(us[static_cast<size_t>(i)]);
                double const mu = sum_u / static_cast<double>(s1 - s0);
                int m = 0;
                if (mu <= 8.0) {
                    constexpr double kMus[13] = {0.20, 0.35, 0.55, 0.80, 1.15, 1.60, 2.15,
                                                 2.85, 3.70, 4.75, 6.00, 7.00, 8.00};
                    for (int j = 0; j < 13; ++j) {
                        if (mu >= kMus[j]) m = j;
                    }
                } else {
                    int const delta = static_cast<int>(
                        takx::det::round_bounded_i64(4.0 * takx::det::det_log2(std::clamp(mu / 8.0, 1.0, 1.0e18))));
                    m = std::clamp(12 + delta, 12, 115);
                }
                center_m[static_cast<size_t>(b)] = m;
            }

            auto trans_q6 = [](int pm, int cm) noexcept -> uint32_t {
                int const d = cm - pm;
                if (d == 0) return 64u;
                if (d == 1 || d == -1) return 3u * 64u;
                if (d == 2 || d == -2) return 4u * 64u;
                if (d >= -4 && d <= 4) return 6u * 64u;
                return 11u * 64u;
            };

            std::vector<std::vector<int>> cands(static_cast<size_t>(num_segs));
            std::vector<std::vector<uint64_t>> dp(static_cast<size_t>(num_segs));
            std::vector<std::vector<int>> par(static_cast<size_t>(num_segs));

            for (int b = 0; b < num_segs; ++b) {
                int const s0 = b * seg_len;
                int const s1 = std::min(len, s0 + seg_len);
                int const lo = std::max(0, center_m[static_cast<size_t>(b)] - 3);
                int const hi = std::min(115, center_m[static_cast<size_t>(b)] + 3);
                for (int m = lo; m <= hi; ++m) {
                    int kb = 0, li = 0;
                    param_mode_to_kb_lut(m, kb, li);
                    const auto &cq = bank_sh[static_cast<size_t>(li)].cost_q6;
                    uint64_t cost = static_cast<uint64_t>((s1 - s0) * kb) * 64ULL;
                    for (int i = s0; i < s1; ++i) {
                        uint64_t const q = us[static_cast<size_t>(i)] >> kb;
                        uint8_t sym = 0, nb = 0;
                        uint64_t ex = 0;
                        encode_ptoken(q, sym, nb, ex);
                        if (sym == 44u) {
                            int const bw = static_cast<int>(std::bit_width(q));
                            cost += static_cast<uint64_t>(12 + 6 + bw) * 64ULL;
                        } else {
                            cost += cq[sym];
                        }
                    }
                    cands[static_cast<size_t>(b)].push_back(m);
                    dp[static_cast<size_t>(b)].push_back(cost);
                }
                par[static_cast<size_t>(b)].assign(cands[static_cast<size_t>(b)].size(), -1);
                if (b > 0) {
                    size_t const cn = cands[static_cast<size_t>(b)].size();
                    size_t const pn = cands[static_cast<size_t>(b - 1)].size();
                    for (size_t j = 0; j < cn; ++j) {
                        uint64_t best_v = UINT64_MAX;
                        int best_p = 0;
                        for (size_t p = 0; p < pn; ++p) {
                            uint64_t const v =
                                dp[static_cast<size_t>(b - 1)][p] +
                                trans_q6(cands[static_cast<size_t>(b - 1)][p], cands[static_cast<size_t>(b)][j]);
                            if (v < best_v) {
                                best_v = v;
                                best_p = static_cast<int>(p);
                            }
                        }
                        dp[static_cast<size_t>(b)][j] += best_v;
                        par[static_cast<size_t>(b)][j] = best_p;
                    }
                }
            }

            int best_j = 0;
            for (size_t j = 1; j < dp[static_cast<size_t>(num_segs - 1)].size(); ++j) {
                if (dp[static_cast<size_t>(num_segs - 1)][j] <
                    dp[static_cast<size_t>(num_segs - 1)][static_cast<size_t>(best_j)]) {
                    best_j = static_cast<int>(j);
                }
            }
            std::vector<int> seg_m(static_cast<size_t>(num_segs));
            for (int b = num_segs - 1; b >= 0; --b) {
                seg_m[static_cast<size_t>(b)] = cands[static_cast<size_t>(b)][static_cast<size_t>(best_j)];
                best_j = par[static_cast<size_t>(b)][static_cast<size_t>(best_j)];
            }

            // Pack compact segment scale trajectory.
            FastBitWriter mbw;
            mbw.reserve_bytes(static_cast<size_t>(num_segs) / size_t{2} + size_t{4});
            mbw.write_bits(static_cast<uint64_t>(seg_m[0]), 7);
            for (int b = 1; b < num_segs; ++b) {
                int const d = seg_m[static_cast<size_t>(b)] - seg_m[static_cast<size_t>(b - 1)];
                if (d == 0) {
                    mbw.write_bits(1, 1); // 1 -> stay (1 bit)
                } else if (d == 1 || d == -1) {
                    mbw.write_bits(0b10, 2);
                    mbw.write_bits(d < 0 ? 1ULL : 0ULL, 1); // 010/110 (3 bits)
                } else if (d == 2 || d == -2) {
                    mbw.write_bits(0b100, 3);
                    mbw.write_bits(d < 0 ? 1ULL : 0ULL, 1); // 0100/1100 (4 bits)
                } else if (d >= -4 && d <= 4) {
                    mbw.write_bits(0b1000, 4);
                    uint64_t const sub = static_cast<uint64_t>((std::abs(d) - 3) | (d < 0 ? 2 : 0));
                    mbw.write_bits(sub, 2); // 6 bits
                } else {
                    mbw.write_bits(0, 4); // 0000 + 7-bit abs (11 bits)
                    mbw.write_bits(static_cast<uint64_t>(seg_m[static_cast<size_t>(b)]), 7);
                }
            }
            mbw.flush();

            std::vector<uint8_t> syms(static_cast<size_t>(len));
            std::vector<uint8_t> nbits(static_cast<size_t>(len));
            std::vector<uint8_t> kbs(static_cast<size_t>(len));
            std::vector<uint8_t> luts(static_cast<size_t>(len));
            std::vector<uint64_t> extras(static_cast<size_t>(len));

            for (int l = 0; l < 4; ++l) {
                int const start = l * base_len;
                int const l_len = (l == 3) ? (base_len + rem) : base_len;
                uint64_t prev_q = 8ULL;
                for (int k = 0; k < l_len; ++k) {
                    int const idx = start + k;
                    int const base_m = seg_m[static_cast<size_t>(idx >> seg_shift)];
                    uint64_t const scaled_pe =
                        (mod_mode == 2u)
                            ? ((parent_env_q4_at(parent_res, len, idx) * static_cast<uint64_t>(par_gain) + 32ULL) >> 6)
                            : 0ULL;
                    int const m = modulate_param_mode(base_m, mod_mode, prev_q, scaled_pe);
                    int kb = 0, li = 0;
                    param_mode_to_kb_lut(m, kb, li);
                    uint64_t const q = us[static_cast<size_t>(idx)] >> kb;
                    kbs[static_cast<size_t>(idx)] = static_cast<uint8_t>(kb);
                    luts[static_cast<size_t>(idx)] = static_cast<uint8_t>(li);
                    encode_ptoken(q, syms[static_cast<size_t>(idx)], nbits[static_cast<size_t>(idx)],
                                  extras[static_cast<size_t>(idx)]);
                    prev_q = (prev_q + std::min<uint64_t>(q, 1024ULL) + 1ULL) >> 1;
                }
            }

            FastBitWriter ebw;
            ebw.reserve_bytes(static_cast<size_t>(len));
            auto emit_ex = [&](int idx) {
                uint8_t const s = syms[static_cast<size_t>(idx)];
                uint8_t const kb = kbs[static_cast<size_t>(idx)];
                if (s == 44u) {
                    uint64_t const q = extras[static_cast<size_t>(idx)]; // >= 2048
                    int const bw = static_cast<int>(std::bit_width(q));  // 12..64
                    ebw.write_bits(static_cast<uint64_t>(bw - 1), 6);
                    ebw.write_bits(q, bw);
                } else if (nbits[static_cast<size_t>(idx)] > 0u) {
                    ebw.write_bits(extras[static_cast<size_t>(idx)], nbits[static_cast<size_t>(idx)]);
                }
                if (kb > 0u) {
                    ebw.write_bits(us[static_cast<size_t>(idx)], kb);
                }
            };
            for (int k = 0; k < base_len; ++k) {
                for (int l = 0; l < 4; ++l) emit_ex(l * base_len + k);
            }
            for (int r = 0; r < rem; ++r) emit_ex(4 * base_len + r);
            ebw.flush();

            std::array<uint32_t, 4> state{kRansL, kRansL, kRansL, kRansL};
            std::vector<uint8_t> rrev;
            rrev.reserve(static_cast<size_t>(len));

            auto rput = [&](uint32_t &st, uint8_t li, uint8_t s) {
                uint32_t const f = bank_sh[li].freqs[s];
                uint32_t const b = bank_sh[li].cdfs[s];
                uint32_t const x_max = ((kRansL >> kParamProbBits) << 8) * f;
                while (st >= x_max) {
                    rrev.push_back(static_cast<uint8_t>(st & 0xFFu));
                    st >>= 8;
                }
                st = ((st / f) << kParamProbBits) + b + (st % f);
            };
            for (int r = rem - 1; r >= 0; --r) {
                int const idx = 4 * base_len + r;
                rput(state[3], luts[static_cast<size_t>(idx)], syms[static_cast<size_t>(idx)]);
            }
            for (int k = base_len - 1; k >= 0; --k) {
                for (int l = 3; l >= 0; --l) {
                    int const idx = l * base_len + k;
                    rput(state[static_cast<size_t>(l)], luts[static_cast<size_t>(idx)], syms[static_cast<size_t>(idx)]);
                }
            }
            (void)res;

            std::vector<uint8_t> out;
            out.reserve(32u + mbw.data().size() + rrev.size() + ebw.data().size());
            out.push_back(static_cast<uint8_t>(ResidualMode::ParametricGgdRans));
            uint8_t const flags = static_cast<uint8_t>((shape & 3) | ((seg_idx & 3) << 2) | ((mod_mode & 3u) << 4));
            out.push_back(flags);
            if (mod_mode == 2u) out.push_back(par_gain);
            push_u16_le(out, static_cast<uint16_t>(mbw.data().size()));
            out.insert(out.end(), mbw.data().begin(), mbw.data().end());
            push_u24_le(out, static_cast<uint32_t>(rrev.size()));
            for (int l = 0; l < 4; ++l) push_u32_le(out, state[static_cast<size_t>(l)]);
            for (auto it = rrev.rbegin(); it != rrev.rend(); ++it) out.push_back(*it);
            out.insert(out.end(), ebw.data().begin(), ebw.data().end());
            return out;
        }

        // Mode 5 (FastRans16): 4-way contiguous 16-bit-renorm Mag+Sign GGD rANS with 8 shapes x 1/8-octave scales.
        struct FastRans16Plan {
            int seg_idx = 2;
            int shape = 4;
            uint8_t mod_mode = 0u;
            uint8_t par_gain = 64u;
            std::vector<uint8_t> seg_m;
            uint64_t est_q6 = UINT64_MAX;
        };

        inline uint64_t fast_rans16_seg_traj_bits(const std::vector<uint8_t> &seg_m) noexcept {
            if (seg_m.empty()) return 0ULL;
            uint64_t bits = 8ULL;
            for (size_t b = 1; b < seg_m.size(); ++b) {
                int const d = static_cast<int>(seg_m[b]) - static_cast<int>(seg_m[b - size_t{1}]);
                if (d == 0)
                    bits += 1ULL;
                else if (d == 1 || d == -1)
                    bits += 3ULL;
                else if (d == 2 || d == -2)
                    bits += 4ULL;
                else if (d >= -6 && d <= 6)
                    bits += 7ULL;
                else
                    bits += 12ULL;
            }
            return bits;
        }

        inline FastRans16Plan plan_fast_rans16(const int64_t *res, int len, int seg_idx, int shape, uint8_t mod_mode,
                                               const uint64_t *abs_r, uint64_t nz_cnt, const int64_t *parent_res,
                                               const std::vector<uint8_t> *reuse_seg_m = nullptr, bool wide_dp = false,
                                               const uint64_t *precomp_scaled_pe = nullptr,
                                               uint8_t precomp_par_gain = 0u,
                                               FastRansMod0SegCache *mod0_cache = nullptr) {
            (void)res;
            const auto &bank_sh = get_fast_ggd_bank()[static_cast<size_t>(shape & 7)];
            int const seg_shift = 4 + (seg_idx & 3); // 16, 32, 64, 128
            int const seg_len = 1 << seg_shift;
            int const num_segs = (len + seg_len - 1) >> seg_shift;

            FastRans16Plan plan;
            plan.seg_idx = seg_idx;
            plan.shape = shape;
            plan.mod_mode = mod_mode;

            if (mod_mode == 2u && parent_res != nullptr) {
                if (precomp_par_gain != 0u) {
                    plan.par_gain = precomp_par_gain;
                } else {
                    double sum_cur = 0.0, sum_par = 0.0;
                    for (int i = 0; i < len; ++i) {
                        sum_cur += static_cast<double>(abs_r[i]);
                        sum_par += static_cast<double>(abs_i64_u64(parent_res[i]));
                    }
                    if (sum_par > 1.0 && sum_cur > 1.0) {
                        double const ratio = (sum_cur / sum_par) * 64.0;
                        plan.par_gain = static_cast<uint8_t>(std::clamp(static_cast<int>(std::llround(ratio)), 1, 255));
                    }
                }
            }

            uint64_t dp_best_q6 = UINT64_MAX;
            uint64_t plan_ops = 0ULL;
            bool ran_dp = false;
            if (reuse_seg_m != nullptr && static_cast<int>(reuse_seg_m->size()) == num_segs) {
                plan.seg_m = *reuse_seg_m;
            } else {
                ran_dp = true;
                bool const use_mod0_cache = (mod_mode == 0u && mod0_cache != nullptr);
                bool const read_mod0_cache = use_mod0_cache && mod0_cache->valid && mod0_cache->len == len &&
                                             static_cast<int>(mod0_cache->center_m.size()) == num_segs &&
                                             static_cast<int>(mod0_cache->segs.size()) == num_segs &&
                                             (!wide_dp || mod0_cache->wide_dp);
                bool const write_mod0_cache = use_mod0_cache && !read_mod0_cache;
                thread_local std::vector<int> center_m;
                std::vector<int> &cm_ref = use_mod0_cache ? mod0_cache->center_m : center_m;
                if (!read_mod0_cache) {
                    cm_ref.resize(static_cast<size_t>(num_segs));
                    for (int b = 0; b < num_segs; ++b) {
                        int const s0 = b << seg_shift;
                        int const s1 = std::min(len, s0 + seg_len);
                        uint64_t seg_or = 0ULL;
                        uint64_t seg_sum = 0ULL;
                        for (int i = s0; i < s1; ++i) {
                            uint64_t const a = abs_r[i];
                            seg_or |= a;
                            seg_sum += a;
                        }
                        double sum_a = 0.0;
                        if ((seg_or >> 46) == 0ULL) [[likely]] {
                            sum_a = static_cast<double>(seg_sum);
                        } else {
                            for (int i = s0; i < s1; ++i) sum_a += static_cast<double>(abs_r[i]);
                        }
                        cm_ref[static_cast<size_t>(b)] = fast_mu_to_center_m(sum_a / static_cast<double>(s1 - s0));
                    }
                    if (write_mod0_cache) {
                        mod0_cache->len = len;
                        mod0_cache->wide_dp = wide_dp;
                        mod0_cache->kb_lo.resize(static_cast<size_t>(num_segs));
                        mod0_cache->n_kb.resize(static_cast<size_t>(num_segs));
                        mod0_cache->segs.resize(static_cast<size_t>(num_segs));
                    }
                }
                const bool use_avx2_dot =
#if TAK_X86_SIMD
                    takx::simd::cpu_supports_avx2();
#else
                    false;
#endif

                constexpr int kMaxCand = 11;
                size_t const dp_sz = static_cast<size_t>(num_segs) * static_cast<size_t>(kMaxCand);
                thread_local std::vector<int> c_mode;
                thread_local std::vector<int> c_cnt;
                thread_local std::vector<uint64_t> dp;
                thread_local std::vector<int> par;
                thread_local std::vector<uint64_t> tl_scaled_pe;
                c_mode.resize(dp_sz);
                c_cnt.resize(static_cast<size_t>(num_segs));
                dp.resize(dp_sz);
                par.assign(dp_sz, -1);
                const uint64_t *scaled_pe_ptr = precomp_scaled_pe;
                if (mod_mode == 2u && parent_res != nullptr && scaled_pe_ptr == nullptr) {
                    tl_scaled_pe.resize(static_cast<size_t>(len));
                    for (int i = 0; i < len; ++i) {
                        tl_scaled_pe[static_cast<size_t>(i)] =
                            (fast_parent_env_q4_at(parent_res, len, i) * static_cast<uint64_t>(plan.par_gain) +
                             32ULL) >>
                            6;
                    }
                    scaled_pe_ptr = tl_scaled_pe.data();
                }

                bool ran_cached_mod0_dp = false;
#if TAK_X86_SIMD
                if (mod_mode != 2u && read_mod0_cache && use_avx2_dot) {
                    plan_fast_rans16_mod0_dp_cached_avx2(len, num_segs, seg_shift, seg_len, wide_dp, *mod0_cache,
                                                         bank_sh, c_mode, c_cnt, dp, par, plan_ops);
                    ran_cached_mod0_dp = true;
                }
#endif
                for (int b = 0; !ran_cached_mod0_dp && b < num_segs; ++b) {
                    int const s0 = b << seg_shift;
                    int const s1 = std::min(len, s0 + seg_len);
                    int const slen = s1 - s0;
                    int const lo = std::max(0, cm_ref[static_cast<size_t>(b)] - (wide_dp ? 6 : 4));
                    int const hi = std::min(255, cm_ref[static_cast<size_t>(b)] + 4);
                    int cnt = 0;
                    int const base_off = b * kMaxCand;
                    if (mod_mode == 2u && parent_res != nullptr) {
                        int const em_lo = std::max(0, lo - 3);
                        int const em_hi = std::min(255, hi + 4);
                        int kb_min = 0, kb_max = 0, li_tmp = 0;
                        fast_mode_to_kb_lut(em_lo, kb_min, li_tmp);
                        fast_mode_to_kb_lut(em_hi, kb_max, li_tmp);
                        int const n_kb = (kb_max - kb_min) + 1;
                        if (n_kb <= 4 && slen <= 128) {
                            uint8_t sym_tab[4][128];
                            int16_t esc_tab[4][128];
                            for (int ks = 0; ks < n_kb; ++ks) {
                                int const kb = kb_min + ks;
                                for (int idx = 0; idx < slen; ++idx) {
                                    uint64_t const q = abs_r[s0 + idx] >> kb;
                                    if (q < 256ULL) [[likely]] {
                                        sym_tab[ks][idx] = kFTokenSym256[static_cast<size_t>(q)];
                                        esc_tab[ks][idx] = int16_t{0};
                                    } else {
                                        sym_tab[ks][idx] = 24u;
                                        esc_tab[ks][idx] =
                                            static_cast<int16_t>((static_cast<int>(std::bit_width(q)) - 12) * 64);
                                    }
                                }
                            }
                            for (int m = lo; m <= hi; ++m) {
                                uint64_t const ref_q4 = fast_mode_mu_q4(m);
                                int d_ks[7];
                                uint64_t d_kb_q6[7];
                                const uint16_t *d_cq[7];
                                for (int di = 0; di < 7; ++di) {
                                    int em = m;
                                    if (di == 1)
                                        em = std::min(255, m + 1);
                                    else if (di == 2)
                                        em = std::min(255, m + 2);
                                    else if (di == 3)
                                        em = std::min(255, m + 4);
                                    else if (di == 4 && m >= 4)
                                        em = std::max(0, m - 1);
                                    else if (di == 5 && m >= 6)
                                        em = std::max(0, m - 2);
                                    else if (di == 6 && m >= 8)
                                        em = std::max(0, m - 3);
                                    int kb = 0, li = 0;
                                    fast_mode_to_kb_lut(em, kb, li);
                                    d_ks[di] = kb - kb_min;
                                    d_kb_q6[di] = static_cast<uint64_t>(kb) * 64ULL;
                                    d_cq[di] = bank_sh[static_cast<size_t>(li)].cost_q6.data();
                                }
                                uint64_t const thr_p4 = ref_q4 << 1;
                                uint64_t const thr_p2 = ref_q4 + (ref_q4 >> 1);
                                uint64_t const thr_p1 = ref_q4 + (ref_q4 >> 2);
                                uint64_t const thr_m1_eff = (m >= 4) ? (ref_q4 << 1) : 0ULL;
                                uint64_t const ref_q4_m6 = (m >= 6) ? ref_q4 : 0ULL;
                                uint64_t const ref_q4_m8 = (m >= 8) ? ref_q4 : 0ULL;
                                uint64_t cost = 0ULL;
                                for (int idx = 0; idx < slen; ++idx) {
                                    uint64_t const spe = scaled_pe_ptr[static_cast<size_t>(s0 + idx)];
                                    int di = 0;
                                    if (spe > thr_p1) {
                                        di = (spe > thr_p4) ? 3 : ((spe > thr_p2) ? 2 : 1);
                                    } else if (spe * 3ULL < thr_m1_eff) {
                                        di = ((spe << 2) < ref_q4_m8) ? 6 : (((spe << 1) < ref_q4_m6) ? 5 : 4);
                                    }
                                    int const ks = d_ks[di];
                                    cost += d_kb_q6[di] + static_cast<uint64_t>(d_cq[di][sym_tab[ks][idx]]) +
                                            static_cast<uint64_t>(static_cast<int64_t>(esc_tab[ks][idx]));
                                }
                                c_mode[static_cast<size_t>(base_off) + static_cast<size_t>(cnt)] = m;
                                dp[static_cast<size_t>(base_off) + static_cast<size_t>(cnt)] = cost;
                                ++cnt;
                            }
                        } else {
                            for (int m = lo; m <= hi; ++m) {
                                uint64_t cost = 0ULL;
                                for (int i = s0; i < s1; ++i) {
                                    int const em = modulate_fast_mode(m, 2u, 0u, scaled_pe_ptr[static_cast<size_t>(i)]);
                                    int kb = 0, li = 0;
                                    fast_mode_to_kb_lut(em, kb, li);
                                    const auto &cq = bank_sh[static_cast<size_t>(li)].cost_q6;
                                    uint64_t const q = abs_r[i] >> kb;
                                    cost += static_cast<uint64_t>(kb) * 64ULL;
                                    if (q < 256ULL) [[likely]] {
                                        cost += cq[kFTokenSym256[static_cast<size_t>(q)]];
                                    } else {
                                        int const bw = static_cast<int>(std::bit_width(q));
                                        cost += static_cast<uint64_t>(cq[24]) + static_cast<uint64_t>(bw) * 64ULL -
                                                12ULL * 64ULL;
                                    }
                                }
                                c_mode[static_cast<size_t>(base_off) + static_cast<size_t>(cnt)] = m;
                                dp[static_cast<size_t>(base_off) + static_cast<size_t>(cnt)] = cost;
                                ++cnt;
                            }
                        }
                        plan_ops += static_cast<uint64_t>(cnt) * static_cast<uint64_t>(slen);
                    } else {
                        // Across hi - lo <= 10 consecutive modes, kb is monotone and takes at most 3 distinct values.
                        int kb_lo = 0, li_tmp = 0;
                        fast_mode_to_kb_lut(lo, kb_lo, li_tmp);
                        int kb_hi = 0;
                        fast_mode_to_kb_lut(hi, kb_hi, li_tmp);
                        int n_kb = (kb_hi - kb_lo) + 1;
                        FastRansMod0SegCache::SegHistBlock local_sb{};
                        FastRansMod0SegCache::SegHistBlock &sb =
                            use_mod0_cache ? mod0_cache->segs[static_cast<size_t>(b)] : local_sb;
                        if (read_mod0_cache) {
                            kb_lo = static_cast<int>(mod0_cache->kb_lo[static_cast<size_t>(b)]);
                            n_kb = static_cast<int>(mod0_cache->n_kb[static_cast<size_t>(b)]);
                        } else {
                            std::memset(sb.kb_hist, 0, sizeof(sb.kb_hist));
                            sb.kb_esc_q6[0] = sb.kb_esc_q6[1] = sb.kb_esc_q6[2] = 0ULL;
                            sb.nz_seg = 0ULL;
                            if (n_kb == 2) {
                                uint16_t *h0 = sb.kb_hist[0];
                                uint16_t *h1 = sb.kb_hist[1];
                                uint64_t esc_bw0 = 0ULL, esc_c0 = 0ULL;
                                uint64_t esc_bw1 = 0ULL, esc_c1 = 0ULL;
                                uint64_t nz_s = 0ULL;
                                int const kb0 = kb_lo;
                                int const kb1 = kb_lo + 1;
                                for (int i = s0; i < s1; ++i) {
                                    uint64_t const a = abs_r[i];
                                    if (a != 0ULL) ++nz_s;
                                    uint64_t const q0 = a >> kb0;
                                    if (q0 < 256ULL) [[likely]] {
                                        h0[kFTokenSym256[static_cast<size_t>(q0)]]++;
                                    } else {
                                        h0[24]++;
                                        esc_bw0 += static_cast<uint64_t>(std::bit_width(q0));
                                        esc_c0++;
                                    }
                                    uint64_t const q1 = a >> kb1;
                                    if (q1 < 256ULL) [[likely]] {
                                        h1[kFTokenSym256[static_cast<size_t>(q1)]]++;
                                    } else {
                                        h1[24]++;
                                        esc_bw1 += static_cast<uint64_t>(std::bit_width(q1));
                                        esc_c1++;
                                    }
                                }
                                sb.nz_seg = nz_s;
                                sb.kb_esc_q6[0] = (esc_bw0 - esc_c0 * 12ULL) * 64ULL;
                                sb.kb_esc_q6[1] = (esc_bw1 - esc_c1 * 12ULL) * 64ULL;
                            } else {
                                for (int ks = 0; ks < n_kb; ++ks) {
                                    int const kb = kb_lo + ks;
                                    uint16_t *h = sb.kb_hist[ks];
                                    uint64_t esc_bw = 0ULL;
                                    uint64_t esc_c = 0ULL;
                                    if (ks == 0) {
                                        uint64_t nz_s = 0ULL;
                                        for (int i = s0; i < s1; ++i) {
                                            uint64_t const a = abs_r[i];
                                            if (a != 0ULL) ++nz_s;
                                            uint64_t const q = a >> kb;
                                            if (q < 256ULL) [[likely]] {
                                                h[kFTokenSym256[static_cast<size_t>(q)]]++;
                                            } else {
                                                h[24]++;
                                                esc_bw += static_cast<uint64_t>(std::bit_width(q));
                                                esc_c++;
                                            }
                                        }
                                        sb.nz_seg = nz_s;
                                    } else {
                                        for (int i = s0; i < s1; ++i) {
                                            uint64_t const q = abs_r[i] >> kb;
                                            if (q < 256ULL) [[likely]] {
                                                h[kFTokenSym256[static_cast<size_t>(q)]]++;
                                            } else {
                                                h[24]++;
                                                esc_bw += static_cast<uint64_t>(std::bit_width(q));
                                                esc_c++;
                                            }
                                        }
                                    }
                                    sb.kb_esc_q6[ks] = (esc_bw - esc_c * 12ULL) * 64ULL;
                                }
                            }
                            if (write_mod0_cache) {
                                mod0_cache->kb_lo[static_cast<size_t>(b)] = static_cast<uint8_t>(kb_lo);
                                mod0_cache->n_kb[static_cast<size_t>(b)] = static_cast<uint8_t>(n_kb);
                            }
                        }
#if TAK_X86_SIMD
                        if (use_avx2_dot) {
                            cnt = plan_fast_rans16_score_seg_avx2(lo, hi, slen, kb_lo, sb, bank_sh,
                                                                  c_mode.data() + base_off, dp.data() + base_off);
                        } else
#endif
                        {
                            (void)use_avx2_dot;
                            for (int m = lo; m <= hi; ++m) {
                                int kb = 0, li = 0;
                                fast_mode_to_kb_lut(m, kb, li);
                                int const ks = kb - kb_lo;
                                const uint16_t *h = sb.kb_hist[ks];
                                const auto &cq = bank_sh[static_cast<size_t>(li)].cost_q6;
                                uint64_t cost =
                                    static_cast<uint64_t>(slen) * static_cast<uint64_t>(kb) * 64ULL + sb.kb_esc_q6[ks];
                                for (int s = 0; s < 25; ++s) {
                                    cost += static_cast<uint64_t>(h[s]) * static_cast<uint64_t>(cq[s]);
                                }
                                c_mode[static_cast<size_t>(base_off) + static_cast<size_t>(cnt)] = m;
                                dp[static_cast<size_t>(base_off) + static_cast<size_t>(cnt)] = cost;
                                ++cnt;
                            }
                        }
                        plan_ops += static_cast<uint64_t>(read_mod0_cache ? 0 : (n_kb * slen)) +
                                    static_cast<uint64_t>(cnt) * 25ULL;
                    }
                    c_cnt[static_cast<size_t>(b)] = cnt;
                    if (b > 0) {
                        int const prev_off = (b - 1) * kMaxCand;
                        int const pcnt = c_cnt[static_cast<size_t>(b - 1)];
                        int const prev_lo = c_mode[static_cast<size_t>(prev_off)];
                        int const shift = lo - prev_lo;
                        uint64_t prev_dp[kMaxCand];
                        for (int p = 0; p < pcnt; ++p) {
                            prev_dp[p] = dp[static_cast<size_t>(prev_off) + static_cast<size_t>(p)];
                        }
                        for (int j = 0; j < cnt; ++j) {
                            uint64_t best_v = UINT64_MAX;
                            int best_p = 0;
                            int const j_sh = j + shift;
                            for (int p = 0; p < pcnt; ++p) {
                                int const d = (j_sh >= p) ? (j_sh - p) : (p - j_sh);
                                static constexpr uint32_t kTransQ6Abs[8] = {64u,  192u, 256u, 448u,
                                                                            448u, 448u, 448u, 768u};
                                uint64_t const v = prev_dp[p] + kTransQ6Abs[d < 7 ? d : 7];
                                if (v < best_v) {
                                    best_v = v;
                                    best_p = p;
                                }
                            }
                            dp[static_cast<size_t>(base_off) + static_cast<size_t>(j)] += best_v;
                            par[static_cast<size_t>(base_off) + static_cast<size_t>(j)] = best_p;
                        }
                        plan_ops += static_cast<uint64_t>(cnt) * static_cast<uint64_t>(pcnt);
                    }
                }

                if (write_mod0_cache) {
                    mod0_cache->valid = true;
                }
                int best_j = 0;
                {
                    int const last_off = (num_segs - 1) * kMaxCand;
                    int const lcnt = c_cnt[static_cast<size_t>(num_segs - 1)];
                    for (int j = 1; j < lcnt; ++j) {
                        if (dp[static_cast<size_t>(last_off) + static_cast<size_t>(j)] <
                            dp[static_cast<size_t>(last_off) + static_cast<size_t>(best_j)]) {
                            best_j = j;
                        }
                    }
                    dp_best_q6 = dp[static_cast<size_t>(last_off) + static_cast<size_t>(best_j)];
                }
                plan.seg_m.resize(static_cast<size_t>(num_segs));
                for (int b = num_segs - 1; b >= 0; --b) {
                    plan.seg_m[static_cast<size_t>(b)] = static_cast<uint8_t>(
                        c_mode[static_cast<size_t>(b) * static_cast<size_t>(kMaxCand) + static_cast<size_t>(best_j)]);
                    best_j = par[static_cast<size_t>(b) * static_cast<size_t>(kMaxCand) + static_cast<size_t>(best_j)];
                }
            }

            uint64_t const mbw_bits = fast_rans16_seg_traj_bits(plan.seg_m);
            uint64_t const mbw_bytes = (mbw_bits + 7ULL) >> 3;
            uint64_t const hdr_q6 = (22ULL + (mod_mode == 2u ? 1ULL : 0ULL) + mbw_bytes) * 512ULL;
            if ((mod_mode == 0u || (mod_mode == 2u && parent_res != nullptr)) && ran_dp) {
                uint64_t const trans_bits = mbw_bits - 8ULL;
                uint64_t const sample_bits_q6 = (dp_best_q6 - trans_bits * 64ULL) + nz_cnt * 64ULL;
                plan.est_q6 = hdr_q6 + sample_bits_q6;
                record_plan_work(plan_ops, 1ULL);
            } else {
                FastRansHist24 hist{};
                hist.header_q6 = hdr_q6;
                if (mod_mode != 0u || mod0_cache == nullptr ||
                    !build_fast_rans_hist24_from_mod0_cache(len, seg_idx, plan.seg_m, *mod0_cache, hist)) {
                    build_fast_rans_hist24(len, seg_idx, mod_mode, plan.par_gain, plan.seg_m, abs_r, parent_res,
                                           precomp_scaled_pe, hist);
                }
                plan.est_q6 = score_fast_rans_hist24(hist, shape);
                if (ran_dp && plan_ops > 0ULL) record_plan_work(plan_ops, 0ULL);
            }
            return plan;
        }

        inline std::vector<uint8_t> encode_fast_rans16_from_plan(const int64_t *res, int len,
                                                                 const FastRans16Plan &plan, const uint64_t *abs_r,
                                                                 const int64_t *parent_res = nullptr) {
            int const seg_idx = plan.seg_idx;
            int const shape = plan.shape;
            uint8_t const mod_mode = plan.mod_mode;
            uint8_t const par_gain = plan.par_gain;
            const auto &seg_m = plan.seg_m;
            const auto &bank_sh = get_fast_ggd_bank()[static_cast<size_t>(shape & 7)];
            int const seg_shift = 4 + (seg_idx & 3); // 16, 32, 64, 128
            int const num_segs = static_cast<int>(seg_m.size());

            // Pack compact 8-bit segment scale trajectory.
            FastBitWriter mbw;
            mbw.reserve_bytes(static_cast<size_t>(num_segs) / size_t{2} + size_t{4});
            mbw.write_bits(static_cast<uint64_t>(seg_m[0]), 8);
            for (int b = 1; b < num_segs; ++b) {
                int const d = static_cast<int>(seg_m[static_cast<size_t>(b)]) -
                              static_cast<int>(seg_m[static_cast<size_t>(b - 1)]);
                if (d == 0) {
                    mbw.write_bits(1, 1); // 1 -> stay (1 bit)
                } else if (d == 1 || d == -1) {
                    mbw.write_bits(0b10, 2);
                    mbw.write_bits(d < 0 ? 1ULL : 0ULL, 1); // 3 bits
                } else if (d == 2 || d == -2) {
                    mbw.write_bits(0b100, 3);
                    mbw.write_bits(d < 0 ? 1ULL : 0ULL, 1); // 4 bits
                } else if (d >= -6 && d <= 6) {
                    mbw.write_bits(0b1000, 4);
                    mbw.write_bits(d < 0 ? 1ULL : 0ULL, 1);
                    mbw.write_bits(static_cast<uint64_t>(std::abs(d) - 3), 2); // 7 bits
                } else {
                    mbw.write_bits(0, 4);
                    mbw.write_bits(static_cast<uint64_t>(seg_m[static_cast<size_t>(b)]), 8); // 12 bits
                }
            }
            mbw.flush();

            thread_local std::vector<uint8_t> syms;
            thread_local std::vector<uint8_t> luts;
            syms.resize(static_cast<size_t>(len));
            luts.resize(static_cast<size_t>(len));
            FastBitWriter ebw;
            ebw.reserve_bytes(static_cast<size_t>(len));

            std::array<uint32_t, 4> lane_ema{4u, 4u, 4u, 4u};
            for (int i = 0; i < len; ++i) {
                int const base_m = static_cast<int>(seg_m[static_cast<size_t>(i >> seg_shift)]);
                int m = base_m;
                int const lane = i & 3;
                if (mod_mode == 1u) {
                    m = modulate_fast_mode(base_m, 1u, lane_ema[static_cast<size_t>(lane)], 0ULL);
                } else if (mod_mode == 2u) {
                    uint64_t const scaled_pe =
                        (fast_parent_env_q4_at(parent_res, len, i) * static_cast<uint64_t>(par_gain) + 32ULL) >> 6;
                    m = modulate_fast_mode(base_m, 2u, 0u, scaled_pe);
                }
                int kb = 0, li = 0;
                fast_mode_to_kb_lut(m, kb, li);
                uint64_t const a = abs_r[i];
                uint64_t const q = a >> kb;
                uint8_t sym = 0, nb = 0;
                uint64_t ex = 0;
                encode_ftoken(q, sym, nb, ex);
                syms[static_cast<size_t>(i)] = sym;
                luts[static_cast<size_t>(i)] = static_cast<uint8_t>(li);

                if (sym == 24u) {
                    int const bw = static_cast<int>(std::bit_width(q)); // 9..64
                    ebw.write_bits(static_cast<uint64_t>(bw) - 1ULL, 6);
                    ebw.write_bits(q, bw);
                } else if (nb > 0u) {
                    ebw.write_bits(ex, nb);
                }
                if (kb > 0) {
                    ebw.write_bits(a, kb);
                }
                if (a != 0ULL) {
                    ebw.write_bits(res[i] < 0 ? 1ULL : 0ULL, 1);
                }
                if (mod_mode == 1u) {
                    lane_ema[static_cast<size_t>(lane)] = (lane_ema[static_cast<size_t>(lane)] +
                                                           static_cast<uint32_t>(std::min<uint64_t>(q, 512ULL)) + 1u) >>
                                                          1;
                }
            }
            ebw.flush();

            std::array<uint32_t, 4> state{kRans16L, kRans16L, kRans16L, kRans16L};
            thread_local std::vector<uint16_t> rrev16;
            rrev16.clear();
            rrev16.reserve(static_cast<size_t>(len) / size_t{2} + size_t{8});

            for (int i = len - 1; i >= 0; --i) {
                uint32_t &st = state[static_cast<size_t>(i & 3)];
                uint8_t const li = luts[static_cast<size_t>(i)];
                uint8_t const s = syms[static_cast<size_t>(i)];
                uint32_t const f = bank_sh[li].freqs[s];
                uint32_t const b = bank_sh[li].cdfs[s];
                uint32_t const x_max = f << 21; // ((kRans16L >> 11) << 16) * f
                if (st >= x_max) {
                    rrev16.push_back(static_cast<uint16_t>(st & 0xFFFFu));
                    st >>= 16;
                }
                st = ((st / f) << kFastProbBits) + b + (st % f);
            }

            std::vector<uint8_t> out;
            out.reserve(size_t{32} + mbw.data().size() + rrev16.size() * size_t{2} + ebw.data().size());
            out.push_back(static_cast<uint8_t>(ResidualMode::FastRans16));
            uint8_t const flags = static_cast<uint8_t>((shape & 7) | ((seg_idx & 3) << 3) | ((mod_mode & 3u) << 5));
            out.push_back(flags);
            if (mod_mode == 2u) out.push_back(par_gain);
            push_u16_le(out, static_cast<uint16_t>(mbw.data().size()));
            out.insert(out.end(), mbw.data().begin(), mbw.data().end());
            push_u24_le(out, static_cast<uint32_t>(rrev16.size()));
            for (int l = 0; l < 4; ++l) push_u32_le(out, state[static_cast<size_t>(l)]);
            for (auto it = rrev16.rbegin(); it != rrev16.rend(); ++it) push_u16_le(out, *it);
            out.insert(out.end(), ebw.data().begin(), ebw.data().end());
            return out;
        }

        inline std::vector<uint8_t> encode_fast_rans16(const int64_t *res, int len, int seg_idx, int shape,
                                                       uint8_t mod_mode, const uint64_t *abs_r,
                                                       const int64_t *parent_res = nullptr) {
            uint64_t nz_cnt = 0ULL;
            for (int i = 0; i < len; ++i) {
                if (abs_r[i] != 0ULL) ++nz_cnt;
            }
            FastRans16Plan const plan = plan_fast_rans16(res, len, seg_idx, shape, mod_mode, abs_r, nz_cnt, parent_res);
            return encode_fast_rans16_from_plan(res, len, plan, abs_r, parent_res);
        }

        inline uint64_t estimate_rans_1ctx_q6(const int64_t *res, int len) {
            record_plan_work(static_cast<uint64_t>(std::max(0, len)) + static_cast<uint64_t>(kNumSyms), 1ULL);
            std::array<uint32_t, kNumSyms> counts{};
            uint64_t extra_bits = 0ULL;
            for (int i = 0; i < len; ++i) {
                uint8_t sym = 0, nb = 0;
                uint64_t ex = 0;
                encode_token(zigzag_encode(res[i]), sym, nb, ex);
                counts[sym]++;
                extra_bits += static_cast<uint64_t>(nb);
            }
            std::array<uint16_t, kNumSyms> freqs{};
            std::array<uint16_t, kNumSyms> cdfs{};
            normalize_freqs(counts, freqs, cdfs);
            std::vector<uint8_t> tmp_hdr;
            write_freq_table(tmp_hdr, freqs);
            uint64_t sym_q6 = 0ULL;
            for (size_t s = 0; s < static_cast<size_t>(kNumSyms); ++s) {
                if (counts[s] == 0u || freqs[s] == 0u) continue;
                double const bits = static_cast<double>(kProbBits) - takx::det::det_log2(static_cast<double>(freqs[s]));
                uint64_t const cost_s_q6 =
                    static_cast<uint64_t>(std::max<int64_t>(0LL, takx::det::round_bounded_i64(bits * 64.0)));
                sym_q6 += static_cast<uint64_t>(counts[s]) * cost_s_q6;
            }
            return (15ULL + static_cast<uint64_t>(tmp_hdr.size())) * 512ULL + sym_q6 + extra_bits * 64ULL;
        }

        inline uint64_t estimate_rice_q6(const int64_t *res, int len) noexcept {
            record_plan_work(static_cast<uint64_t>(std::max(0, len)) * 5ULL, 1ULL);
            uint64_t sum_u = 0;
            for (int i = 0; i < len; ++i) sum_u += zigzag_encode(res[i]);
            uint64_t const mean_u = sum_u / static_cast<uint64_t>(std::max(1, len));
            int est_k = (mean_u > 0) ? (63 - static_cast<int>(std::countl_zero(mean_u))) : 0;
            est_k = std::clamp(est_k, 0, 31);

            uint64_t best_bits = UINT64_MAX;
            for (int k = std::max(0, est_k - 2); k <= std::min(31, est_k + 2); ++k) {
                uint64_t bits = 0;
                bool ok = true;
                for (int i = 0; i < len; ++i) {
                    uint64_t const q = zigzag_encode(res[i]) >> k;
                    if (q > 4096ULL) {
                        ok = false;
                        break;
                    }
                    bits += q + 1ULL + static_cast<uint64_t>(k);
                }
                if (ok && bits < best_bits) {
                    best_bits = bits;
                }
            }
            if (best_bits == UINT64_MAX) return UINT64_MAX;
            return (2ULL + ((best_bits + 7ULL) >> 3)) * 512ULL;
        }

        // Fixed-point cost-table winner selection across AllZero, Constant, GolombRice, Rans1Ctx,
        // and Mode 5 FastRans16: scores candidates from cost_q6 tables and encodes only the single winner.
        inline std::vector<uint8_t> encode_residuals(const int64_t *res, int len, int preset = 2,
                                                     const int64_t *parent_res = nullptr,
                                                     uint64_t *trials_out = nullptr, uint64_t *samples_out = nullptr) {
            auto record_trial = [&]() noexcept {
                if (trials_out != nullptr) *trials_out += 1ULL;
                if (samples_out != nullptr) *samples_out += static_cast<uint64_t>(len);
            };
            if (len <= 0) {
                return {static_cast<uint8_t>(ResidualMode::AllZero)};
            }
            bool all_zero = true;
            bool all_const = true;
            int64_t const first = res[0];
            for (int i = 0; i < len; ++i) {
                if (res[i] != 0) all_zero = false;
                if (res[i] != first) {
                    all_const = false;
                    if (!all_zero) break;
                }
            }
            if (all_zero) {
                return {static_cast<uint8_t>(ResidualMode::AllZero)};
            }
            if (all_const) {
                std::vector<uint8_t> out;
                out.push_back(static_cast<uint8_t>(ResidualMode::Constant));
                push_u64_le(out, static_cast<uint64_t>(first));
                return out;
            }

            if (RX(ENT, -1) >= 0) preset = RX(ENT, -1);
            enum class WinnerKind { Fast16, Rans1Ctx, Rice };
            WinnerKind best_kind = WinnerKind::Rans1Ctx;
            uint64_t best_q6 = UINT64_MAX;
            FastRans16Plan best_fast{};

            if (len < 64) {
                uint64_t const r1_q6 = estimate_rans_1ctx_q6(res, len);
                uint64_t const rice_q6 = estimate_rice_q6(res, len);
                if (rice_q6 < r1_q6) {
                    record_trial();
                    std::vector<uint8_t> rice = encode_rice(res, len);
                    if (!rice.empty()) return rice;
                }
                record_trial();
                return encode_rans_1ctx(res, len);
            }

            thread_local std::vector<uint64_t> abs_r;
            abs_r.resize(static_cast<size_t>(len));
            uint64_t nz_cnt = 0ULL;
            for (int i = 0; i < len; ++i) {
                uint64_t const a = abs_i64_u64(res[i]);
                abs_r[static_cast<size_t>(i)] = a;
                if (a != 0ULL) ++nz_cnt;
            }

            thread_local std::array<FastRansMod0SegCache, 4> mod0_caches;
            for (auto &c : mod0_caches) c.reset(len);

            auto make_hist = [&](int sidx, uint8_t mm, uint8_t pg, const std::vector<uint8_t> &sm, const uint64_t *spe,
                                 FastRansHist24 &h) noexcept {
                uint64_t const mbw_bytes = (fast_rans16_seg_traj_bits(sm) + 7ULL) >> 3;
                h.header_q6 = (22ULL + (mm == 2u ? 1ULL : 0ULL) + mbw_bytes) * 512ULL;
                if (mm == 0u && sidx >= 0 && sidx < 4 &&
                    build_fast_rans_hist24_from_mod0_cache(len, sidx, sm, mod0_caches[static_cast<size_t>(sidx)], h)) {
                    return;
                }
                build_fast_rans_hist24(len, sidx, mm, pg, sm, abs_r.data(), parent_res, spe, h);
            };
            auto set_plan_from_hist = [](int sidx, int sh, uint8_t mm, uint8_t pg, const std::vector<uint8_t> &sm,
                                         uint64_t q6) -> FastRans16Plan {
                FastRans16Plan p;
                p.seg_idx = sidx;
                p.shape = sh;
                p.mod_mode = mm;
                p.par_gain = pg;
                p.est_q6 = q6;
                p.seg_m = sm;
                return p;
            };

            if (preset == 0) {
                best_fast = plan_fast_rans16(res, len, 3, RX(SHAPE0, 5), 0u, abs_r.data(), nz_cnt, nullptr);
                best_q6 = best_fast.est_q6;
                best_kind = WinnerKind::Fast16;
                if (len < 256) {
                    uint64_t const r1_q6 = estimate_rans_1ctx_q6(res, len);
                    if (r1_q6 < best_q6) {
                        best_q6 = r1_q6;
                        best_kind = WinnerKind::Rans1Ctx;
                    }
                }
            } else if (preset == 1) {
                int sh0 = 4, sh1 = 3;
                rank_fast_ggd_shapes(abs_r.data(), len, sh0, sh1);
                record_plan_work(static_cast<uint64_t>(len) + 8ULL * 24ULL * 25ULL, 1ULL);
                best_fast = plan_fast_rans16(res, len, 2, sh0, 0u, abs_r.data(), nz_cnt, nullptr);
                best_q6 = best_fast.est_q6;
                best_kind = WinnerKind::Fast16;
                if (parent_res != nullptr) {
                    FastRans16Plan pp =
                        plan_fast_rans16(res, len, 2, sh0, 2u, abs_r.data(), nz_cnt, parent_res, &best_fast.seg_m);
                    if (pp.est_q6 < best_q6) {
                        best_q6 = pp.est_q6;
                        best_fast = std::move(pp);
                    }
                }
                if (len < 512) {
                    uint64_t const r1_q6 = estimate_rans_1ctx_q6(res, len);
                    if (r1_q6 < best_q6) {
                        best_q6 = r1_q6;
                        best_kind = WinnerKind::Rans1Ctx;
                    }
                }
            } else {
                int sh0 = 4, sh1 = 3;
                rank_fast_ggd_shapes(abs_r.data(), len, sh0, sh1);
                record_plan_work(static_cast<uint64_t>(len) + 8ULL * 24ULL * 25ULL, 1ULL);
                int best_sh = sh0;
                int best_sidx = 2; // seg=64

                std::array<std::vector<uint8_t>, 4> segm_cache;
                auto get_segm = [&](int sidx, const FastRans16Plan *p) {
                    if (sidx >= 0 && sidx < 4 && segm_cache[static_cast<size_t>(sidx)].empty()) {
                        segm_cache[static_cast<size_t>(sidx)] = p->seg_m;
                    }
                };

                bool const wide_dp = (preset >= 2);
                best_fast = plan_fast_rans16(res, len, 2, sh0, 0u, abs_r.data(), nz_cnt, nullptr, nullptr, wide_dp,
                                             nullptr, 0u, &mod0_caches[2]);
                best_q6 = best_fast.est_q6;
                best_kind = WinnerKind::Fast16;
                if (sh1 != sh0) {
                    FastRans16Plan c1 = plan_fast_rans16(res, len, 2, sh1, 0u, abs_r.data(), nz_cnt, nullptr, nullptr,
                                                         wide_dp, nullptr, 0u, &mod0_caches[2]);
                    if (c1.est_q6 < best_q6) {
                        best_q6 = c1.est_q6;
                        best_fast = std::move(c1);
                        best_sh = sh1;
                    }
                }
                get_segm(2, &best_fast);

                // Sweep segment lengths: {16, 32, 128} at -p2+ using fixed-point DP costs
                auto try_seg = [&](int sidx) {
                    if (len < kFastSegLengths[static_cast<size_t>(sidx)] * 2) return;
                    FastRans16Plan cand =
                        plan_fast_rans16(res, len, sidx, best_sh, 0u, abs_r.data(), nz_cnt, nullptr, nullptr, wide_dp,
                                         nullptr, 0u, &mod0_caches[static_cast<size_t>(sidx)]);
                    get_segm(sidx, &cand);
                    if (cand.est_q6 < best_q6) {
                        best_q6 = cand.est_q6;
                        best_fast = std::move(cand);
                        best_sidx = sidx;
                    }
                };
                try_seg(1);                  // 32
                try_seg(3);                  // 128
                if (len >= 1024) try_seg(0); // 16

                auto reuse_for = [&](int sidx) -> const std::vector<uint8_t> * {
                    return (sidx >= 0 && sidx < 4 && !segm_cache[static_cast<size_t>(sidx)].empty())
                               ? &segm_cache[static_cast<size_t>(sidx)]
                               : nullptr;
                };
                if (preset >= 2) {
                    const std::vector<uint8_t> *base_segm = reuse_for(best_sidx);
                    int const orig_sh = best_sh;
                    int best_alt_sh = -1;
                    uint64_t best_alt_q6 = UINT64_MAX;
                    if (base_segm != nullptr &&
                        static_cast<int>(base_segm->size()) ==
                            ((len + (1 << (4 + (best_sidx & 3))) - 1) >> (4 + (best_sidx & 3)))) {
                        FastRansHist24 h_m0{};
                        make_hist(best_sidx, 0u, 64u, *base_segm, nullptr, h_m0);
                        int win_sh = -1;
                        uint64_t win_q6 = best_q6;
                        for (int sh = 0; sh < 8; ++sh) {
                            if (sh == orig_sh) continue;
                            if (best_sidx == 2 && (sh == sh0 || sh == sh1)) continue;
                            uint64_t const q6 = score_fast_rans_hist24(h_m0, sh);
                            if (q6 < best_alt_q6) {
                                best_alt_q6 = q6;
                                best_alt_sh = sh;
                            }
                            if (q6 < win_q6) {
                                win_q6 = q6;
                                win_sh = sh;
                            }
                        }
                        if (win_sh >= 0) {
                            best_q6 = win_q6;
                            best_fast = set_plan_from_hist(best_sidx, win_sh, 0u, 64u, *base_segm, win_q6);
                            best_sh = win_sh;
                        }
                    } else {
                        for (int sh = 0; sh < 8; ++sh) {
                            if (sh == orig_sh) continue;
                            if (best_sidx == 2 && (sh == sh0 || sh == sh1)) continue;
                            FastRans16Plan sc =
                                plan_fast_rans16(res, len, best_sidx, sh, 0u, abs_r.data(), nz_cnt, nullptr, base_segm);
                            if (sc.est_q6 < best_alt_q6) {
                                best_alt_q6 = sc.est_q6;
                                best_alt_sh = sh;
                            }
                            if (sc.est_q6 < best_q6) {
                                best_q6 = sc.est_q6;
                                best_fast = std::move(sc);
                                best_sh = sh;
                            }
                        }
                    }
                    if (best_alt_sh >= 0 &&
                        (best_alt_q6 <= best_q6 + 4ULL * 512ULL || (best_alt_sh == sh1 && best_sidx != 2))) {
                        FastRans16Plan full_alt = plan_fast_rans16(res, len, best_sidx, best_alt_sh, 0u, abs_r.data(),
                                                                   nz_cnt, nullptr, nullptr, wide_dp, nullptr, 0u,
                                                                   &mod0_caches[static_cast<size_t>(best_sidx)]);
                        if (full_alt.est_q6 < best_q6) {
                            best_q6 = full_alt.est_q6;
                            best_fast = std::move(full_alt);
                            best_sh = best_alt_sh;
                            segm_cache[static_cast<size_t>(best_sidx)] = best_fast.seg_m;
                        }
                    }
                    if (best_sh != orig_sh) {
                        int const win_sidx = best_sidx;
                        for (int sidx : {0, 1, 2, 3}) {
                            if (sidx == win_sidx || reuse_for(sidx) == nullptr) continue;
                            FastRans16Plan cs = plan_fast_rans16(res, len, sidx, best_sh, 0u, abs_r.data(), nz_cnt,
                                                                 nullptr, reuse_for(sidx), false, nullptr, 0u,
                                                                 &mod0_caches[static_cast<size_t>(sidx)]);
                            if (cs.est_q6 < best_q6) {
                                best_q6 = cs.est_q6;
                                best_fast = std::move(cs);
                                best_sidx = sidx;
                            }
                        }
                    }
                }

                // Causal volatility modulation (mod=1)
                {
                    const auto *base_sm = reuse_for(best_sidx);
                    int const exp_segs = (len + (1 << (4 + (best_sidx & 3))) - 1) >> (4 + (best_sidx & 3));
                    if (base_sm != nullptr && static_cast<int>(base_sm->size()) == exp_segs) {
                        FastRansHist24 h_m1{};
                        make_hist(best_sidx, 1u, 64u, *base_sm, nullptr, h_m1);
                        int win_sh = -1;
                        uint64_t win_q6 = best_q6;
                        uint64_t const q0 = score_fast_rans_hist24(h_m1, best_sh);
                        if (q0 < win_q6) {
                            win_q6 = q0;
                            win_sh = best_sh;
                        }
                        if (preset >= 2) {
                            for (int sh_nb : {best_sh + 1, best_sh + 2, best_sh - 1}) {
                                if (sh_nb < 0 || sh_nb > 7 || sh_nb == best_sh) continue;
                                uint64_t const qn = score_fast_rans_hist24(h_m1, sh_nb);
                                if (qn < win_q6) {
                                    win_q6 = qn;
                                    win_sh = sh_nb;
                                }
                            }
                        }
                        if (win_sh >= 0) {
                            best_q6 = win_q6;
                            best_fast = set_plan_from_hist(best_sidx, win_sh, 1u, 64u, *base_sm, win_q6);
                        }
                        if (preset >= 2) {
                            std::vector<uint8_t> seg_m1(base_sm->size());
                            for (size_t i = 0; i < base_sm->size(); ++i) {
                                seg_m1[i] =
                                    ((*base_sm)[i] > 0u) ? static_cast<uint8_t>((*base_sm)[i] - 1u) : uint8_t{0};
                            }
                            FastRansHist24 h_m1s{};
                            make_hist(best_sidx, 1u, 64u, seg_m1, nullptr, h_m1s);
                            int win_s_sh = -1;
                            uint64_t win_s_q6 = best_q6;
                            for (int sh_nb : {best_sh, best_sh + 1, best_sh + 2}) {
                                if (sh_nb < 0 || sh_nb > 7) continue;
                                uint64_t const qs = score_fast_rans_hist24(h_m1s, sh_nb);
                                if (qs < win_s_q6) {
                                    win_s_q6 = qs;
                                    win_s_sh = sh_nb;
                                }
                            }
                            if (win_s_sh >= 0) {
                                best_q6 = win_s_q6;
                                best_fast = set_plan_from_hist(best_sidx, win_s_sh, 1u, 64u, seg_m1, win_s_q6);
                            }
                        }
                    } else {
                        FastRans16Plan m1 =
                            plan_fast_rans16(res, len, best_sidx, best_sh, 1u, abs_r.data(), nz_cnt, nullptr, base_sm);
                        get_segm(best_sidx, &m1);
                        if (m1.est_q6 < best_q6) {
                            best_q6 = m1.est_q6;
                            best_fast = std::move(m1);
                        }
                    }
                    if (preset >= 2 && best_sidx != 2) {
                        FastRans16Plan m1_64 =
                            plan_fast_rans16(res, len, 2, best_sh, 1u, abs_r.data(), nz_cnt, nullptr, reuse_for(2));
                        get_segm(2, &m1_64);
                        if (m1_64.est_q6 < best_q6) {
                            best_q6 = m1_64.est_q6;
                            best_fast = std::move(m1_64);
                        }
                    }
                    if (preset >= 2 && best_sidx != 1 && reuse_for(1) != nullptr) {
                        FastRans16Plan m1_32 =
                            plan_fast_rans16(res, len, 1, best_sh, 1u, abs_r.data(), nz_cnt, nullptr, reuse_for(1));
                        get_segm(1, &m1_32);
                        if (m1_32.est_q6 < best_q6) {
                            best_q6 = m1_32.est_q6;
                            best_fast = std::move(m1_32);
                        }
                    }
                    if (preset >= 2 && best_sidx != 3 && reuse_for(3) != nullptr) {
                        FastRans16Plan m1_128 =
                            plan_fast_rans16(res, len, 3, best_sh, 1u, abs_r.data(), nz_cnt, nullptr, reuse_for(3));
                        get_segm(3, &m1_128);
                        if (m1_128.est_q6 < best_q6) {
                            best_q6 = m1_128.est_q6;
                            best_fast = std::move(m1_128);
                        }
                    }
                    if (preset >= 2 && best_sidx != 0 && reuse_for(0) != nullptr) {
                        FastRans16Plan m1_16 =
                            plan_fast_rans16(res, len, 0, best_sh, 1u, abs_r.data(), nz_cnt, nullptr, reuse_for(0));
                        get_segm(0, &m1_16);
                        if (m1_16.est_q6 < best_q6) {
                            best_q6 = m1_16.est_q6;
                            best_fast = std::move(m1_16);
                        }
                    }
                }

                // Cross-channel parent envelope modulation (mod=2)
                if (parent_res != nullptr) {
                    uint8_t cached_pg = 64u;
                    {
                        double sum_cur = 0.0, sum_par = 0.0;
                        for (int i = 0; i < len; ++i) {
                            sum_cur += static_cast<double>(abs_r[static_cast<size_t>(i)]);
                            sum_par += static_cast<double>(abs_i64_u64(parent_res[i]));
                        }
                        if (sum_par > 1.0 && sum_cur > 1.0) {
                            double const ratio = (sum_cur / sum_par) * 64.0;
                            cached_pg = static_cast<uint8_t>(std::clamp(static_cast<int>(std::llround(ratio)), 1, 255));
                        }
                    }
                    thread_local std::vector<uint64_t> cached_spe;
                    cached_spe.resize(static_cast<size_t>(len));
                    for (int i = 0; i < len; ++i) {
                        cached_spe[static_cast<size_t>(i)] =
                            (fast_parent_env_q4_at(parent_res, len, i) * static_cast<uint64_t>(cached_pg) + 32ULL) >> 6;
                    }
                    FastRans16Plan mp = plan_fast_rans16(res, len, best_sidx, best_sh, 2u, abs_r.data(), nz_cnt,
                                                         parent_res, (preset >= 2) ? nullptr : reuse_for(best_sidx),
                                                         wide_dp, cached_spe.data(), cached_pg);
                    get_segm(best_sidx, &mp);
                    if (preset >= 2) {
                        FastRansHist24 h_m2{};
                        make_hist(best_sidx, 2u, cached_pg, mp.seg_m, cached_spe.data(), h_m2);
                        int win_nb_sh = -1;
                        uint64_t win_nb_q6 = std::min(best_q6, mp.est_q6);
                        for (int sh_nb : {best_sh + 1, best_sh + 2, best_sh - 1}) {
                            if (sh_nb < 0 || sh_nb > 7 || sh_nb == best_sh) continue;
                            uint64_t const qn = score_fast_rans_hist24(h_m2, sh_nb);
                            if (qn < win_nb_q6) {
                                win_nb_q6 = qn;
                                win_nb_sh = sh_nb;
                            }
                        }
                        if (win_nb_sh >= 0) {
                            best_q6 = win_nb_q6;
                            best_fast = set_plan_from_hist(best_sidx, win_nb_sh, 2u, cached_pg, mp.seg_m, win_nb_q6);
                        }
                    }
                    if (mp.est_q6 < best_q6) {
                        best_q6 = mp.est_q6;
                        best_fast = std::move(mp);
                    }
                    if (best_sidx != 2) {
                        FastRans16Plan mp64 =
                            plan_fast_rans16(res, len, 2, best_sh, 2u, abs_r.data(), nz_cnt, parent_res, reuse_for(2),
                                             false, cached_spe.data(), cached_pg);
                        get_segm(2, &mp64);
                        if (mp64.est_q6 < best_q6) {
                            best_q6 = mp64.est_q6;
                            best_fast = std::move(mp64);
                        }
                    }
                    if (preset >= 2 && best_sidx != 1) {
                        FastRans16Plan mp32 =
                            plan_fast_rans16(res, len, 1, best_sh, 2u, abs_r.data(), nz_cnt, parent_res, reuse_for(1),
                                             false, cached_spe.data(), cached_pg);
                        get_segm(1, &mp32);
                        if (mp32.est_q6 < best_q6) {
                            best_q6 = mp32.est_q6;
                            best_fast = std::move(mp32);
                        }
                    }
                    if (preset >= 2 && best_sidx != 3 && reuse_for(3) != nullptr) {
                        FastRans16Plan mp128 =
                            plan_fast_rans16(res, len, 3, best_sh, 2u, abs_r.data(), nz_cnt, parent_res, reuse_for(3),
                                             false, cached_spe.data(), cached_pg);
                        get_segm(3, &mp128);
                        if (mp128.est_q6 < best_q6) {
                            best_q6 = mp128.est_q6;
                            best_fast = std::move(mp128);
                        }
                    }
                }

                // Also compete empirical Rans1Ctx via cost table
                uint64_t const r1_q6 = estimate_rans_1ctx_q6(res, len);
                if (r1_q6 < best_q6) {
                    best_q6 = r1_q6;
                    best_kind = WinnerKind::Rans1Ctx;
                }
            }

            if (len <= 256) {
                uint64_t const rice_q6 = estimate_rice_q6(res, len);
                if (rice_q6 < best_q6) {
                    best_kind = WinnerKind::Rice;
                }
            }

            if (best_kind == WinnerKind::Rice) {
                record_trial();
                std::vector<uint8_t> rice = encode_rice(res, len);
                if (!rice.empty()) return rice;
                record_trial();
                return !best_fast.seg_m.empty()
                           ? encode_fast_rans16_from_plan(res, len, best_fast, abs_r.data(), parent_res)
                           : encode_rans_1ctx(res, len);
            }
            if (best_kind == WinnerKind::Rans1Ctx) {
                record_trial();
                return encode_rans_1ctx(res, len);
            }
            record_trial();
            return encode_fast_rans16_from_plan(res, len, best_fast, abs_r.data(), parent_res);
        }

        // Calibrated Mode 5 FastRans16 byte estimator (~15 us for 16k samples) for monotonic RD gating.
        inline size_t quick_ggd_bytes(const int64_t *res, int len) {
            if (len <= 0) return 1u;
            record_plan_work(static_cast<uint64_t>(len) + 8ULL * 24ULL * 25ULL, 1ULL);
            bool all_zero = true;
            for (int i = 0; i < len; ++i) {
                if (res[i] != 0) {
                    all_zero = false;
                    break;
                }
            }
            if (all_zero) return 1u;
            if (len < 64) {
                std::vector<uint8_t> r = encode_rans_1ctx(res, len);
                return r.size();
            }
            constexpr int kSegShift = 6; // 64
            constexpr int kSegLen = 64;
            int const num_segs = (len + kSegLen - 1) >> kSegShift;
            uint32_t hist[24][kFastSyms]{};
            uint32_t li_mask = 0u;
            uint64_t fixed_bits_q6 = 0;
            int prev_m = -1;
            uint64_t meta_bits = 8ULL;
            bool const use_avx2 =
#if TAK_X86_SIMD
                takx::simd::cpu_supports_avx2();
#else
                false;
#endif
            for (int b = 0; b < num_segs; ++b) {
                int const s0 = b << kSegShift;
                int const s1 = std::min(len, s0 + kSegLen);
                int const cnt = s1 - s0;
                uint64_t seg_abs[kSegLen];
                uint64_t seg_or = 0ULL;
                uint64_t seg_sum = 0ULL;
                uint64_t nz_cnt = 0ULL;
#if TAK_X86_SIMD
                if (use_avx2 && cnt == kSegLen) {
                    seg64_abs_sum_nz_avx2(res + s0, seg_abs, seg_or, seg_sum, nz_cnt);
                } else
#endif
                {
                    for (int i = 0; i < cnt; ++i) {
                        uint64_t const a = abs_i64_u64(res[s0 + i]);
                        seg_abs[i] = a;
                        seg_or |= a;
                        seg_sum += a;
                        nz_cnt += (a != 0ULL) ? 1ULL : 0ULL;
                    }
                }
                double sum_a = 0.0;
                if ((seg_or >> 47) == 0ULL) [[likely]] {
                    sum_a = static_cast<double>(seg_sum);
                } else {
                    for (int i = 0; i < cnt; ++i) sum_a += static_cast<double>(seg_abs[i]);
                }
                int const cm = fast_mu_to_center_m(sum_a / static_cast<double>(cnt));
                if (prev_m >= 0) {
                    int const d = std::abs(cm - prev_m);
                    meta_bits += (d == 0) ? 1ULL : (d == 1 ? 3ULL : (d == 2 ? 4ULL : (d <= 6 ? 7ULL : 12ULL)));
                }
                prev_m = cm;
                int kb = 0, li = 0;
                fast_mode_to_kb_lut(cm, kb, li);
                li_mask |= (1u << li);
                fixed_bits_q6 += (static_cast<uint64_t>(cnt * kb) + nz_cnt) * 64ULL;
                uint32_t *h = hist[li];
                for (int i = 0; i < cnt; ++i) {
                    uint64_t const q = seg_abs[i] >> kb;
                    if (q < 256ULL) [[likely]] {
                        h[kFTokenSym256[static_cast<size_t>(q)]]++;
                    } else {
                        h[24]++;
                        int const bw = static_cast<int>(std::bit_width(q));
                        fixed_bits_q6 += static_cast<uint64_t>(6 + bw) * 64ULL;
                    }
                }
            }
            const auto &bank = get_fast_ggd_bank();
            uint64_t best_sym_q6 = UINT64_MAX;
            for (int sh = 0; sh < 8; ++sh) {
                uint64_t cost = 0;
                uint32_t mask = li_mask;
#if TAK_X86_SIMD
                if (use_avx2) {
                    while (mask != 0u) {
                        int const li = std::countr_zero(mask);
                        mask &= mask - 1u;
                        const auto &cq = bank[static_cast<size_t>(sh)][static_cast<size_t>(li)].cost_q6;
                        const uint32_t *h = hist[li];
                        cost += dot_u32_u16_24_avx2(h, cq.data()) + static_cast<uint64_t>(h[24]) * (11ULL * 64ULL);
                    }
                } else
#endif
                {
                    (void)use_avx2;
                    while (mask != 0u) {
                        int const li = std::countr_zero(mask);
                        mask &= mask - 1u;
                        const auto &cq = bank[static_cast<size_t>(sh)][static_cast<size_t>(li)].cost_q6;
                        const uint32_t *h = hist[li];
                        for (int s = 0; s < 24; ++s) {
                            cost += static_cast<uint64_t>(h[s]) * static_cast<uint64_t>(cq[static_cast<size_t>(s)]);
                        }
                        cost += static_cast<uint64_t>(h[24]) * (11ULL * 64ULL);
                    }
                }
                if (cost < best_sym_q6) best_sym_q6 = cost;
            }
            uint64_t const total_bits = ((fixed_bits_q6 + best_sym_q6 + 32ULL) >> 6) + meta_bits + 24ULL * 8ULL;
            return static_cast<size_t>((total_bits + 7ULL) >> 3);
        }

#if TAK_X86_SIMD
#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        inline void seg_sum_abs_batch_avx2(const int64_t *res, int len, int s0_base, int n_segs, uint64_t *ors_out,
                                           uint64_t *sums_out) noexcept {
            __m256i const vzero = _mm256_setzero_si256();
            for (int b = 0; b < n_segs; ++b) {
                int const s0 = s0_base + (b << 7);
                int const cnt = std::min(128, len - s0);
                const int64_t *p = res + s0;
                __m256i vor0 = _mm256_setzero_si256();
                __m256i vor1 = _mm256_setzero_si256();
                __m256i vsum0 = _mm256_setzero_si256();
                __m256i vsum1 = _mm256_setzero_si256();
                int i = 0;
                for (; i + 7 < cnt; i += 8) {
                    __m256i const v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i));
                    __m256i const v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i + 4));
                    __m256i const m0 = _mm256_cmpgt_epi64(vzero, v0);
                    __m256i const m1 = _mm256_cmpgt_epi64(vzero, v1);
                    __m256i const ab0 = _mm256_sub_epi64(_mm256_xor_si256(v0, m0), m0);
                    __m256i const ab1 = _mm256_sub_epi64(_mm256_xor_si256(v1, m1), m1);
                    vor0 = _mm256_or_si256(vor0, ab0);
                    vor1 = _mm256_or_si256(vor1, ab1);
                    vsum0 = _mm256_add_epi64(vsum0, ab0);
                    vsum1 = _mm256_add_epi64(vsum1, ab1);
                }
                for (; i + 3 < cnt; i += 4) {
                    __m256i const v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i));
                    __m256i const m0 = _mm256_cmpgt_epi64(vzero, v0);
                    __m256i const ab0 = _mm256_sub_epi64(_mm256_xor_si256(v0, m0), m0);
                    vor0 = _mm256_or_si256(vor0, ab0);
                    vsum0 = _mm256_add_epi64(vsum0, ab0);
                }
                __m256i const vor = _mm256_or_si256(vor0, vor1);
                __m256i const vsum = _mm256_add_epi64(vsum0, vsum1);
                __m128i const or128 = _mm_or_si128(_mm256_castsi256_si128(vor), _mm256_extracti128_si256(vor, 1));
                __m128i const sm128 = _mm_add_epi64(_mm256_castsi256_si128(vsum), _mm256_extracti128_si256(vsum, 1));
                __m128i const or64 = _mm_or_si128(or128, _mm_unpackhi_epi64(or128, or128));
                __m128i const sm64 = _mm_add_epi64(sm128, _mm_unpackhi_epi64(sm128, sm128));
#if defined(__x86_64__) || defined(_M_X64)
                uint64_t seg_or = static_cast<uint64_t>(_mm_cvtsi128_si64(or64));
                uint64_t seg_sum = static_cast<uint64_t>(_mm_cvtsi128_si64(sm64));
#else
                alignas(16) uint64_t oa[2], sa[2];
                _mm_store_si128(reinterpret_cast<__m128i *>(oa), or64);
                _mm_store_si128(reinterpret_cast<__m128i *>(sa), sm64);
                uint64_t seg_or = oa[0];
                uint64_t seg_sum = sa[0];
#endif
                for (; i < cnt; ++i) {
                    uint64_t const ab = abs_i64_u64(p[i]);
                    seg_or |= ab;
                    seg_sum += ab;
                }
                ors_out[b] = seg_or;
                sums_out[b] = seg_sum;
            }
        }
#elif TAK_ARM_NEON
        inline void seg_sum_abs_i64_neon(const int64_t *p, int cnt, uint64_t &seg_or_out,
                                         uint64_t &seg_sum_out) noexcept {
            uint64x2_t vor = vdupq_n_u64(0ULL);
            uint64x2_t vsum = vdupq_n_u64(0ULL);
            int i = 0;
            for (; i + 1 < cnt; i += 2) {
                int64x2_t const v = vld1q_s64(p + i);
                uint64x2_t const mask = vcltzq_s64(v);
                uint64x2_t const ab = vsubq_u64(veorq_u64(vreinterpretq_u64_s64(v), mask), mask);
                vor = vorrq_u64(vor, ab);
                vsum = vaddq_u64(vsum, ab);
            }
            uint64_t seg_or = vgetq_lane_u64(vor, 0) | vgetq_lane_u64(vor, 1);
            uint64_t seg_sum = vgetq_lane_u64(vsum, 0) + vgetq_lane_u64(vsum, 1);
            for (; i < cnt; ++i) {
                uint64_t const ab = abs_i64_u64(p[i]);
                seg_or |= ab;
                seg_sum += ab;
            }
            seg_or_out = seg_or;
            seg_sum_out = seg_sum;
        }
#endif

        // Fast 128-sample local-Gaussian residual bit-cost estimator calibrated to ParametricGgdRans.
        inline double estimate_residual_bits(const int64_t *res, int len) noexcept {
            if (len <= 0) return 0.0;
            constexpr int kSeg = 128;
            double bits = 24.0;
            uint64_t any_or = 0ULL;
            auto accum_seg = [&](int s0, int cnt, uint64_t seg_or, uint64_t seg_sum) noexcept {
                any_or |= seg_or;
                // When max |v| < 2^46, 128 * |v| < 2^53 so integer sum converted once to double is 0-ULP exact.
                double sum_abs = 0.0;
                if ((seg_or >> 46) == 0ULL) [[likely]] {
                    sum_abs = static_cast<double>(seg_sum);
                } else {
                    int const s1 = s0 + cnt;
                    for (int i = s0; i < s1; ++i) {
                        sum_abs += static_cast<double>(abs_i64_u64(res[i]));
                    }
                }
                double const mean_abs = sum_abs / static_cast<double>(cnt);
                // Differential entropy of Gaussian with E[|r|] = m (sigma = m * sqrt(pi/2)) is log2(m) + 2.373
                double const bps =
                    (mean_abs < 0.25) ? (mean_abs * 4.3 + 0.10) : (takx::det::det_log2(mean_abs + 0.30) + 2.36);
                bits += static_cast<double>(cnt) * bps + 2.0; // +2 bits Viterbi mode delta
            };
#if TAK_X86_SIMD
            if (takx::simd::cpu_supports_avx2()) {
                constexpr int kBatchSegs = 32;
                int const total_segs = (len + kSeg - 1) >> 7;
                uint64_t ors[kBatchSegs];
                uint64_t sums[kBatchSegs];
                for (int b0 = 0; b0 < total_segs; b0 += kBatchSegs) {
                    int const n_segs = std::min(kBatchSegs, total_segs - b0);
                    int const s0_base = b0 << 7;
                    seg_sum_abs_batch_avx2(res, len, s0_base, n_segs, ors, sums);
                    for (int b = 0; b < n_segs; ++b) {
                        int const s0 = s0_base + (b << 7);
                        int const cnt = std::min(kSeg, len - s0);
                        accum_seg(s0, cnt, ors[b], sums[b]);
                    }
                }
                return (any_or == 0ULL) ? 8.0 : bits;
            }
#elif TAK_ARM_NEON
            bool const use_neon = !takx::simd::simd_disabled();
#endif
            for (int s0 = 0; s0 < len; s0 += kSeg) {
                int const s1 = std::min(len, s0 + kSeg);
                int const cnt = s1 - s0;
                uint64_t seg_or = 0ULL;
                uint64_t seg_sum = 0ULL;
#if TAK_ARM_NEON
                if (use_neon) {
                    seg_sum_abs_i64_neon(res + s0, cnt, seg_or, seg_sum);
                } else
#endif
                {
                    for (int i = s0; i < s1; ++i) {
                        uint64_t const ab = abs_i64_u64(res[i]);
                        seg_or |= ab;
                        seg_sum += ab;
                    }
                }
                accum_seg(s0, cnt, seg_or, seg_sum);
            }
            return (any_or == 0ULL) ? 8.0 : bits;
        }

    } // namespace rans
} // namespace takx

#endif // TAKX_RANS_ENCODE_HPP
