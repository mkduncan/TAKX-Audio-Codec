// SPDX-License-Identifier: LGPL-2.1-or-later
// parts mirror FFmpeg libavcodec/takdec.c and takdsp.c, Copyright (c) 2012, 2015 Paul B Mahol
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/tak_encoder_filter.cpp
#include "tak_decoder/simd_dot.hpp"
#include "tak_encoder/encoder.hpp"
#include "tak_encoder/filter.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <climits>
#include <cmath>
#include <cstring>
#include <vector>

namespace takenc {
    namespace {
        constexpr double kPi = 3.14159265358979323846;

        inline int req_sbits(int v) {
            if (v == 0 || v == -1) return 1;
            uint32_t const mag = static_cast<uint32_t>(v < 0 ? ~v : v);
            return static_cast<int>(std::bit_width(mag)) + 1;
        }

        // Compute autocorrelation r[lag_lo..lag_hi] on double buffer via AVX2+FMA / scalar SIMD.
        void compute_autocorrelation_range_d(const double *data, int len, double *r, int lag_lo, int lag_hi) {
            takdecomp::simd::autocorr_range_d_simd(data, len, r, lag_lo, lag_hi);
        }

        // Compute autocorrelation r[0..order] on double buffer (4-way unrolled for SIMD).
        void compute_autocorrelation_d(const double *data, int len, double *r, int order) {
            compute_autocorrelation_range_d(data, len, r, 0, order);
        }

        // Levinson-Durbin: computes nested PARCOR coefficients parcor[0..order-1]
        // and per-order residual variance E_out[0..order-1] (normalized per sample).
        int levinson_durbin(const double *r, int order, int len, double *parcor, double *E_out) {
            if (r[0] <= 0.0 || !std::isfinite(r[0])) return 0;

            std::array<double, 256> a{};
            std::array<double, 256> a_prev{};
            double E = r[0];
            double const inv_len = 1.0 / static_cast<double>(std::max(1, len));

            int computed = 0;
            for (int i = 0; i < order; i++) {
                double sum = r[i + 1];
                for (int j = 0; j < i; j++) {
                    sum += a_prev[static_cast<size_t>(j)] * r[i - j];
                }

                double k = -sum / E;
                if (!std::isfinite(k)) break;
                if (std::abs(k) >= 0.9995) k = (k > 0.0) ? 0.9995 : -0.9995;
                parcor[i] = k;

                for (int j = 0; j < i; j++) {
                    a[static_cast<size_t>(j)] =
                        a_prev[static_cast<size_t>(j)] + k * a_prev[static_cast<size_t>(i - 1 - j)];
                }
                a[static_cast<size_t>(i)] = k;

                E *= (1.0 - k * k);
                if (E <= 1e-12 || !std::isfinite(E)) {
                    E_out[i] = 1e-12;
                    computed = i + 1;
                    break;
                }
                E_out[i] = E * inv_len;
                for (int j = 0; j <= i; j++) a_prev[static_cast<size_t>(j)] = a[static_cast<size_t>(j)];
                computed = i + 1;
            }
            return computed;
        }

        // Burg's algorithm: computes PARCOR reflection coefficients directly from
        // forward/backward prediction errors without zero-padding edge bias.
        // Optionally outputs stage-`guide_ord` forward errors for IRLS L1 weighting.
        int burg_parcor(const double *x, int len, int order, double *parcor, double *E_out,
                        std::vector<double> *guide_err_out = nullptr, int guide_ord = 16) {
            if (len <= 2 || order <= 0) return 0;
            std::vector<double> f(x, x + len);
            std::vector<double> b_cur(x, x + len);
            std::vector<double> b_next(static_cast<size_t>(len));

            double E = 0.0;
            for (int i = 0; i < len; i++) E += x[i] * x[i];
            if (E <= 0.0 || !std::isfinite(E)) return 0;
            E /= static_cast<double>(len);

            int const snap_m = std::min(order - 1, std::max(0, guide_ord - 1));
            int computed = 0;
            for (int m = 0; m < order; m++) {
                const int start = m + 1;
                const int n = len - start;
                const double *fp = f.data() + start;
                const double *bp = b_cur.data() + m;

                double num = 0.0, den = 0.0;
                takdecomp::simd::burg_dot_d_simd(fp, bp, nullptr, n, num, den);
                if (den <= 1e-12 || !std::isfinite(den)) break;

                double k = -2.0 * num / den;
                if (!std::isfinite(k)) break;
                if (std::abs(k) >= 0.9995) k = (k > 0.0) ? 0.9995 : -0.9995;
                parcor[m] = k;

                E *= (1.0 - k * k);
                if (E <= 1e-12 || !std::isfinite(E)) {
                    E_out[m] = 1e-12;
                    computed = m + 1;
                    break;
                }
                E_out[m] = E;
                computed = m + 1;

                if (m + 1 < order || (guide_err_out != nullptr && m == snap_m)) {
                    double *f_out = f.data() + start;
                    double *b_out = b_next.data() + start;
                    (void)takdecomp::simd::burg_update_d_simd(f_out, bp, b_out, n, k);
                    b_cur.swap(b_next);
                    if (guide_err_out != nullptr && m == snap_m) {
                        *guide_err_out = f;
                    }
                }
            }
            return computed;
        }

        // Closed-loop quantized Burg's algorithm (optionally IRLS L1-weighted).
        // Quantizes each reflection coefficient k_m to TAK's exact bitstream grid
        // BEFORE updating the lattice residuals f/b, so higher stages directly
        // compensate for the coarse 6-bit/7-bit quantization error of earlier stages.
        int quantized_burg_parcor(const double *x, int len, int order, int size_val, const double *weights,
                                  double *parcor, double *E_out) {
            if (len <= 2 || order <= 0) return 0;
            std::vector<double> f(x, x + len);
            std::vector<double> b_cur(x, x + len);
            std::vector<double> b_next(static_cast<size_t>(len));

            int const shift = 10 - size_val;
            int const step = 1 << shift;
            int const max_raw = (1 << (size_val - 1)) - 1;
            int const min_raw = -(1 << (size_val - 1));
            constexpr double inv512 = 1.0 / 512.0;

            int computed = 0;
            for (int m = 0; m < order; m++) {
                int const start = m + 1;
                int const n = len - start;
                const double *fp = f.data() + start;
                const double *bp = b_cur.data() + m;

                double num = 0.0;
                double den = 0.0;
                takdecomp::simd::burg_dot_d_simd(fp, bp, (weights != nullptr) ? (weights + start) : nullptr, n, num,
                                                 den);
                if (den <= 1e-12 || !std::isfinite(den)) break;

                double k = -2.0 * num / den;
                if (!std::isfinite(k)) break;
                if (std::abs(k) >= 0.9995) k = (k > 0.0) ? 0.9995 : -0.9995;

                // Quantize k directly to TAK's exact legal PARCOR grid.
                double k_q = 0.0;
                if (m < 2) {
                    int const q = std::clamp(static_cast<int>(std::llround(k * 512.0)), -512, 511);
                    k_q = static_cast<double>(q) * inv512;
                } else {
                    int const raw = std::clamp(static_cast<int>(std::llround(k * 512.0 / static_cast<double>(step))),
                                               min_raw, max_raw);
                    k_q = static_cast<double>(raw * step) * inv512;
                }
                parcor[m] = k_q;

                // Clamp lattice update strictly inside (-1, 1) to prevent instability when q == -512.
                double const k_upd = std::clamp(k_q, -0.998, 0.998);
                double *f_out = f.data() + start;
                double *b_out = b_next.data() + start;
                double const f_sq = takdecomp::simd::burg_update_d_simd(f_out, bp, b_out, n, k_upd);
                b_cur.swap(b_next);

                double const cur_e = f_sq / static_cast<double>(std::max(1, n));
                E_out[m] = std::max(1e-12, cur_e);
                computed = m + 1;
                if (cur_e <= 1e-12 || !std::isfinite(cur_e)) break;
            }
            return computed;
        }

        // Exact Cholesky SPD linear solver A * x = b (for Covariance IRLS-L1 LPC).
        bool cholesky_solve_spd(const std::vector<double> &A, const std::vector<double> &b, int n,
                                std::vector<double> &x) {
            std::vector<double> L(static_cast<size_t>(n * n), 0.0);
            for (int i = 0; i < n; ++i) {
                for (int j = 0; j <= i; ++j) {
                    double sum = A[static_cast<size_t>(i) * static_cast<size_t>(n) + static_cast<size_t>(j)];
                    const double *Li = L.data() + static_cast<size_t>(i * n);
                    const double *Lj = L.data() + static_cast<size_t>(j * n);
                    for (int k = 0; k < j; ++k) sum -= Li[k] * Lj[k];
                    if (i == j) {
                        if (sum <= 1e-12 || !std::isfinite(sum)) return false;
                        L[static_cast<size_t>(i) * static_cast<size_t>(n) + static_cast<size_t>(j)] = std::sqrt(sum);
                    } else {
                        L[static_cast<size_t>(i) * static_cast<size_t>(n) + static_cast<size_t>(j)] = sum / Lj[j];
                    }
                }
            }
            std::vector<double> y(static_cast<size_t>(n), 0.0);
            for (int i = 0; i < n; ++i) {
                double sum = b[static_cast<size_t>(i)];
                const double *Li = L.data() + static_cast<size_t>(i * n);
                for (int k = 0; k < i; ++k) sum -= Li[k] * y[static_cast<size_t>(k)];
                y[static_cast<size_t>(i)] = sum / Li[i];
            }
            x.assign(static_cast<size_t>(n), 0.0);
            for (int i = n - 1; i >= 0; --i) {
                double sum = y[static_cast<size_t>(i)];
                for (int k = i + 1; k < n; ++k)
                    sum -= L[static_cast<size_t>(k) * static_cast<size_t>(n) + static_cast<size_t>(i)] *
                           x[static_cast<size_t>(k)];
                x[static_cast<size_t>(i)] =
                    sum / L[static_cast<size_t>(i) * static_cast<size_t>(n) + static_cast<size_t>(i)];
                if (!std::isfinite(x[static_cast<size_t>(i)])) return false;
            }
            return true;
        }

