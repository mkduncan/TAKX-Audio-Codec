// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx_predictor_internal.hpp"

namespace takx::detail {

    bool fit_ltp_pitch(const std::vector<int64_t> &e1, int preset, PitchParams &out_p, std::vector<int64_t> &e2,
                       std::vector<double> *autocorr_out) {
        (void)preset;
        out_p = {};
        int const len = static_cast<int>(e1.size());
        int const max_lag = std::min(kMaxPitchLag, len - 32);
        if (max_lag < kMinPitchLag) return false;

        std::vector<double> yd(static_cast<size_t>(len));
        std::vector<double> pref_e(static_cast<size_t>(len + 1), 0.0);
        for (int i = 0; i < len; ++i) {
            double const v = static_cast<double>(e1[static_cast<size_t>(i)]);
            yd[static_cast<size_t>(i)] = v;
            pref_e[static_cast<size_t>(i) + size_t{1}] = pref_e[static_cast<size_t>(i)] + v * v;
        }
        if (pref_e[static_cast<size_t>(len)] <= 1e-6) return false;

        std::vector<double> R(static_cast<size_t>(max_lag) + size_t{1}, 0.0);
        compute_autocorr_fft(yd.data(), len, max_lag, R.data());
        if (autocorr_out != nullptr) *autocorr_out = R;

        int best_lag = kMinPitchLag;
        double best_score = 0.0;
        for (int lag = kMinPitchLag; lag <= max_lag; ++lag) {
            double const num = R[static_cast<size_t>(lag)] - yd[static_cast<size_t>(lag)] * yd[0];
            double const ea = pref_e[static_cast<size_t>(len)] - pref_e[static_cast<size_t>(lag) + size_t{1}];
            double const eb = pref_e[static_cast<size_t>(len - lag)] - pref_e[1];
            double const denom = std::sqrt(std::max(0.0, ea * eb));
            if (denom <= 1e-9) continue;
            double const sc = std::abs(num) / denom;
            if (sc > best_score) {
                best_score = sc;
                best_lag = lag;
            }
        }

        if (best_score < 0.12) return false;
        count_lpc_search_macs(9ULL * ((len > best_lag + 1)
                                          ? (static_cast<uint64_t>(len) - static_cast<uint64_t>(best_lag) - 1ULL)
                                          : 0ULL));

        std::vector<double> G(9, 0.0);
        std::vector<double> rhs(3, 0.0);
        for (int i = best_lag + 1; i < len; ++i) {
            double const y = static_cast<double>(e1[static_cast<size_t>(i)]);
            double const v[3] = {
                static_cast<double>(e1[static_cast<size_t>(i) - static_cast<size_t>(best_lag) + size_t{1}]),
                static_cast<double>(e1[static_cast<size_t>(i - best_lag)]),
                static_cast<double>(e1[static_cast<size_t>(i - best_lag - 1)]),
            };
            for (int r = 0; r < 3; ++r) {
                rhs[static_cast<size_t>(r)] += y * v[r];
                for (int c = 0; c < 3; ++c)
                    G[static_cast<size_t>(r) * size_t{3} + static_cast<size_t>(c)] += v[r] * v[c];
            }
        }
        double const ridge = 1e-4 * (G[0] + G[4] + G[8] + 1.0);
        G[0] += ridge;
        G[4] += ridge;
        G[8] += ridge;

        std::vector<double> sol;
        if (!solve_linear_system(G, rhs, 3, sol)) return false;

        std::array<int16_t, 3> qt{};
        bool any_nonzero = false;
        for (int j = 0; j < 3; ++j) {
            long long const q = std::llround(sol[static_cast<size_t>(j)] * 1024.0);
            qt[static_cast<size_t>(j)] = static_cast<int16_t>(std::clamp(q, -2048LL, 2048LL));
            if (qt[static_cast<size_t>(j)] != 0) any_nonzero = true;
        }
        if (!any_nonzero) return false;

        e2.resize(static_cast<size_t>(len));
        count_lpc_search_macs(3ULL * ((len > best_lag + 1)
                                          ? (static_cast<uint64_t>(len) - static_cast<uint64_t>(best_lag) - 1ULL)
                                          : 0ULL));
        for (int i = 0; i <= best_lag; ++i) e2[static_cast<size_t>(i)] = e1[static_cast<size_t>(i)];
        int64_t const p0 = qt[0], p1 = qt[1], p2 = qt[2];
        for (int i = best_lag + 1; i < len; ++i) {
            int64_t const pred =
                (p0 * e1[static_cast<size_t>(i) - static_cast<size_t>(best_lag) + size_t{1}] +
                 p1 * e1[static_cast<size_t>(i - best_lag)] + p2 * e1[static_cast<size_t>(i - best_lag - 1)] + 512LL) >>
                10;
            int64_t const r = e1[static_cast<size_t>(i)] - pred;
            if (std::abs(r) > (1LL << 38)) return false;
            e2[static_cast<size_t>(i)] = r;
        }

        out_p.active = true;
        out_p.lag = static_cast<uint16_t>(best_lag);
        out_p.taps = qt;
        return true;
    }

    namespace {
#if TAK_X86_SIMD
#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void sparse_corr_4lags_avx2(const double *__restrict cur_res, const double *__restrict y, int len, int d0,
                                    int d1, int d2, int d3, int scan_step, double &out0, double &out1, double &out2,
                                    double &out3) noexcept {
            int const ds[4] = {d0, d1, d2, d3};
            int const d_max = std::max(std::max(d0, d1), std::max(d2, d3));
            double p[4] = {0.0, 0.0, 0.0, 0.0};
            for (int k = 0; k < 4; ++k) {
                int const dk = ds[k];
                double s = 0.0;
                for (int i = dk; i < d_max && i < len; i += scan_step) {
                    s += cur_res[i] * y[i - dk];
                }
                p[k] = s;
            }
            __m256d vsum = _mm256_loadu_pd(p);
            for (int i = d_max; i < len; i += scan_step) {
                __m256d const vr = _mm256_set1_pd(cur_res[i]);
                __m256d const vy = _mm256_set_pd(y[i - d3], y[i - d2], y[i - d1], y[i - d0]);
                vsum = _mm256_add_pd(vsum, _mm256_mul_pd(vr, vy));
            }
            alignas(32) double res4[4];
            _mm256_store_pd(res4, vsum);
            out0 = res4[0];
            out1 = res4[1];
            out2 = res4[2];
            out3 = res4[3];
        }

#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void sparse_gram_avx2(const double *__restrict y, int len, int i0, const int *lags, int K, double *__restrict G,
                              double *__restrict rhs) noexcept {
            alignas(32) __m256d vrhs0 = _mm256_setzero_pd();
            alignas(32) __m256d vrhs1 = _mm256_setzero_pd();
            __m256d vG0[8]{};
            __m256d vG1[8]{};
            int const d0 = (K > 0) ? lags[0] : 0;
            int const d1 = (K > 1) ? lags[1] : 0;
            int const d2 = (K > 2) ? lags[2] : 0;
            int const d3 = (K > 3) ? lags[3] : 0;
            int const d4 = (K > 4) ? lags[4] : 0;
            int const d5 = (K > 5) ? lags[5] : 0;
            int const d6 = (K > 6) ? lags[6] : 0;
            int const d7 = (K > 7) ? lags[7] : 0;
            for (int r = 0; r < K; ++r) {
                vG0[r] = _mm256_setzero_pd();
                vG1[r] = _mm256_setzero_pd();
            }
            for (int i = i0; i < len; ++i) {
                double const yi = y[i];
                __m256d const vyi = _mm256_set1_pd(yi);
                double const v0 = y[i - d0];
                double const v1 = y[i - d1];
                double const v2 = y[i - d2];
                double const v3 = y[i - d3];
                __m256d const vv0 = _mm256_set_pd(v3, v2, v1, v0);
                vrhs0 = _mm256_add_pd(vrhs0, _mm256_mul_pd(vyi, vv0));
                if (K <= 4) {
                    vG0[0] = _mm256_add_pd(vG0[0], _mm256_mul_pd(_mm256_set1_pd(v0), vv0));
                    if (K > 1) vG0[1] = _mm256_add_pd(vG0[1], _mm256_mul_pd(_mm256_set1_pd(v1), vv0));
                    if (K > 2) vG0[2] = _mm256_add_pd(vG0[2], _mm256_mul_pd(_mm256_set1_pd(v2), vv0));
                    if (K > 3) vG0[3] = _mm256_add_pd(vG0[3], _mm256_mul_pd(_mm256_set1_pd(v3), vv0));
                } else {
                    double const v4 = y[i - d4];
                    double const v5 = y[i - d5];
                    double const v6 = y[i - d6];
                    double const v7 = y[i - d7];
                    __m256d const vv1 = _mm256_set_pd(v7, v6, v5, v4);
                    vrhs1 = _mm256_add_pd(vrhs1, _mm256_mul_pd(vyi, vv1));
                    double const vs[8] = {v0, v1, v2, v3, v4, v5, v6, v7};
                    for (int r = 0; r < K; ++r) {
                        __m256d const vr = _mm256_set1_pd(vs[r]);
                        if (r < 4) vG0[r] = _mm256_add_pd(vG0[r], _mm256_mul_pd(vr, vv0));
                        vG1[r] = _mm256_add_pd(vG1[r], _mm256_mul_pd(vr, vv1));
                    }
                }
            }
            alignas(32) double rbuf[8];
            _mm256_store_pd(rbuf, vrhs0);
            if (K > 4) _mm256_store_pd(rbuf + 4, vrhs1);
            for (int r = 0; r < K; ++r) rhs[r] = rbuf[r];
            for (int r = 0; r < K; ++r) {
                alignas(32) double gbuf[8];
                if (r < 4) _mm256_store_pd(gbuf, vG0[r]);
                if (K > 4) _mm256_store_pd(gbuf + 4, vG1[r]);
                for (int c = r; c < K; ++c) G[r * K + c] = gbuf[c];
            }
        }

#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        double sparse_recompute_res_avx2(const double *__restrict y, int len, int i0, const int *lags, const double *w,
                                         int K, double *__restrict cur_res) noexcept {
            double next_E = 0.0;
            int i = 0;
            for (; i < i0 && i < len; ++i) {
                double pred = 0.0;
                for (int r = 0; r < K; ++r) {
                    int const d = lags[r];
                    if (i >= d) pred += w[r] * y[i - d];
                }
                double const err = y[i] - pred;
                cur_res[i] = err;
                next_E += err * err;
            }
            __m256d vw[8];
            for (int r = 0; r < K; ++r) vw[r] = _mm256_set1_pd(w[r]);
            for (; i + 3 < len; i += 4) {
                __m256d vpred = _mm256_setzero_pd();
                for (int r = 0; r < K; ++r) {
                    vpred = _mm256_add_pd(vpred, _mm256_mul_pd(vw[r], _mm256_loadu_pd(y + i - lags[r])));
                }
                __m256d const verr = _mm256_sub_pd(_mm256_loadu_pd(y + i), vpred);
                _mm256_storeu_pd(cur_res + i, verr);
                alignas(32) double sq[4];
                _mm256_store_pd(sq, _mm256_mul_pd(verr, verr));
                next_E += sq[0];
                next_E += sq[1];
                next_E += sq[2];
                next_E += sq[3];
            }
            for (; i < len; ++i) {
                double pred = 0.0;
                for (int r = 0; r < K; ++r) {
                    pred += w[r] * y[i - lags[r]];
                }
                double const err = y[i] - pred;
                cur_res[i] = err;
                next_E += err * err;
            }
            return next_E;
        }
#endif
    } // namespace

    bool fit_sparse_lpc(const std::vector<int64_t> &e2, int min_lag, int max_k, const PitchParams &ltp,
                        SparseParams &out_s, std::vector<int64_t> &e3, const std::vector<double> *precomp_autocorr) {
        out_s = {};
        int const len = static_cast<int>(e2.size());
        int const start_lag = std::max(8, min_lag);
        int const max_lag = std::min(kMaxSparseLag, len / 2);
        if (max_k <= 0 || max_lag <= start_lag + 4 || len < 256) return false;

        thread_local std::vector<double> tl_y;
        thread_local std::vector<double> tl_pref_e;
        thread_local std::vector<double> tl_R_local;
        thread_local std::vector<double> tl_cur_res;
        size_t const len_u = static_cast<size_t>(len);
        if (tl_y.size() < len_u) tl_y.resize(len_u);
        if (tl_pref_e.size() < len_u + size_t{1}) tl_pref_e.resize(len_u + size_t{1});
        double *y = tl_y.data();
        double *pref_e = tl_pref_e.data();
        pref_e[0] = 0.0;
        for (int i = 0; i < len; ++i) {
            double const v = static_cast<double>(e2[static_cast<size_t>(i)]);
            y[i] = v;
            pref_e[i + 1] = pref_e[i] + v * v;
        }
        double const E0 = pref_e[len];
        if (E0 <= 1e-6) return false;

        const double *R_ptr = nullptr;
        if (precomp_autocorr == nullptr || static_cast<int>(precomp_autocorr->size()) <= max_lag) {
            size_t const r_need = static_cast<size_t>(max_lag) + size_t{1};
            if (tl_R_local.size() < r_need) tl_R_local.resize(r_need);
            std::fill_n(tl_R_local.data(), r_need, 0.0);
            compute_autocorr_fft(y, len, max_lag, tl_R_local.data());
            R_ptr = tl_R_local.data();
        } else {
            R_ptr = precomp_autocorr->data();
        }

        // Deterministic top-24 selection in ascending lag order:
        // strictly higher scores come first; ties keep the earlier (smaller) lag d.
        constexpr size_t kKeepMax = 24u;
        std::array<std::pair<double, int>, kKeepMax> top_lags{};
        size_t keep_n = 0u;
        uint64_t sp_macs = 0;
        for (int d = start_lag; d <= max_lag; ++d) {
            if (ltp.active && std::abs(d - static_cast<int>(ltp.lag)) <= 2) continue;
            double const num = R_ptr[d];
            double const ed = pref_e[len - d];
            if (ed <= 1e-9) continue;
            double const sc = (num * num) / ed;
            if (keep_n == kKeepMax && !(sc > top_lags[kKeepMax - 1u].first)) continue;
            size_t ins = (keep_n < kKeepMax) ? keep_n++ : (kKeepMax - 1u);
            while (ins > 0u && sc > top_lags[ins - 1u].first) {
                top_lags[ins] = top_lags[ins - 1u];
                --ins;
            }
            top_lags[ins] = {sc, d};
        }
        if (keep_n == 0u) return false;

        if (tl_cur_res.size() < len_u) tl_cur_res.resize(len_u);
        double *cur_res = tl_cur_res.data();
        std::memcpy(cur_res, y, len_u * sizeof(double));
        std::vector<int> chosen_lags;
        std::vector<double> chosen_w;
        double cur_E = E0;
        int const scan_step = (len > 4096) ? 2 : 1;
#if TAK_X86_SIMD
        bool const use_avx2 = takx::simd::cpu_supports_avx2();
#endif

        for (int k = 0; k < max_k; ++k) {
            int elig_idx[24];
            int elig_d[24];
            double nums[24]{};
            int n_elig = 0;
            for (int li = 0; li < static_cast<int>(keep_n); ++li) {
                int const d = top_lags[static_cast<size_t>(li)].second;
                bool dup = false;
                for (int const ex : chosen_lags) {
                    if (ex == d) {
                        dup = true;
                        break;
                    }
                }
                if (dup) continue;
                if (d < len) {
                    sp_macs += (static_cast<uint64_t>(len) - static_cast<uint64_t>(d) +
                                static_cast<uint64_t>(scan_step) - 1ULL) /
                               static_cast<uint64_t>(scan_step);
                }
                elig_idx[n_elig] = li;
                elig_d[n_elig] = d;
                ++n_elig;
            }
#if TAK_X86_SIMD
            if (use_avx2 && n_elig > 0) {
                int grp[2][24];
                int ng[2] = {0, 0};
                for (int e = 0; e < n_elig; ++e) {
                    int const p = (scan_step == 2) ? (elig_d[e] & 1) : 0;
                    grp[p][ng[p]++] = e;
                }
                for (int p = 0; p < ((scan_step == 2) ? 2 : 1); ++p) {
                    int g = 0;
                    for (; g + 3 < ng[p]; g += 4) {
                        int const i0 = grp[p][g + 0], i1 = grp[p][g + 1];
                        int const i2 = grp[p][g + 2], i3 = grp[p][g + 3];
                        sparse_corr_4lags_avx2(cur_res, y, len, elig_d[i0], elig_d[i1], elig_d[i2], elig_d[i3],
                                               scan_step, nums[i0], nums[i1], nums[i2], nums[i3]);
                    }
                    for (; g < ng[p]; ++g) {
                        int const e = grp[p][g];
                        int const d = elig_d[e];
                        double num = 0.0;
                        for (int i = d; i < len; i += scan_step) num += cur_res[i] * y[i - d];
                        nums[e] = num;
                    }
                }
            } else
#endif
            {
                for (int e = 0; e < n_elig; ++e) {
                    int const d = elig_d[e];
                    double num = 0.0;
                    for (int i = d; i < len; i += scan_step) num += cur_res[i] * y[i - d];
                    nums[e] = num;
                }
            }

            int best_d = -1;
            double best_corr = 0.0;
            for (int e = 0; e < n_elig; ++e) {
                int const d = elig_d[e];
                double const ed = pref_e[len - d] / static_cast<double>(scan_step);
                if (ed <= 1e-9) continue;
                double const num = nums[e];
                double const c = (num * num) / ed;
                if (c > best_corr) {
                    best_corr = c;
                    best_d = d;
                }
            }
            (void)elig_idx;
            if (best_d < 0) break;
            if ((best_corr * static_cast<double>(scan_step)) / (cur_E + 1e-9) < 0.008) break;

            chosen_lags.push_back(best_d);
            int const K = static_cast<int>(chosen_lags.size());
            thread_local std::vector<double> tl_G;
            thread_local std::vector<double> tl_rhs;
            tl_G.assign(static_cast<size_t>(K) * static_cast<size_t>(K), 0.0);
            tl_rhs.assign(static_cast<size_t>(K), 0.0);
            auto &G = tl_G;
            auto &rhs = tl_rhs;
            int const i0 = *std::max_element(chosen_lags.begin(), chosen_lags.end());
#if TAK_X86_SIMD
            if (use_avx2 && K <= 8) {
                sparse_gram_avx2(y, len, i0, chosen_lags.data(), K, G.data(), rhs.data());
            } else
#endif
            {
                for (int i = i0; i < len; ++i) {
                    double const yi = y[i];
                    for (int r = 0; r < K; ++r) {
                        double const vr = y[i - chosen_lags[static_cast<size_t>(r)]];
                        rhs[static_cast<size_t>(r)] += yi * vr;
                        for (int c = r; c < K; ++c) {
                            G[static_cast<size_t>(r) * static_cast<size_t>(K) + static_cast<size_t>(c)] +=
                                vr * y[i - chosen_lags[static_cast<size_t>(c)]];
                        }
                    }
                }
            }
            double trace = 0.0;
            for (int r = 0; r < K; ++r) {
                for (int c = 0; c < r; ++c)
                    G[static_cast<size_t>(r) * static_cast<size_t>(K) + static_cast<size_t>(c)] =
                        G[static_cast<size_t>(c) * static_cast<size_t>(K) + static_cast<size_t>(r)];
                trace += G[static_cast<size_t>(r) * static_cast<size_t>(K) + static_cast<size_t>(r)];
            }
            double const ridge = 1e-4 * (trace / static_cast<double>(K) + 1.0);
            for (int r = 0; r < K; ++r)
                G[static_cast<size_t>(r) * static_cast<size_t>(K) + static_cast<size_t>(r)] += ridge;

            thread_local std::vector<double> tl_w;
            tl_w.clear();
            auto &w = tl_w;
            if (!solve_linear_system(G, rhs, K, w)) {
                chosen_lags.pop_back();
                break;
            }
            chosen_w = std::move(w);

            double next_E = 0.0;
#if TAK_X86_SIMD
            if (use_avx2 && K <= 8) {
                next_E = sparse_recompute_res_avx2(y, len, i0, chosen_lags.data(), chosen_w.data(), K, cur_res);
            } else
#endif
            {
                for (int i = 0; i < len; ++i) {
                    double pred = 0.0;
                    for (int r = 0; r < K; ++r) {
                        int const d = chosen_lags[static_cast<size_t>(r)];
                        if (i >= d) pred += chosen_w[static_cast<size_t>(r)] * y[i - d];
                    }
                    double const err = y[i] - pred;
                    cur_res[i] = err;
                    next_E += err * err;
                }
            }
            cur_E = next_E;
            sp_macs += ((len > i0) ? (static_cast<uint64_t>(len) - static_cast<uint64_t>(i0)) : 0ULL) *
                           static_cast<uint64_t>(K) * (static_cast<uint64_t>(K) + 3ULL) / 2ULL +
                       static_cast<uint64_t>(len) * static_cast<uint64_t>(K);
        }
        count_lpc_search_macs(sp_macs);

        if (chosen_lags.empty()) return false;
        for (size_t k = 0; k < chosen_lags.size(); ++k) {
            long long const q = std::llround(chosen_w[k] * 1024.0);
            int16_t const qt = static_cast<int16_t>(std::clamp(q, -2048LL, 2048LL));
            if (qt != 0) {
                out_s.lags.push_back(static_cast<uint16_t>(chosen_lags[k]));
                out_s.taps.push_back(qt);
            }
        }
        if (out_s.lags.empty()) return false;

        int const K = static_cast<int>(out_s.lags.size());
        e3.resize(static_cast<size_t>(len));
        count_lpc_search_macs(static_cast<uint64_t>(len) * static_cast<uint64_t>(K));
        for (int i = 0; i < len; ++i) {
            int64_t sum = 512LL;
            for (int k = 0; k < K; ++k) {
                int const d = static_cast<int>(out_s.lags[static_cast<size_t>(k)]);
                if (i >= d)
                    sum += static_cast<int64_t>(out_s.taps[static_cast<size_t>(k)]) * e2[static_cast<size_t>(i - d)];
            }
            int64_t const r = e2[static_cast<size_t>(i)] - (sum >> 10);
            if (std::abs(r) > (1LL << 38)) return false;
            e3[static_cast<size_t>(i)] = r;
        }
        return true;
    }

    namespace {
        // =====================================================================
        // Stage 4: Bit-Exact 64-Tap Integer Backward-Adaptive NLMS
        // =====================================================================
        // Uses Q12 int16_t weights w[64] clamped to [-1900, +1900] and int16_t regressors
        // x_reg[64] clamped to [-16383, +16383]. 64 * 1900 * 16383 < INT32_MAX, and
        // weight updates use exact VPMULHRSW rounding ((x * g + 16384) >> 15) so AVX2
        // and scalar C++ produce bit-identical output on every CPU/OS.
        inline int16_t clamp_reg16(int64_t v, int shift) noexcept {
            int64_t const sv = v >> shift;
            return static_cast<int16_t>(std::clamp<int64_t>(sv, -16383LL, 16383LL));
        }

        inline int64_t nlms_mu_num(uint8_t mode) noexcept {
            // mode 1 = slow/stationary (64t), mode 2 = fast/transient (64t), mode 3 = 48t temporal + 16t cross-ch
            if (mode == 1u) return 640LL;
            if (mode == 2u) return 1664LL;
            return 1152LL;
        }

#if TAK_X86_SIMD
#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void run_nlms_decode_avx2(const int64_t *in_sig, int64_t *out_sig, int len, uint8_t mode, int nlms_shift,
                                  const int64_t *parent_e) {
            alignas(32) int16_t x_reg[kNlmsTaps]{};
            __m256i w0 = _mm256_setzero_si256();
            __m256i w1 = _mm256_setzero_si256();
            __m256i w2 = _mm256_setzero_si256();
            __m256i w3 = _mm256_setzero_si256();
            __m256i const vmin_w = _mm256_set1_epi16(-1900);
            __m256i const vmax_w = _mm256_set1_epi16(1900);
            int64_t const mu = nlms_mu_num(mode);
            bool const use_cross = (mode == 3u && parent_e != nullptr);
            int const temp_taps = use_cross ? 48 : 64;

            std::vector<int16_t> par16;
            if (use_cross) {
                par16.resize(static_cast<size_t>(len));
                for (int i = 0; i < len; ++i) par16[static_cast<size_t>(i)] = clamp_reg16(parent_e[i], nlms_shift);
            }

            std::vector<int16_t> hist(static_cast<size_t>(temp_taps + len), 0);

            for (int i = 0; i < len; ++i) {
                std::memcpy(x_reg, hist.data() + i, static_cast<size_t>(temp_taps) * sizeof(int16_t));
                if (use_cross) {
                    for (int k = 0; k < 16; ++k) {
                        int const pidx = std::clamp(i - 8 + k, 0, len - 1);
                        x_reg[48 + k] = par16[static_cast<size_t>(pidx)];
                    }
                }

                __m256i const x0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(x_reg));
                __m256i const x1 = _mm256_load_si256(reinterpret_cast<const __m256i *>(x_reg + 16));
                __m256i const x2 = _mm256_load_si256(reinterpret_cast<const __m256i *>(x_reg + 32));
                __m256i const x3 = _mm256_load_si256(reinterpret_cast<const __m256i *>(x_reg + 48));

                __m256i const p01 = _mm256_add_epi32(_mm256_madd_epi16(w0, x0), _mm256_madd_epi16(w1, x1));
                __m256i const p23 = _mm256_add_epi32(_mm256_madd_epi16(w2, x2), _mm256_madd_epi16(w3, x3));
                __m256i const p32 = _mm256_add_epi32(p01, p23);
                __m128i const p128 = _mm_add_epi32(_mm256_castsi256_si128(p32), _mm256_extracti128_si256(p32, 1));
                int32_t const sum32 = 2048 + static_cast<int32_t>(takx::simd::hsum_epi32_128(p128));
                int64_t const pred =
                    static_cast<int64_t>(static_cast<uint64_t>(static_cast<int64_t>(sum32 >> 12)) << nlms_shift);

                int64_t const r_val = in_sig[i];
                int64_t const e_val = r_val + pred;
                if (exceeds_safety_limit(e_val, kSampleSafetyLimit))
                    throw std::runtime_error("TAK-X NLMS IIR overflow");
                out_sig[i] = e_val;

                if (r_val != 0) {
                    // Exact 64-bit sum of squares matching scalar and TAKX_FORMAT.md §3.4.
                    __m256i const e01 = _mm256_add_epi32(_mm256_madd_epi16(x0, x0), _mm256_madd_epi16(x1, x1));
                    __m256i const e23 = _mm256_add_epi32(_mm256_madd_epi16(x2, x2), _mm256_madd_epi16(x3, x3));
                    uint64_t const E =
                        static_cast<uint64_t>(hsum_madd_i64_avx2(e01)) + static_cast<uint64_t>(hsum_madd_i64_avx2(e23));
                    uint64_t const denom = (E >> 8) + 256ULL;
                    int64_t const r_sh = std::clamp<int64_t>(r_val >> nlms_shift, -(1LL << 30), (1LL << 30));
                    int64_t const raw_g = (r_sh * mu) / static_cast<int64_t>(denom);
                    int16_t const g = static_cast<int16_t>(std::clamp<int64_t>(raw_g, -16384LL, 16384LL));
                    if (g != 0) {
                        __m256i const vg = _mm256_set1_epi16(g);
                        w0 = _mm256_min_epi16(
                            _mm256_max_epi16(_mm256_adds_epi16(w0, _mm256_mulhrs_epi16(x0, vg)), vmin_w), vmax_w);
                        w1 = _mm256_min_epi16(
                            _mm256_max_epi16(_mm256_adds_epi16(w1, _mm256_mulhrs_epi16(x1, vg)), vmin_w), vmax_w);
                        w2 = _mm256_min_epi16(
                            _mm256_max_epi16(_mm256_adds_epi16(w2, _mm256_mulhrs_epi16(x2, vg)), vmin_w), vmax_w);
                        w3 = _mm256_min_epi16(
                            _mm256_max_epi16(_mm256_adds_epi16(w3, _mm256_mulhrs_epi16(x3, vg)), vmin_w), vmax_w);
                    }
                }

                hist[static_cast<size_t>(temp_taps) + static_cast<size_t>(i)] = clamp_reg16(e_val, nlms_shift);
            }
        }
