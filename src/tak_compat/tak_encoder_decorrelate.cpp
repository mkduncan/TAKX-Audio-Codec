// SPDX-License-Identifier: LGPL-2.1-or-later
// parts mirror FFmpeg libavcodec/takdec.c and takdsp.c, Copyright (c) 2012, 2015 Paul B Mahol
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/tak_encoder_decorrelate.cpp
#include "tak_decoder/simd_dot.hpp"
#include "tak_encoder/decorrelate.hpp"
#include "tak_encoder/encoder.hpp"
#include "tak_encoder/filter.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace takenc {
    namespace {
        // takc.exe wraps the modes 4/5 source to int16 before scaling it
        inline uint32_t scale_source_u32(int32_t x, int shift, int factor) {
            int32_t const s = static_cast<int16_t>(x >> shift);
            return static_cast<uint32_t>((factor * s + 128) >> 8) << shift;
        }

        // takc.exe saturates the modes 6/7 history to int16
        inline int16_t saturate_int16(int32_t x) {
            return static_cast<int16_t>(std::clamp(x, -32768, 32767));
        }

        inline int32_t clip_intp2_13(int32_t a) {
            if (((static_cast<unsigned>(a) + (1u << 13)) & ~((2u << 13) - 1u)) != 0u) {
                return (a < 0 ? -1 : 0) ^ ((1 << 13) - 1);
            }
            return a;
        }

        // smallest shift that brings every x >> shift inside int16, where all decoders agree on modes 4-7
        int min_int16_shift(const int32_t *x, int len) {
            int32_t peak = 0;
            for (int i = 1; i < len; i++) {
                peak = std::max(peak, x[i] < 0 ? ~x[i] : x[i]);
            }
            int shift = 0;
            while ((peak >> shift) > 32767) shift++;
            return shift;
        }

        int compute_optimal_factor(const int32_t *pred_source, const int32_t *target, int len, int shift) {
            // Decoder computes: (((factor * int16(src >> shift)) + 128) >> 8) << shift.
            // Scaling target by 1 / (1 << shift) matches the decoder's left-shift back.
            double const inv_scale = 1.0 / static_cast<double>(1u << shift);
            double sum_p2 = 0.0;
            double sum_pt = 0.0;
            for (int i = 1; i < len; i++) {
                double const p = static_cast<double>(static_cast<int16_t>(pred_source[i] >> shift));
                double const t = static_cast<double>(target[i]) * inv_scale;
                sum_p2 += p * p;
                sum_pt += p * t;
            }
            if (sum_p2 < 1.0) return 0;
            double const factor_d = (sum_pt / sum_p2) * 256.0;
            int factor = static_cast<int>(std::llround(std::clamp(factor_d, -512.0, 511.0)));
            return std::clamp(factor, -512, 511);
        }

        // IRLS L1-weighted factor (optimizes Laplacian/Rice entropy rather than L2 outliers).
        int compute_irls_factor(const int32_t *pred_source, const int32_t *target, int len, int shift, int init_fac) {
            double const inv_scale = 1.0 / static_cast<double>(1u << shift);
            double a = static_cast<double>(init_fac) / 256.0;
            for (int iter = 0; iter < 3; iter++) {
                double sum_abs = 0.0;
                for (int i = 1; i < len; i++) {
                    double const p = static_cast<double>(static_cast<int16_t>(pred_source[i] >> shift));
                    double const t = static_cast<double>(target[i]) * inv_scale;
                    sum_abs += std::abs(a * p - t);
                }
                double const eps = std::max(1.0, 0.25 * (sum_abs / static_cast<double>(std::max(1, len - 1))));
                double num = 0.0, den = 0.0;
                for (int i = 1; i < len; i++) {
                    double const p = static_cast<double>(static_cast<int16_t>(pred_source[i] >> shift));
                    double const t = static_cast<double>(target[i]) * inv_scale;
                    double const w = 1.0 / (eps + std::abs(a * p - t));
                    num += w * p * t;
                    den += w * p * p;
                }
                if (den < 1e-6) break;
                a = std::clamp(num / den, -2.0, 511.0 / 256.0);
            }
            int const fac = static_cast<int>(std::llround(a * 256.0));
            return std::clamp(fac, -512, 511);
        }

        // Fit a lightweight order-8 Levinson AR analysis filter A(z) = 1 + sum a[k] z^{-(k+1)}
        // on `src` so cross-channel decorrelators optimize post-LPC (whitened) residual entropy.
        int fit_prewhitening_lpc8(const double *src, int n, double a_out[8]) {
            if (n < 64) return 0;
            constexpr int P = 8;
            double r[P + 1]{};
            takdecomp::simd::autocorr_range_d_simd(src, n, r, 0, P);
            if (r[0] <= 1e-6 || !std::isfinite(r[0])) return 0;
            r[0] *= 1.0001; // mild ridge for clean stability
            double a[P]{};
            double a_prev[P]{};
            double E = r[0];
            int ord = 0;
            for (int i = 0; i < P; ++i) {
                double sum = r[i + 1];
                for (int j = 0; j < i; ++j) sum += a_prev[j] * r[i - j];
                double k = -sum / E;
                if (!std::isfinite(k) || std::abs(k) >= 0.995) break;
                for (int j = 0; j < i; ++j) a[j] = a_prev[j] + k * a_prev[i - 1 - j];
                a[i] = k;
                E *= (1.0 - k * k);
                if (E <= 1e-12) break;
                for (int j = 0; j <= i; ++j) a_prev[j] = a[j];
                ord = i + 1;
            }
            for (int j = 0; j < ord; ++j) a_out[j] = a_prev[j];
            return ord;
        }

        // Prewhitened L2/IRLS optimal factor for TAK modes 4 & 5: aligns the inter-channel
        // scale with the high-frequency spectrum left after channel LPC instead of bass energy.
        int compute_prewhitened_factor(const int32_t *pred_source, const int32_t *target, int len, int shift) {
            int const n = len - 1;
            if (n < 64) return 0;
            double const inv_scale = 1.0 / static_cast<double>(1u << shift);
            std::vector<double> p_buf(static_cast<size_t>(n));
            std::vector<double> t_buf(static_cast<size_t>(n));
            for (int i = 0; i < n; ++i) {
                p_buf[static_cast<size_t>(i)] = static_cast<double>(static_cast<int16_t>(pred_source[i + 1] >> shift));
                t_buf[static_cast<size_t>(i)] = static_cast<double>(target[i + 1]) * inv_scale;
            }
            double a[8]{};
            int const ord = fit_prewhitening_lpc8(p_buf.data(), n, a);
            if (ord <= 0) return 0;

            std::vector<double> pw(static_cast<size_t>(n - ord));
            std::vector<double> tw(static_cast<size_t>(n - ord));
            double sum_p2 = 0.0, sum_pt = 0.0;
            for (int i = ord; i < n; ++i) {
                double wp = p_buf[static_cast<size_t>(i)];
                double wt = t_buf[static_cast<size_t>(i)];
                for (int k = 0; k < ord; ++k) {
                    wp += a[k] * p_buf[static_cast<size_t>(i - 1 - k)];
                    wt += a[k] * t_buf[static_cast<size_t>(i - 1 - k)];
                }
                pw[static_cast<size_t>(i - ord)] = wp;
                tw[static_cast<size_t>(i - ord)] = wt;
                sum_p2 += wp * wp;
                sum_pt += wp * wt;
            }
            if (sum_p2 < 1.0) return 0;
            double fac = std::clamp(sum_pt / sum_p2, -2.0, 511.0 / 256.0);
            int const m = n - ord;
            for (int it = 0; it < 2; ++it) {
                double sa = 0.0;
                for (int i = 0; i < m; ++i)
                    sa += std::abs(fac * pw[static_cast<size_t>(i)] - tw[static_cast<size_t>(i)]);
                double const eps = std::max(1.0, 0.25 * (sa / static_cast<double>(std::max(1, m))));
                double num = 0.0, den = 0.0;
                for (int i = 0; i < m; ++i) {
                    double const wp = pw[static_cast<size_t>(i)];
                    double const wt = tw[static_cast<size_t>(i)];
                    double const w = 1.0 / (eps + std::abs(fac * wp - wt));
                    num += w * wp * wt;
                    den += w * wp * wp;
                }
                if (den < 1e-6) break;
                fac = std::clamp(num / den, -2.0, 511.0 / 256.0);
            }
            return std::clamp(static_cast<int>(std::llround(fac * 256.0)), -512, 511);
        }

        bool solve_linear_system(int n, std::vector<double> &A, std::vector<double> &b, std::vector<double> &x) {
            for (int i = 0; i < n; i++) {
                int pivot = i;
                for (int j = i + 1; j < n; j++) {
                    if (std::abs(A[static_cast<size_t>(j) * static_cast<size_t>(n) + static_cast<size_t>(i)]) >
                        std::abs(A[static_cast<size_t>(pivot) * static_cast<size_t>(n) + static_cast<size_t>(i)])) {
                        pivot = j;
                    }
                }
                if (pivot != i) {
                    for (int j = i; j < n; j++) {
                        std::swap(A[static_cast<size_t>(i) * static_cast<size_t>(n) + static_cast<size_t>(j)],
                                  A[static_cast<size_t>(pivot) * static_cast<size_t>(n) + static_cast<size_t>(j)]);
                    }
                    std::swap(b[static_cast<size_t>(i)], b[static_cast<size_t>(pivot)]);
                }
                if (std::abs(A[static_cast<size_t>(i) * static_cast<size_t>(n) + static_cast<size_t>(i)]) < 1e-12) {
                    return false;
                }
                double const inv_diag =
                    1.0 / A[static_cast<size_t>(i) * static_cast<size_t>(n) + static_cast<size_t>(i)];
                for (int j = i + 1; j < n; j++) {
                    double const factor =
                        A[static_cast<size_t>(j) * static_cast<size_t>(n) + static_cast<size_t>(i)] * inv_diag;
                    for (int k = i; k < n; k++) {
                        A[static_cast<size_t>(j) * static_cast<size_t>(n) + static_cast<size_t>(k)] -=
                            factor * A[static_cast<size_t>(i) * static_cast<size_t>(n) + static_cast<size_t>(k)];
                    }
                    b[static_cast<size_t>(j)] -= factor * b[static_cast<size_t>(i)];
                }
            }
            for (int i = n - 1; i >= 0; i--) {
                double sum = 0.0;
                for (int j = i + 1; j < n; j++) {
                    sum += A[static_cast<size_t>(i) * static_cast<size_t>(n) + static_cast<size_t>(j)] *
                           x[static_cast<size_t>(j)];
                }
                x[static_cast<size_t>(i)] = (b[static_cast<size_t>(i)] - sum) /
                                            A[static_cast<size_t>(i) * static_cast<size_t>(n) + static_cast<size_t>(i)];
            }
            return true;
        }

        bool compute_cross_fir_variants(const int32_t *target, const int32_t *source, int len, int K, int shift,
                                        std::vector<std::vector<int>> &filters_out) {
            filters_out.clear();
            // Modes 6/7 skip sample 0 and predict target[1 + K/2 + i] from
            // saturate_int16(source[1 + i + m] >> shift), scaling the result back by (1 << shift).
            int const n = len - 1;
            int const count = n - (K - 1);
            if (count <= 0) return false;

            const int32_t *s_base = source + 1;
            const int32_t *t_base = target + 1 + K / 2;
            double const inv_scale = 1.0 / static_cast<double>(1u << shift);

            std::vector<double> s_buf(static_cast<size_t>(n));
            for (int i = 0; i < n; i++) {
                s_buf[static_cast<size_t>(i)] = static_cast<double>(saturate_int16(s_base[i] >> shift));
            }
            std::vector<double> t_buf(static_cast<size_t>(count));
            for (int i = 0; i < count; i++) {
                t_buf[static_cast<size_t>(i)] = static_cast<double>(t_base[i]) * inv_scale;
            }

            std::vector<double> R_base(static_cast<size_t>(K * K), 0.0);
            std::vector<double> C_base(static_cast<size_t>(K), 0.0);

            // Compute RHS C[0..K-1] in O(K*N).
            for (int m = 0; m < K; m++) {
                double s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0;
                const double *sm = s_buf.data() + m;
                int i = 0;
                for (; i + 3 < count; i += 4) {
                    s0 += t_buf[static_cast<size_t>(i)] * sm[i];
                    s1 += t_buf[static_cast<size_t>(i) + size_t{1}] * sm[i + 1];
                    s2 += t_buf[static_cast<size_t>(i) + size_t{2}] * sm[i + 2];
                    s3 += t_buf[static_cast<size_t>(i) + size_t{3}] * sm[i + 3];
                }
                double sum_c = (s0 + s1) + (s2 + s3);
                for (; i < count; i++) sum_c += t_buf[static_cast<size_t>(i)] * sm[i];
                C_base[static_cast<size_t>(m)] = sum_c;
            }

            // Compute R[m, j] in O(K*N) via shift recurrence.
            for (int d = 0; d < K; d++) {
                double s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0;
                const double *sd = s_buf.data() + d;
                int i = 0;
                for (; i + 3 < count; i += 4) {
                    s0 += s_buf[static_cast<size_t>(i)] * sd[i];
                    s1 += s_buf[static_cast<size_t>(i) + size_t{1}] * sd[i + 1];
                    s2 += s_buf[static_cast<size_t>(i) + size_t{2}] * sd[i + 2];
                    s3 += s_buf[static_cast<size_t>(i) + size_t{3}] * sd[i + 3];
                }
                double val = (s0 + s1) + (s2 + s3);
                for (; i < count; i++) val += s_buf[static_cast<size_t>(i)] * sd[i];

                R_base[static_cast<size_t>(d)] = val;
                R_base[static_cast<size_t>(d) * static_cast<size_t>(K)] = val;
                for (int m = 0; m + 1 + d < K; m++) {
                    val += s_buf[static_cast<size_t>(m) + static_cast<size_t>(count)] *
                               s_buf[static_cast<size_t>(m) + static_cast<size_t>(d) + static_cast<size_t>(count)] -
                           s_buf[static_cast<size_t>(m)] * s_buf[static_cast<size_t>(m) + static_cast<size_t>(d)];
                    int const r1 = m + 1;
                    int const c1 = m + 1 + d;
                    R_base[static_cast<size_t>(r1) * static_cast<size_t>(K) + static_cast<size_t>(c1)] = val;
                    R_base[static_cast<size_t>(c1) * static_cast<size_t>(K) + static_cast<size_t>(r1)] = val;
                }
            }

            double const diag_scale = std::max(1.0, R_base[0]);
            std::vector<double> x_l2(static_cast<size_t>(K), 0.0);
            bool have_l2 = false;

            auto push_quant = [&](const std::vector<double> &xv) {
                std::vector<int> q(static_cast<size_t>(K));
                for (int i = 0; i < K; i++) {
                    double const val = xv[static_cast<size_t>(i)] * 1024.0;
                    int const quant = static_cast<int>(std::llround(std::clamp(val, -8192.0, 8191.0)));
                    q[static_cast<size_t>(i)] = std::clamp(quant, -8192, 8191);
                }
                for (const auto &prev : filters_out) {
                    if (prev == q) return;
                }
                filters_out.push_back(std::move(q));
            };

            // Solve standard L2 plus Ridge-regularized variant (reduces tap variance
            // and 4-tap descriptor code_size while preventing overfitting).
            for (double rel_ridge : {0.0, 1e-3}) {
                std::vector<double> R = R_base;
                std::vector<double> C = C_base;
                double const reg = std::max(1e-6, diag_scale * rel_ridge);
                for (int m = 0; m < K; m++)
                    R[static_cast<size_t>(m) * static_cast<size_t>(K) + static_cast<size_t>(m)] += reg;
                std::vector<double> x(static_cast<size_t>(K), 0.0);
                if (solve_linear_system(K, R, C, x)) {
                    if (!have_l2) {
                        x_l2 = x;
                        have_l2 = true;
                    }
                    push_quant(x);
                }
            }

            // 1-step IRLS L1-weighted cross-FIR (downweights outlier transients so the
            // cross-channel predictor targets Laplacian residual entropy).
            if (have_l2 && count >= 64) {
                std::vector<double> err(static_cast<size_t>(count));
                double sum_abs = 0.0;
                for (int i = 0; i < count; i++) {
                    double pred = 0.0;
                    const double *si = s_buf.data() + i;
                    for (int m = 0; m < K; m++) pred += x_l2[static_cast<size_t>(m)] * si[m];
                    double const e = std::abs(pred - t_buf[static_cast<size_t>(i)]);
                    err[static_cast<size_t>(i)] = e;
                    sum_abs += e;
                }
                double const eps = std::max(1.0, 0.25 * (sum_abs / static_cast<double>(count)));
                std::vector<double> Rw(static_cast<size_t>(K * K), 0.0);
                std::vector<double> Cw(static_cast<size_t>(K), 0.0);
                // Stride-2 subsampling when count > 2048 keeps IRLS cross-FIR fast.
                int const stride = (count > 2048) ? 2 : 1;
                for (int i = 0; i < count; i += stride) {
                    double const w = 1.0 / (eps + err[static_cast<size_t>(i)]);
                    const double *si = s_buf.data() + i;
                    double const wt = w * t_buf[static_cast<size_t>(i)];
                    for (int m = 0; m < K; m++) {
                        double const wsm = w * si[m];
                        Cw[static_cast<size_t>(m)] += wt * si[m];
                        for (int j = m; j < K; j++) {
                            Rw[static_cast<size_t>(m) * static_cast<size_t>(K) + static_cast<size_t>(j)] += wsm * si[j];
                        }
                    }
                }
                for (int m = 0; m < K; m++) {
                    for (int j = 0; j < m; j++) {
                        Rw[static_cast<size_t>(m) * static_cast<size_t>(K) + static_cast<size_t>(j)] =
                            Rw[static_cast<size_t>(j) * static_cast<size_t>(K) + static_cast<size_t>(m)];
                    }
                    Rw[static_cast<size_t>(m) * static_cast<size_t>(K) + static_cast<size_t>(m)] +=
                        std::max(1e-6, Rw[0] * 1e-4);
                }
                std::vector<double> xw(static_cast<size_t>(K), 0.0);
                if (solve_linear_system(K, Rw, Cw, xw)) {
                    push_quant(xw);
                }
            }

            // LPC-prewhitened Cross-FIR (L2 + Ridge + 1-step IRLS-L1):
            // Fits the 8/16-tap cross-channel FIR on the whitened spectrum A(z)*source -> A(z)*target
            // so taps target post-LPC residual entropy instead of being dominated by 1/f bass energy.
            if (count >= 128) {
                double a_pw[8]{};
                int const pw_ord = fit_prewhitening_lpc8(s_buf.data(), n, a_pw);
                if (pw_ord > 0 && count > pw_ord + 32) {
                    std::vector<double> sw(static_cast<size_t>(n), 0.0);
                    for (int i = pw_ord; i < n; ++i) {
                        double v = s_buf[static_cast<size_t>(i)];
                        for (int k = 0; k < pw_ord; ++k) v += a_pw[k] * s_buf[static_cast<size_t>(i - 1 - k)];
                        sw[static_cast<size_t>(i)] = v;
                    }
                    int const p_cnt = count - pw_ord;
                    std::vector<double> tw(static_cast<size_t>(p_cnt), 0.0);
                    for (int i = 0; i < p_cnt; ++i) {
                        int const ti = i + pw_ord;
                        double v = t_buf[static_cast<size_t>(ti)];
                        for (int k = 0; k < pw_ord; ++k) v += a_pw[k] * t_buf[static_cast<size_t>(ti - 1 - k)];
                        tw[static_cast<size_t>(i)] = v;
                    }
                    const double *sw_base = sw.data() + pw_ord;
                    std::vector<double> Rp(static_cast<size_t>(K * K), 0.0);
                    std::vector<double> Cp(static_cast<size_t>(K), 0.0);
                    for (int m = 0; m < K; ++m) {
                        const double *sm = sw_base + m;
                        double s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0;
                        int i = 0;
                        for (; i + 3 < p_cnt; i += 4) {
                            s0 += tw[static_cast<size_t>(i)] * sm[i];
                            s1 += tw[static_cast<size_t>(i) + size_t{1}] * sm[i + 1];
                            s2 += tw[static_cast<size_t>(i) + size_t{2}] * sm[i + 2];
                            s3 += tw[static_cast<size_t>(i) + size_t{3}] * sm[i + 3];
                        }
                        double sc = (s0 + s1) + (s2 + s3);
                        for (; i < p_cnt; ++i) sc += tw[static_cast<size_t>(i)] * sm[i];
                        Cp[static_cast<size_t>(m)] = sc;
                    }
                    for (int d = 0; d < K; ++d) {
                        const double *sd = sw_base + d;
                        double s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0;
                        int i = 0;
                        for (; i + 3 < p_cnt; i += 4) {
                            s0 += sw_base[i] * sd[i];
                            s1 += sw_base[i + 1] * sd[i + 1];
                            s2 += sw_base[i + 2] * sd[i + 2];
                            s3 += sw_base[i + 3] * sd[i + 3];
                        }
                        double val = (s0 + s1) + (s2 + s3);
                        for (; i < p_cnt; ++i) val += sw_base[i] * sd[i];
                        Rp[static_cast<size_t>(d)] = val;
                        Rp[static_cast<size_t>(d) * static_cast<size_t>(K)] = val;
                        for (int m = 0; m + 1 + d < K; ++m) {
                            val += sw_base[m + p_cnt] * sw_base[m + d + p_cnt] - sw_base[m] * sw_base[m + d];
                            int const r1 = m + 1, c1 = m + 1 + d;
                            Rp[static_cast<size_t>(r1) * static_cast<size_t>(K) + static_cast<size_t>(c1)] = val;
                            Rp[static_cast<size_t>(c1) * static_cast<size_t>(K) + static_cast<size_t>(r1)] = val;
                        }
                    }

                    double const pd = std::max(1.0, Rp[0]);
                    std::vector<double> x_pw_l2(static_cast<size_t>(K), 0.0);
                    bool have_pw_l2 = false;
                    {
                        std::vector<double> R = Rp, C = Cp;
                        double const reg = std::max(1e-6, pd * 1e-4);
                        for (int m = 0; m < K; ++m)
                            R[static_cast<size_t>(m) * static_cast<size_t>(K) + static_cast<size_t>(m)] += reg;
                        std::vector<double> x(static_cast<size_t>(K), 0.0);
                        if (solve_linear_system(K, R, C, x)) {
                            x_pw_l2 = x;
                            have_pw_l2 = true;
                            push_quant(x);
                        }
                    }

                    // 1-step IRLS-L1 on the prewhitened pair
                    if (have_pw_l2) {
                        std::vector<double> err(static_cast<size_t>(p_cnt));
                        double sa = 0.0;
                        int const stride = (p_cnt > 2048) ? 2 : 1;
                        int cnt_e = 0;
                        for (int i = 0; i < p_cnt; i += stride) {
                            double pred = 0.0;
                            const double *si = sw_base + i;
                            for (int m = 0; m < K; ++m) pred += x_pw_l2[static_cast<size_t>(m)] * si[m];
                            double const e = std::abs(pred - tw[static_cast<size_t>(i)]);
                            err[static_cast<size_t>(i)] = e;
                            sa += e;
                            cnt_e++;
                        }
                        double const eps = std::max(1.0, 0.25 * (sa / static_cast<double>(std::max(1, cnt_e))));
                        std::vector<double> Rw(static_cast<size_t>(K * K), 0.0);
                        std::vector<double> Cw(static_cast<size_t>(K), 0.0);
                        for (int i = 0; i < p_cnt; i += stride) {
                            double const w = 1.0 / (eps + err[static_cast<size_t>(i)]);
                            const double *si = sw_base + i;
                            double const wt = w * tw[static_cast<size_t>(i)];
                            for (int m = 0; m < K; ++m) {
                                double const wsm = w * si[m];
                                Cw[static_cast<size_t>(m)] += wt * si[m];
                                for (int j = m; j < K; ++j)
                                    Rw[static_cast<size_t>(m) * static_cast<size_t>(K) + static_cast<size_t>(j)] +=
                                        wsm * si[j];
                            }
                        }
                        for (int m = 0; m < K; ++m) {
                            for (int j = 0; j < m; ++j)
                                Rw[static_cast<size_t>(m) * static_cast<size_t>(K) + static_cast<size_t>(j)] =
                                    Rw[static_cast<size_t>(j) * static_cast<size_t>(K) + static_cast<size_t>(m)];
                            Rw[static_cast<size_t>(m) * static_cast<size_t>(K) + static_cast<size_t>(m)] +=
                                std::max(1e-6, Rw[0] * 2e-4);
                        }
                        std::vector<double> xw(static_cast<size_t>(K), 0.0);
                        if (solve_linear_system(K, Rw, Cw, xw)) {
                            push_quant(xw);
                        }
                    }
                }
            }

            return !filters_out.empty();
        }

        void choose_edge_dvals(const int32_t *p_src, const int32_t *p_tgt, int n, int K, bool &dval1_out,
                               bool &dval2_out) {
            int const order_half = K / 2;
            uint64_t raw1 = 0, diff1 = 0;
            for (int i = 0; i < order_half; i++) {
                int64_t const t = p_tgt[i];
                int64_t const d = t - static_cast<int64_t>(p_src[i]);
                raw1 += static_cast<uint64_t>(t < 0 ? -t : t);
                diff1 += static_cast<uint64_t>(d < 0 ? -d : d);
            }
            dval1_out = (diff1 < raw1);

            uint64_t raw2 = 0, diff2 = 0;
            for (int i = n - order_half + 1; i < n; i++) {
                int64_t const t = p_tgt[i];
                int64_t const d = t - static_cast<int64_t>(p_src[i]);
                raw2 += static_cast<uint64_t>(t < 0 ? -t : t);
                diff2 += static_cast<uint64_t>(d < 0 ? -d : d);
            }
            dval2_out = (diff2 < raw2);
        }

        // Keeps the 32-bit FIR sum well-behaved with any int16 history.
        bool fir_sum_fits(const std::vector<int> &filter) {
            int64_t sum = 0;
            for (int f : filter) sum += std::abs(f);
            return sum <= 65535;
        }

        double mode_overhead_bits(int mode, int shift, const std::vector<int> &filter) {
            if (mode >= 4 && mode <= 5) {
                return static_cast<double>(1 + (shift > 0 ? 4 : 0) + 10);
            }
            if (mode >= 6) {
                int const K = static_cast<int>(filter.size());
                int const num_groups = K / 4;
                int bits = 1 + (shift > 0 ? 4 : 0) + 1 + 2 + num_groups * 3;
                for (int i = 0; i < K; i += 4) {
                    bits += 4 * Decorrelator::filter_code_size(&filter[static_cast<size_t>(i)]);
                }
                return static_cast<double>(bits);
            }
            return 0.0;
        }
    } // namespace

    int Decorrelator::filter_code_size(const int *group) {
        int size = 7;
        for (int j = 0; j < 4; j++) {
            // signed width, so -8192 takes 14 bits like 8191
            int const f = group[j];
            size = std::max(size, static_cast<int>(std::bit_width(static_cast<uint32_t>(f < 0 ? ~f : f))) + 1);
        }
        return size;
    }

    void Decorrelator::apply_mode(int mode, int shift, int factor, bool dval1, bool dval2,
                                  const std::vector<int> &filter, const int32_t *src1, const int32_t *src2,
                                  int32_t *dst1, int32_t *dst2, int len) {
        if (len <= 0) return;

        // Sample 0 is always copied verbatim and never modified by TAK decorrelation.
        dst1[0] = src1[0];
        dst2[0] = src2[0];

        switch (mode) {
        case 0:
            for (int i = 1; i < len; i++) {
                dst1[i] = src1[i];
                dst2[i] = src2[i];
            }
            break;
        case 1: // Left / Side (decoder: p2 = p1 + p2 -> encode: dst2 = src2 - src1)
            for (int i = 1; i < len; i++) {
                dst1[i] = src1[i];
                dst2[i] = static_cast<int32_t>(static_cast<uint32_t>(src2[i]) - static_cast<uint32_t>(src1[i]));
            }
            break;
        case 2: // Side / Right (decoder: p1 = p2 - p1 -> encode: dst1 = src2 - src1)
            for (int i = 1; i < len; i++) {
                dst1[i] = static_cast<int32_t>(static_cast<uint32_t>(src2[i]) - static_cast<uint32_t>(src1[i]));
                dst2[i] = src2[i];
            }
            break;
        case 3: // Mid / Side (decoder: a = p1 - (p2 >> 1); p1 = a; p2 = a + p2)
            for (int i = 1; i < len; i++) {
                int32_t const diff =
                    static_cast<int32_t>(static_cast<uint32_t>(src2[i]) - static_cast<uint32_t>(src1[i]));
                dst1[i] = static_cast<int32_t>(static_cast<uint32_t>(src1[i]) + static_cast<uint32_t>(diff >> 1));
                dst2[i] = diff;
            }
            break;
        case 4: // decoder swaps p1,p2 then p1(Right) = Scale(Left) - p1
            for (int i = 1; i < len; i++) {
                dst1[i] = src1[i];
                dst2[i] =
                    static_cast<int32_t>(scale_source_u32(src1[i], shift, factor) - static_cast<uint32_t>(src2[i]));
            }
            break;
        case 5: // decoder p1(Left) = Scale(Right) - p1
            for (int i = 1; i < len; i++) {
                dst1[i] =
                    static_cast<int32_t>(scale_source_u32(src2[i], shift, factor) - static_cast<uint32_t>(src1[i]));
                dst2[i] = src2[i];
            }
            break;
        case 6:   // Cross-FIR: source = c1, target = c2
        case 7: { // Cross-FIR: source = c2, target = c1
            const int32_t *p_src = ((mode == 6) ? src1 : src2) + 1;
            const int32_t *p_tgt = ((mode == 6) ? src2 : src1) + 1;
            int32_t *p_src_dst = ((mode == 6) ? dst1 : dst2) + 1;
            int32_t *p_tgt_dst = ((mode == 6) ? dst2 : dst1) + 1;
            int const n = len - 1;
            int const K = static_cast<int>(filter.size());
            int const order_half = K / 2;

            for (int i = 0; i < n; i++) {
                p_src_dst[i] = p_src[i];
            }

            for (int i = 0; i < order_half; i++) {
                p_tgt_dst[i] =
                    dval1 ? static_cast<int32_t>(static_cast<uint32_t>(p_tgt[i]) - static_cast<uint32_t>(p_src[i]))
                          : p_tgt[i];
            }
            for (int i = n - order_half + 1; i < n; i++) {
                p_tgt_dst[i] =
                    dval2 ? static_cast<int32_t>(static_cast<uint32_t>(p_tgt[i]) - static_cast<uint32_t>(p_src[i]))
                          : p_tgt[i];
            }

            int const body_len = n - (K - 1);
            for (int i = 0; i < body_len; i++) {
                uint32_t v = 1u << 9;
                for (int j = 0; j < K; j++) {
                    int32_t const r = saturate_int16(p_src[i + j] >> shift);
                    v += static_cast<uint32_t>(r * filter[static_cast<size_t>(j)]);
                }
                int32_t const hist = static_cast<int32_t>(v) >> 10;
                uint32_t const pred = static_cast<uint32_t>(clip_intp2_13(hist)) << shift;
                p_tgt_dst[order_half + i] = static_cast<int32_t>(pred - static_cast<uint32_t>(p_tgt[order_half + i]));
            }
            break;
        }
        default:
            throw std::runtime_error("Invalid decorrelation mode");
        }
    }

    void Decorrelator::apply_result(const DecorrelationResult &res, const int32_t *src1, const int32_t *src2,
                                    int32_t *dst1, int32_t *dst2, int len) {
        apply_mode(res.mode, res.shift, res.factor, res.dval1, res.dval2, res.filter, src1, src2, dst1, dst2, len);
    }

    std::vector<Decorrelator::DecorrelationResult>
    Decorrelator::find_best_candidates(const int32_t *data_c1, const int32_t *data_c2, int len, int max_candidates) {
        std::vector<int32_t> buf1(static_cast<size_t>(len));
        std::vector<int32_t> buf2(static_cast<size_t>(len));

        double const base_c1 = estimate_piecewise_lpc_bits(data_c1, len);
        double const base_c2 = estimate_piecewise_lpc_bits(data_c2, len);

        // Keep best result for each of the 8 decorrelation modes 0..7.
        std::vector<DecorrelationResult> per_mode(8);
        std::vector<bool> have_mode(8, false);
        for (auto &r : per_mode) r.est_cost = std::numeric_limits<double>::infinity();

        auto evaluate = [&](int mode, int shift, int factor, bool dval1, bool dval2,
                            const std::vector<int> &filter) -> double {
            apply_mode(mode, shift, factor, dval1, dval2, filter, data_c1, data_c2, buf1.data(), buf2.data(), len);
            double cost1 = 0.0;
            double cost2 = 0.0;
            if (mode == 0) {
                cost1 = base_c1;
                cost2 = base_c2;
            } else if (mode == 1 || mode == 4 || mode == 6) {
                // c1 unchanged
                cost1 = base_c1;
                cost2 = estimate_piecewise_lpc_bits(buf2.data(), len);
            } else if (mode == 2 || mode == 5 || mode == 7) {
                // c2 unchanged
                cost1 = estimate_piecewise_lpc_bits(buf1.data(), len);
                cost2 = base_c2;
            } else {
                cost1 = estimate_piecewise_lpc_bits(buf1.data(), len);
                cost2 = estimate_piecewise_lpc_bits(buf2.data(), len);
            }
            double const total_cost = cost1 + cost2 + mode_overhead_bits(mode, shift, filter);
            auto &slot = per_mode[static_cast<size_t>(mode)];
            if (total_cost < slot.est_cost) {
                slot.mode = mode;
                slot.shift = shift;
                slot.factor = factor;
                slot.filter_order = static_cast<int>(filter.size());
                slot.dval1 = dval1;
                slot.dval2 = dval2;
                slot.filter = filter;
                slot.est_cost = total_cost;
                have_mode[static_cast<size_t>(mode)] = true;
            }
            return total_cost;
        };

        std::vector<int> const dummy_filter;
        evaluate(0, 0, 0, true, true, dummy_filter);
        evaluate(1, 0, 0, true, true, dummy_filter);
        evaluate(2, 0, 0, true, true, dummy_filter);
        evaluate(3, 0, 0, true, true, dummy_filter);

        // modes 4/5 and 6/7 take their source from c1 (4, 6) or c2 (5, 7); dshift is coded as 0..16.
        // Official Reference Takc.exe requires length = len - 1 >= 64 (len >= 65) for modes 4/5
        // and length >= 256 (len >= 257) for modes 6/7.
        int const min_shift1 = min_int16_shift(data_c1, len);
        int const min_shift2 = min_int16_shift(data_c2, len);
        int const max_shift1 = std::min(min_shift1 + 2, 16);
        int const max_shift2 = std::min(min_shift2 + 2, 16);

        int best_sh4 = min_shift1;
        int best_sh5 = min_shift2;
        if (len >= 65) {
            double best_c4 = std::numeric_limits<double>::infinity();
            for (int shift = min_shift1; shift <= max_shift1; shift++) {
                int const fac_l2 = compute_optimal_factor(data_c1, data_c2, len, shift);
                if (fac_l2 != 0) {
                    evaluate(4, shift, fac_l2, true, true, dummy_filter);
                    int const fac_l1 = compute_irls_factor(data_c1, data_c2, len, shift, fac_l2);
                    if (fac_l1 != 0 && fac_l1 != fac_l2) {
                        evaluate(4, shift, fac_l1, true, true, dummy_filter);
                    }
                    if (shift == min_shift1) {
                        int const fac_pw = compute_prewhitened_factor(data_c1, data_c2, len, shift);
                        if (fac_pw != 0 && fac_pw != fac_l2 && fac_pw != fac_l1) {
                            evaluate(4, shift, fac_pw, true, true, dummy_filter);
                        }
                    }
                    if (per_mode[4].est_cost < best_c4) {
                        best_c4 = per_mode[4].est_cost;
                        best_sh4 = shift;
                    }
                }
            }
            // Refine winning mode-4 factor directly against piecewise post-LPC bit cost.
            if (have_mode[4]) {
                int cur_f = per_mode[4].factor;
                int const sh = per_mode[4].shift;
                for (int step : {16, 8, 4, 2, 1}) {
                    for (int dir : {-1, 1}) {
                        int const cand_f = std::clamp(cur_f + dir * step, -512, 511);
                        if (cand_f == cur_f || cand_f == 0) continue;
                        double const c = evaluate(4, sh, cand_f, true, true, dummy_filter);
                        if (c <= per_mode[4].est_cost && per_mode[4].factor == cand_f) {
                            cur_f = cand_f;
                        }
                    }
                }
            }

            double best_c5 = std::numeric_limits<double>::infinity();
            for (int shift = min_shift2; shift <= max_shift2; shift++) {
                int const fac_l2 = compute_optimal_factor(data_c2, data_c1, len, shift);
                if (fac_l2 != 0) {
                    evaluate(5, shift, fac_l2, true, true, dummy_filter);
                    int const fac_l1 = compute_irls_factor(data_c2, data_c1, len, shift, fac_l2);
                    if (fac_l1 != 0 && fac_l1 != fac_l2) {
                        evaluate(5, shift, fac_l1, true, true, dummy_filter);
                    }
                    if (shift == min_shift2) {
                        int const fac_pw = compute_prewhitened_factor(data_c2, data_c1, len, shift);
                        if (fac_pw != 0 && fac_pw != fac_l2 && fac_pw != fac_l1) {
                            evaluate(5, shift, fac_pw, true, true, dummy_filter);
                        }
                    }
                    if (per_mode[5].est_cost < best_c5) {
                        best_c5 = per_mode[5].est_cost;
                        best_sh5 = shift;
                    }
                }
            }
            if (have_mode[5]) {
                int cur_f = per_mode[5].factor;
                int const sh = per_mode[5].shift;
                for (int step : {16, 8, 4, 2, 1}) {
                    for (int dir : {-1, 1}) {
                        int const cand_f = std::clamp(cur_f + dir * step, -512, 511);
                        if (cand_f == cur_f || cand_f == 0) continue;
                        double const c = evaluate(5, sh, cand_f, true, true, dummy_filter);
                        if (c <= per_mode[5].est_cost && per_mode[5].factor == cand_f) {
                            cur_f = cand_f;
                        }
                    }
                }
            }
        }

        // Helper: RD 4-tap group-width boundary clamping on cross-FIR taps (saves 4 bits/group).
        auto prune_cross_fir = [&](int mode) {
            if (!have_mode[static_cast<size_t>(mode)]) return;
            auto &slot = per_mode[static_cast<size_t>(mode)];
            int const K = static_cast<int>(slot.filter.size());
            if (K < 8) return;
            for (int g = 0; g < K; g += 4) {
                int const cur_sz = filter_code_size(&slot.filter[static_cast<size_t>(g)]);
                if (cur_sz <= 7) continue;
                std::vector<int> trial = slot.filter;
                int const lo = -(1 << (cur_sz - 2));
                int const hi = (1 << (cur_sz - 2)) - 1;
                bool touched = false;
                for (int j = 0; j < 4; j++) {
                    int const v = trial[static_cast<size_t>(g) + static_cast<size_t>(j)];
                    int const cl = std::clamp(v, lo, hi);
                    if (cl != v) {
                        trial[static_cast<size_t>(g) + static_cast<size_t>(j)] = cl;
                        touched = true;
                    }
                }
                if (touched && fir_sum_fits(trial)) {
                    evaluate(mode, slot.shift, 0, slot.dval1, slot.dval2, trial);
                }
            }
        };

        // Modes 6/7 require len >= 257 (length = len - 1 >= 256 in the decoder).
        if (len >= 257) {
            int const sh6_lo = min_shift1;
            int const sh6_hi = std::min(16, std::max(min_shift1 + 1, best_sh4));
            for (int K : {8, 16}) {
                bool d1 = true, d2 = true;
                choose_edge_dvals(data_c1 + 1, data_c2 + 1, len - 1, K, d1, d2);
                for (int shift = sh6_lo; shift <= sh6_hi; shift++) {
                    std::vector<std::vector<int>> variants;
                    if (compute_cross_fir_variants(data_c2, data_c1, len, K, shift, variants)) {
                        for (const auto &flt : variants) {
                            if (fir_sum_fits(flt)) evaluate(6, shift, 0, d1, d2, flt);
                        }
                    }
                }
            }
            prune_cross_fir(6);

            int const sh7_lo = min_shift2;
            int const sh7_hi = std::min(16, std::max(min_shift2 + 1, best_sh5));
            for (int K : {8, 16}) {
                bool d1 = true, d2 = true;
                choose_edge_dvals(data_c2 + 1, data_c1 + 1, len - 1, K, d1, d2);
                for (int shift = sh7_lo; shift <= sh7_hi; shift++) {
                    std::vector<std::vector<int>> variants;
                    if (compute_cross_fir_variants(data_c1, data_c2, len, K, shift, variants)) {
                        for (const auto &flt : variants) {
                            if (fir_sum_fits(flt)) evaluate(7, shift, 0, d1, d2, flt);
                        }
                    }
                }
            }
            prune_cross_fir(7);
        }

        std::vector<DecorrelationResult> results;
        for (int m = 0; m < 8; m++) {
            if (have_mode[static_cast<size_t>(m)]) {
                results.push_back(std::move(per_mode[static_cast<size_t>(m)]));
            }
        }
        std::sort(results.begin(), results.end(),
                  [](const DecorrelationResult &a, const DecorrelationResult &b) { return a.est_cost < b.est_cost; });
        if (max_candidates > 0 && static_cast<int>(results.size()) > max_candidates) {
            results.resize(static_cast<size_t>(max_candidates));
        }
        return results;
    }

    Decorrelator::DecorrelationResult Decorrelator::apply_decorrelation(int32_t *data_c1, int32_t *data_c2, int len) {
        auto cands = find_best_candidates(data_c1, data_c2, len, 1);
        DecorrelationResult best = cands.empty() ? DecorrelationResult{} : std::move(cands[0]);
        std::vector<int32_t> buf1(static_cast<size_t>(len));
        std::vector<int32_t> buf2(static_cast<size_t>(len));
        apply_result(best, data_c1, data_c2, buf1.data(), buf2.data(), len);
        std::copy(buf1.begin(), buf1.end(), data_c1);
        std::copy(buf2.begin(), buf2.end(), data_c2);
        return best;
    }

    bool Decorrelator::evaluate_mc_pair(int mode, const int32_t *src_c2, const int32_t *tgt_c1, int len,
                                        DecorrelationResult &res_out, double &gain_bits_out, double base_c2_hint,
                                        double base_c1_hint) {
        if (len < 16) return false;
        if (mode == 4 && len < 65) return false;
        if (mode == 6 && len < 257) return false;

        // Fast correlation gate: uncorrelated channel pairs (|r| < 0.04) have an
        // information-theoretic upper bound of < 20 bits gain on a 16384-sample
        // frame, well below the 128-bit MC edge acceptance threshold.
        double e1 = 0.0, e2 = 0.0, dot0 = 0.0;
        for (int i = 1; i < len; i++) {
            double const a = static_cast<double>(src_c2[i]);
            double const b = static_cast<double>(tgt_c1[i]);
            e1 += a * a;
            e2 += b * b;
            dot0 += a * b;
        }
        if (e1 <= 1.0 || e2 <= 1.0) return false;
        double const denom = std::sqrt(e1 * e2);
        if (mode != 6) {
            if (std::abs(dot0) < 0.04 * denom) return false;
        } else {
            double max_corr = std::abs(dot0) / denom;
            for (int lag : {-2, -1, 1, 2}) {
                double dot = 0.0;
                int const s0 = std::max(1, 1 - lag);
                int const s1 = std::min(len, len - lag);
                for (int i = s0; i < s1; i++) {
                    dot += static_cast<double>(src_c2[i]) * static_cast<double>(tgt_c1[i + lag]);
                }
                max_corr = std::max(max_corr, std::abs(dot) / denom);
            }
            if (max_corr < 0.04) return false;
        }

        double const base_c2 = (base_c2_hint >= 0.0) ? base_c2_hint : estimate_piecewise_lpc_bits(src_c2, len);
        double const base_c1 = (base_c1_hint >= 0.0) ? base_c1_hint : estimate_piecewise_lpc_bits(tgt_c1, len);
        std::vector<int32_t> buf1(static_cast<size_t>(len));
        std::vector<int32_t> buf2(static_cast<size_t>(len));

        double best_cost = std::numeric_limits<double>::infinity();
        DecorrelationResult best{};

        auto try_one = [&](int shift, int factor, bool d1, bool d2, const std::vector<int> &flt) {
            apply_mode(mode, shift, factor, d1, d2, flt, src_c2, tgt_c1, buf1.data(), buf2.data(), len);
            double const c_new =
                (mode == 3)
                    ? (estimate_piecewise_lpc_bits(buf1.data(), len) + estimate_piecewise_lpc_bits(buf2.data(), len))
                    : (base_c2 + estimate_piecewise_lpc_bits(buf2.data(), len));
            double const total = c_new + mode_overhead_bits(mode, shift, flt);
            if (total < best_cost) {
                best_cost = total;
                best.mode = mode;
                best.shift = shift;
                best.factor = factor;
                best.filter_order = static_cast<int>(flt.size());
                best.dval1 = d1;
                best.dval2 = d2;
                best.filter = flt;
                best.est_cost = total;
            }
        };

        std::vector<int> const dummy;
        if (mode == 1 || mode == 3) {
            try_one(0, 0, true, true, dummy);
        } else if (mode == 4) {
            int const min_sh = min_int16_shift(src_c2, len);
            int const max_sh = std::min(min_sh + 2, 16);
            for (int sh = min_sh; sh <= max_sh; sh++) {
                int const fac = compute_optimal_factor(src_c2, tgt_c1, len, sh);
                if (fac != 0) {
                    try_one(sh, fac, true, true, dummy);
                    int const fac_l1 = compute_irls_factor(src_c2, tgt_c1, len, sh, fac);
                    if (fac_l1 != 0 && fac_l1 != fac) try_one(sh, fac_l1, true, true, dummy);
                    int const fac_pw = compute_prewhitened_factor(src_c2, tgt_c1, len, sh);
                    if (fac_pw != 0 && fac_pw != fac && fac_pw != fac_l1) try_one(sh, fac_pw, true, true, dummy);
                }
            }
            if (std::isfinite(best_cost)) {
                int cur_f = best.factor;
                int const sh = best.shift;
                for (int step : {16, 4, 1}) {
                    for (int dir : {-1, 1}) {
                        int const cf = std::clamp(cur_f + dir * step, -512, 511);
                        if (cf == cur_f || cf == 0) continue;
                        try_one(sh, cf, true, true, dummy);
                        if (best.factor == cf) cur_f = cf;
                    }
                }
            }
        } else if (mode == 6) {
            int const min_sh = min_int16_shift(src_c2, len);
            int const max_sh = std::min(min_sh + 2, 16);
            for (int K : {8, 16}) {
                bool d1 = true, d2 = true;
                choose_edge_dvals(src_c2 + 1, tgt_c1 + 1, len - 1, K, d1, d2);
                for (int sh = min_sh; sh <= max_sh; sh++) {
                    std::vector<std::vector<int>> variants;
                    if (compute_cross_fir_variants(tgt_c1, src_c2, len, K, sh, variants)) {
                        for (const auto &flt : variants) {
                            if (fir_sum_fits(flt)) try_one(sh, 0, d1, d2, flt);
                        }
                    }
                }
            }
        } else {
            return false;
        }

        double const base_pair = base_c2 + base_c1;
        if (!std::isfinite(best_cost) || best_cost >= base_pair) return false;
        gain_bits_out = base_pair - best_cost;
        res_out = std::move(best);
        return true;
    }
} // namespace takenc