        // Levinson step-down: converts causal predictor taps a_pred (x[n] ~= sum_{m=0}^{P-1} a_pred[m] x[n-1-m])
        // into exact TAK minimum-phase PARCOR reflection coefficients k[0..P-1].
        bool direct_to_parcor(const std::vector<double> &a_pred, int P, double *parcor_out) {
            if (P <= 0 || P > 256) return false;
            std::array<double, 256> a{};
            std::array<double, 256> a_prev{};
            for (int j = 0; j < P; ++j) a[static_cast<size_t>(j)] = -a_pred[static_cast<size_t>(j)];
            for (int m = P - 1; m >= 0; --m) {
                double const k = a[static_cast<size_t>(m)];
                if (!std::isfinite(k) || std::abs(k) >= 0.9995) return false;
                parcor_out[m] = k;
                if (m > 0) {
                    double const inv_den = 1.0 / (1.0 - k * k);
                    for (int j = 0; j < m; ++j) {
                        a_prev[static_cast<size_t>(j)] =
                            (a[static_cast<size_t>(j)] - k * a[static_cast<size_t>(m - 1 - j)]) * inv_den;
                    }
                    for (int j = 0; j < m; ++j) a[static_cast<size_t>(j)] = a_prev[static_cast<size_t>(j)];
                }
            }
            return true;
        }

        // Exact causal Covariance Cholesky + IRLS-L1 estimator -> TAK PARCOR.
        // Solves the exact unwindowed causal normal equations on [P .. len-1] in O(len*P + P^2),
        // applies IRLS-L1 weighting to minimize Laplacian residual entropy, and steps down to PARCOR.
        bool cov_irls_parcor(const double *x, int len, int P, int irls_iters, double *parcor_out) {
            if (P < 4 || P > 128 || len < P + 32) return false;
            int const count = len - P;

            std::vector<double> G(static_cast<size_t>(P * P), 0.0);
            std::vector<double> rhs(static_cast<size_t>(P), 0.0);

            // RHS[r] = sum_{i=P}^{len-1} x[i] * x[i - 1 - r]
            for (int r = 0; r < P; ++r) {
                const double *xr = x + (P - 1 - r);
                const double *x0 = x + P;
                double s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0;
                int i = 0;
                for (; i + 3 < count; i += 4) {
                    s0 += x0[i] * xr[i];
                    s1 += x0[i + 1] * xr[i + 1];
                    s2 += x0[i + 2] * xr[i + 2];
                    s3 += x0[i + 3] * xr[i + 3];
                }
                double acc = (s0 + s1) + (s2 + s3);
                for (; i < count; ++i) acc += x0[i] * xr[i];
                rhs[static_cast<size_t>(r)] = acc;
            }

            // G[r, c] = sum_{i=P}^{len-1} x[i - 1 - r] * x[i - 1 - c] in exact O(len * P + P^2) via shift recurrence.
            for (int d = 0; d < P; ++d) {
                const double *xa = x + (P - 1);
                const double *xb = x + (P - 1 - d);
                double s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0;
                int i = 0;
                for (; i + 3 < count; i += 4) {
                    s0 += xa[i] * xb[i];
                    s1 += xa[i + 1] * xb[i + 1];
                    s2 += xa[i + 2] * xb[i + 2];
                    s3 += xa[i + 3] * xb[i + 3];
                }
                double val = (s0 + s1) + (s2 + s3);
                for (; i < count; ++i) val += xa[i] * xb[i];

                G[static_cast<size_t>(d)] = val;
                G[static_cast<size_t>(d) * static_cast<size_t>(P)] = val;
                for (int r = 0; r + 1 + d < P; ++r) {
                    // Advance (r, r+d) -> (r+1, r+1+d): drop i=len-1 term, add i=P-1 term
                    int const drop_a = len - 2 - r;
                    int const drop_b = len - 2 - r - d;
                    int const add_a = P - 2 - r;
                    int const add_b = P - 2 - r - d;
                    val += x[add_a] * x[add_b] - x[drop_a] * x[drop_b];
                    int const r1 = r + 1, c1 = r + 1 + d;
                    G[static_cast<size_t>(r1) * static_cast<size_t>(P) + static_cast<size_t>(c1)] = val;
                    G[static_cast<size_t>(c1) * static_cast<size_t>(P) + static_cast<size_t>(r1)] = val;
                }
            }

            double trace = 0.0;
            for (int r = 0; r < P; ++r)
                trace += G[static_cast<size_t>(r) * static_cast<size_t>(P) + static_cast<size_t>(r)];
            if (trace <= 1e-6 || !std::isfinite(trace)) return false;
            double const mean_diag = trace / static_cast<double>(P);

            std::vector<double> a_pred;
            bool solved = false;
            for (double rel_r : {1e-6, 1e-4, 1e-2}) {
                std::vector<double> Gr = G;
                double const reg = std::max(1e-6, mean_diag * rel_r);
                for (int r = 0; r < P; ++r)
                    Gr[static_cast<size_t>(r) * static_cast<size_t>(P) + static_cast<size_t>(r)] += reg;
                if (cholesky_solve_spd(Gr, rhs, P, a_pred)) {
                    solved = true;
                    break;
                }
            }
            if (!solved) return false;

            // IRLS-L1 refinement (adaptive stride keeps O(N*P^2) fast on large frames/orders).
            int const stride = std::max(1, static_cast<int>((static_cast<int64_t>(count) * P) / 140000LL));
            std::vector<double> a_best = a_pred;
            for (int it = 0; it < irls_iters; ++it) {
                double sa = 0.0;
                int cnt_e = 0;
                std::vector<double> err(static_cast<size_t>((count + stride - 1) / stride), 0.0);
                for (int i = 0, ei = 0; i < count; i += stride, ++ei) {
                    double pred = 0.0;
                    const double *xp = x + (P + i);
                    for (int r = 0; r < P; ++r) pred += a_pred[static_cast<size_t>(r)] * xp[-1 - r];
                    double const e = std::abs(xp[0] - pred);
                    err[static_cast<size_t>(ei)] = e;
                    sa += e;
                    cnt_e++;
                }
                double const mean_e = sa / static_cast<double>(std::max(1, cnt_e));
                if (mean_e <= 1e-6) break;
                double const eps = 0.25 * mean_e;

                std::vector<double> Gw(static_cast<size_t>(P * P), 0.0);
                std::vector<double> rw(static_cast<size_t>(P), 0.0);
                for (int i = 0, ei = 0; i < count; i += stride, ++ei) {
                    double const w = 1.0 / (eps + err[static_cast<size_t>(ei)]);
                    const double *xp = x + (P + i);
                    double const wy = w * xp[0];
                    for (int r = 0; r < P; ++r) {
                        double const xr = xp[-1 - r];
                        double const wxr = w * xr;
                        rw[static_cast<size_t>(r)] += wy * xr;
                        double *Gr = Gw.data() + static_cast<size_t>(r * P);
                        for (int c = r; c < P; ++c) Gr[c] += wxr * xp[-1 - c];
                    }
                }
                double tr_w = 0.0;
                for (int r = 0; r < P; ++r) {
                    for (int c = 0; c < r; ++c)
                        Gw[static_cast<size_t>(r) * static_cast<size_t>(P) + static_cast<size_t>(c)] =
                            Gw[static_cast<size_t>(c) * static_cast<size_t>(P) + static_cast<size_t>(r)];
                    tr_w += Gw[static_cast<size_t>(r) * static_cast<size_t>(P) + static_cast<size_t>(r)];
                }
                if (tr_w <= 1e-9) break;
                double const reg_w = std::max(1e-6, (tr_w / static_cast<double>(P)) * 1e-5);
                for (int r = 0; r < P; ++r)
                    Gw[static_cast<size_t>(r) * static_cast<size_t>(P) + static_cast<size_t>(r)] += reg_w;
                std::vector<double> a_next;
                if (!cholesky_solve_spd(Gw, rw, P, a_next)) break;
                a_pred = std::move(a_next);
                a_best = a_pred;
            }

            if (direct_to_parcor(a_best, P, parcor_out)) return true;
            // Fallback with stronger ridge if borderline pole near unit circle
            std::vector<double> Gr = G;
            double const reg = std::max(1e-4, mean_diag * 2e-3);
            for (int r = 0; r < P; ++r)
                Gr[static_cast<size_t>(r) * static_cast<size_t>(P) + static_cast<size_t>(r)] += reg;
            if (cholesky_solve_spd(Gr, rhs, P, a_best) && direct_to_parcor(a_best, P, parcor_out)) return true;
            return false;
        }