#elif TAK_ARM_NEON
        void run_nlms_decode_neon(const int64_t *in_sig, int64_t *out_sig, int len, uint8_t mode, int nlms_shift,
                                  const int64_t *parent_e) {
            alignas(16) int16_t x_reg[kNlmsTaps]{};
            int16x8_t w0 = vdupq_n_s16(0);
            int16x8_t w1 = vdupq_n_s16(0);
            int16x8_t w2 = vdupq_n_s16(0);
            int16x8_t w3 = vdupq_n_s16(0);
            int16x8_t w4 = vdupq_n_s16(0);
            int16x8_t w5 = vdupq_n_s16(0);
            int16x8_t w6 = vdupq_n_s16(0);
            int16x8_t w7 = vdupq_n_s16(0);
            int16x8_t const vmin_w = vdupq_n_s16(-1900);
            int16x8_t const vmax_w = vdupq_n_s16(1900);
            int64_t const mu = nlms_mu_num(mode);
            bool const use_cross = (mode == 3u && parent_e != nullptr);
            int const temp_taps = use_cross ? 48 : 64;

            std::vector<int16_t> par16;
            if (use_cross) {
                par16.resize(static_cast<size_t>(len));
                for (int i = 0; i < len; ++i) par16[static_cast<size_t>(i)] = clamp_reg16(parent_e[i], nlms_shift);
            }

            std::vector<int16_t> hist(static_cast<size_t>(temp_taps + len), 0);

            for (int i = 0; i < len; ++i) {
                std::memcpy(x_reg, hist.data() + i, static_cast<size_t>(temp_taps) * sizeof(int16_t));
                if (use_cross) {
                    for (int k = 0; k < 16; ++k) {
                        int const pidx = std::clamp(i - 8 + k, 0, len - 1);
                        x_reg[48 + k] = par16[static_cast<size_t>(pidx)];
                    }
                }

                int16x8_t const x0 = vld1q_s16(x_reg + 0);
                int16x8_t const x1 = vld1q_s16(x_reg + 8);
                int16x8_t const x2 = vld1q_s16(x_reg + 16);
                int16x8_t const x3 = vld1q_s16(x_reg + 24);
                int16x8_t const x4 = vld1q_s16(x_reg + 32);
                int16x8_t const x5 = vld1q_s16(x_reg + 40);
                int16x8_t const x6 = vld1q_s16(x_reg + 48);
                int16x8_t const x7 = vld1q_s16(x_reg + 56);

                int32x4_t p0 = vmlal_high_s16(vmull_s16(vget_low_s16(w0), vget_low_s16(x0)), w0, x0);
                p0 = vmlal_high_s16(vmlal_s16(p0, vget_low_s16(w1), vget_low_s16(x1)), w1, x1);
                p0 = vmlal_high_s16(vmlal_s16(p0, vget_low_s16(w2), vget_low_s16(x2)), w2, x2);
                p0 = vmlal_high_s16(vmlal_s16(p0, vget_low_s16(w3), vget_low_s16(x3)), w3, x3);

                int32x4_t p1 = vmlal_high_s16(vmull_s16(vget_low_s16(w4), vget_low_s16(x4)), w4, x4);
                p1 = vmlal_high_s16(vmlal_s16(p1, vget_low_s16(w5), vget_low_s16(x5)), w5, x5);
                p1 = vmlal_high_s16(vmlal_s16(p1, vget_low_s16(w6), vget_low_s16(x6)), w6, x6);
                p1 = vmlal_high_s16(vmlal_s16(p1, vget_low_s16(w7), vget_low_s16(x7)), w7, x7);

                int32_t const sum32 = 2048 + vaddvq_s32(vaddq_s32(p0, p1));
                int64_t const pred =
                    static_cast<int64_t>(static_cast<uint64_t>(static_cast<int64_t>(sum32 >> 12)) << nlms_shift);

                int64_t const r_val = in_sig[i];
                int64_t const e_val = r_val + pred;
                if (exceeds_safety_limit(e_val, kSampleSafetyLimit))
                    throw std::runtime_error("TAK-X NLMS IIR overflow");
                out_sig[i] = e_val;

                if (r_val != 0) {
                    int32x4_t const s01 =
                        vmlal_high_s16(vmlal_s16(vmlal_high_s16(vmull_s16(vget_low_s16(x0), vget_low_s16(x0)), x0, x0),
                                                 vget_low_s16(x1), vget_low_s16(x1)),
                                       x1, x1);
                    int32x4_t const s23 =
                        vmlal_high_s16(vmlal_s16(vmlal_high_s16(vmull_s16(vget_low_s16(x2), vget_low_s16(x2)), x2, x2),
                                                 vget_low_s16(x3), vget_low_s16(x3)),
                                       x3, x3);
                    int32x4_t const s45 =
                        vmlal_high_s16(vmlal_s16(vmlal_high_s16(vmull_s16(vget_low_s16(x4), vget_low_s16(x4)), x4, x4),
                                                 vget_low_s16(x5), vget_low_s16(x5)),
                                       x5, x5);
                    int32x4_t const s67 =
                        vmlal_high_s16(vmlal_s16(vmlal_high_s16(vmull_s16(vget_low_s16(x6), vget_low_s16(x6)), x6, x6),
                                                 vget_low_s16(x7), vget_low_s16(x7)),
                                       x7, x7);
                    int64x2_t e64 = vpaddlq_s32(s01);
                    e64 = vpadalq_s32(e64, s23);
                    e64 = vpadalq_s32(e64, s45);
                    e64 = vpadalq_s32(e64, s67);
                    uint64_t const E = static_cast<uint64_t>(vaddvq_s64(e64));
                    uint64_t const denom = (E >> 8) + 256ULL;
                    int64_t const r_sh = std::clamp<int64_t>(r_val >> nlms_shift, -(1LL << 30), (1LL << 30));
                    int64_t const raw_g = (r_sh * mu) / static_cast<int64_t>(denom);
                    int16_t const g = static_cast<int16_t>(std::clamp<int64_t>(raw_g, -16384LL, 16384LL));
                    if (g != 0) {
                        int16x8_t const vg = vdupq_n_s16(g);
                        w0 = vminq_s16(vmaxq_s16(vqaddq_s16(w0, vqrdmulhq_s16(x0, vg)), vmin_w), vmax_w);
                        w1 = vminq_s16(vmaxq_s16(vqaddq_s16(w1, vqrdmulhq_s16(x1, vg)), vmin_w), vmax_w);
                        w2 = vminq_s16(vmaxq_s16(vqaddq_s16(w2, vqrdmulhq_s16(x2, vg)), vmin_w), vmax_w);
                        w3 = vminq_s16(vmaxq_s16(vqaddq_s16(w3, vqrdmulhq_s16(x3, vg)), vmin_w), vmax_w);
                        w4 = vminq_s16(vmaxq_s16(vqaddq_s16(w4, vqrdmulhq_s16(x4, vg)), vmin_w), vmax_w);
                        w5 = vminq_s16(vmaxq_s16(vqaddq_s16(w5, vqrdmulhq_s16(x5, vg)), vmin_w), vmax_w);
                        w6 = vminq_s16(vmaxq_s16(vqaddq_s16(w6, vqrdmulhq_s16(x6, vg)), vmin_w), vmax_w);
                        w7 = vminq_s16(vmaxq_s16(vqaddq_s16(w7, vqrdmulhq_s16(x7, vg)), vmin_w), vmax_w);
                    }
                }

                hist[static_cast<size_t>(temp_taps) + static_cast<size_t>(i)] = clamp_reg16(e_val, nlms_shift);
            }
        }
#endif

        void run_nlms_decode_scalar(const int64_t *in_sig, int64_t *out_sig, int len, uint8_t mode, int nlms_shift,
                                    const int64_t *parent_e) {
            std::array<int16_t, kNlmsTaps> w{};
            std::array<int16_t, kNlmsTaps> x_reg{};
            int64_t const mu = nlms_mu_num(mode);
            bool const use_cross = (mode == 3u && parent_e != nullptr);
            int const temp_taps = use_cross ? 48 : 64;

            std::vector<int16_t> par16;
            if (use_cross) {
                par16.resize(static_cast<size_t>(len));
                for (int i = 0; i < len; ++i) par16[static_cast<size_t>(i)] = clamp_reg16(parent_e[i], nlms_shift);
            }
            std::vector<int16_t> hist(static_cast<size_t>(temp_taps + len), 0);

            for (int i = 0; i < len; ++i) {
                std::memcpy(x_reg.data(), hist.data() + i, static_cast<size_t>(temp_taps) * sizeof(int16_t));
                if (use_cross) {
                    for (int k = 0; k < 16; ++k) {
                        int const pidx = std::clamp(i - 8 + k, 0, len - 1);
                        x_reg[size_t{48} + static_cast<size_t>(k)] = par16[static_cast<size_t>(pidx)];
                    }
                }

                int32_t sum32 = 2048;
                for (int j = 0; j < kNlmsTaps; ++j) {
                    sum32 += static_cast<int32_t>(w[static_cast<size_t>(j)]) *
                             static_cast<int32_t>(x_reg[static_cast<size_t>(j)]);
                }
                int64_t const pred =
                    static_cast<int64_t>(static_cast<uint64_t>(static_cast<int64_t>(sum32 >> 12)) << nlms_shift);

                int64_t const r_val = in_sig[i];
                int64_t const e_val = r_val + pred;
                if (exceeds_safety_limit(e_val, kSampleSafetyLimit))
                    throw std::runtime_error("TAK-X NLMS IIR overflow");
                out_sig[i] = e_val;

                if (r_val != 0) {
                    uint64_t E = 0;
                    for (int j = 0; j < kNlmsTaps; ++j) {
                        int32_t const xv = x_reg[static_cast<size_t>(j)];
                        E += static_cast<uint64_t>(static_cast<uint32_t>(xv * xv));
                    }
                    uint64_t const denom = (E >> 8) + 256ULL;
                    int64_t const r_sh = std::clamp<int64_t>(r_val >> nlms_shift, -(1LL << 30), (1LL << 30));
                    int64_t const raw_g = (r_sh * mu) / static_cast<int64_t>(denom);
                    int16_t const g = static_cast<int16_t>(std::clamp<int64_t>(raw_g, -16384LL, 16384LL));
                    if (g != 0) {
                        for (int j = 0; j < kNlmsTaps; ++j) {
                            int16_t const dw = static_cast<int16_t>(
                                (static_cast<int32_t>(x_reg[static_cast<size_t>(j)]) * static_cast<int32_t>(g) +
                                 16384) >>
                                15);
                            w[static_cast<size_t>(j)] = static_cast<int16_t>(std::clamp<int32_t>(
                                static_cast<int32_t>(w[static_cast<size_t>(j)]) + static_cast<int32_t>(dw), -1900,
                                1900));
                        }
                    }
                }

                hist[static_cast<size_t>(temp_taps) + static_cast<size_t>(i)] = clamp_reg16(e_val, nlms_shift);
            }
        }
    } // namespace

    void run_nlms_decode(const int64_t *in_sig, int64_t *out_sig, int len, uint8_t mode, int nlms_shift,
                         const int64_t *parent_e) {
#if TAK_X86_SIMD
        if (takx::simd::cpu_supports_avx2()) {
            run_nlms_decode_avx2(in_sig, out_sig, len, mode, nlms_shift, parent_e);
            return;
        }
#elif TAK_ARM_NEON
        if (!takx::simd::simd_disabled()) {
            run_nlms_decode_neon(in_sig, out_sig, len, mode, nlms_shift, parent_e);
            return;
        }
#endif
        run_nlms_decode_scalar(in_sig, out_sig, len, mode, nlms_shift, parent_e);
    }

    namespace {
        void run_huber_nlms_scalar(bool is_encode, const int64_t *in_sig, int64_t *out_sig, int len,
                                   const HuberNlmsStage &st, const int64_t *parent_e) {
            int const T = kHuberTaps[st.tap_code & 7u];
            bool const is_cross = kHuberIsCross[st.tap_code & 7u];
            int const B = huber_stage_block_size(st);
            int64_t const mu_q10 = kHuberMu[st.mu_code & 7u];
            int const shift_s = static_cast<int>(st.shift_s);
            uint64_t const reg_eps = 16ULL << (st.init_reg_code & 0x0Fu);
            int const huber_q2 = (st.huber_code == 0u) ? 0 : (6 + 2 * static_cast<int>(st.huber_code - 1u));

            alignas(32) int16_t w[512]{};
            thread_local std::vector<int16_t> tl_reg_sc;
            size_t const need = static_cast<size_t>(len) + static_cast<size_t>(T) + size_t{16};
            if (tl_reg_sc.size() < need) tl_reg_sc.resize(need, 0);
            int16_t *reg = tl_reg_sc.data();
            std::memset(reg, 0, static_cast<size_t>(T) * sizeof(int16_t));
            std::memset(reg + len + T, 0, 16u * sizeof(int16_t));

            uint64_t E = 0ULL;
            if (is_cross) {
                if (parent_e == nullptr) throw std::runtime_error("TAK-X cross-channel Huber-NLMS missing parent");
                int const half = T / 2;
                std::memset(reg, 0, static_cast<size_t>(half) * sizeof(int16_t));
                for (int idx = 0; idx < len; ++idx) {
                    reg[half + idx] = scale_reg16_bi(parent_e[idx], shift_s);
                }
                std::memset(reg + half + len, 0,
                            static_cast<size_t>(need - static_cast<size_t>(half + len)) * sizeof(int16_t));
                for (int j = 0; j < T; ++j) {
                    int64_t const xv = reg[j];
                    E += static_cast<uint64_t>(xv * xv);
                }
            }

            uint64_t err_ema = 256ULL;

            for (int i = 0; i < len; i += B) {
                int const cnt = std::min(B, len - i);
                // Block-shared normalization & Huber threshold (computed once per block, bit-identical to AVX2).
                uint64_t const E_blk = (E >> 6) + reg_eps;
                int const bw = static_cast<int>(std::bit_width(E_blk));
                int64_t const inv_mul =
                    mu_q10 * static_cast<int64_t>(kRecipQ15[static_cast<size_t>((E_blk >> (bw - 5)) & 15ULL)]);
                int64_t const thresh =
                    (huber_q2 > 0)
                        ? std::max<int64_t>(4LL, static_cast<int64_t>((err_ema * static_cast<uint64_t>(huber_q2)) >> 6))
                        : 65535LL;

                int32_t g_blk[8]{};
                bool any_nz = false;
                uint64_t abs_sum = 0ULL;

                for (int k = 0; k < cnt; ++k) {
                    const int16_t *rk = reg + (i + k);
                    int64_t dot = 0;
                    for (int j = 0; j < T; ++j) {
                        dot += static_cast<int64_t>(w[j]) * static_cast<int64_t>(rk[j]);
                    }
                    int64_t const pred = scale_pred_q15_bi(dot, shift_s);
                    int64_t e_val = 0, r_val = 0;
                    if (is_encode) {
                        e_val = in_sig[i + k];
                        r_val = e_val - pred;
                        out_sig[i + k] = r_val;
                    } else {
                        r_val = in_sig[i + k];
                        e_val = r_val + pred;
                        if (exceeds_safety_limit(e_val, kSampleSafetyLimit)) {
                            throw std::runtime_error("TAK-X Huber-NLMS IIR overflow");
                        }
                        out_sig[i + k] = e_val;
                    }

                    int64_t const r_s = scale_err_bi(r_val, shift_s);
                    abs_sum += static_cast<uint64_t>(r_s < 0 ? -r_s : r_s);
                    int64_t const r_clip = (huber_q2 > 0) ? std::clamp(r_s, -thresh, thresh) : r_s;
                    int16_t const gk =
                        (r_clip == 0)
                            ? int16_t{0}
                            : static_cast<int16_t>(std::clamp<int64_t>((r_clip * inv_mul) >> bw, -4096LL, 4096LL));
                    g_blk[k] = static_cast<int32_t>(gk);
                    if (gk != 0) any_nz = true;

                    int64_t const x_out = reg[i + k];
                    int64_t x_in = 0;
                    if (!is_cross) {
                        int16_t const xin16 = scale_reg16_bi(e_val, shift_s);
                        reg[i + T + k] = xin16;
                        x_in = xin16;
                    } else {
                        x_in = reg[i + T + k];
                    }
                    E = E + static_cast<uint64_t>(x_in * x_in) - static_cast<uint64_t>(x_out * x_out);
                }

                if (huber_q2 > 0 && cnt == B) {
                    if (B == 8)
                        err_ema = ((err_ema * 3ULL) + (abs_sum << 1) + 2ULL) >> 2;
                    else if (B == 4)
                        err_ema = ((err_ema * 7ULL) + (abs_sum << 2) + 4ULL) >> 3;
                    else
                        err_ema = ((err_ema * 31ULL) + (abs_sum << 4) + 16ULL) >> 5;
                }

                if (st.leak || any_nz) {
                    for (int j = 0; j < T; ++j) {
                        int32_t wj = static_cast<int32_t>(w[j]);
                        if (st.leak) wj -= (wj >> 10);
                        int32_t dw_sum = 0;
                        for (int k = 0; k < cnt; ++k) {
                            if (g_blk[k] != 0) {
                                dw_sum += (static_cast<int32_t>(reg[i + k + j]) * g_blk[k] + 16384) >> 15;
                            }
                        }
                        w[j] = static_cast<int16_t>(std::clamp<int32_t>(wj + dw_sum, -16384, 16384));
                    }
                }
            }
        }

#if TAK_X86_SIMD
        // Single-YMM-register sample-by-sample (B=1) 16-tap Huber-NLMS keeping weights in registers.
        template <bool IsEncode, bool FastShift>
#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void run_huber_nlms_avx2_16_b1(const int64_t *in_sig, int64_t *out_sig, int len, const HuberNlmsStage &st) {
            int64_t const mu_q10 = kHuberMu[st.mu_code & 7u];
            int const shift_s = static_cast<int>(st.shift_s);
            uint64_t const reg_eps = 16ULL << (st.init_reg_code & 0x0Fu);
            int const huber_q2 = (st.huber_code == 0u) ? 0 : (6 + 2 * static_cast<int>(st.huber_code - 1u));
            bool const leak = st.leak;
            int const fast_rsh = FastShift ? (15 - shift_s) : 15;
            int64_t const fast_rbias = 1LL << (fast_rsh - 1);

            thread_local std::vector<int16_t> tl_reg;
            size_t const need = static_cast<size_t>(len) + size_t{32};
            if (tl_reg.size() < need) tl_reg.resize(need, 0);
            int16_t *__restrict reg = tl_reg.data();
            std::memset(reg, 0, 16u * sizeof(int16_t));

            __m256i vw = _mm256_setzero_si256();
            __m256i const vmin_w = _mm256_set1_epi16(-16384);
            __m256i const vmax_w = _mm256_set1_epi16(16384);
            uint64_t E = 0ULL;
            uint64_t err_ema = 256ULL;

            for (int i = 0; i < len; ++i) {
                __m256i const vx = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(reg + i));
                int64_t const dot = hsum_madd_i64_avx2(_mm256_madd_epi16(vw, vx));
                int64_t const pred = FastShift ? ((dot + fast_rbias) >> fast_rsh) : scale_pred_q15_bi(dot, shift_s);
                int64_t e_val = 0, r_val = 0;
                if constexpr (IsEncode) {
                    e_val = in_sig[i];
                    r_val = e_val - pred;
                    out_sig[i] = r_val;
                } else {
                    r_val = in_sig[i];
                    e_val = r_val + pred;
                    if (exceeds_safety_limit(e_val, kSampleSafetyLimit)) [[unlikely]] {
                        throw std::runtime_error("TAK-X Huber-NLMS IIR overflow");
                    }
                    out_sig[i] = e_val;
                }

                int64_t const r_s =
                    FastShift ? std::clamp<int64_t>(r_val >> shift_s, -65535LL, 65535LL) : scale_err_bi(r_val, shift_s);
                int64_t r_clip = r_s;
                if (huber_q2 > 0) {
                    int64_t const thresh =
                        std::max<int64_t>(4LL, static_cast<int64_t>((err_ema * static_cast<uint64_t>(huber_q2)) >> 6));
                    r_clip = std::clamp(r_s, -thresh, thresh);
                    uint64_t const abs_rs = static_cast<uint64_t>(r_s < 0 ? -r_s : r_s);
                    err_ema = ((err_ema * 31ULL) + (abs_rs << 4) + 16ULL) >> 5;
                }
                uint64_t const E_blk = (E >> 6) + reg_eps;
                int const bw = static_cast<int>(std::bit_width(E_blk));
                int64_t const inv_q15 =
                    static_cast<int64_t>(kRecipQ15[static_cast<size_t>((E_blk >> (bw - 5)) & 15ULL)]);
                int16_t const gk =
                    static_cast<int16_t>(std::clamp<int64_t>((r_clip * (mu_q10 * inv_q15)) >> bw, -4096LL, 4096LL));

                int64_t const x_out = reg[i];
                int16_t const xin16 =
                    FastShift ? static_cast<int16_t>(std::clamp<int64_t>(e_val >> shift_s, -16383LL, 16383LL))
                              : scale_reg16_bi(e_val, shift_s);
                reg[i + 16] = xin16;
                int64_t const x_in = xin16;
                E = E + static_cast<uint64_t>(x_in * x_in) - static_cast<uint64_t>(x_out * x_out);

                if (leak) {
                    vw = _mm256_sub_epi16(vw, _mm256_srai_epi16(vw, 10));
                }
                if (gk != 0) {
                    __m256i const dw = _mm256_mulhrs_epi16(vx, _mm256_set1_epi16(gk));
                    vw = _mm256_min_epi16(_mm256_max_epi16(_mm256_adds_epi16(vw, dw), vmin_w), vmax_w);
                }
            }
        }

        template <bool IsEncode, int T, int B, bool IsCross, bool FastShift>
#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void run_huber_nlms_avx2_core(const int64_t *in_sig, int64_t *out_sig, int len, const HuberNlmsStage &st,
                                      const int64_t *parent_e) {
            int64_t const mu_q10 = kHuberMu[st.mu_code & 7u];
            int const shift_s = static_cast<int>(st.shift_s);
            uint64_t const reg_eps = 16ULL << (st.init_reg_code & 0x0Fu);
            int const huber_q2 = (st.huber_code == 0u) ? 0 : (6 + 2 * static_cast<int>(st.huber_code - 1u));
            bool const leak = st.leak;
            int const fast_rsh = FastShift ? (15 - shift_s) : 15;
            int64_t const fast_rbias = 1LL << (fast_rsh - 1);

            alignas(32) int16_t w[T]{};
            thread_local std::vector<int16_t> tl_reg;
            size_t const need = static_cast<size_t>(len) + static_cast<size_t>(T) + size_t{16};
            if (tl_reg.size() < need) tl_reg.resize(need, 0);
            int16_t *__restrict reg = tl_reg.data();

            uint64_t E = 0ULL;
            if constexpr (IsCross) {
                if (parent_e == nullptr) throw std::runtime_error("TAK-X cross-channel Huber-NLMS missing parent");
                constexpr int half = T / 2;
                std::memset(reg, 0, static_cast<size_t>(half) * sizeof(int16_t));
                for (int idx = 0; idx < len; ++idx) {
                    reg[half + idx] =
                        FastShift
                            ? static_cast<int16_t>(std::clamp<int64_t>(parent_e[idx] >> shift_s, -16383LL, 16383LL))
                            : scale_reg16_bi(parent_e[idx], shift_s);
                }
                std::memset(reg + half + len, 0,
                            static_cast<size_t>(need - static_cast<size_t>(half + len)) * sizeof(int16_t));
                for (int j = 0; j < T; ++j) {
                    int64_t const xv = reg[j];
                    E += static_cast<uint64_t>(xv * xv);
                }
            } else {
                std::memset(reg, 0, static_cast<size_t>(T) * sizeof(int16_t));
            }

            uint64_t err_ema = 256ULL;
            __m256i const vmin_w = _mm256_set1_epi16(-16384);
            __m256i const vmax_w = _mm256_set1_epi16(16384);
            __m128i const v_zero128 = _mm_setzero_si128();

            int i = 0;
            for (; i + B <= len; i += B) {
                if constexpr (!IsCross) {
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(reg + i + T), v_zero128);
                }
                int64_t p0 = 0, p1 = 0, p2 = 0, p3 = 0;
                int64_t p4 = 0, p5 = 0, p6 = 0, p7 = 0;
                const int16_t *__restrict r0 = reg + i;

                // Compile-time unrolled 64-tap chunked widening + pure-register horizontal sum.
                for (int c = 0; c < T; c += 64) {
                    constexpr int chunk = (T < 64) ? T : 64;
                    if constexpr (B == 8) {
                        __m256i a0 = _mm256_setzero_si256();
                        __m256i a1 = _mm256_setzero_si256();
                        __m256i a2 = _mm256_setzero_si256();
                        __m256i a3 = _mm256_setzero_si256();
                        __m256i a4 = _mm256_setzero_si256();
                        __m256i a5 = _mm256_setzero_si256();
                        __m256i a6 = _mm256_setzero_si256();
                        __m256i a7 = _mm256_setzero_si256();
                        for (int j = c; j < c + chunk; j += 16) {
                            __m256i const vw = _mm256_load_si256(reinterpret_cast<const __m256i *>(w + j));
                            a0 = _mm256_add_epi32(
                                a0, _mm256_madd_epi16(
                                        vw, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 0))));
                            a1 = _mm256_add_epi32(
                                a1, _mm256_madd_epi16(
                                        vw, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 1))));
                            a2 = _mm256_add_epi32(
                                a2, _mm256_madd_epi16(
                                        vw, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 2))));
                            a3 = _mm256_add_epi32(
                                a3, _mm256_madd_epi16(
                                        vw, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 3))));
                            a4 = _mm256_add_epi32(
                                a4, _mm256_madd_epi16(
                                        vw, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 4))));
                            a5 = _mm256_add_epi32(
                                a5, _mm256_madd_epi16(
                                        vw, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 5))));
                            a6 = _mm256_add_epi32(
                                a6, _mm256_madd_epi16(
                                        vw, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 6))));
                            a7 = _mm256_add_epi32(
                                a7, _mm256_madd_epi16(
                                        vw, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 7))));
                        }
                        hsum4_madd_i64_regs_avx2(a0, a1, a2, a3, p0, p1, p2, p3);
                        hsum4_madd_i64_regs_avx2(a4, a5, a6, a7, p4, p5, p6, p7);
                    } else {
                        __m256i a0 = _mm256_setzero_si256();
                        __m256i a1 = _mm256_setzero_si256();
                        __m256i a2 = _mm256_setzero_si256();
                        __m256i a3 = _mm256_setzero_si256();
                        for (int j = c; j < c + chunk; j += 16) {
                            __m256i const vw = _mm256_load_si256(reinterpret_cast<const __m256i *>(w + j));
                            a0 = _mm256_add_epi32(
                                a0, _mm256_madd_epi16(
                                        vw, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 0))));
                            a1 = _mm256_add_epi32(
                                a1, _mm256_madd_epi16(
                                        vw, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 1))));
                            a2 = _mm256_add_epi32(
                                a2, _mm256_madd_epi16(
                                        vw, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 2))));
                            a3 = _mm256_add_epi32(
                                a3, _mm256_madd_epi16(
                                        vw, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 3))));
                        }
                        hsum4_madd_i64_regs_avx2(a0, a1, a2, a3, p0, p1, p2, p3);
                    }
                }

                // Block-shared normalization & Huber threshold (computed once per block).
                uint64_t const E_blk = (E >> 6) + reg_eps;
                int const bw = static_cast<int>(std::bit_width(E_blk));
                int64_t const inv_mul =
                    mu_q10 * static_cast<int64_t>(kRecipQ15[static_cast<size_t>((E_blk >> (bw - 5)) & 15ULL)]);
                int64_t const thresh =
                    (huber_q2 > 0)
                        ? std::max<int64_t>(4LL, static_cast<int64_t>((err_ema * static_cast<uint64_t>(huber_q2)) >> 6))
                        : 65535LL;

                alignas(16) int16_t xin[8]{};
                int16_t g_blk[B]{};
                int any_nz = 0;
                uint64_t abs_sum = 0ULL;
                uint64_t ovf_acc = 0ULL;

                auto step_k = [&](int k, int64_t pk) noexcept -> int64_t {
                    int64_t const pred = FastShift ? ((pk + fast_rbias) >> fast_rsh) : scale_pred_q15_bi(pk, shift_s);
                    int64_t e_val = 0, r_val = 0;
                    if constexpr (IsEncode) {
                        e_val = in_sig[i + k];
                        r_val = e_val - pred;
                        out_sig[i + k] = r_val;
                    } else {
                        r_val = in_sig[i + k];
                        e_val = r_val + pred;
                        ovf_acc |= static_cast<uint64_t>(exceeds_safety_limit(e_val, kSampleSafetyLimit));
                        out_sig[i + k] = e_val;
                    }
                    int64_t const r_s = FastShift ? std::clamp<int64_t>(r_val >> shift_s, -65535LL, 65535LL)
                                                  : scale_err_bi(r_val, shift_s);
                    abs_sum += static_cast<uint64_t>(r_s < 0 ? -r_s : r_s);
                    int64_t const r_clip = std::clamp(r_s, -thresh, thresh);
                    int16_t const gk =
                        static_cast<int16_t>(std::clamp<int64_t>((r_clip * inv_mul) >> bw, -4096LL, 4096LL));
                    g_blk[k] = gk;
                    any_nz |= gk;
                    if constexpr (!IsCross) {
                        int16_t const xv =
                            FastShift ? static_cast<int16_t>(std::clamp<int64_t>(e_val >> shift_s, -16383LL, 16383LL))
                                      : scale_reg16_bi(e_val, shift_s);
                        xin[k] = xv;
                        return xv;
                    } else {
                        return 0;
                    }
                };

                if constexpr (B == 8) {
                    if constexpr (!IsCross) {
                        int64_t const f1 = w[T - 1], f2 = w[T - 2], f3 = w[T - 3], f4 = w[T - 4];
                        int64_t const f5 = w[T - 5], f6 = w[T - 6], f7 = w[T - 7];
                        int64_t nr;
                        nr = step_k(0, p0);
                        p1 += nr * f1;
                        p2 += nr * f2;
                        p3 += nr * f3;
                        p4 += nr * f4;
                        p5 += nr * f5;
                        p6 += nr * f6;
                        p7 += nr * f7;
                        nr = step_k(1, p1);
                        p2 += nr * f1;
                        p3 += nr * f2;
                        p4 += nr * f3;
                        p5 += nr * f4;
                        p6 += nr * f5;
                        p7 += nr * f6;
                        nr = step_k(2, p2);
                        p3 += nr * f1;
                        p4 += nr * f2;
                        p5 += nr * f3;
                        p6 += nr * f4;
                        p7 += nr * f5;
                        nr = step_k(3, p3);
                        p4 += nr * f1;
                        p5 += nr * f2;
                        p6 += nr * f3;
                        p7 += nr * f4;
                        nr = step_k(4, p4);
                        p5 += nr * f1;
                        p6 += nr * f2;
                        p7 += nr * f3;
                        nr = step_k(5, p5);
                        p6 += nr * f1;
                        p7 += nr * f2;
                        nr = step_k(6, p6);
                        p7 += nr * f1;
                        (void)step_k(7, p7);
                        __m128i const v_in = _mm_load_si128(reinterpret_cast<const __m128i *>(xin));
                        _mm_storeu_si128(reinterpret_cast<__m128i *>(reg + i + T), v_in);
                        __m128i const v_out = _mm_loadu_si128(reinterpret_cast<const __m128i *>(r0));
                        __m128i const ed = _mm_sub_epi32(_mm_madd_epi16(v_in, v_in), _mm_madd_epi16(v_out, v_out));
                        __m128i const ed2 = _mm_add_epi32(ed, _mm_shuffle_epi32(ed, 0xEE));
                        __m128i const ed1 = _mm_add_epi32(ed2, _mm_shuffle_epi32(ed2, 0x55));
                        E = static_cast<uint64_t>(static_cast<int64_t>(E) +
                                                  static_cast<int64_t>(_mm_cvtsi128_si32(ed1)));
                    } else {
                        (void)step_k(0, p0);
                        (void)step_k(1, p1);
                        (void)step_k(2, p2);
                        (void)step_k(3, p3);
                        (void)step_k(4, p4);
                        (void)step_k(5, p5);
                        (void)step_k(6, p6);
                        (void)step_k(7, p7);
                        __m128i const v_in = _mm_loadu_si128(reinterpret_cast<const __m128i *>(reg + i + T));
                        __m128i const v_out = _mm_loadu_si128(reinterpret_cast<const __m128i *>(r0));
                        __m128i const ed = _mm_sub_epi32(_mm_madd_epi16(v_in, v_in), _mm_madd_epi16(v_out, v_out));
                        __m128i const ed2 = _mm_add_epi32(ed, _mm_shuffle_epi32(ed, 0xEE));
                        __m128i const ed1 = _mm_add_epi32(ed2, _mm_shuffle_epi32(ed2, 0x55));
                        E = static_cast<uint64_t>(static_cast<int64_t>(E) +
                                                  static_cast<int64_t>(_mm_cvtsi128_si32(ed1)));
                    }
                    if (huber_q2 > 0) err_ema = ((err_ema * 3ULL) + (abs_sum << 1) + 2ULL) >> 2;
                } else {
                    if constexpr (!IsCross) {
                        int64_t const f1 = w[T - 1], f2 = w[T - 2], f3 = w[T - 3];
                        int64_t nr;
                        nr = step_k(0, p0);
                        p1 += nr * f1;
                        p2 += nr * f2;
                        p3 += nr * f3;
                        nr = step_k(1, p1);
                        p2 += nr * f1;
                        p3 += nr * f2;
                        nr = step_k(2, p2);
                        p3 += nr * f1;
                        (void)step_k(3, p3);
                        for (int k = 0; k < 4; ++k) {
                            reg[i + T + k] = xin[k];
                            int64_t const xi = xin[k], xo = r0[k];
                            E = E + static_cast<uint64_t>(xi * xi) - static_cast<uint64_t>(xo * xo);
                        }
                    } else {
                        (void)step_k(0, p0);
                        (void)step_k(1, p1);
                        (void)step_k(2, p2);
                        (void)step_k(3, p3);
                        for (int k = 0; k < 4; ++k) {
                            int64_t const xi = reg[i + T + k], xo = r0[k];
                            E = E + static_cast<uint64_t>(xi * xi) - static_cast<uint64_t>(xo * xo);
                        }
                    }
                    if (huber_q2 > 0) err_ema = ((err_ema * 7ULL) + (abs_sum << 2) + 4ULL) >> 3;
                }
                if constexpr (!IsEncode) {
                    if (ovf_acc != 0ULL) [[unlikely]] {
                        throw std::runtime_error("TAK-X Huber-NLMS IIR overflow");
                    }
                }

                // Parallel-tree block weight update: depth-3 binary tree with single clamp.
                if (leak || any_nz != 0) {
                    if constexpr (B == 8) {
                        __m256i const vg0 = _mm256_set1_epi16(g_blk[0]);
                        __m256i const vg1 = _mm256_set1_epi16(g_blk[1]);
                        __m256i const vg2 = _mm256_set1_epi16(g_blk[2]);
                        __m256i const vg3 = _mm256_set1_epi16(g_blk[3]);
                        __m256i const vg4 = _mm256_set1_epi16(g_blk[4]);
                        __m256i const vg5 = _mm256_set1_epi16(g_blk[5]);
                        __m256i const vg6 = _mm256_set1_epi16(g_blk[6]);
                        __m256i const vg7 = _mm256_set1_epi16(g_blk[7]);
                        for (int j = 0; j < T; j += 16) {
                            __m256i vw = _mm256_load_si256(reinterpret_cast<const __m256i *>(w + j));
                            if (leak) vw = _mm256_sub_epi16(vw, _mm256_srai_epi16(vw, 10));
                            __m256i const d01 = _mm256_add_epi16(
                                _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 0)),
                                                    vg0),
                                _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 1)),
                                                    vg1));
                            __m256i const d23 = _mm256_add_epi16(
                                _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 2)),
                                                    vg2),
                                _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 3)),
                                                    vg3));
                            __m256i const d45 = _mm256_add_epi16(
                                _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 4)),
                                                    vg4),
                                _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 5)),
                                                    vg5));
                            __m256i const d67 = _mm256_add_epi16(
                                _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 6)),
                                                    vg6),
                                _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 7)),
                                                    vg7));
                            __m256i const dw = _mm256_add_epi16(_mm256_add_epi16(d01, d23), _mm256_add_epi16(d45, d67));
                            vw = _mm256_min_epi16(_mm256_max_epi16(_mm256_adds_epi16(vw, dw), vmin_w), vmax_w);
                            _mm256_store_si256(reinterpret_cast<__m256i *>(w + j), vw);
                        }
                    } else {
                        __m256i const vg0 = _mm256_set1_epi16(g_blk[0]);
                        __m256i const vg1 = _mm256_set1_epi16(g_blk[1]);
                        __m256i const vg2 = _mm256_set1_epi16(g_blk[2]);
                        __m256i const vg3 = _mm256_set1_epi16(g_blk[3]);
                        for (int j = 0; j < T; j += 16) {
                            __m256i vw = _mm256_load_si256(reinterpret_cast<const __m256i *>(w + j));
                            if (leak) vw = _mm256_sub_epi16(vw, _mm256_srai_epi16(vw, 10));
                            __m256i const d01 = _mm256_add_epi16(
                                _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 0)),
                                                    vg0),
                                _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 1)),
                                                    vg1));
                            __m256i const d23 = _mm256_add_epi16(
                                _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 2)),
                                                    vg2),
                                _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 3)),
                                                    vg3));
                            __m256i const dw = _mm256_add_epi16(d01, d23);
                            vw = _mm256_min_epi16(_mm256_max_epi16(_mm256_adds_epi16(vw, dw), vmin_w), vmax_w);
                            _mm256_store_si256(reinterpret_cast<__m256i *>(w + j), vw);
                        }
                    }
                }
            }

            // Scalar tail (< B samples) — exact match.
            if (i < len) {
                int const cnt = len - i;
                for (int k = 0; k < cnt; ++k) {
                    const int16_t *rk = reg + (i + k);
                    int64_t dot = 0;
                    for (int j = 0; j < T; ++j) dot += static_cast<int64_t>(w[j]) * static_cast<int64_t>(rk[j]);
                    int64_t const pred = scale_pred_q15_bi(dot, shift_s);
                    int64_t e_val = 0, r_val = 0;
                    if constexpr (IsEncode) {
                        e_val = in_sig[i + k];
                        r_val = e_val - pred;
                        out_sig[i + k] = r_val;
                    } else {
                        r_val = in_sig[i + k];
                        e_val = r_val + pred;
                        if (exceeds_safety_limit(e_val, kSampleSafetyLimit)) {
                            throw std::runtime_error("TAK-X Huber-NLMS IIR overflow");
                        }
                        out_sig[i + k] = e_val;
                    }
                    if constexpr (!IsCross) {
                        reg[i + T + k] = scale_reg16_bi(e_val, shift_s);
                    }
                }
            }
        }

        template <bool IsEncode, int B, bool IsCross, bool FastShift>
        void dispatch_huber_taps_avx2(const int64_t *in_sig, int64_t *out_sig, int len, const HuberNlmsStage &st,
                                      const int64_t *parent_e) {
            if constexpr (IsCross) {
                if ((st.tap_code & 7u) == 6u)
                    run_huber_nlms_avx2_core<IsEncode, 32, B, true, FastShift>(in_sig, out_sig, len, st, parent_e);
                else
                    run_huber_nlms_avx2_core<IsEncode, 64, B, true, FastShift>(in_sig, out_sig, len, st, parent_e);
            } else {
                switch (st.tap_code & 7u) {
                case 0u:
                    run_huber_nlms_avx2_core<IsEncode, 16, B, false, FastShift>(in_sig, out_sig, len, st, parent_e);
                    break;
                case 1u:
                    run_huber_nlms_avx2_core<IsEncode, 32, B, false, FastShift>(in_sig, out_sig, len, st, parent_e);
                    break;
                case 2u:
                    run_huber_nlms_avx2_core<IsEncode, 64, B, false, FastShift>(in_sig, out_sig, len, st, parent_e);
                    break;
                case 3u:
                    run_huber_nlms_avx2_core<IsEncode, 128, B, false, FastShift>(in_sig, out_sig, len, st, parent_e);
                    break;
                case 4u:
                    run_huber_nlms_avx2_core<IsEncode, 256, B, false, FastShift>(in_sig, out_sig, len, st, parent_e);
                    break;
                default:
                    run_huber_nlms_avx2_core<IsEncode, 512, B, false, FastShift>(in_sig, out_sig, len, st, parent_e);
                    break;
                }
            }
        }
#elif TAK_ARM_NEON
        template <bool IsEncode, bool FastShift>
        void run_huber_nlms_neon_16_b1(const int64_t *in_sig, int64_t *out_sig, int len, const HuberNlmsStage &st) {
            int64_t const mu_q10 = kHuberMu[st.mu_code & 7u];
            int const shift_s = static_cast<int>(st.shift_s);
            uint64_t const reg_eps = 16ULL << (st.init_reg_code & 0x0Fu);
            int const huber_q2 = (st.huber_code == 0u) ? 0 : (6 + 2 * static_cast<int>(st.huber_code - 1u));
            bool const leak = st.leak;
            int const fast_rsh = FastShift ? (15 - shift_s) : 15;
            int64_t const fast_rbias = 1LL << (fast_rsh - 1);

            thread_local std::vector<int16_t> tl_reg;
            size_t const need = static_cast<size_t>(len) + size_t{32};
            if (tl_reg.size() < need) tl_reg.resize(need, 0);
            int16_t *__restrict reg = tl_reg.data();
            std::memset(reg, 0, 16u * sizeof(int16_t));

            int16x8_t vw0 = vdupq_n_s16(0);
            int16x8_t vw1 = vdupq_n_s16(0);
            int16x8_t const vmin_w = vdupq_n_s16(-16384);
            int16x8_t const vmax_w = vdupq_n_s16(16384);
            uint64_t E = 0ULL;
            uint64_t err_ema = 256ULL;

            for (int i = 0; i < len; ++i) {
                int16x8_t const vx0 = vld1q_s16(reg + i);
                int16x8_t const vx1 = vld1q_s16(reg + i + 8);
                int32x4_t acc = vmlal_high_s16(vmull_s16(vget_low_s16(vw0), vget_low_s16(vx0)), vw0, vx0);
                acc = vmlal_high_s16(vmlal_s16(acc, vget_low_s16(vw1), vget_low_s16(vx1)), vw1, vx1);
                int64_t const dot = vaddvq_s64(vpaddlq_s32(acc));
                int64_t const pred = FastShift ? ((dot + fast_rbias) >> fast_rsh) : scale_pred_q15_bi(dot, shift_s);
                int64_t e_val = 0, r_val = 0;
                if constexpr (IsEncode) {
                    e_val = in_sig[i];
                    r_val = e_val - pred;
                    out_sig[i] = r_val;
                } else {
                    r_val = in_sig[i];
                    e_val = r_val + pred;
                    if (exceeds_safety_limit(e_val, kSampleSafetyLimit)) [[unlikely]] {
                        throw std::runtime_error("TAK-X Huber-NLMS IIR overflow");
                    }
                    out_sig[i] = e_val;
                }

                int64_t const r_s =
                    FastShift ? std::clamp<int64_t>(r_val >> shift_s, -65535LL, 65535LL) : scale_err_bi(r_val, shift_s);
                int64_t r_clip = r_s;
                if (huber_q2 > 0) {
                    int64_t const thresh =
                        std::max<int64_t>(4LL, static_cast<int64_t>((err_ema * static_cast<uint64_t>(huber_q2)) >> 6));
                    r_clip = std::clamp(r_s, -thresh, thresh);
                    uint64_t const abs_rs = static_cast<uint64_t>(r_s < 0 ? -r_s : r_s);
                    err_ema = ((err_ema * 31ULL) + (abs_rs << 4) + 16ULL) >> 5;
                }
                uint64_t const E_blk = (E >> 6) + reg_eps;
                int const bw = static_cast<int>(std::bit_width(E_blk));
                int64_t const inv_q15 =
                    static_cast<int64_t>(kRecipQ15[static_cast<size_t>((E_blk >> (bw - 5)) & 15ULL)]);
                int16_t const gk =
                    static_cast<int16_t>(std::clamp<int64_t>((r_clip * (mu_q10 * inv_q15)) >> bw, -4096LL, 4096LL));

                int64_t const x_out = reg[i];
                int16_t const xin16 =
                    FastShift ? static_cast<int16_t>(std::clamp<int64_t>(e_val >> shift_s, -16383LL, 16383LL))
                              : scale_reg16_bi(e_val, shift_s);
                reg[i + 16] = xin16;
                int64_t const x_in = xin16;
                E = E + static_cast<uint64_t>(x_in * x_in) - static_cast<uint64_t>(x_out * x_out);

                if (leak) {
                    vw0 = vsubq_s16(vw0, vshrq_n_s16(vw0, 10));
                    vw1 = vsubq_s16(vw1, vshrq_n_s16(vw1, 10));
                }
                if (gk != 0) {
                    int16x8_t const vg = vdupq_n_s16(gk);
                    vw0 = vminq_s16(vmaxq_s16(vqaddq_s16(vw0, vqrdmulhq_s16(vx0, vg)), vmin_w), vmax_w);
                    vw1 = vminq_s16(vmaxq_s16(vqaddq_s16(vw1, vqrdmulhq_s16(vx1, vg)), vmin_w), vmax_w);
                }
            }
        }

        template <bool IsEncode, int T, int B, bool IsCross, bool FastShift>
        void run_huber_nlms_neon_core(const int64_t *in_sig, int64_t *out_sig, int len, const HuberNlmsStage &st,
                                      const int64_t *parent_e) {
            int64_t const mu_q10 = kHuberMu[st.mu_code & 7u];
            int const shift_s = static_cast<int>(st.shift_s);
            uint64_t const reg_eps = 16ULL << (st.init_reg_code & 0x0Fu);
            int const huber_q2 = (st.huber_code == 0u) ? 0 : (6 + 2 * static_cast<int>(st.huber_code - 1u));
            bool const leak = st.leak;
            int const fast_rsh = FastShift ? (15 - shift_s) : 15;
            int64_t const fast_rbias = 1LL << (fast_rsh - 1);

            alignas(16) int16_t w[T]{};
            thread_local std::vector<int16_t> tl_reg;
            size_t const need = static_cast<size_t>(len) + static_cast<size_t>(T) + size_t{16};
            if (tl_reg.size() < need) tl_reg.resize(need, 0);
            int16_t *__restrict reg = tl_reg.data();

            uint64_t E = 0ULL;
            if constexpr (IsCross) {
                if (parent_e == nullptr) throw std::runtime_error("TAK-X cross-channel Huber-NLMS missing parent");
                constexpr int half = T / 2;
                std::memset(reg, 0, static_cast<size_t>(half) * sizeof(int16_t));
                for (int idx = 0; idx < len; ++idx) {
                    reg[half + idx] =
                        FastShift
                            ? static_cast<int16_t>(std::clamp<int64_t>(parent_e[idx] >> shift_s, -16383LL, 16383LL))
                            : scale_reg16_bi(parent_e[idx], shift_s);
                }
                std::memset(reg + half + len, 0,
                            static_cast<size_t>(need - static_cast<size_t>(half + len)) * sizeof(int16_t));
                for (int j = 0; j < T; ++j) {
                    int64_t const xv = reg[j];
                    E += static_cast<uint64_t>(xv * xv);
                }
            } else {
                std::memset(reg, 0, static_cast<size_t>(T) * sizeof(int16_t));
            }

            uint64_t err_ema = 256ULL;
            int16x8_t const vmin_w = vdupq_n_s16(-16384);
            int16x8_t const vmax_w = vdupq_n_s16(16384);
            int16x8_t const v_zero16 = vdupq_n_s16(0);

            int i = 0;
            for (; i + B <= len; i += B) {
                if constexpr (!IsCross) {
                    vst1q_s16(reg + i + T, v_zero16);
                }
                int64_t p0 = 0, p1 = 0, p2 = 0, p3 = 0;
                int64_t p4 = 0, p5 = 0, p6 = 0, p7 = 0;
                const int16_t *__restrict r0 = reg + i;

                // 32-tap chunked widening keeps int32x4_t lanes <= 2.147e9 < INT32_MAX.
                if constexpr (B == 8) {
                    int64x2_t s0 = vdupq_n_s64(0), s1 = vdupq_n_s64(0), s2 = vdupq_n_s64(0), s3 = vdupq_n_s64(0);
                    int64x2_t s4 = vdupq_n_s64(0), s5 = vdupq_n_s64(0), s6 = vdupq_n_s64(0), s7 = vdupq_n_s64(0);
                    for (int c = 0; c < T; c += 32) {
                        constexpr int chunk = (T < 32) ? T : 32;
                        int32x4_t a0 = vdupq_n_s32(0), a1 = vdupq_n_s32(0), a2 = vdupq_n_s32(0), a3 = vdupq_n_s32(0);
                        int32x4_t a4 = vdupq_n_s32(0), a5 = vdupq_n_s32(0), a6 = vdupq_n_s32(0), a7 = vdupq_n_s32(0);
                        for (int j = c; j < c + chunk; j += 8) {
                            int16x8_t const vw = vld1q_s16(w + j);
                            int16x4_t const vw_lo = vget_low_s16(vw);
                            int16x8_t const vx0 = vld1q_s16(r0 + j);
                            int16x8_t const vx8 = vld1q_s16(r0 + j + 8);
                            int16x8_t const vx1 = vextq_s16(vx0, vx8, 1);
                            int16x8_t const vx2 = vextq_s16(vx0, vx8, 2);
                            int16x8_t const vx3 = vextq_s16(vx0, vx8, 3);
                            int16x8_t const vx4 = vextq_s16(vx0, vx8, 4);
                            int16x8_t const vx5 = vextq_s16(vx0, vx8, 5);
                            int16x8_t const vx6 = vextq_s16(vx0, vx8, 6);
                            int16x8_t const vx7 = vextq_s16(vx0, vx8, 7);
                            a0 = vmlal_high_s16(vmlal_s16(a0, vw_lo, vget_low_s16(vx0)), vw, vx0);
                            a1 = vmlal_high_s16(vmlal_s16(a1, vw_lo, vget_low_s16(vx1)), vw, vx1);
                            a2 = vmlal_high_s16(vmlal_s16(a2, vw_lo, vget_low_s16(vx2)), vw, vx2);
                            a3 = vmlal_high_s16(vmlal_s16(a3, vw_lo, vget_low_s16(vx3)), vw, vx3);
                            a4 = vmlal_high_s16(vmlal_s16(a4, vw_lo, vget_low_s16(vx4)), vw, vx4);
                            a5 = vmlal_high_s16(vmlal_s16(a5, vw_lo, vget_low_s16(vx5)), vw, vx5);
                            a6 = vmlal_high_s16(vmlal_s16(a6, vw_lo, vget_low_s16(vx6)), vw, vx6);
                            a7 = vmlal_high_s16(vmlal_s16(a7, vw_lo, vget_low_s16(vx7)), vw, vx7);
                        }
                        s0 = vpadalq_s32(s0, a0);
                        s1 = vpadalq_s32(s1, a1);
                        s2 = vpadalq_s32(s2, a2);
                        s3 = vpadalq_s32(s3, a3);
                        s4 = vpadalq_s32(s4, a4);
                        s5 = vpadalq_s32(s5, a5);
                        s6 = vpadalq_s32(s6, a6);
                        s7 = vpadalq_s32(s7, a7);
                    }
                    p0 = vaddvq_s64(s0);
                    p1 = vaddvq_s64(s1);
                    p2 = vaddvq_s64(s2);
                    p3 = vaddvq_s64(s3);
                    p4 = vaddvq_s64(s4);
                    p5 = vaddvq_s64(s5);
                    p6 = vaddvq_s64(s6);
                    p7 = vaddvq_s64(s7);
                } else {
                    int64x2_t s0 = vdupq_n_s64(0), s1 = vdupq_n_s64(0), s2 = vdupq_n_s64(0), s3 = vdupq_n_s64(0);
                    for (int c = 0; c < T; c += 32) {
                        constexpr int chunk = (T < 32) ? T : 32;
                        int32x4_t a0 = vdupq_n_s32(0), a1 = vdupq_n_s32(0), a2 = vdupq_n_s32(0), a3 = vdupq_n_s32(0);
                        for (int j = c; j < c + chunk; j += 8) {
                            int16x8_t const vw = vld1q_s16(w + j);
                            int16x4_t const vw_lo = vget_low_s16(vw);
                            int16x8_t const vx0 = vld1q_s16(r0 + j);
                            int16x8_t const vx8 = vld1q_s16(r0 + j + 8);
                            int16x8_t const vx1 = vextq_s16(vx0, vx8, 1);
                            int16x8_t const vx2 = vextq_s16(vx0, vx8, 2);
                            int16x8_t const vx3 = vextq_s16(vx0, vx8, 3);
                            a0 = vmlal_high_s16(vmlal_s16(a0, vw_lo, vget_low_s16(vx0)), vw, vx0);
                            a1 = vmlal_high_s16(vmlal_s16(a1, vw_lo, vget_low_s16(vx1)), vw, vx1);
                            a2 = vmlal_high_s16(vmlal_s16(a2, vw_lo, vget_low_s16(vx2)), vw, vx2);
                            a3 = vmlal_high_s16(vmlal_s16(a3, vw_lo, vget_low_s16(vx3)), vw, vx3);
                        }
                        s0 = vpadalq_s32(s0, a0);
                        s1 = vpadalq_s32(s1, a1);
                        s2 = vpadalq_s32(s2, a2);
                        s3 = vpadalq_s32(s3, a3);
                    }
                    p0 = vaddvq_s64(s0);
                    p1 = vaddvq_s64(s1);
                    p2 = vaddvq_s64(s2);
                    p3 = vaddvq_s64(s3);
                }

                uint64_t const E_blk = (E >> 6) + reg_eps;
                int const bw = static_cast<int>(std::bit_width(E_blk));
                int64_t const inv_mul =
                    mu_q10 * static_cast<int64_t>(kRecipQ15[static_cast<size_t>((E_blk >> (bw - 5)) & 15ULL)]);
                int64_t const thresh =
                    (huber_q2 > 0)
                        ? std::max<int64_t>(4LL, static_cast<int64_t>((err_ema * static_cast<uint64_t>(huber_q2)) >> 6))
                        : 65535LL;

                alignas(16) int16_t xin[8]{};
                int16_t g_blk[B]{};
                int any_nz = 0;
                uint64_t abs_sum = 0ULL;
                uint64_t ovf_acc = 0ULL;

                auto step_k = [&](int k, int64_t pk) noexcept -> int64_t {
                    int64_t const pred = FastShift ? ((pk + fast_rbias) >> fast_rsh) : scale_pred_q15_bi(pk, shift_s);
                    int64_t e_val = 0, r_val = 0;
                    if constexpr (IsEncode) {
                        e_val = in_sig[i + k];
                        r_val = e_val - pred;
                        out_sig[i + k] = r_val;
                    } else {
                        r_val = in_sig[i + k];
                        e_val = r_val + pred;
                        ovf_acc |= static_cast<uint64_t>(exceeds_safety_limit(e_val, kSampleSafetyLimit));
                        out_sig[i + k] = e_val;
                    }
                    int64_t const r_s = FastShift ? std::clamp<int64_t>(r_val >> shift_s, -65535LL, 65535LL)
                                                  : scale_err_bi(r_val, shift_s);
                    abs_sum += static_cast<uint64_t>(r_s < 0 ? -r_s : r_s);
                    int64_t const r_clip = std::clamp(r_s, -thresh, thresh);
                    int16_t const gk =
                        static_cast<int16_t>(std::clamp<int64_t>((r_clip * inv_mul) >> bw, -4096LL, 4096LL));
                    g_blk[k] = gk;
                    any_nz |= gk;
                    if constexpr (!IsCross) {
                        int16_t const xv =
                            FastShift ? static_cast<int16_t>(std::clamp<int64_t>(e_val >> shift_s, -16383LL, 16383LL))
                                      : scale_reg16_bi(e_val, shift_s);
                        xin[k] = xv;
                        return xv;
                    } else {
                        return 0;
                    }
                };

                if constexpr (B == 8) {
                    if constexpr (!IsCross) {
                        int64_t const f1 = w[T - 1], f2 = w[T - 2], f3 = w[T - 3], f4 = w[T - 4];
                        int64_t const f5 = w[T - 5], f6 = w[T - 6], f7 = w[T - 7];
                        int64_t nr;
                        nr = step_k(0, p0);
                        p1 += nr * f1;
                        p2 += nr * f2;
                        p3 += nr * f3;
                        p4 += nr * f4;
                        p5 += nr * f5;
                        p6 += nr * f6;
                        p7 += nr * f7;
                        nr = step_k(1, p1);
                        p2 += nr * f1;
                        p3 += nr * f2;
                        p4 += nr * f3;
                        p5 += nr * f4;
                        p6 += nr * f5;
                        p7 += nr * f6;
                        nr = step_k(2, p2);
                        p3 += nr * f1;
                        p4 += nr * f2;
                        p5 += nr * f3;
                        p6 += nr * f4;
                        p7 += nr * f5;
                        nr = step_k(3, p3);
                        p4 += nr * f1;
                        p5 += nr * f2;
                        p6 += nr * f3;
                        p7 += nr * f4;
                        nr = step_k(4, p4);
                        p5 += nr * f1;
                        p6 += nr * f2;
                        p7 += nr * f3;
                        nr = step_k(5, p5);
                        p6 += nr * f1;
                        p7 += nr * f2;
                        nr = step_k(6, p6);
                        p7 += nr * f1;
                        (void)step_k(7, p7);
                        int16x8_t const v_in = vld1q_s16(xin);
                        vst1q_s16(reg + i + T, v_in);
                        int16x8_t const v_out = vld1q_s16(r0);
                        int32x4_t const sq_in =
                            vmlal_high_s16(vmull_s16(vget_low_s16(v_in), vget_low_s16(v_in)), v_in, v_in);
                        int32x4_t const sq_out =
                            vmlal_high_s16(vmull_s16(vget_low_s16(v_out), vget_low_s16(v_out)), v_out, v_out);
                        int64_t const ed = vaddvq_s64(vsubq_s64(vpaddlq_s32(sq_in), vpaddlq_s32(sq_out)));
                        E = static_cast<uint64_t>(static_cast<int64_t>(E) + ed);
                    } else {
                        (void)step_k(0, p0);
                        (void)step_k(1, p1);
                        (void)step_k(2, p2);
                        (void)step_k(3, p3);
                        (void)step_k(4, p4);
                        (void)step_k(5, p5);
                        (void)step_k(6, p6);
                        (void)step_k(7, p7);
                        int16x8_t const v_in = vld1q_s16(reg + i + T);
                        int16x8_t const v_out = vld1q_s16(r0);
                        int32x4_t const sq_in =
                            vmlal_high_s16(vmull_s16(vget_low_s16(v_in), vget_low_s16(v_in)), v_in, v_in);
                        int32x4_t const sq_out =
                            vmlal_high_s16(vmull_s16(vget_low_s16(v_out), vget_low_s16(v_out)), v_out, v_out);
                        int64_t const ed = vaddvq_s64(vsubq_s64(vpaddlq_s32(sq_in), vpaddlq_s32(sq_out)));
                        E = static_cast<uint64_t>(static_cast<int64_t>(E) + ed);
                    }
                    if (huber_q2 > 0) err_ema = ((err_ema * 3ULL) + (abs_sum << 1) + 2ULL) >> 2;
                } else {
                    if constexpr (!IsCross) {
                        int64_t const f1 = w[T - 1], f2 = w[T - 2], f3 = w[T - 3];
                        int64_t nr;
                        nr = step_k(0, p0);
                        p1 += nr * f1;
                        p2 += nr * f2;
                        p3 += nr * f3;
                        nr = step_k(1, p1);
                        p2 += nr * f1;
                        p3 += nr * f2;
                        nr = step_k(2, p2);
                        p3 += nr * f1;
                        (void)step_k(3, p3);
                        for (int k = 0; k < 4; ++k) {
                            reg[i + T + k] = xin[k];
                            int64_t const xi = xin[k], xo = r0[k];
                            E = E + static_cast<uint64_t>(xi * xi) - static_cast<uint64_t>(xo * xo);
                        }
                    } else {
                        (void)step_k(0, p0);
                        (void)step_k(1, p1);
                        (void)step_k(2, p2);
                        (void)step_k(3, p3);
                        for (int k = 0; k < 4; ++k) {
                            int64_t const xi = reg[i + T + k], xo = r0[k];
                            E = E + static_cast<uint64_t>(xi * xi) - static_cast<uint64_t>(xo * xo);
                        }
                    }
                    if (huber_q2 > 0) err_ema = ((err_ema * 7ULL) + (abs_sum << 2) + 4ULL) >> 3;
                }
                if constexpr (!IsEncode) {
                    if (ovf_acc != 0ULL) [[unlikely]] {
                        throw std::runtime_error("TAK-X Huber-NLMS IIR overflow");
                    }
                }

                if (leak || any_nz != 0) {
                    if constexpr (B == 8) {
                        int16x8_t const vg0 = vdupq_n_s16(g_blk[0]);
                        int16x8_t const vg1 = vdupq_n_s16(g_blk[1]);
                        int16x8_t const vg2 = vdupq_n_s16(g_blk[2]);
                        int16x8_t const vg3 = vdupq_n_s16(g_blk[3]);
                        int16x8_t const vg4 = vdupq_n_s16(g_blk[4]);
                        int16x8_t const vg5 = vdupq_n_s16(g_blk[5]);
                        int16x8_t const vg6 = vdupq_n_s16(g_blk[6]);
                        int16x8_t const vg7 = vdupq_n_s16(g_blk[7]);
                        for (int j = 0; j < T; j += 8) {
                            int16x8_t vw = vld1q_s16(w + j);
                            if (leak) vw = vsubq_s16(vw, vshrq_n_s16(vw, 10));
                            int16x8_t const vx0 = vld1q_s16(r0 + j);
                            int16x8_t const vx8 = vld1q_s16(r0 + j + 8);
                            int16x8_t const vx1 = vextq_s16(vx0, vx8, 1);
                            int16x8_t const vx2 = vextq_s16(vx0, vx8, 2);
                            int16x8_t const vx3 = vextq_s16(vx0, vx8, 3);
                            int16x8_t const vx4 = vextq_s16(vx0, vx8, 4);
                            int16x8_t const vx5 = vextq_s16(vx0, vx8, 5);
                            int16x8_t const vx6 = vextq_s16(vx0, vx8, 6);
                            int16x8_t const vx7 = vextq_s16(vx0, vx8, 7);
                            int16x8_t const d01 = vaddq_s16(vqrdmulhq_s16(vx0, vg0), vqrdmulhq_s16(vx1, vg1));
                            int16x8_t const d23 = vaddq_s16(vqrdmulhq_s16(vx2, vg2), vqrdmulhq_s16(vx3, vg3));
                            int16x8_t const d45 = vaddq_s16(vqrdmulhq_s16(vx4, vg4), vqrdmulhq_s16(vx5, vg5));
                            int16x8_t const d67 = vaddq_s16(vqrdmulhq_s16(vx6, vg6), vqrdmulhq_s16(vx7, vg7));
                            int16x8_t const dw = vaddq_s16(vaddq_s16(d01, d23), vaddq_s16(d45, d67));
                            vw = vminq_s16(vmaxq_s16(vqaddq_s16(vw, dw), vmin_w), vmax_w);
                            vst1q_s16(w + j, vw);
                        }
                    } else {
                        int16x8_t const vg0 = vdupq_n_s16(g_blk[0]);
                        int16x8_t const vg1 = vdupq_n_s16(g_blk[1]);
                        int16x8_t const vg2 = vdupq_n_s16(g_blk[2]);
                        int16x8_t const vg3 = vdupq_n_s16(g_blk[3]);
                        for (int j = 0; j < T; j += 8) {
                            int16x8_t vw = vld1q_s16(w + j);
                            if (leak) vw = vsubq_s16(vw, vshrq_n_s16(vw, 10));
                            int16x8_t const vx0 = vld1q_s16(r0 + j);
                            int16x8_t const vx8 = vld1q_s16(r0 + j + 8);
                            int16x8_t const vx1 = vextq_s16(vx0, vx8, 1);
                            int16x8_t const vx2 = vextq_s16(vx0, vx8, 2);
                            int16x8_t const vx3 = vextq_s16(vx0, vx8, 3);
                            int16x8_t const d01 = vaddq_s16(vqrdmulhq_s16(vx0, vg0), vqrdmulhq_s16(vx1, vg1));
                            int16x8_t const d23 = vaddq_s16(vqrdmulhq_s16(vx2, vg2), vqrdmulhq_s16(vx3, vg3));
                            int16x8_t const dw = vaddq_s16(d01, d23);
                            vw = vminq_s16(vmaxq_s16(vqaddq_s16(vw, dw), vmin_w), vmax_w);
                            vst1q_s16(w + j, vw);
                        }
                    }
                }
            }

            if (i < len) {
                int const cnt = len - i;
                for (int k = 0; k < cnt; ++k) {
                    const int16_t *rk = reg + (i + k);
                    int64_t dot = 0;
                    for (int j = 0; j < T; ++j) dot += static_cast<int64_t>(w[j]) * static_cast<int64_t>(rk[j]);
                    int64_t const pred = scale_pred_q15_bi(dot, shift_s);
                    int64_t e_val = 0, r_val = 0;
                    if constexpr (IsEncode) {
                        e_val = in_sig[i + k];
                        r_val = e_val - pred;
                        out_sig[i + k] = r_val;
                    } else {
                        r_val = in_sig[i + k];
                        e_val = r_val + pred;
                        if (exceeds_safety_limit(e_val, kSampleSafetyLimit)) {
                            throw std::runtime_error("TAK-X Huber-NLMS IIR overflow");
                        }
                        out_sig[i + k] = e_val;
                    }
                    if constexpr (!IsCross) {
                        reg[i + T + k] = scale_reg16_bi(e_val, shift_s);
                    }
                }
            }
        }

        template <bool IsEncode, int B, bool IsCross, bool FastShift>
        void dispatch_huber_taps_neon(const int64_t *in_sig, int64_t *out_sig, int len, const HuberNlmsStage &st,
                                      const int64_t *parent_e) {
            if constexpr (IsCross) {
                if ((st.tap_code & 7u) == 6u)
                    run_huber_nlms_neon_core<IsEncode, 32, B, true, FastShift>(in_sig, out_sig, len, st, parent_e);
                else
                    run_huber_nlms_neon_core<IsEncode, 64, B, true, FastShift>(in_sig, out_sig, len, st, parent_e);
            } else {
                switch (st.tap_code & 7u) {
                case 0u:
                    run_huber_nlms_neon_core<IsEncode, 16, B, false, FastShift>(in_sig, out_sig, len, st, parent_e);
                    break;
                case 1u:
                    run_huber_nlms_neon_core<IsEncode, 32, B, false, FastShift>(in_sig, out_sig, len, st, parent_e);
                    break;
                case 2u:
                    run_huber_nlms_neon_core<IsEncode, 64, B, false, FastShift>(in_sig, out_sig, len, st, parent_e);
                    break;
                case 3u:
                    run_huber_nlms_neon_core<IsEncode, 128, B, false, FastShift>(in_sig, out_sig, len, st, parent_e);
                    break;
                case 4u:
                    run_huber_nlms_neon_core<IsEncode, 256, B, false, FastShift>(in_sig, out_sig, len, st, parent_e);
                    break;
                default:
                    run_huber_nlms_neon_core<IsEncode, 512, B, false, FastShift>(in_sig, out_sig, len, st, parent_e);
                    break;
                }
            }
        }