        // Build tfilter from quantized PARCOR predictors (exact match to decoder),
        // then quantize to int16 filter taps using filter_quant.
        // Returns true if no int16 tap wrapped around, false if any tap wrapped.
        bool build_tfilter_and_taps(const int *predictors, int filter_order, int filter_quant,
                                    std::array<uint32_t, 256> &tfilter, int16_t *filter_out) {
            tfilter[0] = static_cast<uint32_t>(predictors[0] * 64);
            auto scale_by_predictor = [](const uint32_t p, const uint32_t v) -> int32_t {
                return static_cast<int32_t>(p * v + 256u) >> 9;
            };
            for (int i = 1; i < filter_order; i++) {
                uint32_t const p = static_cast<uint32_t>(predictors[i]);
                for (int j = 0; j < (i + 1) / 2; j++) {
                    uint32_t const v1 = tfilter[static_cast<size_t>(j)];
                    uint32_t const v2 = tfilter[static_cast<size_t>(i - 1 - j)];
                    uint32_t const x = v1 + static_cast<uint32_t>(scale_by_predictor(p, v2));
                    tfilter[static_cast<size_t>(i - 1 - j)] = v2 + static_cast<uint32_t>(scale_by_predictor(p, v1));
                    tfilter[static_cast<size_t>(j)] = x;
                }
                tfilter[static_cast<size_t>(i)] = static_cast<uint32_t>(predictors[i] * 64);
            }

            uint32_t const x = 1u << (32 - (15 - filter_quant));
            uint32_t const y = 1u << ((15 - filter_quant) - 1);
            bool clean = true;
            auto const to_filter = [&](const uint32_t t) -> int16_t {
                int32_t const quantized = static_cast<int32_t>(t + y) >> (15 - filter_quant);
                int32_t const neg = -quantized;
                if (neg < -32768 || neg > 32767) clean = false;
                return static_cast<int16_t>(static_cast<int32_t>(x - static_cast<uint32_t>(quantized)));
            };
            for (int i = 0, j = filter_order - 1; i < filter_order / 2; i++, j--) {
                filter_out[j] = to_filter(tfilter[static_cast<size_t>(i)]);
                filter_out[i] = to_filter(tfilter[static_cast<size_t>(j)]);
            }
            if ((filter_order & 1) != 0) {
                int const m = filter_order / 2;
                filter_out[m] = to_filter(tfilter[static_cast<size_t>(m)]);
            }
            return clean;
        }

        int choose_safe_filter_quant(const std::array<uint32_t, 256> &tfilter, int filter_order, int16_t *filter_out) {
            for (int fq = 10; fq >= 3; fq--) {
                uint32_t const x = 1u << (32 - (15 - fq));
                uint32_t const y = 1u << ((15 - fq) - 1);
                bool clean = true;
                for (int i = 0; i < filter_order; i++) {
                    int32_t const q = static_cast<int32_t>(tfilter[static_cast<size_t>(i)] + y) >> (15 - fq);
                    if (-q < -32768 || -q > 32767) {
                        clean = false;
                        break;
                    }
                }
                if (clean || fq == 3) {
                    auto const to_filter = [&](const uint32_t t) -> int16_t {
                        int32_t const q = static_cast<int32_t>(t + y) >> (15 - fq);
                        return static_cast<int16_t>(static_cast<int32_t>(x - static_cast<uint32_t>(q)));
                    };
                    for (int i = 0, j = filter_order - 1; i < filter_order / 2; i++, j--) {
                        filter_out[j] = to_filter(tfilter[static_cast<size_t>(i)]);
                        filter_out[i] = to_filter(tfilter[static_cast<size_t>(j)]);
                    }
                    return fq;
                }
            }
            return 10;
        }

        // Compute filter residuals, matching decoder bit-for-bit, while accumulating
        // the sum of zigzag residual magnitudes for O(1) entropy-mode estimation.
        // Because every TAK filter_order is a multiple of 4, 4-way independent
        // uint32_t accumulation vectorizes cleanly and produces bit-identical wraps.
        uint64_t compute_filter_residuals(const int32_t *__restrict decoded, int eff_size,
                                          const int16_t *__restrict filter, int filter_order, int filter_quant,
                                          int dshift, int32_t *__restrict residuals_out) {
            return takdecomp::simd::compute_filter_residuals_simd(decoded, eff_size, filter, filter_order, filter_quant,
                                                                  dshift, residuals_out);
        }

        // Fast 1-pass single-mode entropy bit cost given precomputed sum_zz.
        int fast_single_mode_bits(const int32_t *data, int n, uint64_t sum_zz) {
            if (n <= 0 || sum_zz == 0u) return 7;
            uint64_t const mean =
                std::max<uint64_t>(1u, (sum_zz + static_cast<uint64_t>(n) / 2u) / static_cast<uint64_t>(n));
            int const bw = static_cast<int>(std::bit_width(mean));
            int m0 = (bw <= 1) ? 1 : (2 * (bw - 1));
            if (bw >= 2 && ((mean >> (bw - 2)) & 1u) != 0u) m0 += 1;
            m0 = std::clamp(m0, 1, 50);

            int best = Encoder::calc_bits_needed(m0, data, n);
            if (m0 + 1 <= 50) {
                int const c1 = Encoder::calc_bits_needed(m0 + 1, data, n);
                if (c1 < best) best = c1;
            }
            if (best >= INT_MAX / 4) {
                int dummy = 0;
                best = Encoder::best_single_mode(data, n, dummy);
            }
            return 7 + best;
        }

        void quantize_parcor(const double *parcor, int filter_order, int size_val, std::vector<int> &predictors) {
            predictors.resize(static_cast<size_t>(std::max(4, filter_order)));
            int const shift = 10 - size_val;
            int const step = 1 << shift;
            int const max_raw = (1 << (size_val - 1)) - 1;
            int const min_raw = -(1 << (size_val - 1));

            for (int i = 0; i < filter_order; i++) {
                double const k = parcor[i];
                if (i < 2) {
                    int const q = static_cast<int>(std::llround(k * 512.0));
                    predictors[static_cast<size_t>(i)] = std::clamp(q, -512, 511);
                } else {
                    int const raw = static_cast<int>(std::llround(k * 512.0 / static_cast<double>(step)));
                    predictors[static_cast<size_t>(i)] = std::clamp(raw, min_raw, max_raw) * step;
                }
            }
            for (int i = filter_order; i < 4; i++) predictors[static_cast<size_t>(i)] = 0;
        }

        int filter_header_and_desc_bits(int dshift, int filter_quant, bool has_prev_subframe, bool reuse_warmup,
                                        const PredictorPacking &pack) {
            // filter_flag(1) + order_idx(4) + [reuse_flag(1)] + [warmup_lpc_mode(2) if !reuse]
            // + dshift_flag(1) + [dshift(4)] + size(1) + fq_flag(1) + [fq(3)] + predictors
            int bits = 1 + 4;
            if (has_prev_subframe) bits += 1;
            if (!reuse_warmup) bits += 2;
            bits += 1 + (dshift > 0 ? 4 : 0);
            bits += 1; // size
            bits += 1 + (filter_quant != 10 ? 3 : 0);
            bits += pack.total_bits;
            return bits;
        }

        // Choose optimal warmup_lpc_mode in {0, 1, 2} for warmup samples.
        int best_warmup_bits(const int32_t *samples, int filter_order, int uval, bool exact_partition,
                             int &best_lpc_mode_out, std::vector<int32_t> &warmup_res_out) {
            int best_bits = INT_MAX;
            int best_mode = 0;
            std::vector<int32_t> buf(static_cast<size_t>(filter_order));
            for (int lm = 0; lm <= 2; lm++) {
                std::copy(samples, samples + filter_order, buf.begin());
                inverse_lpc(buf.data(), lm, filter_order);
                int cost = 0;
                if (exact_partition) {
                    cost = Encoder::plan_residues(buf.data(), filter_order, uval).cost;
                } else {
                    int dummy = 0;
                    cost = 7 + Encoder::best_single_mode(buf.data(), filter_order, dummy);
                }
                if (cost < best_bits) {
                    best_bits = cost;
                    best_mode = lm;
                    warmup_res_out = buf;
                }
            }
            best_lpc_mode_out = best_mode;
            return best_bits;
        }

        uint32_t max_abs_range(const int32_t *p, int n) {
            uint32_t m = 0;
            for (int i = 0; i < n; i++) {
                uint32_t const s = static_cast<uint32_t>(p[i]);
                uint32_t const a = (p[i] < 0) ? (0u - s) : s;
                if (a > m) m = a;
            }
            return m;
        }

        int shift_for_int16(uint32_t max_abs) {
            int sh = 0;
            while ((max_abs >> sh) > 32767u) sh++;
            return sh;
        }
    } // namespace

    PredictorPacking compute_predictor_packing(const int *predictors, int filter_order, int size) {
        PredictorPacking best{};
        if (filter_order <= 4) {
            best.esc1 = 0;
            best.total_bits = 20 + 2 * size;
            return best;
        }

        int const shift = 10 - size;
        int const num_groups = (filter_order - 4) / 4;
        std::array<int, 64> g_req{};
        int max_req = 1;
        for (int g = 0; g < num_groups; g++) {
            int r = 1;
            for (int j = 0; j < 4; j++) {
                int const raw = predictors[4 + 4 * g + j] >> shift;
                r = std::max(r, req_sbits(raw));
            }
            g_req[static_cast<size_t>(g)] = r;
            max_req = std::max(max_req, r);
        }

        best.total_bits = INT_MAX;
        int const max_esc1 = (max_req <= size - 1) ? 1 : 0;
        for (int esc1 = 0; esc1 <= max_esc1; esc1++) {
            int const tmp = size - esc1;
            int const min_w = tmp - 3;
            PredictorPacking cur{};
            cur.esc1 = esc1;
            int bits = 20 + 2 * size + 1;
            for (int g = 0; g < num_groups; g++) {
                int const w = std::clamp(g_req[static_cast<size_t>(g)], min_w, tmp);
                cur.group_bits[static_cast<size_t>(g)] = w;
                bits += 2 + 4 * w;
            }
            cur.total_bits = bits;
            if (bits < best.total_bits) {
                best = cur;
            }
        }
        return best;
    }