#endif
    } // namespace

    void run_huber_nlms(bool is_encode, const int64_t *in_sig, int64_t *out_sig, int len, const HuberNlmsStage &st,
                        const int64_t *parent_e) {
#if TAK_X86_SIMD
        if (takx::simd::cpu_supports_avx2()) {
            int const B = huber_stage_block_size(st);
            bool const is_cross = kHuberIsCross[st.tap_code & 7u];
            bool const fast_shift = (st.shift_s >= 0 && st.shift_s < 15);
            if (B == 1) {
                if (is_encode) {
                    if (fast_shift)
                        run_huber_nlms_avx2_16_b1<true, true>(in_sig, out_sig, len, st);
                    else
                        run_huber_nlms_avx2_16_b1<true, false>(in_sig, out_sig, len, st);
                } else {
                    if (fast_shift)
                        run_huber_nlms_avx2_16_b1<false, true>(in_sig, out_sig, len, st);
                    else
                        run_huber_nlms_avx2_16_b1<false, false>(in_sig, out_sig, len, st);
                }
                return;
            }
            if (is_encode) {
                if (B == 4) {
                    if (is_cross) {
                        if (fast_shift)
                            dispatch_huber_taps_avx2<true, 4, true, true>(in_sig, out_sig, len, st, parent_e);
                        else
                            dispatch_huber_taps_avx2<true, 4, true, false>(in_sig, out_sig, len, st, parent_e);
                    } else {
                        if (fast_shift)
                            dispatch_huber_taps_avx2<true, 4, false, true>(in_sig, out_sig, len, st, parent_e);
                        else
                            dispatch_huber_taps_avx2<true, 4, false, false>(in_sig, out_sig, len, st, parent_e);
                    }
                } else {
                    if (is_cross) {
                        if (fast_shift)
                            dispatch_huber_taps_avx2<true, 8, true, true>(in_sig, out_sig, len, st, parent_e);
                        else
                            dispatch_huber_taps_avx2<true, 8, true, false>(in_sig, out_sig, len, st, parent_e);
                    } else {
                        if (fast_shift)
                            dispatch_huber_taps_avx2<true, 8, false, true>(in_sig, out_sig, len, st, parent_e);
                        else
                            dispatch_huber_taps_avx2<true, 8, false, false>(in_sig, out_sig, len, st, parent_e);
                    }
                }
            } else {
                if (B == 4) {
                    if (is_cross) {
                        if (fast_shift)
                            dispatch_huber_taps_avx2<false, 4, true, true>(in_sig, out_sig, len, st, parent_e);
                        else
                            dispatch_huber_taps_avx2<false, 4, true, false>(in_sig, out_sig, len, st, parent_e);
                    } else {
                        if (fast_shift)
                            dispatch_huber_taps_avx2<false, 4, false, true>(in_sig, out_sig, len, st, parent_e);
                        else
                            dispatch_huber_taps_avx2<false, 4, false, false>(in_sig, out_sig, len, st, parent_e);
                    }
                } else {
                    if (is_cross) {
                        if (fast_shift)
                            dispatch_huber_taps_avx2<false, 8, true, true>(in_sig, out_sig, len, st, parent_e);
                        else
                            dispatch_huber_taps_avx2<false, 8, true, false>(in_sig, out_sig, len, st, parent_e);
                    } else {
                        if (fast_shift)
                            dispatch_huber_taps_avx2<false, 8, false, true>(in_sig, out_sig, len, st, parent_e);
                        else
                            dispatch_huber_taps_avx2<false, 8, false, false>(in_sig, out_sig, len, st, parent_e);
                    }
                }
            }
            return;
        }
#elif TAK_ARM_NEON
        if (!takx::simd::simd_disabled()) {
            int const B = huber_stage_block_size(st);
            bool const is_cross = kHuberIsCross[st.tap_code & 7u];
            bool const fast_shift = (st.shift_s >= 0 && st.shift_s < 15);
            if (B == 1) {
                if (is_encode) {
                    if (fast_shift)
                        run_huber_nlms_neon_16_b1<true, true>(in_sig, out_sig, len, st);
                    else
                        run_huber_nlms_neon_16_b1<true, false>(in_sig, out_sig, len, st);
                } else {
                    if (fast_shift)
                        run_huber_nlms_neon_16_b1<false, true>(in_sig, out_sig, len, st);
                    else
                        run_huber_nlms_neon_16_b1<false, false>(in_sig, out_sig, len, st);
                }
                return;
            }
            if (is_encode) {
                if (B == 4) {
                    if (is_cross) {
                        if (fast_shift)
                            dispatch_huber_taps_neon<true, 4, true, true>(in_sig, out_sig, len, st, parent_e);
                        else
                            dispatch_huber_taps_neon<true, 4, true, false>(in_sig, out_sig, len, st, parent_e);
                    } else {
                        if (fast_shift)
                            dispatch_huber_taps_neon<true, 4, false, true>(in_sig, out_sig, len, st, parent_e);
                        else
                            dispatch_huber_taps_neon<true, 4, false, false>(in_sig, out_sig, len, st, parent_e);
                    }
                } else {
                    if (is_cross) {
                        if (fast_shift)
                            dispatch_huber_taps_neon<true, 8, true, true>(in_sig, out_sig, len, st, parent_e);
                        else
                            dispatch_huber_taps_neon<true, 8, true, false>(in_sig, out_sig, len, st, parent_e);
                    } else {
                        if (fast_shift)
                            dispatch_huber_taps_neon<true, 8, false, true>(in_sig, out_sig, len, st, parent_e);
                        else
                            dispatch_huber_taps_neon<true, 8, false, false>(in_sig, out_sig, len, st, parent_e);
                    }
                }
            } else {
                if (B == 4) {
                    if (is_cross) {
                        if (fast_shift)
                            dispatch_huber_taps_neon<false, 4, true, true>(in_sig, out_sig, len, st, parent_e);
                        else
                            dispatch_huber_taps_neon<false, 4, true, false>(in_sig, out_sig, len, st, parent_e);
                    } else {
                        if (fast_shift)
                            dispatch_huber_taps_neon<false, 4, false, true>(in_sig, out_sig, len, st, parent_e);
                        else
                            dispatch_huber_taps_neon<false, 4, false, false>(in_sig, out_sig, len, st, parent_e);
                    }
                } else {
                    if (is_cross) {
                        if (fast_shift)
                            dispatch_huber_taps_neon<false, 8, true, true>(in_sig, out_sig, len, st, parent_e);
                        else
                            dispatch_huber_taps_neon<false, 8, true, false>(in_sig, out_sig, len, st, parent_e);
                    } else {
                        if (fast_shift)
                            dispatch_huber_taps_neon<false, 8, false, true>(in_sig, out_sig, len, st, parent_e);
                        else
                            dispatch_huber_taps_neon<false, 8, false, false>(in_sig, out_sig, len, st, parent_e);
                    }
                }
            }
            return;
        }
#endif
        run_huber_nlms_scalar(is_encode, in_sig, out_sig, len, st, parent_e);
    }

    namespace {
#if TAK_X86_SIMD
#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void prepare_huber_nlms_reg_pos_avx2(const int64_t *__restrict src_sig, int len, int shift_s,
                                             int16_t *__restrict dst) noexcept {
            __m256i const vsign = _mm256_set1_epi64x(std::numeric_limits<int64_t>::min());
            __m256i const vsign_sh = _mm256_set1_epi64x((shift_s > 0) ? (1LL << (63 - shift_s)) : 0LL);
            __m256i const v_lo = _mm256_set1_epi64x(-16383LL);
            __m256i const v_hi = _mm256_set1_epi64x(16383LL);
            int i = 0;
            for (; i + 7 < len; i += 8) {
                __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src_sig + i));
                __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src_sig + i + 4));
                if (shift_s > 0) {
                    v0 = _mm256_sub_epi64(_mm256_srli_epi64(_mm256_xor_si256(v0, vsign), shift_s), vsign_sh);
                    v1 = _mm256_sub_epi64(_mm256_srli_epi64(_mm256_xor_si256(v1, vsign), shift_s), vsign_sh);
                }
                v0 = _mm256_blendv_epi8(v0, v_lo, _mm256_cmpgt_epi64(v_lo, v0));
                v0 = _mm256_blendv_epi8(v0, v_hi, _mm256_cmpgt_epi64(v0, v_hi));
                v1 = _mm256_blendv_epi8(v1, v_lo, _mm256_cmpgt_epi64(v_lo, v1));
                v1 = _mm256_blendv_epi8(v1, v_hi, _mm256_cmpgt_epi64(v1, v_hi));
                __m256i const s0 = _mm256_shuffle_epi32(v0, 0x08);
                __m128i const p0 = _mm_unpacklo_epi64(_mm256_castsi256_si128(s0), _mm256_extracti128_si256(s0, 1));
                __m256i const s1 = _mm256_shuffle_epi32(v1, 0x08);
                __m128i const p1 = _mm_unpacklo_epi64(_mm256_castsi256_si128(s1), _mm256_extracti128_si256(s1, 1));
                _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i), _mm_packs_epi32(p0, p1));
            }
            for (; i < len; ++i) {
                dst[i] = scale_reg16_bi(src_sig[i], shift_s);
            }
        }
#endif
    } // namespace

    void prepare_huber_nlms_reg(const int64_t *src_sig, int len, int T, bool is_cross, int shift_s,
                                std::vector<int16_t> &reg_out, uint64_t &init_E_out) {
        size_t const need = static_cast<size_t>(len) + static_cast<size_t>(T) + size_t{16};
        if (reg_out.size() < need) reg_out.resize(need);
        int const offset = is_cross ? (T / 2) : T;
        size_t const off_u = static_cast<size_t>(offset);
        size_t const len_u = static_cast<size_t>(std::max(0, len));
        std::memset(reg_out.data(), 0, off_u * sizeof(int16_t));
        std::memset(reg_out.data() + off_u + len_u, 0, (need - off_u - len_u) * sizeof(int16_t));
#if TAK_X86_SIMD
        if (shift_s >= 0 && len > 0 && takx::simd::cpu_supports_avx2()) {
            prepare_huber_nlms_reg_pos_avx2(src_sig, len, shift_s, reg_out.data() + off_u);
        } else
#endif
        {
            for (int idx = 0; idx < len; ++idx) {
                reg_out[off_u + static_cast<size_t>(idx)] = scale_reg16_bi(src_sig[idx], shift_s);
            }
        }
        uint64_t init_E = 0ULL;
        if (is_cross) {
            for (int j = 0; j < T; ++j) {
                int64_t const xv = reg_out[static_cast<size_t>(j)];
                init_E += static_cast<uint64_t>(xv * xv);
            }
        }
        init_E_out = init_E;
    }

    namespace {
        void run_huber_nlms_encode_range_scalar(const int64_t *in_sig, const int16_t *reg, int64_t *out_sig,
                                                int start_i, int end_i, int total_len, const HuberNlmsStage &st,
                                                HuberNlmsState &state) {
            int const T = kHuberTaps[st.tap_code & 7u];
            int const B = huber_stage_block_size(st);
            int64_t const mu_q10 = kHuberMu[st.mu_code & 7u];
            int const shift_s = static_cast<int>(st.shift_s);
            uint64_t const reg_eps = 16ULL << (st.init_reg_code & 0x0Fu);
            int const huber_q2 = (st.huber_code == 0u) ? 0 : (6 + 2 * static_cast<int>(st.huber_code - 1u));

            int16_t *w = state.w;
            uint64_t E = state.E;
            uint64_t err_ema = state.err_ema;

            int i = start_i;
            for (; i < end_i; i += B) {
                int const cnt = std::min(B, end_i - i);
                if (cnt < B && end_i == total_len) break;

                uint64_t const E_blk = (E >> 6) + reg_eps;
                int const bw = static_cast<int>(std::bit_width(E_blk));
                int64_t const inv_mul =
                    mu_q10 * static_cast<int64_t>(kRecipQ15[static_cast<size_t>((E_blk >> (bw - 5)) & 15ULL)]);
                int64_t const thresh =
                    (huber_q2 > 0)
                        ? std::max<int64_t>(4LL, static_cast<int64_t>((err_ema * static_cast<uint64_t>(huber_q2)) >> 6))
                        : 65535LL;

                int32_t g_blk[8]{};
                bool any_nz = false;
                uint64_t abs_sum = 0ULL;

                for (int k = 0; k < cnt; ++k) {
                    const int16_t *rk = reg + (i + k);
                    int64_t dot = 0;
                    for (int j = 0; j < T; ++j) {
                        dot += static_cast<int64_t>(w[j]) * static_cast<int64_t>(rk[j]);
                    }
                    int64_t const pred = scale_pred_q15_bi(dot, shift_s);
                    int64_t const r_val = in_sig[i + k] - pred;
                    out_sig[i + k] = r_val;

                    int64_t const r_s = scale_err_bi(r_val, shift_s);
                    abs_sum += static_cast<uint64_t>(r_s < 0 ? -r_s : r_s);
                    int64_t const r_clip = (huber_q2 > 0) ? std::clamp(r_s, -thresh, thresh) : r_s;
                    int16_t const gk =
                        (r_clip == 0)
                            ? int16_t{0}
                            : static_cast<int16_t>(std::clamp<int64_t>((r_clip * inv_mul) >> bw, -4096LL, 4096LL));
                    g_blk[k] = static_cast<int32_t>(gk);
                    if (gk != 0) any_nz = true;

                    int64_t const x_out = reg[i + k];
                    int64_t const x_in = reg[i + T + k];
                    E = E + static_cast<uint64_t>(x_in * x_in) - static_cast<uint64_t>(x_out * x_out);
                }

                if (huber_q2 > 0 && cnt == B) {
                    if (B == 8)
                        err_ema = ((err_ema * 3ULL) + (abs_sum << 1) + 2ULL) >> 2;
                    else if (B == 4)
                        err_ema = ((err_ema * 7ULL) + (abs_sum << 2) + 4ULL) >> 3;
                    else
                        err_ema = ((err_ema * 31ULL) + (abs_sum << 4) + 16ULL) >> 5;
                }

                if (st.leak || any_nz) {
                    for (int j = 0; j < T; ++j) {
                        int32_t wj = static_cast<int32_t>(w[j]);
                        if (st.leak) wj -= (wj >> 10);
                        int32_t dw_sum = 0;
                        for (int k = 0; k < cnt; ++k) {
                            if (g_blk[k] != 0) {
                                dw_sum += (static_cast<int32_t>(reg[i + k + j]) * g_blk[k] + 16384) >> 15;
                            }
                        }
                        w[j] = static_cast<int16_t>(std::clamp<int32_t>(wj + dw_sum, -16384, 16384));
                    }
                }
            }

            if (i < end_i) {
                int const cnt = end_i - i;
                for (int k = 0; k < cnt; ++k) {
                    const int16_t *rk = reg + (i + k);
                    int64_t dot = 0;
                    for (int j = 0; j < T; ++j) dot += static_cast<int64_t>(w[j]) * static_cast<int64_t>(rk[j]);
                    int64_t const pred = scale_pred_q15_bi(dot, shift_s);
                    out_sig[i + k] = in_sig[i + k] - pred;
                }
                i = end_i;
            }

            state.E = E;
            state.err_ema = err_ema;
            state.pos = end_i;
        }

#if TAK_X86_SIMD
#if defined(__GNUC__) || defined(__clang__)
#define TAKX_NLMS_AVX2_INLINE inline __attribute__((always_inline, target("avx2")))
#elif defined(_MSC_VER)
#define TAKX_NLMS_AVX2_INLINE __forceinline
#else
#define TAKX_NLMS_AVX2_INLINE inline
#endif

        TAKX_NLMS_AVX2_INLINE int32_t huber_max_abs_16_avx2(__m256i v) noexcept {
            __m256i const ab = _mm256_abs_epi16(v);
            __m128i m8 = _mm_max_epi16(_mm256_castsi256_si128(ab), _mm256_extracti128_si256(ab, 1));
            m8 = _mm_max_epi16(m8, _mm_srli_si128(m8, 8));
            m8 = _mm_max_epi16(m8, _mm_srli_si128(m8, 4));
            m8 = _mm_max_epi16(m8, _mm_srli_si128(m8, 2));
            return static_cast<int32_t>(_mm_extract_epi16(m8, 0));
        }

        TAKX_NLMS_AVX2_INLINE int32_t huber_max_abs_reg_avx2(const int16_t *p, int n) noexcept {
            __m256i vmax = _mm256_setzero_si256();
            int i = 0;
            for (; i + 15 < n; i += 16) {
                vmax = _mm256_max_epi16(vmax,
                                        _mm256_abs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i))));
            }
            int32_t m = huber_max_abs_16_avx2(vmax);
            for (; i < n; ++i) {
                int32_t const v = static_cast<int32_t>(p[i]);
                int32_t const av = (v < 0) ? -v : v;
                if (av > m) m = av;
            }
            return m;
        }

        TAKX_NLMS_AVX2_INLINE __m256i huber_clamp_i64_avx2(__m256i v, __m256i lo, __m256i hi) noexcept {
            v = _mm256_blendv_epi8(v, lo, _mm256_cmpgt_epi64(lo, v));
            return _mm256_blendv_epi8(v, hi, _mm256_cmpgt_epi64(v, hi));
        }

        TAKX_NLMS_AVX2_INLINE __m256i huber_srai_i64_avx2(__m256i v, int sh, __m256i vsign, __m256i vsign_sh) noexcept {
            return (sh > 0) ? _mm256_sub_epi64(_mm256_srli_epi64(_mm256_xor_si256(v, vsign), sh), vsign_sh) : v;
        }

        TAKX_NLMS_AVX2_INLINE __m256i huber_hadd_i32_4_vec_avx2(__m256i a0, __m256i a1, __m256i a2,
                                                                __m256i a3) noexcept {
            __m128i const s0 = _mm_add_epi32(_mm256_castsi256_si128(a0), _mm256_extracti128_si256(a0, 1));
            __m128i const s1 = _mm_add_epi32(_mm256_castsi256_si128(a1), _mm256_extracti128_si256(a1, 1));
            __m128i const s2 = _mm_add_epi32(_mm256_castsi256_si128(a2), _mm256_extracti128_si256(a2, 1));
            __m128i const s3 = _mm_add_epi32(_mm256_castsi256_si128(a3), _mm256_extracti128_si256(a3, 1));
            return _mm256_cvtepi32_epi64(_mm_hadd_epi32(_mm_hadd_epi32(s0, s1), _mm_hadd_epi32(s2, s3)));
        }

        TAKX_NLMS_AVX2_INLINE __m256i huber_extract_u64_pair_vec_avx2(__m256i u01, __m256i u23) noexcept {
            __m128i const r01 = _mm_add_epi64(_mm256_castsi256_si128(u01), _mm256_extracti128_si256(u01, 1));
            __m128i const r23 = _mm_add_epi64(_mm256_castsi256_si128(u23), _mm256_extracti128_si256(u23, 1));
            return _mm256_inserti128_si256(_mm256_castsi128_si256(r01), r23, 1);
        }

        TAKX_NLMS_AVX2_INLINE void huber_step_b8_fast_avx2(const int64_t *__restrict in_p, int64_t *__restrict out_p,
                                                           __m256i p03, __m256i p47, int shift_s, int fast_rsh,
                                                           int64_t fast_rbias, int64_t thresh, int64_t inv_mul, int bw,
                                                           uint64_t &abs_sum_out, int16_t *__restrict g_blk,
                                                           int &any_nz_out) noexcept {
            __m256i const vsign = _mm256_set1_epi64x(std::numeric_limits<int64_t>::min());
            __m256i const v_zero = _mm256_setzero_si256();
            __m256i const vbias = _mm256_set1_epi64x(fast_rbias);
            __m256i const vsign_pred = _mm256_set1_epi64x(1LL << (63 - fast_rsh));
            __m256i const vsign_err = _mm256_set1_epi64x((shift_s > 0) ? (1LL << (63 - shift_s)) : 0LL);
            __m256i const vsign_bw = _mm256_set1_epi64x(1LL << (63 - bw));
            __m256i const v_lo = _mm256_set1_epi64x(-65535LL);
            __m256i const v_hi = _mm256_set1_epi64x(65535LL);
            __m256i const v_tlo = _mm256_set1_epi64x(-thresh);
            __m256i const v_thi = _mm256_set1_epi64x(thresh);
            __m256i const v_glo = _mm256_set1_epi64x(-4096LL);
            __m256i const v_ghi = _mm256_set1_epi64x(4096LL);
            __m256i const v_inv = _mm256_set1_epi64x(inv_mul);

            __m256i const pred03 = huber_srai_i64_avx2(_mm256_add_epi64(p03, vbias), fast_rsh, vsign, vsign_pred);
            __m256i const pred47 = huber_srai_i64_avx2(_mm256_add_epi64(p47, vbias), fast_rsh, vsign, vsign_pred);
            __m256i const vr03 = _mm256_sub_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(in_p)), pred03);
            __m256i const vr47 =
                _mm256_sub_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(in_p + 4)), pred47);
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(out_p), vr03);
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(out_p + 4), vr47);

            __m256i const rs03 = huber_clamp_i64_avx2(huber_srai_i64_avx2(vr03, shift_s, vsign, vsign_err), v_lo, v_hi);
            __m256i const rs47 = huber_clamp_i64_avx2(huber_srai_i64_avx2(vr47, shift_s, vsign, vsign_err), v_lo, v_hi);
            __m256i const m03 = _mm256_cmpgt_epi64(v_zero, rs03);
            __m256i const m47 = _mm256_cmpgt_epi64(v_zero, rs47);
            __m256i const ab_sum4 = _mm256_add_epi64(_mm256_sub_epi64(_mm256_xor_si256(rs03, m03), m03),
                                                     _mm256_sub_epi64(_mm256_xor_si256(rs47, m47), m47));
            __m128i const ab2 = _mm_add_epi64(_mm256_castsi256_si128(ab_sum4), _mm256_extracti128_si256(ab_sum4, 1));
            __m128i const ab1 = _mm_add_epi64(ab2, _mm_srli_si128(ab2, 8));
            abs_sum_out = static_cast<uint64_t>(extract_lo_i64_avx2(ab1));

            __m256i const rc03 = huber_clamp_i64_avx2(rs03, v_tlo, v_thi);
            __m256i const rc47 = huber_clamp_i64_avx2(rs47, v_tlo, v_thi);
            __m256i const g03 = huber_clamp_i64_avx2(
                huber_srai_i64_avx2(_mm256_mul_epi32(rc03, v_inv), bw, vsign, vsign_bw), v_glo, v_ghi);
            __m256i const g47 = huber_clamp_i64_avx2(
                huber_srai_i64_avx2(_mm256_mul_epi32(rc47, v_inv), bw, vsign, vsign_bw), v_glo, v_ghi);
            any_nz_out = (_mm256_testz_si256(_mm256_or_si256(g03, g47), _mm256_or_si256(g03, g47)) == 0) ? 1 : 0;
            __m256i const g03_sh = _mm256_shuffle_epi32(g03, 0x08);
            __m128i const g03_32 =
                _mm_unpacklo_epi64(_mm256_castsi256_si128(g03_sh), _mm256_extracti128_si256(g03_sh, 1));
            __m256i const g47_sh = _mm256_shuffle_epi32(g47, 0x08);
            __m128i const g47_32 =
                _mm_unpacklo_epi64(_mm256_castsi256_si128(g47_sh), _mm256_extracti128_si256(g47_sh, 1));
            _mm_storeu_si128(reinterpret_cast<__m128i *>(g_blk), _mm_packs_epi32(g03_32, g47_32));
        }

        TAKX_NLMS_AVX2_INLINE void huber_step_b4_fast_avx2(const int64_t *__restrict in_p, int64_t *__restrict out_p,
                                                           __m256i p03, int shift_s, int fast_rsh, int64_t fast_rbias,
                                                           int64_t thresh, int64_t inv_mul, int bw,
                                                           uint64_t &abs_sum_out, int16_t *__restrict g_blk,
                                                           int &any_nz_out) noexcept {
            __m256i const vsign = _mm256_set1_epi64x(std::numeric_limits<int64_t>::min());
            __m256i const v_zero = _mm256_setzero_si256();
            __m256i const vbias = _mm256_set1_epi64x(fast_rbias);
            __m256i const vsign_pred = _mm256_set1_epi64x(1LL << (63 - fast_rsh));
            __m256i const vsign_err = _mm256_set1_epi64x((shift_s > 0) ? (1LL << (63 - shift_s)) : 0LL);
            __m256i const vsign_bw = _mm256_set1_epi64x(1LL << (63 - bw));
            __m256i const v_lo = _mm256_set1_epi64x(-65535LL);
            __m256i const v_hi = _mm256_set1_epi64x(65535LL);
            __m256i const v_tlo = _mm256_set1_epi64x(-thresh);
            __m256i const v_thi = _mm256_set1_epi64x(thresh);
            __m256i const v_glo = _mm256_set1_epi64x(-4096LL);
            __m256i const v_ghi = _mm256_set1_epi64x(4096LL);
            __m256i const v_inv = _mm256_set1_epi64x(inv_mul);

            __m256i const pred03 = huber_srai_i64_avx2(_mm256_add_epi64(p03, vbias), fast_rsh, vsign, vsign_pred);
            __m256i const vr03 = _mm256_sub_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(in_p)), pred03);
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(out_p), vr03);

            __m256i const rs03 = huber_clamp_i64_avx2(huber_srai_i64_avx2(vr03, shift_s, vsign, vsign_err), v_lo, v_hi);
            __m256i const m03 = _mm256_cmpgt_epi64(v_zero, rs03);
            __m256i const ab_sum4 = _mm256_sub_epi64(_mm256_xor_si256(rs03, m03), m03);
            __m128i const ab2 = _mm_add_epi64(_mm256_castsi256_si128(ab_sum4), _mm256_extracti128_si256(ab_sum4, 1));
            __m128i const ab1 = _mm_add_epi64(ab2, _mm_srli_si128(ab2, 8));
            abs_sum_out = static_cast<uint64_t>(extract_lo_i64_avx2(ab1));

            __m256i const rc03 = huber_clamp_i64_avx2(rs03, v_tlo, v_thi);
            __m256i const g03 = huber_clamp_i64_avx2(
                huber_srai_i64_avx2(_mm256_mul_epi32(rc03, v_inv), bw, vsign, vsign_bw), v_glo, v_ghi);
            any_nz_out = (_mm256_testz_si256(g03, g03) == 0) ? 1 : 0;
            __m256i const g03_sh = _mm256_shuffle_epi32(g03, 0x08);
            __m128i const g03_32 =
                _mm_unpacklo_epi64(_mm256_castsi256_si128(g03_sh), _mm256_extracti128_si256(g03_sh, 1));
            _mm_storel_epi64(reinterpret_cast<__m128i *>(g_blk), _mm_packs_epi32(g03_32, g03_32));
        }

        template <bool FastShift, bool HasHuber, bool Leak>