    void inverse_lpc(int32_t *data, int mode, int length) {
        if (mode == 0 || length < 2) return;
        if (mode == 1) {
            for (int i = length - 1; i >= 1; i--)
                data[i] = static_cast<int32_t>(static_cast<uint32_t>(data[i]) - static_cast<uint32_t>(data[i - 1]));
        } else if (mode == 2) {
            for (int i = length - 1; i >= 2; i--)
                data[i] =
                    static_cast<int32_t>(static_cast<uint32_t>(data[i]) - 2u * static_cast<uint32_t>(data[i - 1]) +
                                         static_cast<uint32_t>(data[i - 2]));
            data[1] = static_cast<int32_t>(static_cast<uint32_t>(data[1]) - static_cast<uint32_t>(data[0]));
        } else if (mode == 3) {
            for (int i = length - 1; i >= 3; i--)
                data[i] =
                    static_cast<int32_t>(static_cast<uint32_t>(data[i]) - 3u * static_cast<uint32_t>(data[i - 1]) +
                                         3u * static_cast<uint32_t>(data[i - 2]) - static_cast<uint32_t>(data[i - 3]));
            if (length > 2) {
                data[2] = static_cast<int32_t>(static_cast<uint32_t>(data[2]) - 2u * static_cast<uint32_t>(data[1]) +
                                               static_cast<uint32_t>(data[0]));
            }
            data[1] = static_cast<int32_t>(static_cast<uint32_t>(data[1]) - static_cast<uint32_t>(data[0]));
        }
    }

    int estimate_lpc_cost(const int32_t *samples, int length, int lpc_mode) {
        std::vector<int32_t> tmp(samples, samples + length);
        inverse_lpc(tmp.data(), lpc_mode, length);
        int dummy = 0;
        return Encoder::best_single_mode(tmp.data() + 1, length - 1, dummy);
    }

    double estimate_channel_lpc_bits(const int32_t *samples, int length) {
        if (length <= 2) return 0.0;
        const int32_t *p = samples + 1;
        int const n = length - 1;
        uint32_t const peak = max_abs_range(p, n);
        if (peak == 0u) return 7.0;

        int const sh = shift_for_int16(peak);
        std::vector<double> x(static_cast<size_t>(n));
        for (int i = 0; i < n; i++) {
            x[static_cast<size_t>(i)] = static_cast<double>(p[i] >> sh);
        }

        int const order = std::min(24, n - 1);
        double r[25]{};
        compute_autocorrelation_d(x.data(), n, r, order);
        if (r[0] <= 0.0) return 7.0;

        double parcor[24]{};
        double E[24]{};
        int const got = levinson_durbin(r, order, n, parcor, E);
        double var = r[0] / static_cast<double>(n);
        if (got > 0) {
            var = std::min(var, E[got - 1]);
        }
        // Account for the downshift we applied for autocorrelation.
        double const scale_bits = static_cast<double>(sh);
        double const per_sample = std::max(0.5, 0.5 * std::log2(std::max(1.0, var)) + scale_bits + 1.5);
        return per_sample * static_cast<double>(n);
    }

    double estimate_piecewise_lpc_bits(const int32_t *samples, int length) {
        double best = estimate_channel_lpc_bits(samples, length);
        if (length >= 512) {
            int const half = (length - 1) / 2;
            // Construct two contiguous spans (each expects sample 0 skipped inside estimate_channel_lpc_bits).
            double const c0 = estimate_channel_lpc_bits(samples, half + 1);
            double const c1 = estimate_channel_lpc_bits(samples + half, length - half);
            best = std::min(best, c0 + c1 + 90.0);
        }
        return best;
    }

    void compute_guide_residuals(const int32_t *samples, int length, std::vector<int32_t> &out) {
        out.assign(samples, samples + length);
        if (length <= 20) return;

        uint32_t const peak = max_abs_range(samples, length);
        if (peak == 0u || peak > (32767u << 16)) return;

        int const min_sh = shift_for_int16(peak);
        int pred_sh = min_sh;
        while (pred_sh < 16 && (peak >> pred_sh) > 8191u) pred_sh++;
        int const dshift = std::min(16, pred_sh);

        std::vector<double> x(static_cast<size_t>(length));
        for (int i = 0; i < length; i++) {
            x[static_cast<size_t>(i)] = static_cast<double>(samples[i] >> dshift);
        }

        int const order = 16;
        double r[17]{};
        compute_autocorrelation_d(x.data(), length, r, order);
        double parcor[16]{};
        double E[16]{};
        if (levinson_durbin(r, order, length, parcor, E) < order) return;

        std::vector<int> preds;
        quantize_parcor(parcor, order, 7, preds);
        std::array<uint32_t, 256> tfilter{};
        int16_t filter[256]{};
        int fq = 10;
        if (!build_tfilter_and_taps(preds.data(), order, 10, tfilter, filter)) {
            fq = choose_safe_filter_quant(tfilter, order, filter);
        }
        std::vector<int32_t> res(static_cast<size_t>(length - order));
        compute_filter_residuals(samples, length, filter, order, fq, dshift, res.data());
        for (int i = 0; i < order; i++) out[static_cast<size_t>(i)] = samples[i];
        std::copy(res.begin(), res.end(), out.begin() + order);
    }

    static inline int decode_complexity_penalty(int filter_order, int subframe_size, double lambda) {
        if (lambda <= 0.0 || filter_order <= 0) return 0;
        return static_cast<int>(
            std::llround(lambda * static_cast<double>(filter_order) * (static_cast<double>(subframe_size) / 1024.0)));
    }

    bool find_best_filter(const int32_t *subframe_data, int subframe_size, int prev_subframe_size, int uval,
                          const EncoderConfig &cfg, FilterConfig &best_out, bool deep_estimators) {
        if (subframe_size <= 0) return false;
        int const max_idx = std::min(cfg.max_filter_order_idx, 14);
        int const tap_cap = (cfg.max_decode_taps > 0) ? cfg.max_decode_taps : 256;
        bool const has_prev = (prev_subframe_size > 0);

        // Determine maximum legal order across non-reuse and reuse paths.
        int max_order_noreuse = 0;
        int max_order_reuse = 0;
        for (int idx = 0; idx <= max_idx; idx++) {
            int const ord = predictor_sizes[static_cast<size_t>(idx)];
            if (ord == 0 || ord > tap_cap) continue;
            if (subframe_size > ord) max_order_noreuse = ord;
            if (has_prev && prev_subframe_size >= ord) max_order_reuse = ord;
        }
        int const max_order = std::max(max_order_noreuse, max_order_reuse);
        if (max_order == 0) return false;

        uint32_t const sub_peak = max_abs_range(subframe_data, subframe_size);
        if (sub_peak == 0u) return false; // all zeros: unfiltered mode 0 wins at 8 bits
        if (sub_peak > (32767u << 16)) return false;

        // Build candidate estimators (each yields nested PARCOR for all orders 1..max_order).
        struct Estimator {
            std::array<double, 256> parcor{};
            std::array<double, 256> E{};
            int max_valid = 0;
        };
        std::vector<Estimator> estimators;
        estimators.reserve(7);

        // Prepare scaled double buffer for the subframe (plus small history prefix if available).
        int const ac_hist = std::min(prev_subframe_size, max_order_reuse);
        int const ac_len = subframe_size + (ac_hist > 0 ? std::min(ac_hist, 64) : 0);
        const int32_t *ac_src = subframe_data - (ac_len - subframe_size);
        uint32_t const ac_peak = std::max(sub_peak, max_abs_range(ac_src, ac_len - subframe_size));
        if (ac_peak > (32767u << 16)) {
            // Fall back to subframe-only if preceding samples exceed 16+16 range.
            ac_src = subframe_data;
        }
        int const ac_n = static_cast<int>(subframe_data + subframe_size - ac_src);
        int const ac_sh = shift_for_int16(max_abs_range(ac_src, ac_n));

        std::vector<double> x_ac(static_cast<size_t>(ac_n));
        for (int i = 0; i < ac_n; i++) {
            x_ac[static_cast<size_t>(i)] = static_cast<double>(ac_src[i] >> ac_sh);
        }

        // Estimator 0: Unwindowed autocorrelation (always fast) — two-stage so
        // near-exact low-order signals (e.g. pure tones) skip high lags 33..256,
        // and pure white noise exits immediately without testing FIR candidates.
        int best_ac_ord = max_order;
        double ac_gain_bits = 1e9;
        bool ac_near_exact = false;
        {
            Estimator est;
            std::array<double, 257> r{};
            int const ac_ord = std::min(max_order, ac_n - 1);
            int const stage1_ord = std::min(ac_ord, 32);
            compute_autocorrelation_range_d(x_ac.data(), ac_n, r.data(), 0, stage1_ord);
            double const raw_var = std::max(1e-12, r[0] / static_cast<double>(std::max(1, ac_n)));
            est.max_valid = levinson_durbin(r.data(), stage1_ord, ac_n, est.parcor.data(), est.E.data());
            if (ac_ord > stage1_ord && est.max_valid == stage1_ord &&
                est.E[static_cast<size_t>(stage1_ord - 1)] > raw_var * 1e-6) {
                compute_autocorrelation_range_d(x_ac.data(), ac_n, r.data(), stage1_ord + 1, ac_ord);
                est.max_valid = levinson_durbin(r.data(), ac_ord, ac_n, est.parcor.data(), est.E.data());
            }
            if (est.max_valid >= 4) {
                double const raw_mdl = 0.5 * static_cast<double>(subframe_size) * std::log2(raw_var);
                double best_mdl = 1e18;
                double best_var = raw_var;
                int chosen_ord = 4;
                for (int idx = 0; idx <= max_idx; idx++) {
                    int const ord = predictor_sizes[static_cast<size_t>(idx)];
                    if (ord == 0 || ord > est.max_valid || ord > tap_cap) continue;
                    double const v = std::max(1e-12, est.E[static_cast<size_t>(ord - 1)]);
                    double const cpen = static_cast<double>(
                        decode_complexity_penalty(ord, subframe_size, cfg.decode_complexity_lambda));
                    double const mdl = 0.5 * static_cast<double>(subframe_size) * std::log2(v) + 25.0 +
                                       4.5 * static_cast<double>(ord) + cpen;
                    if (mdl < best_mdl) {
                        best_mdl = mdl;
                        best_var = v;
                        chosen_ord = ord;
                    }
                }
                // White-noise fast exit: if even the best continuous LPC + descriptor
                // overhead is worse than unfiltered by >= 24 bits, no quantized fixed-point
                // TAK filter can beat the unfiltered path.
                if (best_mdl >= raw_mdl + 24.0) return false;

                best_ac_ord = chosen_ord;
                ac_gain_bits = 0.5 * static_cast<double>(subframe_size) * std::log2(std::max(1.0, raw_var / best_var));
                ac_near_exact = (best_var <= raw_var * 1e-6);
                estimators.push_back(est);
            }
        }

        // White-noise fast exit: if even the best LPC order yields < 20 bits of
        // prediction gain across the whole subframe, unfiltered mode 0..50 wins
        // and running Burg/IRLS/Tukey/Hann cannot help.
        bool const worthwhile_filter = (ac_gain_bits >= 20.0);
        int const burg_cap = ac_near_exact ? std::min(max_order, std::max(16, best_ac_ord * 2))
                                           : (deep_estimators ? std::min(max_order, std::max(48, best_ac_ord * 2))
                                                              : std::min(max_order, std::max(32, best_ac_ord * 2)));
        int const burg_ord = std::min(burg_cap, ac_n - 2);

        // Estimator 1: Closed-loop quantized Burg (size=7 grid) — compensates for TAK's
        // coarse PARCOR quantization inside the lattice recursion itself.
        if (worthwhile_filter && !cfg.fast_split_screen && cfg.try_burg && cfg.preset >= 1 && ac_n >= 32 &&
            burg_ord >= 4) {
            Estimator est;
            est.max_valid =
                quantized_burg_parcor(x_ac.data(), ac_n, burg_ord, 7, nullptr, est.parcor.data(), est.E.data());
            if (est.max_valid >= 4) estimators.push_back(est);
        }

        // Deep-polish estimators run ONLY on the final winning subframes (deep_estimators == true),
        // keeping partition search fast while giving every emitted subframe all 7 estimators.
        if (worthwhile_filter && deep_estimators && !cfg.fast_split_screen && burg_ord >= 4) {
            // Estimator 2: Standard Burg's method (captures guide residuals for IRLS L1 Burg).
            std::vector<double> burg_guide_err;
            bool const want_irls = (cfg.try_burg && cfg.preset >= 2 && ac_n >= 48);
            if (cfg.try_burg) {
                Estimator est;
                est.max_valid = burg_parcor(x_ac.data(), ac_n, burg_ord, est.parcor.data(), est.E.data(),
                                            want_irls ? &burg_guide_err : nullptr, 16);
                if (est.max_valid >= 4) estimators.push_back(est);
            }

            // Estimator 3: IRLS L1-weighted closed-loop Burg — directly targets Laplacian/Rice
            // entropy and suppresses transient spikes inside a subframe.
            if (want_irls && static_cast<int>(burg_guide_err.size()) == ac_n) {
                double sum_abs = 0.0;
                for (int i = 16; i < ac_n; i++) sum_abs += std::abs(burg_guide_err[static_cast<size_t>(i)]);
                double const mean_abs = sum_abs / static_cast<double>(std::max(1, ac_n - 16));
                if (mean_abs > 1e-6) {
                    double const eps = 0.25 * mean_abs;
                    std::vector<double> weights(static_cast<size_t>(ac_n), 1.0);
                    for (int i = 0; i < ac_n; i++) {
                        weights[static_cast<size_t>(i)] =
                            1.0 / (eps + std::abs(burg_guide_err[static_cast<size_t>(i)]));
                    }
                    Estimator est;
                    est.max_valid = quantized_burg_parcor(x_ac.data(), ac_n, burg_ord, 7, weights.data(),
                                                          est.parcor.data(), est.E.data());
                    if (est.max_valid >= 4) estimators.push_back(est);
                }
            }

            // Estimator 4: Closed-loop quantized Burg on size=6 grid (at -p2+ where high-order
            // size=6 filters often beat size=7 due to lower predictor descriptor overhead).
            if (cfg.try_burg && cfg.preset >= 2 && ac_n >= 64) {
                Estimator est;
                est.max_valid =
                    quantized_burg_parcor(x_ac.data(), ac_n, burg_ord, 6, nullptr, est.parcor.data(), est.E.data());
                if (est.max_valid >= 4) estimators.push_back(est);
            }

            // Estimator 5: Tukey-windowed autocorrelation (10% cosine taper on each edge).
            if (cfg.try_tukey && ac_n >= 32) {
                std::vector<double> x_win = x_ac;
                int const taper = std::max(4, ac_n / 10);
                for (int i = 0; i < taper; i++) {
                    double const w =
                        0.5 * (1.0 - std::cos(kPi * static_cast<double>(i + 1) / static_cast<double>(taper + 1)));
                    x_win[static_cast<size_t>(i)] *= w;
                    x_win[static_cast<size_t>(ac_n - 1 - i)] *= w;
                }
                Estimator est;
                std::array<double, 257> r{};
                int const win_ord = std::min(burg_cap, ac_n - 1);
                compute_autocorrelation_d(x_win.data(), ac_n, r.data(), win_ord);
                est.max_valid = levinson_durbin(r.data(), win_ord, ac_n, est.parcor.data(), est.E.data());
                if (est.max_valid >= 4) estimators.push_back(est);
            }

            // Estimator 6: Hann-windowed autocorrelation (reduces spectral leakage on tonal music/speech).
            if (cfg.try_tukey && cfg.preset >= 3 && ac_n >= 64) {
                std::vector<double> x_win(static_cast<size_t>(ac_n));
                double const inv_n = 2.0 * kPi / static_cast<double>(ac_n - 1);
                for (int i = 0; i < ac_n; i++) {
                    x_win[static_cast<size_t>(i)] =
                        x_ac[static_cast<size_t>(i)] * (0.5 - 0.5 * std::cos(inv_n * static_cast<double>(i)));
                }
                Estimator est;
                std::array<double, 257> r{};
                int const win_ord = std::min(burg_cap, ac_n - 1);
                compute_autocorrelation_d(x_win.data(), ac_n, r.data(), win_ord);
                est.max_valid = levinson_durbin(r.data(), win_ord, ac_n, est.parcor.data(), est.E.data());
                if (est.max_valid >= 4) estimators.push_back(est);
            }
        }

        if (estimators.empty()) return false;

        // Rank (order_idx, reuse, est_idx) candidates using MDL score so we evaluate
        // exact quantized residuals on the most promising orders without wasting work.
        struct OrderCand {
            int order_idx = 0;
            int est_idx = 0;
            bool reuse = false;
            double score = 0.0;
        };
        std::vector<OrderCand> order_cands;
        order_cands.reserve(64);

        for (int idx = 0; idx <= max_idx; idx++) {
            int const ord = predictor_sizes[static_cast<size_t>(idx)];
            if (ord == 0 || ord > tap_cap) continue;
            bool const can_reuse = has_prev && (prev_subframe_size >= ord);
            bool const can_noreuse = (subframe_size > ord);
            if (!can_reuse && !can_noreuse) continue;

            double const cpen =
                static_cast<double>(decode_complexity_penalty(ord, subframe_size, cfg.decode_complexity_lambda));
            for (int e = 0; e < static_cast<int>(estimators.size()); e++) {
                if (estimators[static_cast<size_t>(e)].max_valid < ord) continue;
                double const var = std::max(1e-6, estimators[static_cast<size_t>(e)].E[static_cast<size_t>(ord - 1)]);
                double const est_desc = 25.0 + 4.5 * static_cast<double>(ord) + cpen;
                if (can_reuse) {
                    double const sc = 0.5 * static_cast<double>(subframe_size) * std::log2(var) + est_desc;
                    order_cands.push_back({idx, e, true, sc});
                }
                // Non-reuse only needs to compete when reuse is unavailable, or for small orders / high presets.
                if (can_noreuse && (!can_reuse || (ord <= 32 && cfg.preset >= 2))) {
                    double const warm_pen = static_cast<double>(ord) *
                                            (0.5 * std::log2(std::max(2.0, static_cast<double>(sub_peak))) + 1.0);
                    double const sc =
                        0.5 * static_cast<double>(subframe_size - ord) * std::log2(var) + est_desc + warm_pen;
                    order_cands.push_back({idx, e, false, sc});
                }
            }
        }
        if (order_cands.empty()) return false;

        std::sort(order_cands.begin(), order_cands.end(),
                  [](const OrderCand &a, const OrderCand &b) { return a.score < b.score; });

        int const max_screen =
            cfg.fast_split_screen
                ? 3
                : (deep_estimators ? ((cfg.preset <= 1) ? 6 : ((cfg.preset == 2) ? 10 : ((cfg.preset == 3) ? 14 : 18)))
                                   : ((cfg.preset == 0) ? 3 : ((cfg.preset == 1) ? 4 : ((cfg.preset == 2) ? 5 : 6))));
        if (static_cast<int>(order_cands.size()) > max_screen) {
            order_cands.resize(static_cast<size_t>(max_screen));
        }

        // Precompute fast non-reuse warmup bits per order_idx so we never recompute.
        std::array<int, 16> cached_warm_bits{};
        std::array<int, 16> cached_warm_lpc{};
        std::array<std::vector<int32_t>, 16> cached_warm_res{};
        cached_warm_bits.fill(-1);

        // Keep top K candidates by fast screening score, then re-score with exact plan_residues.
        int const top_k = cfg.fast_split_screen
                              ? 1
                              : (deep_estimators ? ((cfg.preset <= 1) ? 3 : ((cfg.preset == 2) ? 4 : 6))
                                                 : ((cfg.preset <= 2) ? 2 : 3));
        struct ScreenedCand {
            FilterConfig fc;
            int est_idx = 0;
            int min_dshift = 0;
        };
        std::vector<ScreenedCand> top_cands;
        top_cands.reserve(static_cast<size_t>(top_k) + size_t{4});

        std::vector<int32_t> resid_buf(static_cast<size_t>(subframe_size));
        std::array<uint32_t, 256> tfilter{};
        int16_t filter[256]{};

        auto cand_obj = [&](const FilterConfig &fc) -> int {
            return fc.total_bits +
                   decode_complexity_penalty(fc.filter_order, subframe_size, cfg.decode_complexity_lambda);
        };

        auto push_top = [&](ScreenedCand &&sc) {
            if (static_cast<int>(top_cands.size()) < top_k) {
                top_cands.push_back(std::move(sc));
                std::sort(top_cands.begin(), top_cands.end(), [&](const ScreenedCand &a, const ScreenedCand &b) {
                    return cand_obj(a.fc) < cand_obj(b.fc);
                });
            } else if (cand_obj(sc.fc) < cand_obj(top_cands.back().fc)) {
                top_cands.back() = std::move(sc);
                std::sort(top_cands.begin(), top_cands.end(), [&](const ScreenedCand &a, const ScreenedCand &b) {
                    return cand_obj(a.fc) < cand_obj(b.fc);
                });
            }
        };

        // Anchor dshift on the #1 order candidate so subsequent orders screen
        // at a single dshift instead of re-sweeping the whole range.
        int anchor_dshift = -1;
        int const primary_sz = cfg.try_size7 ? 7 : 6;

        for (size_t ci = 0; ci < order_cands.size(); ci++) {
            const auto &oc = order_cands[ci];
            int const ord = predictor_sizes[static_cast<size_t>(oc.order_idx)];
            const int32_t *eff_data = oc.reuse ? (subframe_data - ord) : subframe_data;
            int const eff_size = oc.reuse ? (subframe_size + ord) : subframe_size;
            int const n_res = eff_size - ord;

            uint32_t eff_peak = sub_peak;
            if (oc.reuse) {
                eff_peak = std::max(sub_peak, max_abs_range(eff_data, ord));
                if (eff_peak > (32767u << 16)) continue;
            }
            int const min_dshift = shift_for_int16(eff_peak);
            int pred_dshift = min_dshift;
            while (pred_dshift < 16 && (eff_peak >> pred_dshift) > 8191u) pred_dshift++;

            int dshift_lo = 0;
            int dshift_hi = 0;
            if (anchor_dshift < 0) {
                dshift_lo =
                    (cfg.preset == 0 || cfg.fast_split_screen) ? std::max(min_dshift, pred_dshift - 1) : min_dshift;
                dshift_hi = std::min(16, pred_dshift + 1);
            } else {
                dshift_lo = std::clamp(anchor_dshift, min_dshift, 16);
                dshift_hi = dshift_lo;
            }

            int warm_bits = 0;
            int warm_lpc = 0;
            if (!oc.reuse) {
                if (cached_warm_bits[static_cast<size_t>(oc.order_idx)] < 0) {
                    cached_warm_bits[static_cast<size_t>(oc.order_idx)] = best_warmup_bits(
                        subframe_data, ord, uval, false, cached_warm_lpc[static_cast<size_t>(oc.order_idx)],
                        cached_warm_res[static_cast<size_t>(oc.order_idx)]);
                }
                warm_bits = cached_warm_bits[static_cast<size_t>(oc.order_idx)];
                warm_lpc = cached_warm_lpc[static_cast<size_t>(oc.order_idx)];
            }

            const double *parcor = estimators[static_cast<size_t>(oc.est_idx)].parcor.data();

            std::vector<int> preds_p;
            quantize_parcor(parcor, ord, primary_sz, preds_p);
            PredictorPacking const pack_p = compute_predictor_packing(preds_p.data(), ord, primary_sz);

            int fq_p = 10;
            if (!build_tfilter_and_taps(preds_p.data(), ord, 10, tfilter, filter)) {
                fq_p = choose_safe_filter_quant(tfilter, ord, filter);
            }

            int best_sh = -1;
            int best_bits_p = INT_MAX;
            for (int dshift = dshift_lo; dshift <= dshift_hi; dshift++) {
                uint64_t const sum_zz =
                    compute_filter_residuals(eff_data, eff_size, filter, ord, fq_p, dshift, resid_buf.data());
                int const res_bits = fast_single_mode_bits(resid_buf.data(), n_res, sum_zz);
                int const hdr_bits = filter_header_and_desc_bits(dshift, fq_p, has_prev, oc.reuse, pack_p);
                int const tot = hdr_bits + warm_bits + res_bits;
                if (tot < best_bits_p) {
                    best_bits_p = tot;
                    best_sh = dshift;
                }
            }

            if (best_sh < 0) continue;
            if (anchor_dshift < 0) anchor_dshift = best_sh;

            if (static_cast<int>(top_cands.size()) < top_k || best_bits_p < top_cands.back().fc.total_bits) {
                FilterConfig fc;
                fc.order_index = oc.order_idx;
                fc.filter_order = ord;
                fc.filter_quant = fq_p;
                fc.dshift = best_sh;
                fc.size = primary_sz;
                fc.reuse_warmup = oc.reuse;
                fc.predictors = std::move(preds_p);
                fc.warmup_lpc_mode = warm_lpc;
                if (!oc.reuse) fc.warmup_residuals = cached_warm_res[static_cast<size_t>(oc.order_idx)];
                fc.total_bits = best_bits_p;
                push_top({std::move(fc), oc.est_idx, min_dshift});
            }
        }

        if (top_cands.empty()) return false;

        // Check dshift +-1 and size=6 ONLY on the surviving top candidates (instead
        // of multiplying FIR passes across all screened orders).
        if (!cfg.fast_split_screen) {
            size_t const base_cnt = top_cands.size();
            for (size_t ti = 0; ti < base_cnt; ti++) {
                auto const seed = top_cands[ti];
                int const ord = seed.fc.filter_order;
                const int32_t *eff_data = seed.fc.reuse_warmup ? (subframe_data - ord) : subframe_data;
                int const eff_size = seed.fc.reuse_warmup ? (subframe_size + ord) : subframe_size;
                int const n_res = eff_size - ord;
                int const warm_bits =
                    seed.fc.reuse_warmup ? 0 : cached_warm_bits[static_cast<size_t>(seed.fc.order_index)];

                // Check neighboring dshift +-1 on #1 winner when preset >= 2.
                if (ti == 0 && cfg.preset >= 2) {
                    build_tfilter_and_taps(seed.fc.predictors.data(), ord, seed.fc.filter_quant, tfilter, filter);
                    PredictorPacking const pack =
                        compute_predictor_packing(seed.fc.predictors.data(), ord, seed.fc.size);
                    for (int delta : {-1, 1}) {
                        int const dsh = seed.fc.dshift + delta;
                        if (dsh < seed.min_dshift || dsh > 16) continue;
                        uint64_t const sum_zz = compute_filter_residuals(eff_data, eff_size, filter, ord,
                                                                         seed.fc.filter_quant, dsh, resid_buf.data());
                        int const res_bits = fast_single_mode_bits(resid_buf.data(), n_res, sum_zz);
                        int const tot = filter_header_and_desc_bits(dsh, seed.fc.filter_quant, has_prev,
                                                                    seed.fc.reuse_warmup, pack) +
                                        warm_bits + res_bits;
                        if (tot < top_cands[ti].fc.total_bits) {
                            top_cands[ti].fc.dshift = dsh;
                            top_cands[ti].fc.total_bits = tot;
                        }
                    }
                }

                // Check size = 6 at the winning dshift (saves descriptor bits at high orders).
                if (cfg.try_size7 && (ti == 0 || cfg.preset >= 2) && (cfg.preset >= 1 || ord >= 12)) {
                    const double *parcor = estimators[static_cast<size_t>(seed.est_idx)].parcor.data();
                    std::vector<int> preds6;
                    quantize_parcor(parcor, ord, 6, preds6);
                    PredictorPacking const pack6 = compute_predictor_packing(preds6.data(), ord, 6);
                    int fq6 = 10;
                    if (!build_tfilter_and_taps(preds6.data(), ord, 10, tfilter, filter)) {
                        fq6 = choose_safe_filter_quant(tfilter, ord, filter);
                    }
                    int const use_sh = top_cands[ti].fc.dshift;
                    uint64_t const sum_zz =
                        compute_filter_residuals(eff_data, eff_size, filter, ord, fq6, use_sh, resid_buf.data());
                    int const res_bits = fast_single_mode_bits(resid_buf.data(), n_res, sum_zz);
                    int const tot6 = filter_header_and_desc_bits(use_sh, fq6, has_prev, seed.fc.reuse_warmup, pack6) +
                                     warm_bits + res_bits;
                    if (tot6 < top_cands[ti].fc.total_bits + 32) {
                        FilterConfig fc6 = top_cands[ti].fc;
                        fc6.size = 6;
                        fc6.filter_quant = fq6;
                        fc6.predictors = std::move(preds6);
                        fc6.total_bits = tot6;
                        top_cands.push_back({std::move(fc6), seed.est_idx, seed.min_dshift});
                    }
                }
            }
        }

        // Re-derive PARCOR on the exact shifted signal (samples >> dshift) for the
        // best candidate if its winning dshift differs from ac_sh, since truncation
        // at high dshift changes the quantized history the filter actually sees.
        if (!cfg.fast_split_screen && cfg.preset >= 2 && top_cands[0].fc.dshift != ac_sh) {
            FilterConfig const &seed = top_cands[0].fc;
            int const ord = seed.filter_order;
            const int32_t *eff_data = seed.reuse_warmup ? (subframe_data - ord) : subframe_data;
            int const eff_size = seed.reuse_warmup ? (subframe_size + ord) : subframe_size;
            int const n_res = eff_size - ord;
            std::vector<double> x_sh(static_cast<size_t>(eff_size));
            for (int i = 0; i < eff_size; i++) {
                x_sh[static_cast<size_t>(i)] = static_cast<double>(eff_data[i] >> seed.dshift);
            }
            std::array<double, 256> p_sh{};
            std::array<double, 256> e_sh{};
            bool ok = false;
            if (cfg.try_burg && cfg.preset >= 3) {
                ok = burg_parcor(x_sh.data(), eff_size, ord, p_sh.data(), e_sh.data()) >= ord;
            } else {
                std::array<double, 257> r_sh{};
                compute_autocorrelation_d(x_sh.data(), eff_size, r_sh.data(), ord);
                ok = levinson_durbin(r_sh.data(), ord, eff_size, p_sh.data(), e_sh.data()) >= ord;
            }
            if (ok) {
                FilterConfig alt = seed;
                quantize_parcor(p_sh.data(), ord, alt.size, alt.predictors);
                int fq = 10;
                if (!build_tfilter_and_taps(alt.predictors.data(), ord, 10, tfilter, filter)) {
                    fq = choose_safe_filter_quant(tfilter, ord, filter);
                }
                alt.filter_quant = fq;
                uint64_t const sum_zz =
                    compute_filter_residuals(eff_data, eff_size, filter, ord, fq, alt.dshift, resid_buf.data());
                int const res_bits = fast_single_mode_bits(resid_buf.data(), n_res, sum_zz);
                PredictorPacking const pack = compute_predictor_packing(alt.predictors.data(), ord, alt.size);
                int const warm_bits = alt.reuse_warmup ? 0 : cached_warm_bits[static_cast<size_t>(alt.order_index)];
                alt.total_bits = filter_header_and_desc_bits(alt.dshift, fq, has_prev, alt.reuse_warmup, pack) +
                                 warm_bits + res_bits;
                if (alt.total_bits < seed.total_bits) {
                    top_cands.push_back({std::move(alt), top_cands[0].est_idx, top_cands[0].min_dshift});
                }
            }
        }

        // Exact causal Covariance Cholesky + IRLS-L1 -> TAK PARCOR on the winning order(s)
        // during deep polish: directly minimizes causal L1 residual entropy on the exact
        // shifted history + residual span [ord .. eff_size-1] without window/symmetry bias.
        if (deep_estimators && !cfg.fast_split_screen && cfg.preset >= 2 && !top_cands.empty()) {
            int const max_cov_ord = cfg.max_compression ? 128 : ((cfg.preset >= 3) ? 96 : 64);
            int const irls_iters = (cfg.preset >= 3) ? 2 : 1;
            int const n_cov_try = cfg.max_compression ? 2 : 1;
            int tried_ord = -1;
            int cov_done = 0;
            size_t const init_cnt = top_cands.size();
            for (size_t ci = 0; ci < init_cnt && cov_done < n_cov_try; ++ci) {
                FilterConfig const seed = top_cands[ci].fc;
                int const ord = seed.filter_order;
                if (ord < 4 || ord > max_cov_ord || ord == tried_ord) continue;
                const int32_t *eff_data = seed.reuse_warmup ? (subframe_data - ord) : subframe_data;
                int const eff_size = seed.reuse_warmup ? (subframe_size + ord) : subframe_size;
                int const n_res = eff_size - ord;
                if (n_res < 32) continue;

                tried_ord = ord;
                cov_done++;
                std::vector<double> x_cov(static_cast<size_t>(eff_size));
                for (int i = 0; i < eff_size; ++i) {
                    x_cov[static_cast<size_t>(i)] = static_cast<double>(eff_data[i] >> seed.dshift);
                }
                std::array<double, 128> p_cov{};
                if (!cov_irls_parcor(x_cov.data(), eff_size, ord, irls_iters, p_cov.data())) continue;

                auto try_cov_sz = [&](int sz) {
                    FilterConfig alt = seed;
                    alt.size = sz;
                    quantize_parcor(p_cov.data(), ord, sz, alt.predictors);
                    int fq = 10;
                    if (!build_tfilter_and_taps(alt.predictors.data(), ord, 10, tfilter, filter)) {
                        fq = choose_safe_filter_quant(tfilter, ord, filter);
                    }
                    alt.filter_quant = fq;
                    uint64_t const sum_zz =
                        compute_filter_residuals(eff_data, eff_size, filter, ord, fq, alt.dshift, resid_buf.data());
                    int const res_bits = fast_single_mode_bits(resid_buf.data(), n_res, sum_zz);
                    PredictorPacking const pack = compute_predictor_packing(alt.predictors.data(), ord, sz);
                    int const warm_bits = alt.reuse_warmup ? 0 : cached_warm_bits[static_cast<size_t>(alt.order_index)];
                    alt.total_bits = filter_header_and_desc_bits(alt.dshift, fq, has_prev, alt.reuse_warmup, pack) +
                                     warm_bits + res_bits;
                    if (alt.total_bits < seed.total_bits + 32) {
                        top_cands.push_back({std::move(alt), top_cands[ci].est_idx, top_cands[ci].min_dshift});
                    }
                };
                try_cov_sz(seed.size);
                if (cfg.preset >= 3 && seed.size == 7) {
                    try_cov_sz(6);
                }
            }
        }

        // Exact partitioned-residue scoring on the top candidates.
        // During fast screening / non-deep finalist ranking, cap exact DP scoring to the
        // leading candidates while keeping full candidate coverage during deep polish.
        if (cfg.fast_split_screen || !cfg.deep_polish) {
            std::sort(top_cands.begin(), top_cands.end(),
                      [&](const auto &a, const auto &b) { return cand_obj(a.fc) < cand_obj(b.fc); });
            size_t const cap = cfg.fast_split_screen ? 1u : 2u;
            if (top_cands.size() > cap) top_cands.resize(cap);
        }

        FilterConfig best_exact;
        int best_exact_obj = INT_MAX;
        for (auto &sc : top_cands) {
            auto &fc = sc.fc;
            int const ord = fc.filter_order;
            const int32_t *eff_data = fc.reuse_warmup ? (subframe_data - ord) : subframe_data;
            int const eff_size = fc.reuse_warmup ? (subframe_size + ord) : subframe_size;
            int const n_res = eff_size - ord;

            build_tfilter_and_taps(fc.predictors.data(), ord, fc.filter_quant, tfilter, filter);
            fc.filter_residuals.resize(static_cast<size_t>(n_res));
            compute_filter_residuals(eff_data, eff_size, filter, ord, fc.filter_quant, fc.dshift,
                                     fc.filter_residuals.data());

            int warm_bits = 0;
            if (!fc.reuse_warmup) {
                warm_bits = best_warmup_bits(subframe_data, ord, uval, true, fc.warmup_lpc_mode, fc.warmup_residuals);
            }
            int const res_bits = Encoder::plan_residues(fc.filter_residuals.data(), n_res, uval).cost;
            PredictorPacking const pack = compute_predictor_packing(fc.predictors.data(), ord, fc.size);
            int const hdr_bits =
                filter_header_and_desc_bits(fc.dshift, fc.filter_quant, has_prev, fc.reuse_warmup, pack);
            int const tot = hdr_bits + warm_bits + res_bits;
            int const obj = tot + decode_complexity_penalty(ord, subframe_size, cfg.decode_complexity_lambda);
            if (obj < best_exact_obj) {
                best_exact_obj = obj;
                fc.total_bits = tot;
                best_exact = std::move(fc);
            }
        }

        best_out = std::move(best_exact);
        return true;
    }