#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void run_huber_nlms_encode_range_avx2_16_b1_core(const int64_t *in_sig, const int16_t *reg, int64_t *out_sig,
                                                         int start_i, int end_i, const HuberNlmsStage &st,
                                                         HuberNlmsState &state) {
            int64_t const mu_q10 = kHuberMu[st.mu_code & 7u];
            int const shift_s = static_cast<int>(st.shift_s);
            uint64_t const reg_eps = 16ULL << (st.init_reg_code & 0x0Fu);
            int const huber_q2 = HasHuber ? (6 + 2 * static_cast<int>(st.huber_code - 1u)) : 0;
            int const fast_rsh = FastShift ? (15 - shift_s) : 15;
            int64_t const fast_rbias = 1LL << (fast_rsh - 1);

            __m256i vw = _mm256_load_si256(reinterpret_cast<const __m256i *>(state.w));
            __m256i const vmin_w = _mm256_set1_epi16(-16384);
            __m256i const vmax_w = _mm256_set1_epi16(16384);
            uint64_t E = state.E;
            uint64_t err_ema = state.err_ema;

            int32_t const max_reg = huber_max_abs_reg_avx2(reg + start_i, (end_i - start_i) + 16);
            int32_t const fast_i32_max_w =
                (max_reg > 0) ? std::min<int32_t>(16384, static_cast<int32_t>(2147483647LL / (16LL * max_reg))) : 16384;
            if (fast_i32_max_w >= 16384) {
                for (int i = start_i; i < end_i; ++i) {
                    uint64_t const E_blk = (E >> 6) + reg_eps;
                    int const bw = static_cast<int>(std::bit_width(E_blk));
                    int64_t const inv_mul =
                        mu_q10 * static_cast<int64_t>(kRecipQ15[static_cast<size_t>((E_blk >> (bw - 5)) & 15ULL)]);
                    int64_t const thresh =
                        HasHuber ? std::max<int64_t>(
                                       4LL, static_cast<int64_t>((err_ema * static_cast<uint64_t>(huber_q2)) >> 6))
                                 : 65535LL;

                    __m256i const vx = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(reg + i));
                    __m256i const prod = _mm256_madd_epi16(vw, vx);
                    __m128i const s4 = _mm_add_epi32(_mm256_castsi256_si128(prod), _mm256_extracti128_si256(prod, 1));
                    __m128i const s2 = _mm_add_epi32(s4, _mm_shuffle_epi32(s4, 0xEE));
                    __m128i const s1 = _mm_add_epi32(s2, _mm_shuffle_epi32(s2, 0x55));
                    int64_t const dot = static_cast<int64_t>(_mm_cvtsi128_si32(s1));

                    int64_t const pred = FastShift ? ((dot + fast_rbias) >> fast_rsh) : scale_pred_q15_bi(dot, shift_s);
                    int64_t const r_val = in_sig[i] - pred;
                    out_sig[i] = r_val;

                    int64_t const r_s = FastShift ? std::clamp<int64_t>(r_val >> shift_s, -65535LL, 65535LL)
                                                  : scale_err_bi(r_val, shift_s);
                    int64_t r_clip = r_s;
                    if constexpr (HasHuber) {
                        r_clip = std::clamp(r_s, -thresh, thresh);
                        uint64_t const abs_rs = static_cast<uint64_t>(r_s < 0 ? -r_s : r_s);
                        err_ema = ((err_ema * 31ULL) + (abs_rs << 4) + 16ULL) >> 5;
                    }
                    int16_t const gk =
                        static_cast<int16_t>(std::clamp<int64_t>((r_clip * inv_mul) >> bw, -4096LL, 4096LL));

                    int64_t const x_out = reg[i];
                    int64_t const x_in = reg[i + 16];
                    E = E + static_cast<uint64_t>(x_in * x_in) - static_cast<uint64_t>(x_out * x_out);

                    if constexpr (Leak) {
                        vw = _mm256_sub_epi16(vw, _mm256_srai_epi16(vw, 10));
                    }
                    if (gk != 0) {
                        __m256i const dw = _mm256_mulhrs_epi16(vx, _mm256_set1_epi16(gk));
                        vw = _mm256_min_epi16(_mm256_max_epi16(_mm256_adds_epi16(vw, dw), vmin_w), vmax_w);
                    }
                }
            } else {
                int32_t w_bound = huber_max_abs_16_avx2(vw);
                int rescan_cooldown = (w_bound > fast_i32_max_w) ? 64 : 0;

                for (int i = start_i; i < end_i; ++i) {
                    uint64_t const E_blk = (E >> 6) + reg_eps;
                    int const bw = static_cast<int>(std::bit_width(E_blk));
                    int64_t const inv_mul =
                        mu_q10 * static_cast<int64_t>(kRecipQ15[static_cast<size_t>((E_blk >> (bw - 5)) & 15ULL)]);
                    int64_t const thresh =
                        HasHuber ? std::max<int64_t>(
                                       4LL, static_cast<int64_t>((err_ema * static_cast<uint64_t>(huber_q2)) >> 6))
                                 : 65535LL;

                    __m256i const vx = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(reg + i));
                    __m256i const prod = _mm256_madd_epi16(vw, vx);
                    int64_t dot = 0;
                    if (w_bound <= fast_i32_max_w) {
                        __m128i const s4 =
                            _mm_add_epi32(_mm256_castsi256_si128(prod), _mm256_extracti128_si256(prod, 1));
                        __m128i const s2 = _mm_add_epi32(s4, _mm_shuffle_epi32(s4, 0xEE));
                        __m128i const s1 = _mm_add_epi32(s2, _mm_shuffle_epi32(s2, 0x55));
                        dot = static_cast<int64_t>(_mm_cvtsi128_si32(s1));
                    } else {
                        dot = hsum_madd_i64_avx2(prod);
                    }

                    int64_t const pred = FastShift ? ((dot + fast_rbias) >> fast_rsh) : scale_pred_q15_bi(dot, shift_s);
                    int64_t const r_val = in_sig[i] - pred;
                    out_sig[i] = r_val;

                    int64_t const r_s = FastShift ? std::clamp<int64_t>(r_val >> shift_s, -65535LL, 65535LL)
                                                  : scale_err_bi(r_val, shift_s);
                    int64_t r_clip = r_s;
                    if constexpr (HasHuber) {
                        r_clip = std::clamp(r_s, -thresh, thresh);
                        uint64_t const abs_rs = static_cast<uint64_t>(r_s < 0 ? -r_s : r_s);
                        err_ema = ((err_ema * 31ULL) + (abs_rs << 4) + 16ULL) >> 5;
                    }
                    int16_t const gk =
                        static_cast<int16_t>(std::clamp<int64_t>((r_clip * inv_mul) >> bw, -4096LL, 4096LL));

                    int64_t const x_out = reg[i];
                    int64_t const x_in = reg[i + 16];
                    E = E + static_cast<uint64_t>(x_in * x_in) - static_cast<uint64_t>(x_out * x_out);

                    if constexpr (Leak) {
                        vw = _mm256_sub_epi16(vw, _mm256_srai_epi16(vw, 10));
                    }
                    if (gk != 0) {
                        __m256i const dw = _mm256_mulhrs_epi16(vx, _mm256_set1_epi16(gk));
                        vw = _mm256_min_epi16(_mm256_max_epi16(_mm256_adds_epi16(vw, dw), vmin_w), vmax_w);
                        int32_t const ag = (gk < 0) ? -gk : gk;
                        w_bound = std::min<int32_t>(16384, w_bound + ((ag + 1) >> 1) + 1);
                        if (rescan_cooldown > 0) --rescan_cooldown;
                        if (w_bound > fast_i32_max_w && rescan_cooldown == 0) {
                            w_bound = huber_max_abs_16_avx2(vw);
                            if (w_bound > fast_i32_max_w) rescan_cooldown = 64;
                        }
                    }
                }
            }

            _mm256_store_si256(reinterpret_cast<__m256i *>(state.w), vw);
            state.E = E;
            state.err_ema = err_ema;
            state.pos = end_i;
        }

        template <bool FastShift>
        void run_huber_nlms_encode_range_avx2_16_b1(const int64_t *in_sig, const int16_t *reg, int64_t *out_sig,
                                                    int start_i, int end_i, const HuberNlmsStage &st,
                                                    HuberNlmsState &state) {
            bool const has_huber = (st.huber_code != 0u);
            if (has_huber) {
                if (st.leak)
                    run_huber_nlms_encode_range_avx2_16_b1_core<FastShift, true, true>(in_sig, reg, out_sig, start_i,
                                                                                       end_i, st, state);
                else
                    run_huber_nlms_encode_range_avx2_16_b1_core<FastShift, true, false>(in_sig, reg, out_sig, start_i,
                                                                                        end_i, st, state);
            } else {
                if (st.leak)
                    run_huber_nlms_encode_range_avx2_16_b1_core<FastShift, false, true>(in_sig, reg, out_sig, start_i,
                                                                                        end_i, st, state);
                else
                    run_huber_nlms_encode_range_avx2_16_b1_core<FastShift, false, false>(in_sig, reg, out_sig, start_i,
                                                                                         end_i, st, state);
            }
        }

        TAKX_NLMS_AVX2_INLINE void huber_accum_u64_pair_avx2(__m256i x0, __m256i x1, __m256i x2, __m256i x3,
                                                             __m256i &u01, __m256i &u23) noexcept {
            __m256i const s0 = _mm256_srai_epi32(x0, 31);
            __m256i const s1 = _mm256_srai_epi32(x1, 31);
            __m256i const s2 = _mm256_srai_epi32(x2, 31);
            __m256i const s3 = _mm256_srai_epi32(x3, 31);
            __m256i const p0 = _mm256_add_epi64(_mm256_unpacklo_epi32(x0, s0), _mm256_unpackhi_epi32(x0, s0));
            __m256i const p1 = _mm256_add_epi64(_mm256_unpacklo_epi32(x1, s1), _mm256_unpackhi_epi32(x1, s1));
            __m256i const p2 = _mm256_add_epi64(_mm256_unpacklo_epi32(x2, s2), _mm256_unpackhi_epi32(x2, s2));
            __m256i const p3 = _mm256_add_epi64(_mm256_unpacklo_epi32(x3, s3), _mm256_unpackhi_epi32(x3, s3));
            u01 = _mm256_add_epi64(u01, _mm256_add_epi64(_mm256_unpacklo_epi64(p0, p1), _mm256_unpackhi_epi64(p0, p1)));
            u23 = _mm256_add_epi64(u23, _mm256_add_epi64(_mm256_unpacklo_epi64(p2, p3), _mm256_unpackhi_epi64(p2, p3)));
        }

        // Exact per-lane abs-weight pair sum (8 lanes of int32):
        // Each lane l in [0..7] accumulates sum_{j: j%16 in {2l, 2l+1}} |w[j]| over all 16-tap vectors.
        // Because _mm256_madd_epi16(r, w) sums (r[2l]*w[2l] + r[2l+1]*w[2l+1]) into lane l,
        // |a_l(final)| <= max_reg * sum_{vec} (|w[2l]| + |w[2l+1]|).
        // Checking max_lane <= 2147483647 / max_reg guarantees NO int32 overflow in a_l during a single-pass dot;
        // checking total_sum <= 2147483647 / max_reg guarantees NO int32 overflow during horizontal sum either.
        TAKX_NLMS_AVX2_INLINE void huber_lane_sum_stats_avx2(__m256i vlane_sum, int32_t &max_lane_out,
                                                             int64_t &total_sum_out) noexcept {
            __m128i const lo = _mm256_castsi256_si128(vlane_sum);
            __m128i const hi = _mm256_extracti128_si256(vlane_sum, 1);
            __m128i m4 = _mm_max_epi32(lo, hi);
            m4 = _mm_max_epi32(m4, _mm_shuffle_epi32(m4, 0xEE));
            m4 = _mm_max_epi32(m4, _mm_shuffle_epi32(m4, 0x55));
            max_lane_out = _mm_cvtsi128_si32(m4);

            __m128i s4 = _mm_add_epi32(lo, hi);
            s4 = _mm_add_epi32(s4, _mm_shuffle_epi32(s4, 0xEE));
            s4 = _mm_add_epi32(s4, _mm_shuffle_epi32(s4, 0x55));
            total_sum_out = static_cast<int64_t>(static_cast<uint32_t>(_mm_cvtsi128_si32(s4)));
        }

        TAKX_NLMS_AVX2_INLINE void huber_scan_w_lane_sums_avx2(const int16_t *w, int T, int32_t &max_lane_out,
                                                               int64_t &total_sum_out) noexcept {
            __m256i const v_ones16 = _mm256_set1_epi16(1);
            __m256i vlane = _mm256_setzero_si256();
            for (int j = 0; j < T; j += 16) {
                __m256i const vw = _mm256_load_si256(reinterpret_cast<const __m256i *>(w + j));
                vlane = _mm256_add_epi32(vlane, _mm256_madd_epi16(_mm256_abs_epi16(vw), v_ones16));
            }
            huber_lane_sum_stats_avx2(vlane, max_lane_out, total_sum_out);
        }

        struct HuberWBoundTracker {
            int32_t max_lane_w = 2147483647;
            int64_t total_sum_w = 2147483647LL;
            int rescan_cooldown = 0;

            TAKX_NLMS_AVX2_INLINE void init(const int16_t *w, int T) noexcept {
                huber_scan_w_lane_sums_avx2(w, T, max_lane_w, total_sum_w);
            }

            inline bool can_single_chunk(int32_t max_safe_sum_w) const noexcept { return max_lane_w <= max_safe_sum_w; }
            inline bool can_fast_i32(int32_t max_safe_sum_w) const noexcept {
                return total_sum_w <= static_cast<int64_t>(max_safe_sum_w);
            }

            TAKX_NLMS_AVX2_INLINE void set_from_vlane(__m256i vlane_sum, int32_t max_safe_sum_w) noexcept {
                huber_lane_sum_stats_avx2(vlane_sum, max_lane_w, total_sum_w);
                rescan_cooldown = (max_lane_w > max_safe_sum_w) ? 64 : 0;
            }
        };

        TAKX_NLMS_AVX2_INLINE void huber_extract_u64_pair_avx2(__m256i u01, __m256i u23, int64_t &q0, int64_t &q1,
                                                               int64_t &q2, int64_t &q3) noexcept {
            __m128i const r01 = _mm_add_epi64(_mm256_castsi256_si128(u01), _mm256_extracti128_si256(u01, 1));
            __m128i const r23 = _mm_add_epi64(_mm256_castsi256_si128(u23), _mm256_extracti128_si256(u23, 1));
#if defined(__x86_64__) || defined(_M_X64)
            q0 = _mm_cvtsi128_si64(r01);
            q1 = _mm_extract_epi64(r01, 1);
            q2 = _mm_cvtsi128_si64(r23);
            q3 = _mm_extract_epi64(r23, 1);
#else
            alignas(16) int64_t a[2], b[2];
            _mm_store_si128(reinterpret_cast<__m128i *>(a), r01);
            _mm_store_si128(reinterpret_cast<__m128i *>(b), r23);
            q0 = a[0];
            q1 = a[1];
            q2 = b[0];
            q3 = b[1];
#endif
        }

        TAKX_NLMS_AVX2_INLINE void huber_hadd_i32_4_avx2(__m256i a0, __m256i a1, __m256i a2, __m256i a3, int64_t &q0,
                                                         int64_t &q1, int64_t &q2, int64_t &q3) noexcept {
            __m128i const s0 = _mm_add_epi32(_mm256_castsi256_si128(a0), _mm256_extracti128_si256(a0, 1));
            __m128i const s1 = _mm_add_epi32(_mm256_castsi256_si128(a1), _mm256_extracti128_si256(a1, 1));
            __m128i const s2 = _mm_add_epi32(_mm256_castsi256_si128(a2), _mm256_extracti128_si256(a2, 1));
            __m128i const s3 = _mm_add_epi32(_mm256_castsi256_si128(a3), _mm256_extracti128_si256(a3, 1));
            __m128i const h = _mm_hadd_epi32(_mm_hadd_epi32(s0, s1), _mm_hadd_epi32(s2, s3));
            alignas(16) int32_t v32[4];
            _mm_store_si128(reinterpret_cast<__m128i *>(v32), h);
            q0 = static_cast<int64_t>(v32[0]);
            q1 = static_cast<int64_t>(v32[1]);
            q2 = static_cast<int64_t>(v32[2]);
            q3 = static_cast<int64_t>(v32[3]);
        }

        template <int T>
        TAKX_NLMS_AVX2_INLINE void huber_compute_dot_b8_avx2(const int16_t *__restrict w, const int16_t *__restrict r0,
                                                             const HuberWBoundTracker &w_tracker,
                                                             int32_t max_safe_sum_w, int64_t &p0, int64_t &p1,
                                                             int64_t &p2, int64_t &p3, int64_t &p4, int64_t &p5,
                                                             int64_t &p6, int64_t &p7) noexcept {
            if (w_tracker.can_single_chunk(max_safe_sum_w)) {
                __m256i a0 = _mm256_setzero_si256(), a1 = _mm256_setzero_si256();
                __m256i a2 = _mm256_setzero_si256(), a3 = _mm256_setzero_si256();
                __m256i a4 = _mm256_setzero_si256(), a5 = _mm256_setzero_si256();
                __m256i a6 = _mm256_setzero_si256(), a7 = _mm256_setzero_si256();
                for (int j = 0; j < T; j += 16) {
                    __m256i const vw = _mm256_load_si256(reinterpret_cast<const __m256i *>(w + j));
                    const int16_t *rj = r0 + j;
                    a0 = _mm256_add_epi32(
                        a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vw));
                    a1 = _mm256_add_epi32(
                        a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vw));
                    a2 = _mm256_add_epi32(
                        a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vw));
                    a3 = _mm256_add_epi32(
                        a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vw));
                    a4 = _mm256_add_epi32(
                        a4, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)), vw));
                    a5 = _mm256_add_epi32(
                        a5, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)), vw));
                    a6 = _mm256_add_epi32(
                        a6, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)), vw));
                    a7 = _mm256_add_epi32(
                        a7, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)), vw));
                }
                if (w_tracker.can_fast_i32(max_safe_sum_w)) {
                    huber_hadd_i32_4_avx2(a0, a1, a2, a3, p0, p1, p2, p3);
                    huber_hadd_i32_4_avx2(a4, a5, a6, a7, p4, p5, p6, p7);
                } else {
                    __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                    __m256i u45 = _mm256_setzero_si256(), u67 = _mm256_setzero_si256();
                    huber_accum_u64_pair_avx2(a0, a1, a2, a3, u01, u23);
                    huber_accum_u64_pair_avx2(a4, a5, a6, a7, u45, u67);
                    huber_extract_u64_pair_avx2(u01, u23, p0, p1, p2, p3);
                    huber_extract_u64_pair_avx2(u45, u67, p4, p5, p6, p7);
                }
            } else {
                __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                __m256i u45 = _mm256_setzero_si256(), u67 = _mm256_setzero_si256();
                for (int c = 0; c < T; c += 64) {
                    constexpr int chunk = (T < 64) ? T : 64;
                    __m256i a0 = _mm256_setzero_si256(), a1 = _mm256_setzero_si256();
                    __m256i a2 = _mm256_setzero_si256(), a3 = _mm256_setzero_si256();
                    __m256i a4 = _mm256_setzero_si256(), a5 = _mm256_setzero_si256();
                    __m256i a6 = _mm256_setzero_si256(), a7 = _mm256_setzero_si256();
                    for (int j = c; j < c + chunk; j += 16) {
                        __m256i const vw = _mm256_load_si256(reinterpret_cast<const __m256i *>(w + j));
                        const int16_t *rj = r0 + j;
                        a0 = _mm256_add_epi32(
                            a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vw));
                        a1 = _mm256_add_epi32(
                            a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vw));
                        a2 = _mm256_add_epi32(
                            a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vw));
                        a3 = _mm256_add_epi32(
                            a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vw));
                        a4 = _mm256_add_epi32(
                            a4, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)), vw));
                        a5 = _mm256_add_epi32(
                            a5, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)), vw));
                        a6 = _mm256_add_epi32(
                            a6, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)), vw));
                        a7 = _mm256_add_epi32(
                            a7, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)), vw));
                    }
                    huber_accum_u64_pair_avx2(a0, a1, a2, a3, u01, u23);
                    huber_accum_u64_pair_avx2(a4, a5, a6, a7, u45, u67);
                }
                huber_extract_u64_pair_avx2(u01, u23, p0, p1, p2, p3);
                huber_extract_u64_pair_avx2(u45, u67, p4, p5, p6, p7);
            }
        }

        template <bool FastShift>
        TAKX_NLMS_AVX2_INLINE void
        huber_step_k_avx2(int64_t sig_v, int64_t pk, int shift_s, int fast_rsh, int64_t fast_rbias, bool pred_rsh_fast,
                          int pred_rsh, int64_t pred_rbias, bool err_neg, int err_lsh, int64_t thresh, int64_t inv_mul,
                          int bw, int64_t &out_v, uint64_t &abs_sum, int16_t &g_out, int &any_nz) noexcept {
            int64_t pred = 0;
            int64_t r_val = 0;
            int64_t r_s = 0;
            if constexpr (FastShift) {
                pred = (pk + fast_rbias) >> fast_rsh;
                r_val = sig_v - pred;
                r_s = std::clamp<int64_t>(r_val >> shift_s, -65535LL, 65535LL);
            } else {
                pred = pred_rsh_fast ? ((pk + pred_rbias) >> pred_rsh) : scale_pred_q15_bi(pk, shift_s);
                r_val = sig_v - pred;
                if (err_neg) {
                    int64_t const rc = std::clamp<int64_t>(r_val, -65535LL, 65535LL);
                    r_s = std::clamp<int64_t>(static_cast<int64_t>(static_cast<uint64_t>(rc) << err_lsh), -65535LL,
                                              65535LL);
                } else {
                    r_s = std::clamp<int64_t>(r_val >> shift_s, -65535LL, 65535LL);
                }
            }
            out_v = r_val;
            abs_sum += static_cast<uint64_t>(r_s < 0 ? -r_s : r_s);
            int64_t const r_clip = std::clamp(r_s, -thresh, thresh);
            int16_t const gk = static_cast<int16_t>(std::clamp<int64_t>((r_clip * inv_mul) >> bw, -4096LL, 4096LL));
            g_out = gk;
            any_nz |= gk;
        }

        template <int B>
        TAKX_NLMS_AVX2_INLINE __m256i huber_compute_dw_avx2(const int16_t *__restrict rj, int nz_cnt,
                                                            const int *__restrict nz_off,
                                                            const __m256i *__restrict nz_vg) noexcept {
            switch (nz_cnt) {
            case 0:
                return _mm256_setzero_si256();
            case 1:
                return _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[0])),
                                           nz_vg[0]);
            case 2:
                return _mm256_add_epi16(
                    _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[0])),
                                        nz_vg[0]),
                    _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[1])),
                                        nz_vg[1]));
            case 3:
                return _mm256_add_epi16(
                    _mm256_add_epi16(
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[0])),
                                            nz_vg[0]),
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[1])),
                                            nz_vg[1])),
                    _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[2])),
                                        nz_vg[2]));
            case 4:
                return _mm256_add_epi16(
                    _mm256_add_epi16(
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[0])),
                                            nz_vg[0]),
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[1])),
                                            nz_vg[1])),
                    _mm256_add_epi16(
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[2])),
                                            nz_vg[2]),
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[3])),
                                            nz_vg[3])));
            default:
                if constexpr (B == 8) {
                    switch (nz_cnt) {
                    case 5: {
                        __m256i const d01 = _mm256_add_epi16(
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[0])),
                                                nz_vg[0]),
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[1])),
                                                nz_vg[1]));
                        __m256i const d23 = _mm256_add_epi16(
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[2])),
                                                nz_vg[2]),
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[3])),
                                                nz_vg[3]));
                        return _mm256_add_epi16(
                            _mm256_add_epi16(d01, d23),
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[4])),
                                                nz_vg[4]));
                    }
                    case 6: {
                        __m256i const d01 = _mm256_add_epi16(
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[0])),
                                                nz_vg[0]),
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[1])),
                                                nz_vg[1]));
                        __m256i const d23 = _mm256_add_epi16(
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[2])),
                                                nz_vg[2]),
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[3])),
                                                nz_vg[3]));
                        __m256i const d45 = _mm256_add_epi16(
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[4])),
                                                nz_vg[4]),
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[5])),
                                                nz_vg[5]));
                        return _mm256_add_epi16(_mm256_add_epi16(d01, d23), d45);
                    }
                    case 7: {
                        __m256i const d01 = _mm256_add_epi16(
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[0])),
                                                nz_vg[0]),
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[1])),
                                                nz_vg[1]));
                        __m256i const d23 = _mm256_add_epi16(
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[2])),
                                                nz_vg[2]),
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[3])),
                                                nz_vg[3]));
                        __m256i const d45 = _mm256_add_epi16(
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[4])),
                                                nz_vg[4]),
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[5])),
                                                nz_vg[5]));
                        return _mm256_add_epi16(
                            _mm256_add_epi16(_mm256_add_epi16(d01, d23), d45),
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + nz_off[6])),
                                                nz_vg[6]));
                    }
                    default: {
                        __m256i const d01 = _mm256_add_epi16(
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)),
                                                nz_vg[0]),
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)),
                                                nz_vg[1]));
                        __m256i const d23 = _mm256_add_epi16(
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)),
                                                nz_vg[2]),
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)),
                                                nz_vg[3]));
                        __m256i const d45 = _mm256_add_epi16(
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)),
                                                nz_vg[4]),
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)),
                                                nz_vg[5]));
                        __m256i const d67 = _mm256_add_epi16(
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)),
                                                nz_vg[6]),
                            _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)),
                                                nz_vg[7]));
                        return _mm256_add_epi16(_mm256_add_epi16(d01, d23), _mm256_add_epi16(d45, d67));
                    }
                    }
                } else {
                    return _mm256_setzero_si256();
                }
            }
        }

        TAKX_NLMS_AVX2_INLINE int64_t huber_total_sum_w_avx2(__m256i vlane_sum) noexcept {
            __m128i s4 = _mm_add_epi32(_mm256_castsi256_si128(vlane_sum), _mm256_extracti128_si256(vlane_sum, 1));
            s4 = _mm_add_epi32(s4, _mm_shuffle_epi32(s4, 0xEE));
            s4 = _mm_add_epi32(s4, _mm_shuffle_epi32(s4, 0x55));
            return static_cast<int64_t>(static_cast<uint32_t>(_mm_cvtsi128_si32(s4)));
        }

        // Mode: 0 => nz_cnt == 0 (leak only), 8 => nz_cnt == 8 (all 8 offsets 0..7), 1 => sparse 1..7.
        template <int T, bool Leak, int Mode, bool TrackLane = true>
        TAKX_NLMS_AVX2_INLINE void
        huber_fused_update_dot_b8_avx2(int16_t *__restrict w, const int16_t *__restrict r0,
                                       const int16_t *__restrict rn, const int16_t *__restrict g_blk, int nz_cnt,
                                       const int *__restrict nz_off, const __m256i *__restrict nz_vg, __m256i vmin_w,
                                       __m256i vmax_w, __m256i &a0, __m256i &a1, __m256i &a2, __m256i &a3, __m256i &a4,
                                       __m256i &a5, __m256i &a6, __m256i &a7, __m256i &vlane_sum_out) noexcept {
            __m256i const v_ones16 = TrackLane ? _mm256_set1_epi16(1) : _mm256_setzero_si256();
            __m256i vlane_sum = _mm256_setzero_si256();
            for (int j = 0; j < T; j += 16) {
                __m256i vw = _mm256_load_si256(reinterpret_cast<const __m256i *>(w + j));
                if constexpr (Leak) vw = _mm256_sub_epi16(vw, _mm256_srai_epi16(vw, 10));
                if constexpr (Mode == 8) {
                    const int16_t *rj = r0 + j;
                    __m256i const d01 = _mm256_add_epi16(
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)),
                                            _mm256_set1_epi16(g_blk[0])),
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)),
                                            _mm256_set1_epi16(g_blk[1])));
                    __m256i const d23 = _mm256_add_epi16(
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)),
                                            _mm256_set1_epi16(g_blk[2])),
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)),
                                            _mm256_set1_epi16(g_blk[3])));
                    __m256i const d45 = _mm256_add_epi16(
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)),
                                            _mm256_set1_epi16(g_blk[4])),
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)),
                                            _mm256_set1_epi16(g_blk[5])));
                    __m256i const d67 = _mm256_add_epi16(
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)),
                                            _mm256_set1_epi16(g_blk[6])),
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)),
                                            _mm256_set1_epi16(g_blk[7])));
                    vw =
                        _mm256_adds_epi16(vw, _mm256_add_epi16(_mm256_add_epi16(d01, d23), _mm256_add_epi16(d45, d67)));
                } else if constexpr (Mode == 1) {
                    vw = _mm256_adds_epi16(vw, huber_compute_dw_avx2<8>(r0 + j, nz_cnt, nz_off, nz_vg));
                }
                vw = _mm256_min_epi16(_mm256_max_epi16(vw, vmin_w), vmax_w);
                _mm256_store_si256(reinterpret_cast<__m256i *>(w + j), vw);
                if constexpr (TrackLane) {
                    vlane_sum = _mm256_add_epi32(vlane_sum, _mm256_madd_epi16(_mm256_abs_epi16(vw), v_ones16));
                }

                const int16_t *rnj = rn + j;
                a0 = _mm256_add_epi32(
                    a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rnj + 0)), vw));
                a1 = _mm256_add_epi32(
                    a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rnj + 1)), vw));
                a2 = _mm256_add_epi32(
                    a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rnj + 2)), vw));
                a3 = _mm256_add_epi32(
                    a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rnj + 3)), vw));
                a4 = _mm256_add_epi32(
                    a4, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rnj + 4)), vw));
                a5 = _mm256_add_epi32(
                    a5, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rnj + 5)), vw));
                a6 = _mm256_add_epi32(
                    a6, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rnj + 6)), vw));
                a7 = _mm256_add_epi32(
                    a7, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rnj + 7)), vw));
            }
            if constexpr (TrackLane) {
                vlane_sum_out = vlane_sum;
            } else {
                (void)v_ones16;
                (void)vlane_sum;
                (void)vlane_sum_out;
            }
        }

        // Mode: 0 => nz_cnt == 0 (leak only), 4 => nz_cnt == 4 (all 4 offsets 0..3), 1 => sparse 1..3.
        template <int T, bool Leak, int Mode, bool TrackLane = true>
        TAKX_NLMS_AVX2_INLINE void
        huber_fused_update_dot_b4_avx2(int16_t *__restrict w, const int16_t *__restrict r0,
                                       const int16_t *__restrict rn, const int16_t *__restrict g_blk, int nz_cnt,
                                       const int *__restrict nz_off, const __m256i *__restrict nz_vg, __m256i vmin_w,
                                       __m256i vmax_w, __m256i &a0, __m256i &a1, __m256i &a2, __m256i &a3,
                                       __m256i &vlane_sum_out) noexcept {
            __m256i const v_ones16 = TrackLane ? _mm256_set1_epi16(1) : _mm256_setzero_si256();
            __m256i vlane_sum = _mm256_setzero_si256();
            __m256i const vg0 = (Mode == 4) ? _mm256_set1_epi16(g_blk[0]) : _mm256_setzero_si256();
            __m256i const vg1 = (Mode == 4) ? _mm256_set1_epi16(g_blk[1]) : _mm256_setzero_si256();
            __m256i const vg2 = (Mode == 4) ? _mm256_set1_epi16(g_blk[2]) : _mm256_setzero_si256();
            __m256i const vg3 = (Mode == 4) ? _mm256_set1_epi16(g_blk[3]) : _mm256_setzero_si256();
            for (int j = 0; j < T; j += 16) {
                __m256i vw = _mm256_load_si256(reinterpret_cast<const __m256i *>(w + j));
                if constexpr (Leak) vw = _mm256_sub_epi16(vw, _mm256_srai_epi16(vw, 10));
                if constexpr (Mode == 4) {
                    const int16_t *rj = r0 + j;
                    __m256i const d01 = _mm256_add_epi16(
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vg0),
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vg1));
                    __m256i const d23 = _mm256_add_epi16(
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vg2),
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vg3));
                    vw = _mm256_adds_epi16(vw, _mm256_add_epi16(d01, d23));
                } else if constexpr (Mode == 1) {
                    vw = _mm256_adds_epi16(vw, huber_compute_dw_avx2<4>(r0 + j, nz_cnt, nz_off, nz_vg));
                }
                vw = _mm256_min_epi16(_mm256_max_epi16(vw, vmin_w), vmax_w);
                _mm256_store_si256(reinterpret_cast<__m256i *>(w + j), vw);
                if constexpr (TrackLane) {
                    vlane_sum = _mm256_add_epi32(vlane_sum, _mm256_madd_epi16(_mm256_abs_epi16(vw), v_ones16));
                }

                const int16_t *rnj = rn + j;
                a0 = _mm256_add_epi32(
                    a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rnj + 0)), vw));
                a1 = _mm256_add_epi32(
                    a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rnj + 1)), vw));
                a2 = _mm256_add_epi32(
                    a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rnj + 2)), vw));
                a3 = _mm256_add_epi32(
                    a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rnj + 3)), vw));
            }
            if constexpr (TrackLane) {
                vlane_sum_out = vlane_sum;
            } else {
                (void)v_ones16;
                (void)vlane_sum;
                (void)vlane_sum_out;
            }
        }

        template <int T, int B, bool Leak, int Mode>
        TAKX_NLMS_AVX2_INLINE void
        huber_update_only_avx2(int16_t *__restrict w, const int16_t *__restrict r0, const int16_t *__restrict g_blk,
                               int nz_cnt, const int *__restrict nz_off, const __m256i *__restrict nz_vg,
                               __m256i vmin_w, __m256i vmax_w, __m256i &vlane_sum_out) noexcept {
            __m256i const v_ones16 = _mm256_set1_epi16(1);
            __m256i vlane_sum = _mm256_setzero_si256();
            __m256i const vg0 = (B == 4 && Mode == 4) ? _mm256_set1_epi16(g_blk[0]) : _mm256_setzero_si256();
            __m256i const vg1 = (B == 4 && Mode == 4) ? _mm256_set1_epi16(g_blk[1]) : _mm256_setzero_si256();
            __m256i const vg2 = (B == 4 && Mode == 4) ? _mm256_set1_epi16(g_blk[2]) : _mm256_setzero_si256();
            __m256i const vg3 = (B == 4 && Mode == 4) ? _mm256_set1_epi16(g_blk[3]) : _mm256_setzero_si256();
            for (int j = 0; j < T; j += 16) {
                __m256i vw = _mm256_load_si256(reinterpret_cast<const __m256i *>(w + j));
                if constexpr (Leak) vw = _mm256_sub_epi16(vw, _mm256_srai_epi16(vw, 10));
                if constexpr (B == 8 && Mode == 8) {
                    const int16_t *rj = r0 + j;
                    __m256i const d01 = _mm256_add_epi16(
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)),
                                            _mm256_set1_epi16(g_blk[0])),
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)),
                                            _mm256_set1_epi16(g_blk[1])));
                    __m256i const d23 = _mm256_add_epi16(
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)),
                                            _mm256_set1_epi16(g_blk[2])),
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)),
                                            _mm256_set1_epi16(g_blk[3])));
                    __m256i const d45 = _mm256_add_epi16(
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)),
                                            _mm256_set1_epi16(g_blk[4])),
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)),
                                            _mm256_set1_epi16(g_blk[5])));
                    __m256i const d67 = _mm256_add_epi16(
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)),
                                            _mm256_set1_epi16(g_blk[6])),
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)),
                                            _mm256_set1_epi16(g_blk[7])));
                    vw =
                        _mm256_adds_epi16(vw, _mm256_add_epi16(_mm256_add_epi16(d01, d23), _mm256_add_epi16(d45, d67)));
                } else if constexpr (B == 4 && Mode == 4) {
                    const int16_t *rj = r0 + j;
                    __m256i const d01 = _mm256_add_epi16(
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vg0),
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vg1));
                    __m256i const d23 = _mm256_add_epi16(
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vg2),
                        _mm256_mulhrs_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vg3));
                    vw = _mm256_adds_epi16(vw, _mm256_add_epi16(d01, d23));
                } else if constexpr (Mode == 1) {
                    vw = _mm256_adds_epi16(vw, huber_compute_dw_avx2<B>(r0 + j, nz_cnt, nz_off, nz_vg));
                }
                vw = _mm256_min_epi16(_mm256_max_epi16(vw, vmin_w), vmax_w);
                _mm256_store_si256(reinterpret_cast<__m256i *>(w + j), vw);
                vlane_sum = _mm256_add_epi32(vlane_sum, _mm256_madd_epi16(_mm256_abs_epi16(vw), v_ones16));
            }
            if constexpr (!(B == 4 && Mode == 4)) {
                (void)vg0;
                (void)vg1;
                (void)vg2;
                (void)vg3;
            }
            vlane_sum_out = vlane_sum;
        }

        template <int T, int B, bool FastShift, bool Leak>