    void refine_filter(const int32_t *subframe_data, int subframe_size, int prev_subframe_size, int uval,
                       const EncoderConfig &cfg, FilterConfig &fc) {
        if (fc.filter_order <= 0) return;
        int const ref_passes = cfg.max_compression ? std::max(2, cfg.refinement_passes) : cfg.refinement_passes;
        int const ref_taps = cfg.max_compression ? std::max(32, cfg.refinement_taps) : cfg.refinement_taps;
        bool const do_rd_prune = (cfg.preset >= 1 && fc.filter_order > 4);
        if ((ref_passes <= 0 || ref_taps <= 0) && !do_rd_prune) return;

        bool const has_prev = (prev_subframe_size > 0);
        int const ord = fc.filter_order;
        const int32_t *eff_data = fc.reuse_warmup ? (subframe_data - ord) : subframe_data;
        int const eff_size = fc.reuse_warmup ? (subframe_size + ord) : subframe_size;
        int const n_res = eff_size - ord;
        if (n_res <= 0) return;

        uint32_t const eff_peak = max_abs_range(eff_data, eff_size);
        int const min_dshift = shift_for_int16(eff_peak);
        int const warm_bits = fc.reuse_warmup ? 0 : Encoder::plan_residues(fc.warmup_residuals.data(), ord, uval).cost;
        std::vector<int32_t> trial_res(static_cast<size_t>(n_res));
        std::array<uint32_t, 256> tfilter{};
        alignas(32) int16_t filter[256]{};

        auto price_trial = [&](int dsh, int fq, uint64_t sum_zz) {
            PredictorPacking const pack = compute_predictor_packing(fc.predictors.data(), ord, fc.size);
            int const hdr_bits = filter_header_and_desc_bits(dsh, fq, has_prev, fc.reuse_warmup, pack);
            return hdr_bits + warm_bits + fast_single_mode_bits(trial_res.data(), n_res, sum_zz);
        };

        uint64_t init_zz = 0;
        for (int32_t r : fc.filter_residuals) {
            init_zz += (static_cast<uint32_t>(r) << 1) ^ (r < 0 ? ~0u : 0u);
        }
        PredictorPacking const init_pack = compute_predictor_packing(fc.predictors.data(), ord, fc.size);
        int cur_obj = filter_header_and_desc_bits(fc.dshift, fc.filter_quant, has_prev, fc.reuse_warmup, init_pack) +
                      warm_bits + fast_single_mode_bits(fc.filter_residuals.data(), n_res, init_zz);

        FilterConfig const before_ref = fc;
        bool any_changed = false;

        // Build tap refinement schedule: leading taps 0..N_lead-1 plus top
        // highest-magnitude remaining taps across the whole filter.
        if (ref_passes > 0 && ref_taps > 0) {
            int const n_lead = std::min(ord, ref_taps);
            std::vector<int> tap_order;
            tap_order.reserve(static_cast<size_t>(ord));
            for (int i = 0; i < n_lead; i++) tap_order.push_back(i);

            int const extra_cap = cfg.max_compression ? 64 : ((cfg.preset >= 4) ? 32 : ((cfg.preset >= 3) ? 16 : 0));
            if (extra_cap > 0 && n_lead < ord) {
                std::vector<std::pair<int, int>> tail_taps;
                tail_taps.reserve(static_cast<size_t>(ord - n_lead));
                for (int i = n_lead; i < ord; i++) {
                    int const mag = std::abs(fc.predictors[static_cast<size_t>(i)]);
                    if (mag > 0) tail_taps.push_back({mag, i});
                }
                std::sort(tail_taps.begin(), tail_taps.end(),
                          [](const auto &a, const auto &b) { return a.first > b.first; });
                int const take = std::min(extra_cap, static_cast<int>(tail_taps.size()));
                for (int k = 0; k < take; k++) tap_order.push_back(tail_taps[static_cast<size_t>(k)].second);
            }

            bool improved = true;
            for (int pass = 0; pass < ref_passes && improved; pass++) {
                improved = false;
                for (int i : tap_order) {
                    int const orig_q = fc.predictors[static_cast<size_t>(i)];
                    int const step = (i < 2) ? 1 : (1 << (10 - fc.size));
                    int const min_val = (i < 2) ? -512 : (-(1 << (fc.size - 1)) * step);
                    int const max_val = (i < 2) ? 511 : (((1 << (fc.size - 1)) - 1) * step);

                    int best_q = orig_q;
                    int best_fq = fc.filter_quant;
                    int best_cost = cur_obj;

                    auto try_q = [&](int test_q) {
                        if (test_q < min_val || test_q > max_val) return;
                        fc.predictors[static_cast<size_t>(i)] = test_q;
                        int fq = 10;
                        if (!build_tfilter_and_taps(fc.predictors.data(), ord, 10, tfilter, filter)) {
                            fq = choose_safe_filter_quant(tfilter, ord, filter);
                        }
                        uint64_t const sum_zz =
                            compute_filter_residuals(eff_data, eff_size, filter, ord, fq, fc.dshift, trial_res.data());
                        int const cost = price_trial(fc.dshift, fq, sum_zz);
                        if (cost < best_cost) {
                            best_cost = cost;
                            best_q = test_q;
                            best_fq = fq;
                        }
                    };

                    try_q(orig_q - step);
                    if (best_q == orig_q) {
                        try_q(orig_q + step);
                    }
                    // Leading 10-bit taps k0, k1 benefit from +-2 steps when coarse-seeded.
                    if (i < 2 && cfg.preset >= 3) {
                        if (best_q == orig_q - step)
                            try_q(orig_q - 2 * step);
                        else if (best_q == orig_q + step)
                            try_q(orig_q + 2 * step);
                        else {
                            try_q(orig_q - 2 * step);
                            if (best_q == orig_q) try_q(orig_q + 2 * step);
                        }
                    }

                    fc.predictors[static_cast<size_t>(i)] = best_q;
                    if (best_q != orig_q) {
                        fc.filter_quant = best_fq;
                        cur_obj = best_cost;
                        improved = true;
                        any_changed = true;
                    }
                }
            }

            // Re-check neighboring dshift +-1 after tap refinement (refined taps can reduce clipping).
            if (any_changed) {
                build_tfilter_and_taps(fc.predictors.data(), ord, fc.filter_quant, tfilter, filter);
                for (int delta : {-1, 1}) {
                    int const dsh = fc.dshift + delta;
                    if (dsh < min_dshift || dsh > 16) continue;
                    uint64_t const sum_zz = compute_filter_residuals(eff_data, eff_size, filter, ord, fc.filter_quant,
                                                                     dsh, trial_res.data());
                    int const cost = price_trial(dsh, fc.filter_quant, sum_zz);
                    if (cost < cur_obj) {
                        cur_obj = cost;
                        fc.dshift = dsh;
                    }
                }
            }
        }

        // Rate-Distortion Predictor Group-Width Clamping:
        // In TAK, taps 4..ord-1 are packed in 4-tap groups sized by the widest tap in
        // each group, plus a global esc1 bit that shrinks the max width by 1 for all groups.
        // Clamping outlier taps down by 1 width saves 4 bits per group (or num_groups bits
        // for esc1) whenever the descriptor savings outweigh the residual increase.
        if (do_rd_prune) {
            int const shift = 10 - fc.size;
            int const step = 1 << shift;
            int const num_groups = (ord - 4) / 4;
            auto clamp_raw = [](int raw, int bits) {
                int const lo = -(1 << (bits - 1));
                int const hi = (1 << (bits - 1)) - 1;
                return std::clamp(raw, lo, hi);
            };

            // 1) Try global esc1=1 clamp if current packing has esc1==0 and enough groups.
            PredictorPacking pack_now = compute_predictor_packing(fc.predictors.data(), ord, fc.size);
            if (pack_now.esc1 == 0 && num_groups >= 4) {
                std::vector<int> saved = fc.predictors;
                bool touched = false;
                for (int k = 4; k < ord; k++) {
                    int const raw = fc.predictors[static_cast<size_t>(k)] >> shift;
                    int const clamped = clamp_raw(raw, fc.size - 1);
                    if (clamped != raw) {
                        fc.predictors[static_cast<size_t>(k)] = clamped * step;
                        touched = true;
                    }
                }
                if (touched) {
                    int fq = 10;
                    if (!build_tfilter_and_taps(fc.predictors.data(), ord, 10, tfilter, filter)) {
                        fq = choose_safe_filter_quant(tfilter, ord, filter);
                    }
                    uint64_t const sum_zz =
                        compute_filter_residuals(eff_data, eff_size, filter, ord, fq, fc.dshift, trial_res.data());
                    int const cost = price_trial(fc.dshift, fq, sum_zz);
                    if (cost < cur_obj) {
                        cur_obj = cost;
                        fc.filter_quant = fq;
                        any_changed = true;
                        pack_now = compute_predictor_packing(fc.predictors.data(), ord, fc.size);
                    } else {
                        fc.predictors = std::move(saved);
                    }
                }
            }

            // 2) Try per-group 1-bit width squeeze (saves 4 descriptor bits per squeezed group).
            int const min_w = (fc.size - pack_now.esc1) - 3;
            for (int g = 0; g < num_groups; g++) {
                int const w = pack_now.group_bits[static_cast<size_t>(g)];
                if (w <= min_w) continue;
                int saved4[4]{};
                bool touched = false;
                for (int j = 0; j < 4; j++) {
                    size_t const idx = size_t{4} + size_t{4} * static_cast<size_t>(g) + static_cast<size_t>(j);
                    saved4[j] = fc.predictors[idx];
                    int const raw = saved4[j] >> shift;
                    int const clamped = clamp_raw(raw, w - 1);
                    if (clamped != raw) {
                        fc.predictors[idx] = clamped * step;
                        touched = true;
                    }
                }
                if (!touched) continue;
                int fq = 10;
                if (!build_tfilter_and_taps(fc.predictors.data(), ord, 10, tfilter, filter)) {
                    fq = choose_safe_filter_quant(tfilter, ord, filter);
                }
                uint64_t const sum_zz =
                    compute_filter_residuals(eff_data, eff_size, filter, ord, fq, fc.dshift, trial_res.data());
                int const cost = price_trial(fc.dshift, fq, sum_zz);
                if (cost < cur_obj) {
                    cur_obj = cost;
                    fc.filter_quant = fq;
                    any_changed = true;
                } else {
                    for (int j = 0; j < 4; j++) {
                        fc.predictors[size_t{4} + size_t{4} * static_cast<size_t>(g) + static_cast<size_t>(j)] =
                            saved4[j];
                    }
                }
            }
        }

        if (any_changed) {
            build_tfilter_and_taps(fc.predictors.data(), ord, fc.filter_quant, tfilter, filter);
            compute_filter_residuals(eff_data, eff_size, filter, ord, fc.filter_quant, fc.dshift,
                                     fc.filter_residuals.data());
            PredictorPacking const pack = compute_predictor_packing(fc.predictors.data(), ord, fc.size);
            int const exact_bits =
                filter_header_and_desc_bits(fc.dshift, fc.filter_quant, has_prev, fc.reuse_warmup, pack) + warm_bits +
                Encoder::plan_residues(fc.filter_residuals.data(), n_res, uval).cost;
            if (exact_bits < before_ref.total_bits) {
                fc.total_bits = exact_bits;
            } else {
                fc = before_ref;
            }
        }
    }
} // namespace takenc