#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void run_huber_nlms_encode_range_avx2_core(const int64_t *in_sig, const int16_t *reg, int64_t *out_sig,
                                                   int start_i, int end_i, int total_len, const HuberNlmsStage &st,
                                                   HuberNlmsState &state) {
            int64_t const mu_q10 = kHuberMu[st.mu_code & 7u];
            int const shift_s = static_cast<int>(st.shift_s);
            uint64_t const reg_eps = 16ULL << (st.init_reg_code & 0x0Fu);
            int const huber_q2 = (st.huber_code == 0u) ? 0 : (6 + 2 * static_cast<int>(st.huber_code - 1u));
            int const fast_rsh = FastShift ? (15 - shift_s) : 15;
            int64_t const fast_rbias = 1LL << (fast_rsh - 1);
            bool const pred_rsh_fast = (shift_s < 15);
            int const pred_rsh = pred_rsh_fast ? (15 - shift_s) : 0;
            int64_t const pred_rbias = pred_rsh_fast ? (1LL << (pred_rsh - 1)) : 0LL;
            bool const err_neg = (shift_s < 0);
            int const err_lsh = err_neg ? -shift_s : 0;

            int16_t *w = state.w;
            uint64_t E = state.E;
            uint64_t err_ema = state.err_ema;
            __m256i const vmin_w = _mm256_set1_epi16(-16384);
            __m256i const vmax_w = _mm256_set1_epi16(16384);
            int32_t const max_reg = huber_max_abs_reg_avx2(reg + start_i, (end_i - start_i) + T);
            int32_t const kMaxSafeSumW =
                (max_reg > 0) ? static_cast<int32_t>(std::min<int64_t>(2147483647LL, 2147483647LL / max_reg))
                              : 2147483647;

            bool const always_safe_sum =
                (static_cast<int64_t>(max_reg) * static_cast<int64_t>(T) * 16384LL <= 2147483647LL);
            if constexpr (T <= 64) {
                constexpr int kVecs = T / 16;
                __m256i vw[kVecs];
                __m256i const v_ones16 = _mm256_set1_epi16(1);
                __m256i vlane_init = _mm256_setzero_si256();
                for (int v = 0; v < kVecs; ++v) {
                    vw[v] = _mm256_load_si256(reinterpret_cast<const __m256i *>(w + static_cast<ptrdiff_t>(v) * 16));
                    if (!always_safe_sum) {
                        vlane_init = _mm256_add_epi32(vlane_init, _mm256_madd_epi16(_mm256_abs_epi16(vw[v]), v_ones16));
                    }
                }
                int64_t total_sum_w = always_safe_sum ? 0LL : huber_total_sum_w_avx2(vlane_init);

                int i = start_i;
                for (; i + B <= end_i; i += B) {
                    const int16_t *__restrict r0 = reg + i;
                    uint64_t const E_blk = (E >> 6) + reg_eps;
                    int const bw = static_cast<int>(std::bit_width(E_blk));
                    int64_t const inv_mul =
                        mu_q10 * static_cast<int64_t>(kRecipQ15[static_cast<size_t>((E_blk >> (bw - 5)) & 15ULL)]);
                    int64_t const thresh =
                        (huber_q2 > 0)
                            ? std::max<int64_t>(4LL,
                                                static_cast<int64_t>((err_ema * static_cast<uint64_t>(huber_q2)) >> 6))
                            : 65535LL;

                    int64_t p0 = 0, p1 = 0, p2 = 0, p3 = 0;
                    int64_t p4 = 0, p5 = 0, p6 = 0, p7 = 0;
                    int16_t g_blk[B]{};
                    int any_nz = 0;
                    uint64_t abs_sum = 0ULL;
                    bool used_vec_step = false;
                    if constexpr (B == 8) {
                        __m256i a0 =
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 0)), vw[0]);
                        __m256i a1 =
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 1)), vw[0]);
                        __m256i a2 =
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 2)), vw[0]);
                        __m256i a3 =
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 3)), vw[0]);
                        __m256i a4 =
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 4)), vw[0]);
                        __m256i a5 =
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 5)), vw[0]);
                        __m256i a6 =
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 6)), vw[0]);
                        __m256i a7 =
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 7)), vw[0]);
                        for (int v = 1; v < kVecs; ++v) {
                            const int16_t *rj = r0 + static_cast<ptrdiff_t>(v) * 16;
                            __m256i const wv = vw[v];
                            a0 = _mm256_add_epi32(
                                a0,
                                _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), wv));
                            a1 = _mm256_add_epi32(
                                a1,
                                _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), wv));
                            a2 = _mm256_add_epi32(
                                a2,
                                _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), wv));
                            a3 = _mm256_add_epi32(
                                a3,
                                _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), wv));
                            a4 = _mm256_add_epi32(
                                a4,
                                _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)), wv));
                            a5 = _mm256_add_epi32(
                                a5,
                                _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)), wv));
                            a6 = _mm256_add_epi32(
                                a6,
                                _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)), wv));
                            a7 = _mm256_add_epi32(
                                a7,
                                _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)), wv));
                        }
                        if (total_sum_w <= static_cast<int64_t>(kMaxSafeSumW)) {
                            if constexpr (FastShift) {
                                __m256i const p03v = huber_hadd_i32_4_vec_avx2(a0, a1, a2, a3);
                                __m256i const p47v = huber_hadd_i32_4_vec_avx2(a4, a5, a6, a7);
                                huber_step_b8_fast_avx2(in_sig + i, out_sig + i, p03v, p47v, shift_s, fast_rsh,
                                                        fast_rbias, thresh, inv_mul, bw, abs_sum, g_blk, any_nz);
                                used_vec_step = true;
                            } else {
                                huber_hadd_i32_4_avx2(a0, a1, a2, a3, p0, p1, p2, p3);
                                huber_hadd_i32_4_avx2(a4, a5, a6, a7, p4, p5, p6, p7);
                            }
                        } else {
                            __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                            __m256i u45 = _mm256_setzero_si256(), u67 = _mm256_setzero_si256();
                            huber_accum_u64_pair_avx2(a0, a1, a2, a3, u01, u23);
                            huber_accum_u64_pair_avx2(a4, a5, a6, a7, u45, u67);
                            if constexpr (FastShift) {
                                __m256i const p03v = huber_extract_u64_pair_vec_avx2(u01, u23);
                                __m256i const p47v = huber_extract_u64_pair_vec_avx2(u45, u67);
                                huber_step_b8_fast_avx2(in_sig + i, out_sig + i, p03v, p47v, shift_s, fast_rsh,
                                                        fast_rbias, thresh, inv_mul, bw, abs_sum, g_blk, any_nz);
                                used_vec_step = true;
                            } else {
                                huber_extract_u64_pair_avx2(u01, u23, p0, p1, p2, p3);
                                huber_extract_u64_pair_avx2(u45, u67, p4, p5, p6, p7);
                            }
                        }
                    } else {
                        __m256i a0 =
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 0)), vw[0]);
                        __m256i a1 =
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 1)), vw[0]);
                        __m256i a2 =
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 2)), vw[0]);
                        __m256i a3 =
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 3)), vw[0]);
                        for (int v = 1; v < kVecs; ++v) {
                            const int16_t *rj = r0 + static_cast<ptrdiff_t>(v) * 16;
                            __m256i const wv = vw[v];
                            a0 = _mm256_add_epi32(
                                a0,
                                _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), wv));
                            a1 = _mm256_add_epi32(
                                a1,
                                _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), wv));
                            a2 = _mm256_add_epi32(
                                a2,
                                _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), wv));
                            a3 = _mm256_add_epi32(
                                a3,
                                _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), wv));
                        }
                        if (total_sum_w <= static_cast<int64_t>(kMaxSafeSumW)) {
                            if constexpr (FastShift) {
                                __m256i const p03v = huber_hadd_i32_4_vec_avx2(a0, a1, a2, a3);
                                huber_step_b4_fast_avx2(in_sig + i, out_sig + i, p03v, shift_s, fast_rsh, fast_rbias,
                                                        thresh, inv_mul, bw, abs_sum, g_blk, any_nz);
                                used_vec_step = true;
                            } else {
                                huber_hadd_i32_4_avx2(a0, a1, a2, a3, p0, p1, p2, p3);
                            }
                        } else {
                            __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                            huber_accum_u64_pair_avx2(a0, a1, a2, a3, u01, u23);
                            if constexpr (FastShift) {
                                __m256i const p03v = huber_extract_u64_pair_vec_avx2(u01, u23);
                                huber_step_b4_fast_avx2(in_sig + i, out_sig + i, p03v, shift_s, fast_rsh, fast_rbias,
                                                        thresh, inv_mul, bw, abs_sum, g_blk, any_nz);
                                used_vec_step = true;
                            } else {
                                huber_extract_u64_pair_avx2(u01, u23, p0, p1, p2, p3);
                            }
                        }
                    }

                    if constexpr (B == 8) {
                        if (!used_vec_step) {
                            huber_step_k_avx2<FastShift>(in_sig[i + 0], p0, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 0], abs_sum, g_blk[0], any_nz);
                            huber_step_k_avx2<FastShift>(in_sig[i + 1], p1, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 1], abs_sum, g_blk[1], any_nz);
                            huber_step_k_avx2<FastShift>(in_sig[i + 2], p2, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 2], abs_sum, g_blk[2], any_nz);
                            huber_step_k_avx2<FastShift>(in_sig[i + 3], p3, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 3], abs_sum, g_blk[3], any_nz);
                            huber_step_k_avx2<FastShift>(in_sig[i + 4], p4, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 4], abs_sum, g_blk[4], any_nz);
                            huber_step_k_avx2<FastShift>(in_sig[i + 5], p5, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 5], abs_sum, g_blk[5], any_nz);
                            huber_step_k_avx2<FastShift>(in_sig[i + 6], p6, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 6], abs_sum, g_blk[6], any_nz);
                            huber_step_k_avx2<FastShift>(in_sig[i + 7], p7, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 7], abs_sum, g_blk[7], any_nz);
                        }
                        __m128i const v_in = _mm_loadu_si128(reinterpret_cast<const __m128i *>(reg + i + T));
                        __m128i const v_out = _mm_loadu_si128(reinterpret_cast<const __m128i *>(r0));
                        __m128i const ed = _mm_sub_epi32(_mm_madd_epi16(v_in, v_in), _mm_madd_epi16(v_out, v_out));
                        __m128i const ed2 = _mm_add_epi32(ed, _mm_shuffle_epi32(ed, 0xEE));
                        __m128i const ed1 = _mm_add_epi32(ed2, _mm_shuffle_epi32(ed2, 0x55));
                        E = static_cast<uint64_t>(static_cast<int64_t>(E) +
                                                  static_cast<int64_t>(_mm_cvtsi128_si32(ed1)));
                        if (huber_q2 > 0) err_ema = ((err_ema * 3ULL) + (abs_sum << 1) + 2ULL) >> 2;
                    } else {
                        if (!used_vec_step) {
                            huber_step_k_avx2<FastShift>(in_sig[i + 0], p0, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 0], abs_sum, g_blk[0], any_nz);
                            huber_step_k_avx2<FastShift>(in_sig[i + 1], p1, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 1], abs_sum, g_blk[1], any_nz);
                            huber_step_k_avx2<FastShift>(in_sig[i + 2], p2, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 2], abs_sum, g_blk[2], any_nz);
                            huber_step_k_avx2<FastShift>(in_sig[i + 3], p3, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 3], abs_sum, g_blk[3], any_nz);
                        }
                        __m128i const v_in = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(reg + i + T));
                        __m128i const v_out = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(r0));
                        __m128i const ed = _mm_sub_epi32(_mm_madd_epi16(v_in, v_in), _mm_madd_epi16(v_out, v_out));
                        __m128i const ed64 = _mm_cvtepi32_epi64(ed);
                        __m128i const ed1 = _mm_add_epi64(ed64, _mm_srli_si128(ed64, 8));
                        E = static_cast<uint64_t>(static_cast<int64_t>(E) + extract_lo_i64_avx2(ed1));
                        if (huber_q2 > 0) err_ema = ((err_ema * 7ULL) + (abs_sum << 2) + 4ULL) >> 3;
                    }

                    bool do_update = (any_nz != 0);
                    if constexpr (Leak) do_update = true;
                    if (do_update) {
                        int nz_cnt = 0;
                        int64_t delta_max = 0;
                        for (int k = 0; k < B; ++k) {
                            int32_t const gk = g_blk[k];
                            if (gk != 0) {
                                ++nz_cnt;
                                int64_t const ag = (gk < 0) ? -gk : gk;
                                delta_max += ((static_cast<int64_t>(max_reg) * ag + 16384LL) >> 15) + 1LL;
                            }
                        }
                        int64_t const next_ub = total_sum_w + static_cast<int64_t>(T) * delta_max;
                        bool const need_track = !always_safe_sum && (next_ub > static_cast<int64_t>(kMaxSafeSumW));
                        __m256i vlane_u = _mm256_setzero_si256();
                        if (nz_cnt == B) {
                            if constexpr (B == 4) {
                                __m256i const vg0 = _mm256_set1_epi16(g_blk[0]);
                                __m256i const vg1 = _mm256_set1_epi16(g_blk[1]);
                                __m256i const vg2 = _mm256_set1_epi16(g_blk[2]);
                                __m256i const vg3 = _mm256_set1_epi16(g_blk[3]);
                                for (int v = 0; v < kVecs; ++v) {
                                    if constexpr (Leak) vw[v] = _mm256_sub_epi16(vw[v], _mm256_srai_epi16(vw[v], 10));
                                    const int16_t *rj = r0 + static_cast<ptrdiff_t>(v) * 16;
                                    __m256i const d01 = _mm256_add_epi16(
                                        _mm256_mulhrs_epi16(
                                            _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vg0),
                                        _mm256_mulhrs_epi16(
                                            _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vg1));
                                    __m256i const d23 = _mm256_add_epi16(
                                        _mm256_mulhrs_epi16(
                                            _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vg2),
                                        _mm256_mulhrs_epi16(
                                            _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vg3));
                                    vw[v] = _mm256_adds_epi16(vw[v], _mm256_add_epi16(d01, d23));
                                    vw[v] = _mm256_min_epi16(_mm256_max_epi16(vw[v], vmin_w), vmax_w);
                                    if (need_track) {
                                        vlane_u = _mm256_add_epi32(
                                            vlane_u, _mm256_madd_epi16(_mm256_abs_epi16(vw[v]), v_ones16));
                                    }
                                }
                            } else {
                                if (!need_track) {
                                    __m256i const vg0 = _mm256_set1_epi16(g_blk[0]);
                                    __m256i const vg1 = _mm256_set1_epi16(g_blk[1]);
                                    __m256i const vg2 = _mm256_set1_epi16(g_blk[2]);
                                    __m256i const vg3 = _mm256_set1_epi16(g_blk[3]);
                                    __m256i const vg4 = _mm256_set1_epi16(g_blk[4]);
                                    __m256i const vg5 = _mm256_set1_epi16(g_blk[5]);
                                    __m256i const vg6 = _mm256_set1_epi16(g_blk[6]);
                                    __m256i const vg7 = _mm256_set1_epi16(g_blk[7]);
                                    for (int v = 0; v < kVecs; ++v) {
                                        if constexpr (Leak)
                                            vw[v] = _mm256_sub_epi16(vw[v], _mm256_srai_epi16(vw[v], 10));
                                        const int16_t *rj = r0 + static_cast<ptrdiff_t>(v) * 16;
                                        __m256i const d01 = _mm256_add_epi16(
                                            _mm256_mulhrs_epi16(
                                                _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vg0),
                                            _mm256_mulhrs_epi16(
                                                _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vg1));
                                        __m256i const d23 = _mm256_add_epi16(
                                            _mm256_mulhrs_epi16(
                                                _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vg2),
                                            _mm256_mulhrs_epi16(
                                                _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vg3));
                                        __m256i const d45 = _mm256_add_epi16(
                                            _mm256_mulhrs_epi16(
                                                _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)), vg4),
                                            _mm256_mulhrs_epi16(
                                                _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)), vg5));
                                        __m256i const d67 = _mm256_add_epi16(
                                            _mm256_mulhrs_epi16(
                                                _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)), vg6),
                                            _mm256_mulhrs_epi16(
                                                _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)), vg7));
                                        vw[v] = _mm256_adds_epi16(vw[v], _mm256_add_epi16(_mm256_add_epi16(d01, d23),
                                                                                          _mm256_add_epi16(d45, d67)));
                                        vw[v] = _mm256_min_epi16(_mm256_max_epi16(vw[v], vmin_w), vmax_w);
                                    }
                                } else {
                                    for (int v = 0; v < kVecs; ++v) {
                                        if constexpr (Leak)
                                            vw[v] = _mm256_sub_epi16(vw[v], _mm256_srai_epi16(vw[v], 10));
                                        const int16_t *rj = r0 + static_cast<ptrdiff_t>(v) * 16;
                                        __m256i const d01 = _mm256_add_epi16(
                                            _mm256_mulhrs_epi16(
                                                _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)),
                                                _mm256_set1_epi16(g_blk[0])),
                                            _mm256_mulhrs_epi16(
                                                _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)),
                                                _mm256_set1_epi16(g_blk[1])));
                                        __m256i const d23 = _mm256_add_epi16(
                                            _mm256_mulhrs_epi16(
                                                _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)),
                                                _mm256_set1_epi16(g_blk[2])),
                                            _mm256_mulhrs_epi16(
                                                _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)),
                                                _mm256_set1_epi16(g_blk[3])));
                                        __m256i const d45 = _mm256_add_epi16(
                                            _mm256_mulhrs_epi16(
                                                _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)),
                                                _mm256_set1_epi16(g_blk[4])),
                                            _mm256_mulhrs_epi16(
                                                _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)),
                                                _mm256_set1_epi16(g_blk[5])));
                                        __m256i const d67 = _mm256_add_epi16(
                                            _mm256_mulhrs_epi16(
                                                _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)),
                                                _mm256_set1_epi16(g_blk[6])),
                                            _mm256_mulhrs_epi16(
                                                _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)),
                                                _mm256_set1_epi16(g_blk[7])));
                                        vw[v] = _mm256_adds_epi16(vw[v], _mm256_add_epi16(_mm256_add_epi16(d01, d23),
                                                                                          _mm256_add_epi16(d45, d67)));
                                        vw[v] = _mm256_min_epi16(_mm256_max_epi16(vw[v], vmin_w), vmax_w);
                                        vlane_u = _mm256_add_epi32(
                                            vlane_u, _mm256_madd_epi16(_mm256_abs_epi16(vw[v]), v_ones16));
                                    }
                                }
                            }
                        } else if (nz_cnt > 0) {
                            int nz_off[B]{};
                            __m256i nz_vg[B]{};
                            int idx = 0;
                            for (int k = 0; k < B; ++k) {
                                if (g_blk[k] != 0) {
                                    nz_off[idx] = k;
                                    nz_vg[idx] = _mm256_set1_epi16(g_blk[k]);
                                    ++idx;
                                }
                            }
                            for (int v = 0; v < kVecs; ++v) {
                                if constexpr (Leak) vw[v] = _mm256_sub_epi16(vw[v], _mm256_srai_epi16(vw[v], 10));
                                vw[v] = _mm256_adds_epi16(vw[v],
                                                          huber_compute_dw_avx2<B>(r0 + static_cast<ptrdiff_t>(v) * 16,
                                                                                   nz_cnt, nz_off, nz_vg));
                                vw[v] = _mm256_min_epi16(_mm256_max_epi16(vw[v], vmin_w), vmax_w);
                                if (need_track) {
                                    vlane_u =
                                        _mm256_add_epi32(vlane_u, _mm256_madd_epi16(_mm256_abs_epi16(vw[v]), v_ones16));
                                }
                            }
                        } else {
                            for (int v = 0; v < kVecs; ++v) {
                                if constexpr (Leak) vw[v] = _mm256_sub_epi16(vw[v], _mm256_srai_epi16(vw[v], 10));
                                vw[v] = _mm256_min_epi16(_mm256_max_epi16(vw[v], vmin_w), vmax_w);
                                if (need_track) {
                                    vlane_u =
                                        _mm256_add_epi32(vlane_u, _mm256_madd_epi16(_mm256_abs_epi16(vw[v]), v_ones16));
                                }
                            }
                        }
                        if (need_track) {
                            total_sum_w = huber_total_sum_w_avx2(vlane_u);
                        } else if (!always_safe_sum) {
                            total_sum_w = next_ub;
                        }
                    }
                }

                for (int v = 0; v < kVecs; ++v) {
                    _mm256_store_si256(reinterpret_cast<__m256i *>(w + static_cast<ptrdiff_t>(v) * 16), vw[v]);
                }
                if (i < end_i && end_i == total_len) {
                    int const cnt = end_i - i;
                    for (int k = 0; k < cnt; ++k) {
                        const int16_t *rk = reg + (i + k);
                        int64_t dot = 0;
                        for (int j = 0; j < T; ++j) dot += static_cast<int64_t>(w[j]) * static_cast<int64_t>(rk[j]);
                        int64_t const pred = scale_pred_q15_bi(dot, shift_s);
                        out_sig[i + k] = in_sig[i + k] - pred;
                    }
                }
                state.E = E;
                state.err_ema = err_ema;
                state.pos = end_i;
            } else {
                HuberWBoundTracker w_tracker;
                if (!always_safe_sum) {
                    w_tracker.init(w, T);
                } else {
                    w_tracker.max_lane_w = 0;
                    w_tracker.total_sum_w = 0LL;
                }
                bool const always_fast_i32 = always_safe_sum;

                int64_t p0 = 0, p1 = 0, p2 = 0, p3 = 0;
                int64_t p4 = 0, p5 = 0, p6 = 0, p7 = 0;
                __m256i pref_p03v = _mm256_setzero_si256();
                __m256i pref_p47v = _mm256_setzero_si256();
                bool have_prefetched_dot = false;
                bool have_prefetched_vec = false;

                int i = start_i;
                for (; i + B <= end_i; i += B) {
                    const int16_t *__restrict r0 = reg + i;

                    if constexpr (B == 8) {
                        if (!have_prefetched_dot) {
                            huber_compute_dot_b8_avx2<T>(w, r0, w_tracker, kMaxSafeSumW, p0, p1, p2, p3, p4, p5, p6,
                                                         p7);
                            have_prefetched_vec = false;
                        }
                        have_prefetched_dot = false;
                    } else {
                        if (!have_prefetched_dot) {
                            __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                            if (w_tracker.can_single_chunk(kMaxSafeSumW)) {
                                __m256i a0 = _mm256_setzero_si256();
                                __m256i a1 = _mm256_setzero_si256();
                                __m256i a2 = _mm256_setzero_si256();
                                __m256i a3 = _mm256_setzero_si256();
                                for (int j = 0; j < T; j += 16) {
                                    __m256i const vw = _mm256_load_si256(reinterpret_cast<const __m256i *>(w + j));
                                    const int16_t *rj = r0 + j;
                                    a0 = _mm256_add_epi32(
                                        a0, _mm256_madd_epi16(
                                                _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vw));
                                    a1 = _mm256_add_epi32(
                                        a1, _mm256_madd_epi16(
                                                _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vw));
                                    a2 = _mm256_add_epi32(
                                        a2, _mm256_madd_epi16(
                                                _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vw));
                                    a3 = _mm256_add_epi32(
                                        a3, _mm256_madd_epi16(
                                                _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vw));
                                }
                                if (w_tracker.can_fast_i32(kMaxSafeSumW)) {
                                    huber_hadd_i32_4_avx2(a0, a1, a2, a3, p0, p1, p2, p3);
                                } else {
                                    huber_accum_u64_pair_avx2(a0, a1, a2, a3, u01, u23);
                                    huber_extract_u64_pair_avx2(u01, u23, p0, p1, p2, p3);
                                }
                            } else {
                                for (int c = 0; c < T; c += 64) {
                                    constexpr int chunk = (T < 64) ? T : 64;
                                    __m256i a0 = _mm256_setzero_si256();
                                    __m256i a1 = _mm256_setzero_si256();
                                    __m256i a2 = _mm256_setzero_si256();
                                    __m256i a3 = _mm256_setzero_si256();
                                    for (int j = c; j < c + chunk; j += 16) {
                                        __m256i const vw = _mm256_load_si256(reinterpret_cast<const __m256i *>(w + j));
                                        const int16_t *rj = r0 + j;
                                        a0 = _mm256_add_epi32(
                                            a0, _mm256_madd_epi16(
                                                    _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vw));
                                        a1 = _mm256_add_epi32(
                                            a1, _mm256_madd_epi16(
                                                    _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vw));
                                        a2 = _mm256_add_epi32(
                                            a2, _mm256_madd_epi16(
                                                    _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vw));
                                        a3 = _mm256_add_epi32(
                                            a3, _mm256_madd_epi16(
                                                    _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vw));
                                    }
                                    huber_accum_u64_pair_avx2(a0, a1, a2, a3, u01, u23);
                                }
                                huber_extract_u64_pair_avx2(u01, u23, p0, p1, p2, p3);
                            }
                            have_prefetched_vec = false;
                        }
                        have_prefetched_dot = false;
                    }

                    uint64_t const E_blk = (E >> 6) + reg_eps;
                    int const bw = static_cast<int>(std::bit_width(E_blk));
                    int64_t const inv_mul =
                        mu_q10 * static_cast<int64_t>(kRecipQ15[static_cast<size_t>((E_blk >> (bw - 5)) & 15ULL)]);
                    int64_t const thresh =
                        (huber_q2 > 0)
                            ? std::max<int64_t>(4LL,
                                                static_cast<int64_t>((err_ema * static_cast<uint64_t>(huber_q2)) >> 6))
                            : 65535LL;

                    int16_t g_blk[B]{};
                    int any_nz = 0;
                    uint64_t abs_sum = 0ULL;

                    if constexpr (B == 8) {
                        if constexpr (FastShift) {
                            __m256i const p03v = have_prefetched_vec ? pref_p03v : _mm256_set_epi64x(p3, p2, p1, p0);
                            __m256i const p47v = have_prefetched_vec ? pref_p47v : _mm256_set_epi64x(p7, p6, p5, p4);
                            huber_step_b8_fast_avx2(in_sig + i, out_sig + i, p03v, p47v, shift_s, fast_rsh, fast_rbias,
                                                    thresh, inv_mul, bw, abs_sum, g_blk, any_nz);
                        } else {
                            huber_step_k_avx2<FastShift>(in_sig[i + 0], p0, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 0], abs_sum, g_blk[0], any_nz);
                            huber_step_k_avx2<FastShift>(in_sig[i + 1], p1, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 1], abs_sum, g_blk[1], any_nz);
                            huber_step_k_avx2<FastShift>(in_sig[i + 2], p2, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 2], abs_sum, g_blk[2], any_nz);
                            huber_step_k_avx2<FastShift>(in_sig[i + 3], p3, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 3], abs_sum, g_blk[3], any_nz);
                            huber_step_k_avx2<FastShift>(in_sig[i + 4], p4, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 4], abs_sum, g_blk[4], any_nz);
                            huber_step_k_avx2<FastShift>(in_sig[i + 5], p5, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 5], abs_sum, g_blk[5], any_nz);
                            huber_step_k_avx2<FastShift>(in_sig[i + 6], p6, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 6], abs_sum, g_blk[6], any_nz);
                            huber_step_k_avx2<FastShift>(in_sig[i + 7], p7, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 7], abs_sum, g_blk[7], any_nz);
                        }
                        __m128i const v_in = _mm_loadu_si128(reinterpret_cast<const __m128i *>(reg + i + T));
                        __m128i const v_out = _mm_loadu_si128(reinterpret_cast<const __m128i *>(r0));
                        __m128i const ed = _mm_sub_epi32(_mm_madd_epi16(v_in, v_in), _mm_madd_epi16(v_out, v_out));
                        __m128i const ed2 = _mm_add_epi32(ed, _mm_shuffle_epi32(ed, 0xEE));
                        __m128i const ed1 = _mm_add_epi32(ed2, _mm_shuffle_epi32(ed2, 0x55));
                        E = static_cast<uint64_t>(static_cast<int64_t>(E) +
                                                  static_cast<int64_t>(_mm_cvtsi128_si32(ed1)));
                        if (huber_q2 > 0) err_ema = ((err_ema * 3ULL) + (abs_sum << 1) + 2ULL) >> 2;
                    } else {
                        if constexpr (FastShift) {
                            __m256i const p03v = have_prefetched_vec ? pref_p03v : _mm256_set_epi64x(p3, p2, p1, p0);
                            huber_step_b4_fast_avx2(in_sig + i, out_sig + i, p03v, shift_s, fast_rsh, fast_rbias,
                                                    thresh, inv_mul, bw, abs_sum, g_blk, any_nz);
                        } else {
                            huber_step_k_avx2<FastShift>(in_sig[i + 0], p0, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 0], abs_sum, g_blk[0], any_nz);
                            huber_step_k_avx2<FastShift>(in_sig[i + 1], p1, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 1], abs_sum, g_blk[1], any_nz);
                            huber_step_k_avx2<FastShift>(in_sig[i + 2], p2, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 2], abs_sum, g_blk[2], any_nz);
                            huber_step_k_avx2<FastShift>(in_sig[i + 3], p3, shift_s, fast_rsh, fast_rbias,
                                                         pred_rsh_fast, pred_rsh, pred_rbias, err_neg, err_lsh, thresh,
                                                         inv_mul, bw, out_sig[i + 3], abs_sum, g_blk[3], any_nz);
                        }
                        __m128i const v_in = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(reg + i + T));
                        __m128i const v_out = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(r0));
                        __m128i const ed = _mm_sub_epi32(_mm_madd_epi16(v_in, v_in), _mm_madd_epi16(v_out, v_out));
                        __m128i const ed64 = _mm_cvtepi32_epi64(ed);
                        __m128i const ed1 = _mm_add_epi64(ed64, _mm_srli_si128(ed64, 8));
                        E = static_cast<uint64_t>(static_cast<int64_t>(E) + extract_lo_i64_avx2(ed1));
                        if (huber_q2 > 0) err_ema = ((err_ema * 7ULL) + (abs_sum << 2) + 4ULL) >> 3;
                    }

                    bool do_update = (any_nz != 0);
                    if constexpr (Leak) do_update = true;
                    if (do_update) {
                        // Sparse non-zero g_blk compaction: |mulhrs(r, g)| <= 2048 so sum of <= 8 terms fits int16_t.
                        int nz_cnt = 0;
                        int64_t delta_max = 0;
                        for (int k = 0; k < B; ++k) {
                            int32_t const gk = g_blk[k];
                            if (gk != 0) {
                                ++nz_cnt;
                                int64_t const ag = (gk < 0) ? -gk : gk;
                                delta_max += ((static_cast<int64_t>(max_reg) * ag + 16384LL) >> 15) + 1LL;
                            }
                        }
                        int64_t const next_ub = w_tracker.total_sum_w + static_cast<int64_t>(T) * delta_max;
                        bool const lazy_fast_ok = always_fast_i32 || (next_ub <= static_cast<int64_t>(kMaxSafeSumW));
                        int nz_off[B]{};
                        __m256i nz_vg[B]{};
                        if (nz_cnt > 0 && nz_cnt < B) {
                            int idx = 0;
                            for (int k = 0; k < B; ++k) {
                                if (g_blk[k] != 0) {
                                    nz_off[idx] = k;
                                    nz_vg[idx] = _mm256_set1_epi16(g_blk[k]);
                                    ++idx;
                                }
                            }
                        }
                        if constexpr (B == 8) {
                            if (i + 16 <= end_i && (always_fast_i32 || w_tracker.can_single_chunk(kMaxSafeSumW))) {
                                const int16_t *__restrict rn = r0 + 8;
                                __m256i a0 = _mm256_setzero_si256(), a1 = _mm256_setzero_si256();
                                __m256i a2 = _mm256_setzero_si256(), a3 = _mm256_setzero_si256();
                                __m256i a4 = _mm256_setzero_si256(), a5 = _mm256_setzero_si256();
                                __m256i a6 = _mm256_setzero_si256(), a7 = _mm256_setzero_si256();
                                __m256i vlane_u = _mm256_setzero_si256();
                                if (lazy_fast_ok) {
                                    if (nz_cnt == 8) {
                                        huber_fused_update_dot_b8_avx2<T, Leak, 8, false>(
                                            w, r0, rn, g_blk, nz_cnt, nz_off, nz_vg, vmin_w, vmax_w, a0, a1, a2, a3, a4,
                                            a5, a6, a7, vlane_u);
                                    } else if (nz_cnt == 0) {
                                        huber_fused_update_dot_b8_avx2<T, Leak, 0, false>(
                                            w, r0, rn, g_blk, nz_cnt, nz_off, nz_vg, vmin_w, vmax_w, a0, a1, a2, a3, a4,
                                            a5, a6, a7, vlane_u);
                                    } else {
                                        huber_fused_update_dot_b8_avx2<T, Leak, 1, false>(
                                            w, r0, rn, g_blk, nz_cnt, nz_off, nz_vg, vmin_w, vmax_w, a0, a1, a2, a3, a4,
                                            a5, a6, a7, vlane_u);
                                    }
                                    if (!always_fast_i32) {
                                        w_tracker.total_sum_w = next_ub;
                                        w_tracker.max_lane_w =
                                            static_cast<int32_t>(std::min<int64_t>(2147483647LL, next_ub));
                                    }
                                    if constexpr (FastShift) {
                                        pref_p03v = huber_hadd_i32_4_vec_avx2(a0, a1, a2, a3);
                                        pref_p47v = huber_hadd_i32_4_vec_avx2(a4, a5, a6, a7);
                                        have_prefetched_vec = true;
                                    } else {
                                        huber_hadd_i32_4_avx2(a0, a1, a2, a3, p0, p1, p2, p3);
                                        huber_hadd_i32_4_avx2(a4, a5, a6, a7, p4, p5, p6, p7);
                                        have_prefetched_vec = false;
                                    }
                                    have_prefetched_dot = true;
                                } else {
                                    if (nz_cnt == 8) {
                                        huber_fused_update_dot_b8_avx2<T, Leak, 8, true>(
                                            w, r0, rn, g_blk, nz_cnt, nz_off, nz_vg, vmin_w, vmax_w, a0, a1, a2, a3, a4,
                                            a5, a6, a7, vlane_u);
                                    } else if (nz_cnt == 0) {
                                        huber_fused_update_dot_b8_avx2<T, Leak, 0, true>(
                                            w, r0, rn, g_blk, nz_cnt, nz_off, nz_vg, vmin_w, vmax_w, a0, a1, a2, a3, a4,
                                            a5, a6, a7, vlane_u);
                                    } else {
                                        huber_fused_update_dot_b8_avx2<T, Leak, 1, true>(
                                            w, r0, rn, g_blk, nz_cnt, nz_off, nz_vg, vmin_w, vmax_w, a0, a1, a2, a3, a4,
                                            a5, a6, a7, vlane_u);
                                    }
                                    w_tracker.set_from_vlane(vlane_u, kMaxSafeSumW);
                                    if (w_tracker.can_single_chunk(kMaxSafeSumW)) {
                                        if (w_tracker.can_fast_i32(kMaxSafeSumW)) {
                                            if constexpr (FastShift) {
                                                pref_p03v = huber_hadd_i32_4_vec_avx2(a0, a1, a2, a3);
                                                pref_p47v = huber_hadd_i32_4_vec_avx2(a4, a5, a6, a7);
                                                have_prefetched_vec = true;
                                            } else {
                                                huber_hadd_i32_4_avx2(a0, a1, a2, a3, p0, p1, p2, p3);
                                                huber_hadd_i32_4_avx2(a4, a5, a6, a7, p4, p5, p6, p7);
                                                have_prefetched_vec = false;
                                            }
                                        } else {
                                            __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                                            __m256i u45 = _mm256_setzero_si256(), u67 = _mm256_setzero_si256();
                                            huber_accum_u64_pair_avx2(a0, a1, a2, a3, u01, u23);
                                            huber_accum_u64_pair_avx2(a4, a5, a6, a7, u45, u67);
                                            if constexpr (FastShift) {
                                                pref_p03v = huber_extract_u64_pair_vec_avx2(u01, u23);
                                                pref_p47v = huber_extract_u64_pair_vec_avx2(u45, u67);
                                                have_prefetched_vec = true;
                                            } else {
                                                huber_extract_u64_pair_avx2(u01, u23, p0, p1, p2, p3);
                                                huber_extract_u64_pair_avx2(u45, u67, p4, p5, p6, p7);
                                                have_prefetched_vec = false;
                                            }
                                        }
                                        have_prefetched_dot = true;
                                    }
                                }
                            } else {
                                __m256i vlane_u = _mm256_setzero_si256();
                                if (nz_cnt == 8) {
                                    huber_update_only_avx2<T, 8, Leak, 8>(w, r0, g_blk, nz_cnt, nz_off, nz_vg, vmin_w,
                                                                          vmax_w, vlane_u);
                                } else if (nz_cnt == 0) {
                                    huber_update_only_avx2<T, 8, Leak, 0>(w, r0, g_blk, nz_cnt, nz_off, nz_vg, vmin_w,
                                                                          vmax_w, vlane_u);
                                } else {
                                    huber_update_only_avx2<T, 8, Leak, 1>(w, r0, g_blk, nz_cnt, nz_off, nz_vg, vmin_w,
                                                                          vmax_w, vlane_u);
                                }
                                if (!always_fast_i32) w_tracker.set_from_vlane(vlane_u, kMaxSafeSumW);
                            }
                        } else {
                            if (i + 8 <= end_i && (always_fast_i32 || w_tracker.can_single_chunk(kMaxSafeSumW))) {
                                const int16_t *__restrict rn = r0 + 4;
                                __m256i a0 = _mm256_setzero_si256(), a1 = _mm256_setzero_si256();
                                __m256i a2 = _mm256_setzero_si256(), a3 = _mm256_setzero_si256();
                                __m256i vlane_u = _mm256_setzero_si256();
                                if (lazy_fast_ok) {
                                    if (nz_cnt == 4) {
                                        huber_fused_update_dot_b4_avx2<T, Leak, 4, false>(w, r0, rn, g_blk, nz_cnt,
                                                                                          nz_off, nz_vg, vmin_w, vmax_w,
                                                                                          a0, a1, a2, a3, vlane_u);
                                    } else if (nz_cnt == 0) {
                                        huber_fused_update_dot_b4_avx2<T, Leak, 0, false>(w, r0, rn, g_blk, nz_cnt,
                                                                                          nz_off, nz_vg, vmin_w, vmax_w,
                                                                                          a0, a1, a2, a3, vlane_u);
                                    } else {
                                        huber_fused_update_dot_b4_avx2<T, Leak, 1, false>(w, r0, rn, g_blk, nz_cnt,
                                                                                          nz_off, nz_vg, vmin_w, vmax_w,
                                                                                          a0, a1, a2, a3, vlane_u);
                                    }
                                    if (!always_fast_i32) {
                                        w_tracker.total_sum_w = next_ub;
                                        w_tracker.max_lane_w =
                                            static_cast<int32_t>(std::min<int64_t>(2147483647LL, next_ub));
                                    }
                                    if constexpr (FastShift) {
                                        pref_p03v = huber_hadd_i32_4_vec_avx2(a0, a1, a2, a3);
                                        have_prefetched_vec = true;
                                    } else {
                                        huber_hadd_i32_4_avx2(a0, a1, a2, a3, p0, p1, p2, p3);
                                        have_prefetched_vec = false;
                                    }
                                    have_prefetched_dot = true;
                                } else {
                                    if (nz_cnt == 4) {
                                        huber_fused_update_dot_b4_avx2<T, Leak, 4, true>(w, r0, rn, g_blk, nz_cnt,
                                                                                         nz_off, nz_vg, vmin_w, vmax_w,
                                                                                         a0, a1, a2, a3, vlane_u);
                                    } else if (nz_cnt == 0) {
                                        huber_fused_update_dot_b4_avx2<T, Leak, 0, true>(w, r0, rn, g_blk, nz_cnt,
                                                                                         nz_off, nz_vg, vmin_w, vmax_w,
                                                                                         a0, a1, a2, a3, vlane_u);
                                    } else {
                                        huber_fused_update_dot_b4_avx2<T, Leak, 1, true>(w, r0, rn, g_blk, nz_cnt,
                                                                                         nz_off, nz_vg, vmin_w, vmax_w,
                                                                                         a0, a1, a2, a3, vlane_u);
                                    }
                                    w_tracker.set_from_vlane(vlane_u, kMaxSafeSumW);
                                    if (w_tracker.can_single_chunk(kMaxSafeSumW)) {
                                        if (w_tracker.can_fast_i32(kMaxSafeSumW)) {
                                            if constexpr (FastShift) {
                                                pref_p03v = huber_hadd_i32_4_vec_avx2(a0, a1, a2, a3);
                                                have_prefetched_vec = true;
                                            } else {
                                                huber_hadd_i32_4_avx2(a0, a1, a2, a3, p0, p1, p2, p3);
                                                have_prefetched_vec = false;
                                            }
                                        } else {
                                            __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                                            huber_accum_u64_pair_avx2(a0, a1, a2, a3, u01, u23);
                                            if constexpr (FastShift) {
                                                pref_p03v = huber_extract_u64_pair_vec_avx2(u01, u23);
                                                have_prefetched_vec = true;
                                            } else {
                                                huber_extract_u64_pair_avx2(u01, u23, p0, p1, p2, p3);
                                                have_prefetched_vec = false;
                                            }
                                        }
                                        have_prefetched_dot = true;
                                    }
                                }
                            } else {
                                __m256i vlane_u = _mm256_setzero_si256();
                                if (nz_cnt == 4) {
                                    huber_update_only_avx2<T, 4, Leak, 4>(w, r0, g_blk, nz_cnt, nz_off, nz_vg, vmin_w,
                                                                          vmax_w, vlane_u);
                                } else if (nz_cnt == 0) {
                                    huber_update_only_avx2<T, 4, Leak, 0>(w, r0, g_blk, nz_cnt, nz_off, nz_vg, vmin_w,
                                                                          vmax_w, vlane_u);
                                } else {
                                    huber_update_only_avx2<T, 4, Leak, 1>(w, r0, g_blk, nz_cnt, nz_off, nz_vg, vmin_w,
                                                                          vmax_w, vlane_u);
                                }
                                if (!always_fast_i32) w_tracker.set_from_vlane(vlane_u, kMaxSafeSumW);
                            }
                        }
                    }
                }

                if (i < end_i && end_i == total_len) {
                    int const cnt = end_i - i;
                    for (int k = 0; k < cnt; ++k) {
                        const int16_t *rk = reg + (i + k);
                        int64_t dot = 0;
                        for (int j = 0; j < T; ++j) dot += static_cast<int64_t>(w[j]) * static_cast<int64_t>(rk[j]);
                        int64_t const pred = scale_pred_q15_bi(dot, shift_s);
                        out_sig[i + k] = in_sig[i + k] - pred;
                    }
                }

                state.E = E;
                state.err_ema = err_ema;
                state.pos = end_i;
            }
        }

        template <int B, bool FastShift, bool Leak>
        void dispatch_huber_encode_taps_avx2_leak(const int64_t *in_sig, const int16_t *reg, int64_t *out_sig,
                                                  int start_i, int end_i, int total_len, const HuberNlmsStage &st,
                                                  HuberNlmsState &state) {
            switch (st.tap_code & 7u) {
            case 0u:
                run_huber_nlms_encode_range_avx2_core<16, B, FastShift, Leak>(in_sig, reg, out_sig, start_i, end_i,
                                                                              total_len, st, state);
                break;
            case 1u:
            case 6u:
                run_huber_nlms_encode_range_avx2_core<32, B, FastShift, Leak>(in_sig, reg, out_sig, start_i, end_i,
                                                                              total_len, st, state);
                break;
            case 2u:
            case 7u:
                run_huber_nlms_encode_range_avx2_core<64, B, FastShift, Leak>(in_sig, reg, out_sig, start_i, end_i,
                                                                              total_len, st, state);
                break;
            case 3u:
                run_huber_nlms_encode_range_avx2_core<128, B, FastShift, Leak>(in_sig, reg, out_sig, start_i, end_i,
                                                                               total_len, st, state);
                break;
            case 4u:
                run_huber_nlms_encode_range_avx2_core<256, B, FastShift, Leak>(in_sig, reg, out_sig, start_i, end_i,
                                                                               total_len, st, state);
                break;
            default:
                run_huber_nlms_encode_range_avx2_core<512, B, FastShift, Leak>(in_sig, reg, out_sig, start_i, end_i,
                                                                               total_len, st, state);
                break;
            }
        }

        template <int B, bool FastShift>
        void dispatch_huber_encode_taps_avx2(const int64_t *in_sig, const int16_t *reg, int64_t *out_sig, int start_i,
                                             int end_i, int total_len, const HuberNlmsStage &st,
                                             HuberNlmsState &state) {
            if (st.leak) {
                dispatch_huber_encode_taps_avx2_leak<B, FastShift, true>(in_sig, reg, out_sig, start_i, end_i,
                                                                         total_len, st, state);
            } else {
                dispatch_huber_encode_taps_avx2_leak<B, FastShift, false>(in_sig, reg, out_sig, start_i, end_i,
                                                                          total_len, st, state);
            }
        }
#elif TAK_ARM_NEON
        template <bool FastShift>
        void run_huber_nlms_encode_range_neon_16_b1(const int64_t *__restrict in_sig, const int16_t *__restrict reg,
                                                    int64_t *__restrict out_sig, int start_i, int end_i,
                                                    const HuberNlmsStage &st, HuberNlmsState &state) {
            constexpr int T = 16;
            int64_t const mu_q10 = kHuberMu[st.mu_code & 7u];
            int const shift_s = static_cast<int>(st.shift_s);
            int const fast_rsh = 15 - shift_s;
            int64_t const fast_rbias = (fast_rsh > 0) ? (1LL << (fast_rsh - 1)) : 0LL;
            uint64_t const reg_eps = 16ULL << (st.init_reg_code & 0x0Fu);
            int const huber_q2 = (st.huber_code == 0u) ? 0 : (6 + 2 * static_cast<int>(st.huber_code - 1u));
            bool const leak = st.leak;

            int16x8_t vw0 = vld1q_s16(state.w);
            int16x8_t vw1 = vld1q_s16(state.w + 8);
            int16x8_t const vmin_w = vdupq_n_s16(-16384);
            int16x8_t const vmax_w = vdupq_n_s16(16384);
            uint64_t E = state.E;
            uint64_t err_ema = state.err_ema;

            for (int i = start_i; i < end_i; ++i) {
                int16x8_t const vx0 = vld1q_s16(reg + i);
                int16x8_t const vx1 = vld1q_s16(reg + i + 8);
                int32x4_t acc = vmlal_high_s16(vmull_s16(vget_low_s16(vw0), vget_low_s16(vx0)), vw0, vx0);
                acc = vmlal_high_s16(vmlal_s16(acc, vget_low_s16(vw1), vget_low_s16(vx1)), vw1, vx1);
                int64_t const dot = vaddvq_s64(vpaddlq_s32(acc));
                int64_t const pred = FastShift ? ((dot + fast_rbias) >> fast_rsh) : scale_pred_q15_bi(dot, shift_s);
                int64_t const r_val = in_sig[i] - pred;
                out_sig[i] = r_val;

                uint64_t const E_blk = (E >> 6) + reg_eps;
                int const bw = static_cast<int>(std::bit_width(E_blk));
                int64_t const inv_mul =
                    mu_q10 * static_cast<int64_t>(kRecipQ15[static_cast<size_t>((E_blk >> (bw - 5)) & 15ULL)]);
                int64_t const r_s =
                    FastShift ? std::clamp<int64_t>(r_val >> shift_s, -65535LL, 65535LL) : scale_err_bi(r_val, shift_s);
                int64_t r_clip = r_s;
                if (huber_q2 > 0) {
                    int64_t const thresh =
                        std::max<int64_t>(4LL, static_cast<int64_t>((err_ema * static_cast<uint64_t>(huber_q2)) >> 6));
                    r_clip = std::clamp(r_s, -thresh, thresh);
                    err_ema = ((err_ema * 31ULL) + (static_cast<uint64_t>(r_s < 0 ? -r_s : r_s) << 4) + 16ULL) >> 5;
                }
                int16_t const gk = static_cast<int16_t>(std::clamp<int64_t>((r_clip * inv_mul) >> bw, -4096LL, 4096LL));
                int64_t const x_out = reg[i];
                int64_t const x_in = reg[i + T];
                E = E + static_cast<uint64_t>(x_in * x_in) - static_cast<uint64_t>(x_out * x_out);
                if (leak || gk != 0) {
                    if (leak) {
                        vw0 = vsubq_s16(vw0, vshrq_n_s16(vw0, 10));
                        vw1 = vsubq_s16(vw1, vshrq_n_s16(vw1, 10));
                    }
                    int16x8_t const vg = vdupq_n_s16(gk);
                    vw0 = vminq_s16(vmaxq_s16(vqaddq_s16(vw0, vqrdmulhq_s16(vx0, vg)), vmin_w), vmax_w);
                    vw1 = vminq_s16(vmaxq_s16(vqaddq_s16(vw1, vqrdmulhq_s16(vx1, vg)), vmin_w), vmax_w);
                }
            }
            vst1q_s16(state.w, vw0);
            vst1q_s16(state.w + 8, vw1);
            state.E = E;
            state.err_ema = err_ema;
            state.pos = end_i;
        }

        template <int T, int B, bool FastShift>
        void run_huber_nlms_encode_range_neon_core(const int64_t *__restrict in_sig, const int16_t *__restrict reg,
                                                   int64_t *__restrict out_sig, int start_i, int end_i, int total_len,
                                                   const HuberNlmsStage &st, HuberNlmsState &state) {
            int64_t const mu_q10 = kHuberMu[st.mu_code & 7u];
            int const shift_s = static_cast<int>(st.shift_s);
            int const fast_rsh = FastShift ? (15 - shift_s) : 15;
            int64_t const fast_rbias = 1LL << (fast_rsh - 1);
            bool const pred_rsh_fast = (shift_s < 15);
            int const pred_rsh = pred_rsh_fast ? (15 - shift_s) : 0;
            int64_t const pred_rbias = pred_rsh_fast ? (1LL << (pred_rsh - 1)) : 0LL;
            bool const err_neg = (shift_s < 0);
            int const err_lsh = err_neg ? -shift_s : 0;
            uint64_t const reg_eps = 16ULL << (st.init_reg_code & 0x0Fu);
            int const huber_q2 = (st.huber_code == 0u) ? 0 : (6 + 2 * static_cast<int>(st.huber_code - 1u));
            bool const leak = st.leak;

            int16_t *__restrict w = state.w;
            int16x8_t const vmin_w = vdupq_n_s16(-16384);
            int16x8_t const vmax_w = vdupq_n_s16(16384);
            uint64_t E = state.E;
            uint64_t err_ema = state.err_ema;

            int i = start_i;
            for (; i + B <= end_i; i += B) {
                int64_t p0 = 0, p1 = 0, p2 = 0, p3 = 0, p4 = 0, p5 = 0, p6 = 0, p7 = 0;
                const int16_t *__restrict r0 = reg + i;
                if constexpr (B == 8) {
                    int64x2_t s0 = vdupq_n_s64(0), s1 = vdupq_n_s64(0), s2 = vdupq_n_s64(0), s3 = vdupq_n_s64(0);
                    int64x2_t s4 = vdupq_n_s64(0), s5 = vdupq_n_s64(0), s6 = vdupq_n_s64(0), s7 = vdupq_n_s64(0);
                    for (int c = 0; c < T; c += 32) {
                        constexpr int chunk = (T < 32) ? T : 32;
                        int32x4_t a0 = vdupq_n_s32(0), a1 = vdupq_n_s32(0), a2 = vdupq_n_s32(0), a3 = vdupq_n_s32(0);
                        int32x4_t a4 = vdupq_n_s32(0), a5 = vdupq_n_s32(0), a6 = vdupq_n_s32(0), a7 = vdupq_n_s32(0);
                        for (int j = c; j < c + chunk; j += 8) {
                            int16x8_t const vw = vld1q_s16(w + j);
                            int16x4_t const vw_lo = vget_low_s16(vw);
                            int16x8_t const vx0 = vld1q_s16(r0 + j);
                            int16x8_t const vx8 = vld1q_s16(r0 + j + 8);
                            int16x8_t const vx1 = vextq_s16(vx0, vx8, 1);
                            int16x8_t const vx2 = vextq_s16(vx0, vx8, 2);
                            int16x8_t const vx3 = vextq_s16(vx0, vx8, 3);
                            int16x8_t const vx4 = vextq_s16(vx0, vx8, 4);
                            int16x8_t const vx5 = vextq_s16(vx0, vx8, 5);
                            int16x8_t const vx6 = vextq_s16(vx0, vx8, 6);
                            int16x8_t const vx7 = vextq_s16(vx0, vx8, 7);
                            a0 = vmlal_high_s16(vmlal_s16(a0, vw_lo, vget_low_s16(vx0)), vw, vx0);
                            a1 = vmlal_high_s16(vmlal_s16(a1, vw_lo, vget_low_s16(vx1)), vw, vx1);
                            a2 = vmlal_high_s16(vmlal_s16(a2, vw_lo, vget_low_s16(vx2)), vw, vx2);
                            a3 = vmlal_high_s16(vmlal_s16(a3, vw_lo, vget_low_s16(vx3)), vw, vx3);
                            a4 = vmlal_high_s16(vmlal_s16(a4, vw_lo, vget_low_s16(vx4)), vw, vx4);
                            a5 = vmlal_high_s16(vmlal_s16(a5, vw_lo, vget_low_s16(vx5)), vw, vx5);
                            a6 = vmlal_high_s16(vmlal_s16(a6, vw_lo, vget_low_s16(vx6)), vw, vx6);
                            a7 = vmlal_high_s16(vmlal_s16(a7, vw_lo, vget_low_s16(vx7)), vw, vx7);
                        }
                        s0 = vpadalq_s32(s0, a0);
                        s1 = vpadalq_s32(s1, a1);
                        s2 = vpadalq_s32(s2, a2);
                        s3 = vpadalq_s32(s3, a3);
                        s4 = vpadalq_s32(s4, a4);
                        s5 = vpadalq_s32(s5, a5);
                        s6 = vpadalq_s32(s6, a6);
                        s7 = vpadalq_s32(s7, a7);
                    }
                    p0 = vaddvq_s64(s0);
                    p1 = vaddvq_s64(s1);
                    p2 = vaddvq_s64(s2);
                    p3 = vaddvq_s64(s3);
                    p4 = vaddvq_s64(s4);
                    p5 = vaddvq_s64(s5);
                    p6 = vaddvq_s64(s6);
                    p7 = vaddvq_s64(s7);
                } else {
                    int64x2_t s0 = vdupq_n_s64(0), s1 = vdupq_n_s64(0), s2 = vdupq_n_s64(0), s3 = vdupq_n_s64(0);
                    for (int c = 0; c < T; c += 32) {
                        constexpr int chunk = (T < 32) ? T : 32;
                        int32x4_t a0 = vdupq_n_s32(0), a1 = vdupq_n_s32(0), a2 = vdupq_n_s32(0), a3 = vdupq_n_s32(0);
                        for (int j = c; j < c + chunk; j += 8) {
                            int16x8_t const vw = vld1q_s16(w + j);
                            int16x4_t const vw_lo = vget_low_s16(vw);
                            int16x8_t const vx0 = vld1q_s16(r0 + j);
                            int16x8_t const vx8 = vld1q_s16(r0 + j + 8);
                            int16x8_t const vx1 = vextq_s16(vx0, vx8, 1);
                            int16x8_t const vx2 = vextq_s16(vx0, vx8, 2);
                            int16x8_t const vx3 = vextq_s16(vx0, vx8, 3);
                            a0 = vmlal_high_s16(vmlal_s16(a0, vw_lo, vget_low_s16(vx0)), vw, vx0);
                            a1 = vmlal_high_s16(vmlal_s16(a1, vw_lo, vget_low_s16(vx1)), vw, vx1);
                            a2 = vmlal_high_s16(vmlal_s16(a2, vw_lo, vget_low_s16(vx2)), vw, vx2);
                            a3 = vmlal_high_s16(vmlal_s16(a3, vw_lo, vget_low_s16(vx3)), vw, vx3);
                        }
                        s0 = vpadalq_s32(s0, a0);
                        s1 = vpadalq_s32(s1, a1);
                        s2 = vpadalq_s32(s2, a2);
                        s3 = vpadalq_s32(s3, a3);
                    }
                    p0 = vaddvq_s64(s0);
                    p1 = vaddvq_s64(s1);
                    p2 = vaddvq_s64(s2);
                    p3 = vaddvq_s64(s3);
                }

                uint64_t const E_blk = (E >> 6) + reg_eps;
                int const bw = static_cast<int>(std::bit_width(E_blk));
                int64_t const inv_mul =
                    mu_q10 * static_cast<int64_t>(kRecipQ15[static_cast<size_t>((E_blk >> (bw - 5)) & 15ULL)]);
                int64_t const thresh =
                    (huber_q2 > 0)
                        ? std::max<int64_t>(4LL, static_cast<int64_t>((err_ema * static_cast<uint64_t>(huber_q2)) >> 6))
                        : 65535LL;
                int16_t g_blk[B]{};
                int any_nz = 0;
                uint64_t abs_sum = 0ULL;
                auto step_k = [&](int k, int64_t pk) noexcept {
                    int64_t pred = 0;
                    int64_t r_val = 0;
                    int64_t r_s = 0;
                    if constexpr (FastShift) {
                        pred = (pk + fast_rbias) >> fast_rsh;
                        r_val = in_sig[i + k] - pred;
                        r_s = std::clamp<int64_t>(r_val >> shift_s, -65535LL, 65535LL);
                    } else {
                        pred = pred_rsh_fast ? ((pk + pred_rbias) >> pred_rsh) : scale_pred_q15_bi(pk, shift_s);
                        r_val = in_sig[i + k] - pred;
                        if (err_neg) {
                            int64_t const rc = std::clamp<int64_t>(r_val, -65535LL, 65535LL);
                            r_s = std::clamp<int64_t>(static_cast<int64_t>(static_cast<uint64_t>(rc) << err_lsh),
                                                      -65535LL, 65535LL);
                        } else {
                            r_s = std::clamp<int64_t>(r_val >> shift_s, -65535LL, 65535LL);
                        }
                    }
                    out_sig[i + k] = r_val;
                    abs_sum += static_cast<uint64_t>(r_s < 0 ? -r_s : r_s);
                    int64_t const r_clip = std::clamp(r_s, -thresh, thresh);
                    int16_t const gk =
                        static_cast<int16_t>(std::clamp<int64_t>((r_clip * inv_mul) >> bw, -4096LL, 4096LL));
                    g_blk[k] = gk;
                    any_nz |= gk;
                };
                if constexpr (B == 8) {
                    step_k(0, p0);
                    step_k(1, p1);
                    step_k(2, p2);
                    step_k(3, p3);
                    step_k(4, p4);
                    step_k(5, p5);
                    step_k(6, p6);
                    step_k(7, p7);
                    int16x8_t const v_in = vld1q_s16(reg + i + T);
                    int16x8_t const v_out = vld1q_s16(r0);
                    int32x4_t const sq_in =
                        vmlal_high_s16(vmull_s16(vget_low_s16(v_in), vget_low_s16(v_in)), v_in, v_in);
                    int32x4_t const sq_out =
                        vmlal_high_s16(vmull_s16(vget_low_s16(v_out), vget_low_s16(v_out)), v_out, v_out);
                    int64_t const ed = vaddvq_s64(vsubq_s64(vpaddlq_s32(sq_in), vpaddlq_s32(sq_out)));
                    E = static_cast<uint64_t>(static_cast<int64_t>(E) + ed);
                    if (huber_q2 > 0) err_ema = ((err_ema * 3ULL) + (abs_sum << 1) + 2ULL) >> 2;
                } else {
                    step_k(0, p0);
                    step_k(1, p1);
                    step_k(2, p2);
                    step_k(3, p3);
                    int16x4_t const v_in = vld1_s16(reg + i + T);
                    int16x4_t const v_out = vld1_s16(r0);
                    int32x4_t const sq_in = vmull_s16(v_in, v_in);
                    int32x4_t const sq_out = vmull_s16(v_out, v_out);
                    int64_t const ed = vaddvq_s64(vsubq_s64(vpaddlq_s32(sq_in), vpaddlq_s32(sq_out)));
                    E = static_cast<uint64_t>(static_cast<int64_t>(E) + ed);
                    if (huber_q2 > 0) err_ema = ((err_ema * 7ULL) + (abs_sum << 2) + 4ULL) >> 3;
                }
                if (leak || any_nz != 0) {
                    int nz_off[B];
                    int16x8_t nz_vg[B];
                    int nz_cnt = 0;
                    for (int k = 0; k < B; ++k) {
                        if (g_blk[k] != 0) {
                            nz_off[nz_cnt] = k;
                            nz_vg[nz_cnt] = vdupq_n_s16(g_blk[k]);
                            ++nz_cnt;
                        }
                    }
                    if (nz_cnt == 0) {
                        for (int j = 0; j < T; j += 8) {
                            int16x8_t vw = vld1q_s16(w + j);
                            vw = vsubq_s16(vw, vshrq_n_s16(vw, 10));
                            vw = vminq_s16(vmaxq_s16(vw, vmin_w), vmax_w);
                            vst1q_s16(w + j, vw);
                        }
                    } else if (nz_cnt < 8) {
                        for (int j = 0; j < T; j += 8) {
                            int16x8_t vw = vld1q_s16(w + j);
                            if (leak) vw = vsubq_s16(vw, vshrq_n_s16(vw, 10));
                            int16x8_t dw = vdupq_n_s16(0);
                            for (int u = 0; u < nz_cnt; ++u) {
                                dw = vaddq_s16(dw, vqrdmulhq_s16(vld1q_s16(r0 + j + nz_off[u]), nz_vg[u]));
                            }
                            vw = vminq_s16(vmaxq_s16(vqaddq_s16(vw, dw), vmin_w), vmax_w);
                            vst1q_s16(w + j, vw);
                        }
                    } else if constexpr (B == 8) {
                        int16x8_t const vg0 = nz_vg[0], vg1 = nz_vg[1], vg2 = nz_vg[2], vg3 = nz_vg[3];
                        int16x8_t const vg4 = nz_vg[4], vg5 = nz_vg[5], vg6 = nz_vg[6], vg7 = nz_vg[7];
                        for (int j = 0; j < T; j += 8) {
                            int16x8_t vw = vld1q_s16(w + j);
                            if (leak) vw = vsubq_s16(vw, vshrq_n_s16(vw, 10));
                            int16x8_t const vx0 = vld1q_s16(r0 + j), vx8 = vld1q_s16(r0 + j + 8);
                            int16x8_t const d01 =
                                vaddq_s16(vqrdmulhq_s16(vx0, vg0), vqrdmulhq_s16(vextq_s16(vx0, vx8, 1), vg1));
                            int16x8_t const d23 = vaddq_s16(vqrdmulhq_s16(vextq_s16(vx0, vx8, 2), vg2),
                                                            vqrdmulhq_s16(vextq_s16(vx0, vx8, 3), vg3));
                            int16x8_t const d45 = vaddq_s16(vqrdmulhq_s16(vextq_s16(vx0, vx8, 4), vg4),
                                                            vqrdmulhq_s16(vextq_s16(vx0, vx8, 5), vg5));
                            int16x8_t const d67 = vaddq_s16(vqrdmulhq_s16(vextq_s16(vx0, vx8, 6), vg6),
                                                            vqrdmulhq_s16(vextq_s16(vx0, vx8, 7), vg7));
                            int16x8_t const dw = vaddq_s16(vaddq_s16(d01, d23), vaddq_s16(d45, d67));
                            vw = vminq_s16(vmaxq_s16(vqaddq_s16(vw, dw), vmin_w), vmax_w);
                            vst1q_s16(w + j, vw);
                        }
                    }
                }
            }
            if (i < end_i && end_i == total_len) {
                for (int k = 0; k < end_i - i; ++k) {
                    const int16_t *rk = reg + (i + k);
                    int64_t dot = 0;
                    for (int j = 0; j < T; ++j) dot += static_cast<int64_t>(w[j]) * static_cast<int64_t>(rk[j]);
                    out_sig[i + k] = in_sig[i + k] - scale_pred_q15_bi(dot, shift_s);
                }
            }
            state.E = E;
            state.err_ema = err_ema;
            state.pos = end_i;
        }

        template <int B, bool FastShift>
        void dispatch_huber_encode_taps_neon(const int64_t *in_sig, const int16_t *reg, int64_t *out_sig, int start_i,
                                             int end_i, int total_len, const HuberNlmsStage &st,
                                             HuberNlmsState &state) {
            switch (st.tap_code & 7u) {
            case 0u:
                run_huber_nlms_encode_range_neon_core<16, B, FastShift>(in_sig, reg, out_sig, start_i, end_i, total_len,
                                                                        st, state);
                break;
            case 1u:
            case 6u:
                run_huber_nlms_encode_range_neon_core<32, B, FastShift>(in_sig, reg, out_sig, start_i, end_i, total_len,
                                                                        st, state);
                break;
            case 2u:
            case 7u:
                run_huber_nlms_encode_range_neon_core<64, B, FastShift>(in_sig, reg, out_sig, start_i, end_i, total_len,
                                                                        st, state);
                break;
            case 3u:
                run_huber_nlms_encode_range_neon_core<128, B, FastShift>(in_sig, reg, out_sig, start_i, end_i,
                                                                         total_len, st, state);
                break;
            case 4u:
                run_huber_nlms_encode_range_neon_core<256, B, FastShift>(in_sig, reg, out_sig, start_i, end_i,
                                                                         total_len, st, state);
                break;
            default:
                run_huber_nlms_encode_range_neon_core<512, B, FastShift>(in_sig, reg, out_sig, start_i, end_i,
                                                                         total_len, st, state);
                break;
            }
        }
#endif
    } // namespace

    void run_huber_nlms_encode_range(const int64_t *in_sig, const int16_t *reg, int64_t *out_sig, int start_i,
                                     int end_i, int total_len, const HuberNlmsStage &st, HuberNlmsState &state) {
        if (start_i >= end_i) return;
#if TAK_X86_SIMD
        if (takx::simd::cpu_supports_avx2()) {
            int const B = huber_stage_block_size(st);
            bool const fast_shift = (st.shift_s >= 0 && st.shift_s < 15);
            if (B == 1) {
                if (fast_shift)
                    run_huber_nlms_encode_range_avx2_16_b1<true>(in_sig, reg, out_sig, start_i, end_i, st, state);
                else
                    run_huber_nlms_encode_range_avx2_16_b1<false>(in_sig, reg, out_sig, start_i, end_i, st, state);
                return;
            }
            if (B == 4) {
                if (fast_shift)
                    dispatch_huber_encode_taps_avx2<4, true>(in_sig, reg, out_sig, start_i, end_i, total_len, st,
                                                             state);
                else
                    dispatch_huber_encode_taps_avx2<4, false>(in_sig, reg, out_sig, start_i, end_i, total_len, st,
                                                              state);
            } else {
                if (fast_shift)
                    dispatch_huber_encode_taps_avx2<8, true>(in_sig, reg, out_sig, start_i, end_i, total_len, st,
                                                             state);
                else
                    dispatch_huber_encode_taps_avx2<8, false>(in_sig, reg, out_sig, start_i, end_i, total_len, st,
                                                              state);
            }
            return;
        }
#elif TAK_ARM_NEON
        if (!takx::simd::simd_disabled()) {
            int const B = huber_stage_block_size(st);
            bool const fast_shift = (st.shift_s >= 0 && st.shift_s < 15);
            if (B == 1) {
                if ((st.tap_code & 7u) == 0u) {
                    if (fast_shift)
                        run_huber_nlms_encode_range_neon_16_b1<true>(in_sig, reg, out_sig, start_i, end_i, st, state);
                    else
                        run_huber_nlms_encode_range_neon_16_b1<false>(in_sig, reg, out_sig, start_i, end_i, st, state);
                    return;
                }
            } else if (B == 4) {
                if (fast_shift)
                    dispatch_huber_encode_taps_neon<4, true>(in_sig, reg, out_sig, start_i, end_i, total_len, st,
                                                             state);
                else
                    dispatch_huber_encode_taps_neon<4, false>(in_sig, reg, out_sig, start_i, end_i, total_len, st,
                                                              state);
                return;
            } else {
                if (fast_shift)
                    dispatch_huber_encode_taps_neon<8, true>(in_sig, reg, out_sig, start_i, end_i, total_len, st,
                                                             state);
                else
                    dispatch_huber_encode_taps_neon<8, false>(in_sig, reg, out_sig, start_i, end_i, total_len, st,
                                                              state);
                return;
            }
        }
#endif
        run_huber_nlms_encode_range_scalar(in_sig, reg, out_sig, start_i, end_i, total_len, st, state);
    }

} // namespace takx::detail
