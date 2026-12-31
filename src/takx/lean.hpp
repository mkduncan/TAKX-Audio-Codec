// SPDX-License-Identifier: MIT
// Experiment only: a short encoder path for 16-bit stereo at preset 0. Same bitstream, written for int16/int32/float
// buffers: window -> autocorrelation of L, R, M, S -> Levinson-Durbin on the quantised coefficients -> stereo mode and
// order from the energies -> one residual for each channel -> optional 32-tap NLMS stage -> rANS.
#pragma once
#include "takx/rx.hpp"
#include "takx/takx_rans_encode.hpp"
#include "takx_predictor_internal.hpp"
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <immintrin.h>
#include <vector>
#include <x86intrin.h>

#pragma GCC push_options
#pragma GCC target("avx2,bmi2")

namespace takx::detail::lean {

    struct Prof {
        uint64_t t[8]{};
        ~Prof() {
            static const char *const n[8] = {"split", "window+ac", "levinson", "residual", "nlms", "ent fwd", "rans", "pack"};
            if (RX(LPROF, 0) == 0) return;
            uint64_t s = 1;
            for (uint64_t v : t) s += v;
            for (int i = 0; i < 8; ++i)
                std::fprintf(stderr, "lean %-10s %5.1f%% %8.2f Mcycles\n", n[i], 100.0 * static_cast<double>(t[i]) / static_cast<double>(s),
                             static_cast<double>(t[i]) / 1e6);
            std::fprintf(stderr, "lean slow samples %llu narrow %llu wide %llu\n", static_cast<unsigned long long>(slow), static_cast<unsigned long long>(narrow), static_cast<unsigned long long>(wide));
        }
        uint64_t narrow = 0, wide = 0, slow = 0;
    };
    inline Prof g_prof;
    struct Tick {
        uint64_t t0 = __rdtsc();
        void operator()(int i) {
            if (RX(LPROF, 0) == 0) return;
            uint64_t const t1 = __rdtsc();
            g_prof.t[i] += t1 - t0;
            t0 = t1;
        }
    };

    struct EncSym {
        uint64_t rcp;
        uint32_t xmax;
        uint32_t bias;
        uint32_t cmpl;
        uint32_t pad;
    };
    struct Tables {
        EncSym e[8][24][32]{};
        uint16_t tok[256]{}; // symbol | extra bits << 8
        Tables() {
            const auto &bank = rans::get_fast_ggd_bank();
            for (size_t sh = 0; sh < 8; ++sh)
                for (size_t sc = 0; sc < 24; ++sc)
                    for (size_t s = 0; s < 25; ++s) {
                        uint32_t const f = bank[sh][sc].freqs[s], b = bank[sh][sc].cdfs[s];
                        EncSym &x = e[sh][sc][s];
                        x.xmax = f << 21;
                        x.cmpl = 2048u - f;
                        x.rcp = (f == 1) ? ~0ULL : ~0ULL / f + 1ULL;
                        x.bias = (f == 1) ? b + 2047u : b;
                    }
            for (uint32_t q = 0; q < 256; ++q) {
                if (q < 16) {
                    tok[q] = static_cast<uint16_t>(q);
                } else {
                    uint32_t const lg = 31u - static_cast<uint32_t>(__builtin_clz(q)); // 4..7
                    tok[q] = static_cast<uint16_t>((16u + 2u * (lg - 4u) + ((q >> (lg - 1u)) & 1u)) | ((lg - 1u) << 8));
                }
            }
        }
    };
    inline const Tables &tables() {
        static const Tables t;
        return t;
    }
    inline __m256i ld(const void *p) { return _mm256_loadu_si256(static_cast<const __m256i *>(p)); }
    inline void sto(void *p, __m256i v) { _mm256_storeu_si256(static_cast<__m256i *>(p), v); }

    // Double precision in fixed lanes: the same on every processor when multiply and add are not fused.
    inline void autocorr(const double *x, int n, int P, double *r) {
        for (int g = 0; g <= P; g += 4) {
            __m256d a0 = _mm256_setzero_pd(), a1 = a0, a2 = a0, a3 = a0, c0 = a0, c1 = a0, c2 = a0, c3 = a0;
            const double *y = x - g;
            for (int i = 0; i < n; i += 8) {
                __m256d const u = _mm256_loadu_pd(x + i), v = _mm256_loadu_pd(x + i + 4);
                a0 = _mm256_add_pd(a0, _mm256_mul_pd(u, _mm256_loadu_pd(y + i)));
                a1 = _mm256_add_pd(a1, _mm256_mul_pd(u, _mm256_loadu_pd(y + i - 1)));
                a2 = _mm256_add_pd(a2, _mm256_mul_pd(u, _mm256_loadu_pd(y + i - 2)));
                a3 = _mm256_add_pd(a3, _mm256_mul_pd(u, _mm256_loadu_pd(y + i - 3)));
                c0 = _mm256_add_pd(c0, _mm256_mul_pd(v, _mm256_loadu_pd(y + i + 4)));
                c1 = _mm256_add_pd(c1, _mm256_mul_pd(v, _mm256_loadu_pd(y + i + 3)));
                c2 = _mm256_add_pd(c2, _mm256_mul_pd(v, _mm256_loadu_pd(y + i + 2)));
                c3 = _mm256_add_pd(c3, _mm256_mul_pd(v, _mm256_loadu_pd(y + i + 1)));
            }
            alignas(32) double t[4];
            __m256d const s[4] = {_mm256_add_pd(a0, c0), _mm256_add_pd(a1, c1), _mm256_add_pd(a2, c2), _mm256_add_pd(a3, c3)};
            for (int k = 0; k < 4 && g + k <= P; ++k) {
                _mm256_store_pd(t, s[k]);
                r[g + k] = (t[0] + t[1]) + (t[2] + t[3]);
            }
        }
    }

    constexpr int kMaxP = 32;
    struct Fit {
        int32_t q[kMaxP + 1]{};
        int order = 0;
        double bits = 0.0;
    };

    inline void levinson(double *r, int n, int P, uint8_t grid, Fit &f) {
        f.order = 0;
        double p[kMaxP + 1]{}, pn[kMaxP + 1]{};
        double const n_d = static_cast<double>(n);
        if (r[0] <= 1e-9) {
            f.bits = 0.0;
            return;
        }
        r[0] *= 1.000000000001;
        double err = r[0];
        p[0] = 1.0;
        double best = 0.5 * takx::det::det_log2(std::max(1e-3, err / n_d) + 0.02) * n_d;
        int hdr = 0;
        for (int m = 1; m <= P; ++m) {
            double c = 0.0;
            for (int i = 0; i < m; ++i) {
                double s = 0.0;
                for (int j = 0; j < m; ++j) s += p[j] * r[std::abs(m - i - j)];
                c += p[i] * s;
            }
            double const k = std::clamp(-c / err, -0.99985, 0.99985);
            int32_t const qc = quant_parcor_code(m - 1, k, grid);
            f.q[m - 1] = qc;
            double const kq = static_cast<double>(dequant_parcor_q15(m - 1, qc, grid)) * (1.0 / 32768.0);
            for (int j = 0; j <= m; ++j) pn[j] = p[j] + kq * p[m - j];
            std::memcpy(p, pn, sizeof(double) * static_cast<size_t>(m + 1));
            err = err * (1.0 + kq * kq) + 2.0 * kq * c;
            int const g0 = (m - 1) & ~3;
            uint32_t mx = 0;
            for (int j = g0; j < m; ++j) mx |= static_cast<uint32_t>(f.q[j] < 0 ? ~f.q[j] : f.q[j]);
            int const w = mx == 0 ? 2 : 33 - __builtin_clz(mx);
            int const gb = ((parcor_code_limit(g0, grid) <= 127) ? 3 : 4) + 4 * w;
            double const bits =
                0.5 * takx::det::det_log2(std::max(1e-3, err / n_d) + 0.02) * n_d + static_cast<double>(hdr + gb);
            if ((m & 3) == 0) hdr += gb;
            if (bits < best) {
                best = bits;
                f.order = m;
            }
        }
        f.bits = best;
    }

    // Power spectrum times |1 - z^-1|^2: the autocorrelation of the first difference, without another pass over the samples.
    inline void diff_acf(const double *r, int P, double *d) {
        for (int k = 0; k <= P; ++k) d[k] = 2.0 * r[k] - r[k == 0 ? 1 : k - 1] - r[k + 1];
    }

    // The best pair of the four signals.
    inline double pair_cost(const Fit *f) {
        return std::min({f[0].bits + f[1].bits, f[0].bits + f[3].bits, f[1].bits + f[3].bits, f[2].bits + f[3].bits});
    }

    // Exact Q20 Levinson-Durbin expansion of the format. False when a value leaves the range of this path.
    inline bool expand(const Fit &f, uint8_t grid, int qbits, int32_t *c_rev, int32_t (*prog)[kMaxP]) {
        int64_t a[kMaxP]{};
        int const P = f.order, sh = 20 - qbits;
        int64_t const rd = 1LL << (sh - 1);
        for (int m = 0; m < P; ++m) {
            int64_t const K = dequant_parcor_q15(m, f.q[m], grid);
            for (int j = 0; j < m / 2; ++j) {
                int64_t const aj = a[j], am = a[m - 1 - j];
                a[j] = aj + ((K * am + 16384) >> 15);
                a[m - 1 - j] = am + ((K * aj + 16384) >> 15);
                if (std::abs(a[j]) > (1LL << 46) || std::abs(a[m - 1 - j]) > (1LL << 46)) return false;
            }
            if ((m & 1) != 0) a[m / 2] += (K * a[m / 2] + 16384) >> 15;
            a[m] = K * 32;
            int const ord = m + 1;
            for (int j = 0; j < ord; ++j) {
                int64_t const v = -((a[j] + rd) >> sh);
                if (std::abs(v) > 16777215) return false;
                prog[ord][ord - 1 - j] = static_cast<int32_t>(v);
            }
        }
        if (P > 0) std::memcpy(c_rev, prog[P], sizeof(int32_t) * static_cast<size_t>(P));
        return true;
    }

    inline void residual(const int32_t *x, int n, int P, const int32_t *c, const int32_t (*prog)[kMaxP], int qbits,
                         int64_t peak, int32_t *r) {
        int64_t const bias = 1LL << (qbits - 1);
        if (P == 0) {
            std::memcpy(r, x, sizeof(int32_t) * static_cast<size_t>(n));
            return;
        }
        r[0] = x[0];
        for (int i = 1; i < std::min(P, n); ++i) {
            int64_t s = bias;
            for (int j = 0; j < i; ++j) s += static_cast<int64_t>(prog[i][j]) * x[j];
            r[i] = static_cast<int32_t>(x[i] - (s >> qbits));
        }
        int64_t l1 = 0;
        for (int j = 0; j < P; ++j) l1 += std::abs(c[j]);
        int i = P;
        __m128i const vs = _mm_cvtsi32_si128(qbits);
        if (l1 * peak + bias < 0x7FFFFFFFLL) {
            ++g_prof.narrow;
            __m256i const vb = _mm256_set1_epi32(static_cast<int>(bias));
            for (; i + 16 <= n; i += 16) {
                __m256i s0 = vb, s1 = vb;
                const int32_t *h = x + i - P;
                for (int j = 0; j < P; ++j) {
                    __m256i const cj = _mm256_set1_epi32(c[j]);
                    s0 = _mm256_add_epi32(s0, _mm256_mullo_epi32(cj, ld(h + j)));
                    s1 = _mm256_add_epi32(s1, _mm256_mullo_epi32(cj, ld(h + j + 8)));
                }
                sto(r + i, _mm256_sub_epi32(ld(x + i), _mm256_sra_epi32(s0, vs)));
                sto(r + i + 8, _mm256_sub_epi32(ld(x + i + 8), _mm256_sra_epi32(s1, vs)));
            }
        } else {
            ++g_prof.wide;
            __m256i const vb = _mm256_set1_epi64x(bias);
            for (; i + 8 <= n; i += 8) {
                __m256i s0 = vb, s1 = vb; // even and odd samples
                const int32_t *h = x + i - P;
                for (int j = 0; j < P; ++j) {
                    __m256i const cj = _mm256_set1_epi32(c[j]);
                    __m256i const v = ld(h + j);
                    s0 = _mm256_add_epi64(s0, _mm256_mul_epi32(cj, v));
                    s1 = _mm256_add_epi64(s1, _mm256_mul_epi32(cj, _mm256_srli_epi64(v, 32)));
                }
                // The prediction fits 32 bits: a logical shift gives the right low half.
                s0 = _mm256_srl_epi64(s0, vs);
                s1 = _mm256_slli_epi64(_mm256_srl_epi64(s1, vs), 32);
                sto(r + i, _mm256_sub_epi32(ld(x + i), _mm256_blend_epi32(s0, s1, 0xAA)));
            }
        }
        for (; i < n; ++i) {
            int64_t s = bias;
            for (int j = 0; j < P; ++j) s += static_cast<int64_t>(c[j]) * x[i - P + j];
            r[i] = static_cast<int32_t>(x[i] - (s >> qbits));
        }
    }

    inline __m128i dot4(__m256i w0, __m256i w1, const int16_t *p) {
        __m256i s[4];
        for (int k = 0; k < 4; ++k)
            s[k] = _mm256_add_epi32(_mm256_madd_epi16(w0, ld(p + k)), _mm256_madd_epi16(w1, ld(p + k + 16)));
        __m256i const t = _mm256_hadd_epi32(_mm256_hadd_epi32(s[0], s[1]), _mm256_hadd_epi32(s[2], s[3]));
        return _mm_add_epi32(_mm256_castsi256_si128(t), _mm256_extracti128_si256(t, 1));
    }

    // One 32-tap stage, batch of 8, mu code 3, Huber code 4, regularisation code 3 (the first candidate of preset 1).
    inline int nlms32(const int32_t *in, int n, int32_t *out, int16_t *reg) {
        constexpr int T = 32;
        int64_t sum_abs = 0;
        int32_t peak = 0;
        int const step = n > 4096 ? 2 : 1;
        int cnt = 0;
        for (int i = 0; i < n; i += step, ++cnt) {
            int32_t const a = std::abs(in[i]);
            sum_abs += a;
            peak = std::max(peak, a);
        }
        double const target = std::max(static_cast<double>(sum_abs) / static_cast<double>(cnt) * 8.0, static_cast<double>(peak) * 0.25);
        int const sh = target <= 1.0 ? -6 : std::clamp(takx::det::ceil_log2_pos(target) - 12, -8, 24);
        if (sh >= 15) return 99;
        std::memset(reg, 0, T * sizeof(int16_t));
        {
            __m256i const lo = _mm256_set1_epi32(-16383), hi = _mm256_set1_epi32(16383);
            __m128i const vsh = _mm_cvtsi32_si128(sh >= 0 ? sh : -sh);
            int i = 0;
            for (; i + 16 <= n; i += 16) {
                __m256i a = ld(in + i), b = ld(in + i + 8);
                a = sh >= 0 ? _mm256_sra_epi32(a, vsh) : _mm256_sll_epi32(a, vsh);
                b = sh >= 0 ? _mm256_sra_epi32(b, vsh) : _mm256_sll_epi32(b, vsh);
                a = _mm256_min_epi32(_mm256_max_epi32(a, lo), hi);
                b = _mm256_min_epi32(_mm256_max_epi32(b, lo), hi);
                sto(reg + T + i, _mm256_permute4x64_epi64(_mm256_packs_epi32(a, b), 0xD8));
            }
            for (; i < n; ++i) reg[T + i] = scale_reg16_bi(in[i], sh);
        }
        std::memset(reg + T + n, 0, 48 * sizeof(int16_t));
        alignas(32) int16_t w[T]{};
        uint64_t E = 0;
        int64_t ema = 256;
        uint64_t const eps = 16ULL << 3;
        int const rsh = 15 - sh;
        int64_t const rnd = 1LL << (rsh - 1), mu = kHuberMu[3];
        __m256i const one = _mm256_set1_epi16(1);
        for (int i = 0; i < n; i += 8) {
            int const c8 = std::min(8, n - i);
            uint64_t const Eb = (E >> 6) + eps;
            int const bw = 64 - __builtin_clzll(Eb);
            int64_t const inv = mu * kRecipQ15[(Eb >> (bw - 5)) & 15u];
            int64_t const th = std::max<int64_t>(4, (ema * 12) >> 6);
            __m256i const w0 = ld(w), w1 = ld(w + 16);
            __m256i const la = _mm256_add_epi32(_mm256_madd_epi16(_mm256_abs_epi16(w0), one), _mm256_madd_epi16(_mm256_abs_epi16(w1), one));
            __m128i l4 = _mm_add_epi32(_mm256_castsi256_si128(la), _mm256_extracti128_si256(la, 1));
            l4 = _mm_add_epi32(l4, _mm_shuffle_epi32(l4, 0x4E));
            l4 = _mm_add_epi32(l4, _mm_shuffle_epi32(l4, 0xB1));
            int64_t dots[8]{};
            const int16_t *h = reg + i;
            if (_mm_cvtsi128_si32(l4) < 131072) { // sum |w| * 16383 < 2^31
                sto(dots, _mm256_cvtepi32_epi64(dot4(w0, w1, h)));
                sto(dots + 4, _mm256_cvtepi32_epi64(dot4(w0, w1, h + 4)));
            } else {
                for (int k = 0; k < c8; ++k) {
                    int64_t s = 0;
                    for (int j = 0; j < T; ++j) s += static_cast<int64_t>(w[j]) * h[k + j];
                    dots[k] = s;
                }
            }
            int64_t as = 0;
            int16_t g[8]{};
            int any = 0;
            for (int k = 0; k < c8; ++k) {
                int64_t const rv = in[i + k] - ((dots[k] + rnd) >> rsh);
                out[i + k] = static_cast<int32_t>(rv);
                int64_t const rs = scale_err_bi(rv, sh);
                as += std::abs(rs);
                int64_t const rc = std::clamp(rs, -th, th);
                g[k] = static_cast<int16_t>(std::clamp<int64_t>((rc * inv) >> bw, -4096, 4096));
                if (rc == 0) g[k] = 0;
                any |= g[k];
                int64_t const xo = h[k], xi = h[T + k];
                E += static_cast<uint64_t>(xi * xi) - static_cast<uint64_t>(xo * xo);
            }
            if (c8 == 8) ema = (ema * 3 + (as << 1) + 2) >> 2;
            if (any != 0) {
                __m256i d0 = _mm256_setzero_si256(), d1 = d0;
                for (int k = 0; k < c8; ++k) {
                    __m256i const gk = _mm256_set1_epi16(g[k]);
                    d0 = _mm256_add_epi16(d0, _mm256_mulhrs_epi16(gk, ld(h + k)));
                    d1 = _mm256_add_epi16(d1, _mm256_mulhrs_epi16(gk, ld(h + k + 16)));
                }
                __m256i const cl = _mm256_set1_epi16(16384), cm = _mm256_set1_epi16(-16384);
                sto(w, _mm256_max_epi16(_mm256_min_epi16(_mm256_adds_epi16(w0, d0), cl), cm));
                sto(w + 16, _mm256_max_epi16(_mm256_min_epi16(_mm256_adds_epi16(w1, d1), cl), cm));
            }
        }
        return sh;
    }

    struct StageSpec { int tap, mu, batch, reg; };
    inline const std::vector<StageSpec> &cascade_spec() {
        static const std::vector<StageSpec> v = [] {
            std::vector<StageSpec> o;
            const char *p = std::getenv("RX_LEANC");
            if (p == nullptr) return o;
            while (*p != 0) {
                int q[4] = {0, 3, 1, 4};
                for (int k = 0; k < 4 && *p != 0 && *p != ','; ++k) {
                    char *e = nullptr;
                    q[k] = static_cast<int>(std::strtol(p, &e, 10));
                    p = (*e == ':') ? e + 1 : e;
                }
                if (*p == ',') ++p;
                o.push_back({q[0], q[1], q[2], q[3]});
            }
            return o;
        }();
        return v;
    }

    // The block scale of a stage and its register line: reg[0..T) (or half of it for a cross stage) is zero, then the scaled signal.
    inline int stage_prepare(const int32_t *in, const int32_t *par, int n, int T, int16_t *reg) {
        int const step = n > 4096 ? 2 : 1;
        int64_t sum = 0;
        int32_t peak = 0;
        int cnt = 0;
        if (step == 2) {
            __m256i s = _mm256_setzero_si256(), pk = s, m32 = _mm256_set1_epi64x(0xFFFFFFFFLL);
            int i = 0;
            for (; i + 8 <= n; i += 8) {
                __m256i a = _mm256_and_si256(_mm256_abs_epi32(ld(in + i)), m32);
                if (par != nullptr) a = _mm256_max_epi32(a, _mm256_and_si256(_mm256_abs_epi32(ld(par + i)), m32));
                s = _mm256_add_epi64(s, a);
                pk = _mm256_max_epi32(pk, a);
            }
            alignas(32) int64_t q[4];
            alignas(32) int32_t o[8];
            sto(q, s);
            sto(o, pk);
            sum = q[0] + q[1] + q[2] + q[3];
            for (int32_t const v : o) peak = std::max(peak, v);
            cnt = i / 2;
            for (; i < n; i += 2, ++cnt) {
                int32_t a = std::abs(in[i]);
                if (par != nullptr) a = std::max(a, std::abs(par[i]));
                sum += a;
                peak = std::max(peak, a);
            }
        } else {
            for (int i = 0; i < n; ++i, ++cnt) {
                int32_t a = std::abs(in[i]);
                if (par != nullptr) a = std::max(a, std::abs(par[i]));
                sum += a;
                peak = std::max(peak, a);
            }
        }
        double const target = std::max(static_cast<double>(sum) / static_cast<double>(cnt) * 8.0, static_cast<double>(peak) * 0.25);
        int const sh = target <= 1.0 ? -6 : std::clamp(takx::det::ceil_log2_pos(target) - 12, -8, 24);
        if (sh >= 15) return 99;
        int const off = par != nullptr ? T / 2 : T;
        const int32_t *src = par != nullptr ? par : in;
        std::memset(reg, 0, static_cast<size_t>(off) * sizeof(int16_t));
        __m256i const lo = _mm256_set1_epi32(-16383), hi = _mm256_set1_epi32(16383);
        __m128i const vsh = _mm_cvtsi32_si128(sh >= 0 ? sh : -sh);
        int i = 0;
        for (; i + 16 <= n; i += 16) {
            __m256i a = ld(src + i), b = ld(src + i + 8);
            a = sh >= 0 ? _mm256_sra_epi32(a, vsh) : _mm256_sll_epi32(_mm256_min_epi32(_mm256_max_epi32(a, lo), hi), vsh);
            b = sh >= 0 ? _mm256_sra_epi32(b, vsh) : _mm256_sll_epi32(_mm256_min_epi32(_mm256_max_epi32(b, lo), hi), vsh);
            a = _mm256_min_epi32(_mm256_max_epi32(a, lo), hi);
            b = _mm256_min_epi32(_mm256_max_epi32(b, lo), hi);
            sto(reg + off + i, _mm256_permute4x64_epi64(_mm256_packs_epi32(a, b), 0xD8));
        }
        for (; i < n; ++i) reg[off + i] = scale_reg16_bi(src[i], sh);
        std::memset(reg + off + n, 0, static_cast<size_t>(T - off + 48) * sizeof(int16_t));
        return sh;
    }

    // Block of 8, Huber code 4 (threshold 3 times the running mean error). False when a value leaves the range of this path.
    template <int T> inline bool stage8(const int32_t *in, int n, int32_t *out, const int16_t *reg, int sh, int mu_code, int reg_code, bool cross) {
        constexpr int NB = T / 16;
        alignas(32) int16_t w[T]{};
        uint64_t E = 0;
        if (cross)
            for (int j = 0; j < T; ++j) E += static_cast<uint64_t>(static_cast<int64_t>(reg[j]) * reg[j]);
        int64_t ema = 256, mu = kHuberMu[mu_code];
        uint64_t const eps = 16ULL << reg_code;
        int const rsh = 15 - sh;
        __m256i const vrnd = _mm256_set1_epi32(1 << (rsh - 1)), z = _mm256_setzero_si256();
        __m128i const vrsh = _mm_cvtsi32_si128(rsh), vsh = _mm_cvtsi32_si128(sh >= 0 ? sh : -sh);
        __m256i const e_lo = _mm256_set1_epi32(-65535), e_hi = _mm256_set1_epi32(65535);
        __m256i const cl = _mm256_set1_epi16(16384), cm = _mm256_set1_epi16(-16384);
        __m256i const bias = _mm256_set1_epi64x(1LL << 48), g_lo = _mm256_set1_epi64x(-4096), g_hi = _mm256_set1_epi64x(4096);
        __m256i over = z;
        double w2 = 0.0; // upper bound of the sum of w * w
        for (int i = 0; i < n; i += 8) {
            int const c8 = std::min(8, n - i);
            uint64_t const Eb = (E >> 6) + eps;
            int const bw = 64 - __builtin_clzll(Eb);
            int64_t const inv = mu * kRecipQ15[(Eb >> (bw - 5)) & 15u];
            int64_t const th = std::max<int64_t>(4, (ema * 12) >> 6);
            const int16_t *h = reg + i;
            // |dot| <= |w| |x| (Cauchy-Schwarz): below 2^31 the wrapped 32-bit sums are exact.
            __m128i const xo = _mm_loadu_si128(reinterpret_cast<const __m128i *>(h)), xi = _mm_loadu_si128(reinterpret_cast<const __m128i *>(h + T));
            __m128i e4 = _mm_hadd_epi32(_mm_madd_epi16(xi, xi), _mm_madd_epi16(xo, xo));
            e4 = _mm_hadd_epi32(e4, e4);
            int64_t const e_in = _mm_cvtsi128_si32(e4), e_out = _mm_extract_epi32(e4, 1);
            if (c8 < 8 || w2 * static_cast<double>(E + static_cast<uint64_t>(e_in)) > 4.4e18) { // rare: exact 64-bit sums, one sample at a time
                g_prof.slow += static_cast<uint64_t>(c8);
                int64_t as = 0;
                int16_t g[8]{};
                int any = 0;
                for (int k = 0; k < c8; ++k) {
                    int64_t s = 0;
                    for (int j = 0; j < T; ++j) s += static_cast<int64_t>(w[j]) * h[k + j];
                    int64_t const rv = in[i + k] - ((s + (1LL << (rsh - 1))) >> rsh);
                    if (std::abs(rv) >= (1LL << 30)) return false;
                    out[i + k] = static_cast<int32_t>(rv);
                    int64_t const rs = scale_err_bi(rv, sh);
                    as += std::abs(rs);
                    int64_t const rc = std::clamp(rs, -th, th);
                    g[k] = static_cast<int16_t>(rc == 0 ? 0 : std::clamp<int64_t>((rc * inv) >> bw, -4096, 4096));
                    any |= g[k];
                    int64_t const xo = h[k], xi = h[T + k];
                    E += static_cast<uint64_t>(xi * xi) - static_cast<uint64_t>(xo * xo);
                }
                if (c8 == 8) ema = (ema * 3 + (as << 1) + 2) >> 2;
                if (any != 0) {
                    int64_t q2 = 0;
                    for (int j = 0; j < T; ++j) {
                        int32_t d = 0;
                        for (int k = 0; k < c8; ++k) d += (static_cast<int32_t>(h[k + j]) * g[k] + 16384) >> 15;
                        w[j] = static_cast<int16_t>(std::clamp<int32_t>(w[j] + d, -16384, 16384));
                        q2 += static_cast<int64_t>(w[j]) * w[j];
                    }
                    w2 = static_cast<double>(q2);
                }
                continue;
            }
            __m256i s0 = z, s1 = z, s2 = z, s3 = z, s4 = z, s5 = z, s6 = z, s7 = z;
            for (int b = 0; b < NB; ++b) {
                __m256i const wb = _mm256_load_si256(reinterpret_cast<const __m256i *>(w + 16 * b));
                const int16_t *q = h + 16 * b;
                s0 = _mm256_add_epi32(s0, _mm256_madd_epi16(wb, ld(q)));
                s1 = _mm256_add_epi32(s1, _mm256_madd_epi16(wb, ld(q + 1)));
                s2 = _mm256_add_epi32(s2, _mm256_madd_epi16(wb, ld(q + 2)));
                s3 = _mm256_add_epi32(s3, _mm256_madd_epi16(wb, ld(q + 3)));
                s4 = _mm256_add_epi32(s4, _mm256_madd_epi16(wb, ld(q + 4)));
                s5 = _mm256_add_epi32(s5, _mm256_madd_epi16(wb, ld(q + 5)));
                s6 = _mm256_add_epi32(s6, _mm256_madd_epi16(wb, ld(q + 6)));
                s7 = _mm256_add_epi32(s7, _mm256_madd_epi16(wb, ld(q + 7)));
            }
            __m256i const u = _mm256_hadd_epi32(_mm256_hadd_epi32(s0, s1), _mm256_hadd_epi32(s2, s3));
            __m256i const v = _mm256_hadd_epi32(_mm256_hadd_epi32(s4, s5), _mm256_hadd_epi32(s6, s7));
            __m256i const dots = _mm256_add_epi32(_mm256_permute2x128_si256(u, v, 0x20), _mm256_permute2x128_si256(u, v, 0x31));
            __m256i const rv = _mm256_sub_epi32(ld(in + i), _mm256_sra_epi32(_mm256_add_epi32(dots, vrnd), vrsh));
            sto(out + i, rv);
            over = _mm256_or_si256(over, _mm256_abs_epi32(rv));
            __m256i rs = sh >= 0 ? _mm256_sra_epi32(rv, vsh) : _mm256_sll_epi32(_mm256_min_epi32(_mm256_max_epi32(rv, e_lo), e_hi), vsh);
            rs = _mm256_min_epi32(_mm256_max_epi32(rs, e_lo), e_hi);
            __m256i const ab = _mm256_abs_epi32(rs);
            __m128i a4 = _mm_add_epi32(_mm256_castsi256_si128(ab), _mm256_extracti128_si256(ab, 1));
            a4 = _mm_add_epi32(a4, _mm_shuffle_epi32(a4, 0x4E));
            a4 = _mm_add_epi32(a4, _mm_shuffle_epi32(a4, 0xB1));
            int64_t const as = _mm_cvtsi128_si32(a4);
            int32_t const t32 = static_cast<int32_t>(std::min<int64_t>(th, 65535));
            __m256i const rc = _mm256_min_epi32(_mm256_max_epi32(rs, _mm256_set1_epi32(-t32)), _mm256_set1_epi32(t32));
            __m256i const vi = _mm256_set1_epi64x(inv), off = _mm256_set1_epi64x(1LL << (48 - bw));
            __m128i const vb = _mm_cvtsi32_si128(bw);
            auto shr = [&](__m256i p) {
                p = _mm256_sub_epi64(_mm256_srl_epi64(_mm256_add_epi64(p, bias), vb), off);
                p = _mm256_blendv_epi8(p, g_lo, _mm256_cmpgt_epi64(g_lo, p));
                return _mm256_blendv_epi8(p, g_hi, _mm256_cmpgt_epi64(p, g_hi));
            };
            __m256i const ge = shr(_mm256_mul_epi32(rc, vi)), go = shr(_mm256_mul_epi32(_mm256_srli_epi64(rc, 32), vi));
            __m256i const g32 = _mm256_blend_epi32(ge, _mm256_slli_epi64(go, 32), 0xAA);
            E += static_cast<uint64_t>(e_in) - static_cast<uint64_t>(e_out);
            ema = (ema * 3 + (as << 1) + 2) >> 2;
            if (_mm256_testz_si256(g32, g32) == 0) {
                alignas(16) int16_t g[8];
                _mm_store_si128(reinterpret_cast<__m128i *>(g), _mm_packs_epi32(_mm256_castsi256_si128(g32), _mm256_extracti128_si256(g32, 1)));
                __m256i const g0 = _mm256_set1_epi16(g[0]), g1 = _mm256_set1_epi16(g[1]), g2 = _mm256_set1_epi16(g[2]), g3 = _mm256_set1_epi16(g[3]);
                __m256i const g4 = _mm256_set1_epi16(g[4]), g5 = _mm256_set1_epi16(g[5]), g6 = _mm256_set1_epi16(g[6]), g7 = _mm256_set1_epi16(g[7]);
                __m256i la = z;
                for (int b = 0; b < NB; ++b) {
                    const int16_t *q = h + 16 * b;
                    __m256i d = _mm256_add_epi16(_mm256_mulhrs_epi16(g0, ld(q)), _mm256_mulhrs_epi16(g1, ld(q + 1)));
                    __m256i d2 = _mm256_add_epi16(_mm256_mulhrs_epi16(g2, ld(q + 2)), _mm256_mulhrs_epi16(g3, ld(q + 3)));
                    d = _mm256_add_epi16(d, _mm256_add_epi16(_mm256_mulhrs_epi16(g4, ld(q + 4)), _mm256_mulhrs_epi16(g5, ld(q + 5))));
                    d2 = _mm256_add_epi16(d2, _mm256_add_epi16(_mm256_mulhrs_epi16(g6, ld(q + 6)), _mm256_mulhrs_epi16(g7, ld(q + 7))));
                    __m256i const wb = _mm256_load_si256(reinterpret_cast<const __m256i *>(w + 16 * b));
                    __m256i const nw = _mm256_max_epi16(_mm256_min_epi16(_mm256_adds_epi16(wb, _mm256_add_epi16(d, d2)), cl), cm);
                    _mm256_store_si256(reinterpret_cast<__m256i *>(w + 16 * b), nw);
                    la = _mm256_add_epi32(la, _mm256_srli_epi32(_mm256_madd_epi16(nw, nw), 8));
                }
                __m128i l4 = _mm_add_epi32(_mm256_castsi256_si128(la), _mm256_extracti128_si256(la, 1));
                l4 = _mm_add_epi32(l4, _mm_shuffle_epi32(l4, 0x4E));
                w2 = static_cast<double>(_mm_cvtsi128_si32(_mm_add_epi32(l4, _mm_shuffle_epi32(l4, 0xB1))) + 8 * NB) * 256.0;
            }
        }
        return _mm256_testz_si256(over, _mm256_set1_epi32(static_cast<int>(0xC0000000u))) != 0;
    }

    // 16 taps, one sample at a time.
    inline bool stage16_1(const int32_t *in, int n, int32_t *out, const int16_t *reg, int sh, int mu_code, int reg_code) {
        __m256i w = _mm256_setzero_si256();
        __m256i const lo = _mm256_set1_epi16(-16384), hi = _mm256_set1_epi16(16384);
        uint64_t E = 0, ema = 256;
        uint64_t const eps = 16ULL << reg_code;
        int64_t const mu = kHuberMu[mu_code], rnd = 1LL << (14 - sh);
        int const rsh = 15 - sh;
        int64_t over = 0;
        for (int i = 0; i < n; ++i) {
            __m256i const x = ld(reg + i), pr = _mm256_madd_epi16(w, x);
            __m128i const p0 = _mm256_castsi256_si128(pr), p1 = _mm256_extracti128_si256(pr, 1);
            __m256i const q = _mm256_add_epi64(_mm256_cvtepi32_epi64(p0), _mm256_cvtepi32_epi64(p1));
            __m128i const q2 = _mm_add_epi64(_mm256_castsi256_si128(q), _mm256_extracti128_si256(q, 1));
            int64_t const dot = _mm_cvtsi128_si64(_mm_add_epi64(q2, _mm_unpackhi_epi64(q2, q2)));
            int64_t const rv = in[i] - ((dot + rnd) >> rsh);
            over |= std::abs(rv);
            out[i] = static_cast<int32_t>(rv);
            int64_t const rs = scale_err_bi(rv, sh);
            int64_t const th = std::max<int64_t>(4, static_cast<int64_t>((ema * 12) >> 6));
            int64_t const rc = std::clamp(rs, -th, th);
            ema = (ema * 31 + (static_cast<uint64_t>(std::abs(rs)) << 4) + 16) >> 5;
            uint64_t const Eb = (E >> 6) + eps;
            int const bw = 64 - __builtin_clzll(Eb);
            int64_t const g = std::clamp<int64_t>((rc * (mu * kRecipQ15[(Eb >> (bw - 5)) & 15u])) >> bw, -4096, 4096);
            int64_t const xo = reg[i], xi = reg[i + 16];
            E += static_cast<uint64_t>(xi * xi) - static_cast<uint64_t>(xo * xo);
            w = _mm256_min_epi16(_mm256_max_epi16(_mm256_adds_epi16(w, _mm256_mulhrs_epi16(x, _mm256_set1_epi16(static_cast<int16_t>(g)))), lo), hi);
        }
        return over < (1LL << 30);
    }

    inline double est_bits(const int32_t *r, int n) {
        double b = 0.0;
        __m256i const m32 = _mm256_set1_epi64x(0xFFFFFFFFLL);
        for (int s = 0; s + 128 <= n; s += 128) {
            __m256i a = _mm256_setzero_si256();
            for (int i = 0; i < 128; i += 8) {
                __m256i const v = _mm256_abs_epi32(ld(r + s + i));
                a = _mm256_add_epi64(a, _mm256_add_epi64(_mm256_and_si256(v, m32), _mm256_srli_epi64(v, 32)));
            }
            alignas(32) int64_t q[4];
            sto(q, a);
            b += takx::det::det_log2(static_cast<double>(q[0] + q[1] + q[2] + q[3]) * (1.0 / 128.0) + 0.25);
        }
        return b * 128.0;
    }

    inline bool run_stage(const StageSpec &s, const int32_t *in, const int32_t *par, int n, int32_t *out, int16_t *reg, int &sh) {
        int const T = kHuberTaps[s.tap];
        bool const cross = kHuberIsCross[s.tap];
        sh = stage_prepare(in, cross ? par : nullptr, n, T, reg);
        if (sh == 99) return false;
        if (s.tap == 0 && s.batch == 0) return stage16_1(in, n, out, reg, sh, s.mu, s.reg);
        switch (T) {
        case 16: return stage8<16>(in, n, out, reg, sh, s.mu, s.reg, false);
        case 32: return stage8<32>(in, n, out, reg, sh, s.mu, s.reg, cross);
        case 64: return stage8<64>(in, n, out, reg, sh, s.mu, s.reg, cross);
        case 128: return stage8<128>(in, n, out, reg, sh, s.mu, s.reg, false);
        case 256: return stage8<256>(in, n, out, reg, sh, s.mu, s.reg, false);
        default: return stage8<512>(in, n, out, reg, sh, s.mu, s.reg, false);
        }
    }

    inline void put_le(uint8_t *&p, uint32_t v, int bytes) {
        for (int i = 0; i < bytes; ++i) *p++ = static_cast<uint8_t>(v >> (8 * i));
    }

    struct Bits {
        uint64_t acc = 0;
        unsigned nb = 0;
        uint8_t *x = nullptr;
        inline void put(uint64_t v, unsigned c) {
            acc |= v << nb;
            nb += c;
            std::memcpy(x, &acc, 8);
            x += nb >> 3;
            acc >>= nb & ~7u;
            nb &= 7u;
        }
    };

    inline uint32_t rstep(uint32_t s, const EncSym &e, uint16_t *&w) {
        uint32_t const c = s >= e.xmax ? 1u : 0u;
        w[-1] = static_cast<uint16_t>(s);
        w -= c;
        s >>= (c << 4);
        unsigned long long hi = 0;
        (void)_mulx_u64(s, e.rcp, &hi);
        return s + e.bias + static_cast<uint32_t>(hi) * e.cmpl;
    }

    // The shape of the distribution with the smallest cost, from the counts of (scale, symbol).
    inline int best_shape(const uint32_t (*cnt)[32]) {
        const auto &bank = rans::get_fast_ggd_bank();
        uint64_t best = ~uint64_t{0};
        int sh = 0;
        for (int k = 0; k < 8; ++k) {
            uint64_t c = 0;
            for (size_t l = 0; l < 24; ++l)
                for (size_t s = 0; s < 25; ++s) c += static_cast<uint64_t>(cnt[l][s]) * bank[static_cast<size_t>(k)][l].cost_q6[s];
            if (c < best) {
                best = c;
                sh = k;
            }
        }
        return sh;
    }

    // Residual block of mode 5, modulation 0. Returns the number of bytes, 0 when this path cannot code it.
    inline size_t entropy(const int32_t *r, int n, int &shape, uint8_t *dst, std::vector<uint8_t> &tmp, Tick &tk) {
        const Tables &T = tables();
        constexpr int SL = 128;
        int const segs = (n + SL - 1) / SL;
        if (segs > 512) return 0;
        size_t const need = static_cast<size_t>(n) * 14 + 4096;
        if (tmp.size() < need) tmp.resize(need);
        uint8_t *const xbase = tmp.data();
        uint16_t *const rend = reinterpret_cast<uint16_t *>(tmp.data() + ((need - 64) & ~size_t{1}));
        thread_local std::vector<uint16_t> idx_v;
        if (idx_v.size() < static_cast<size_t>(n)) idx_v.resize(static_cast<size_t>(n));
        uint16_t *const idx = idx_v.data();
        Bits B;
        B.x = xbase;
        uint8_t scale[512];
        int prev = -1;
        int const hyst = RX(LEANH, 1);
        __m256i const z = _mm256_setzero_si256(), lo32 = _mm256_set1_epi64x(0xFFFFFFFFLL);
        for (int b = 0; b < segs; ++b) {
            int const s0 = b * SL, s1 = std::min(n, s0 + SL);
            __m256i sum = z, mxv = z;
            int i = s0;
            alignas(32) uint32_t a[SL];
            for (; i + 8 <= s1; i += 8) {
                __m256i const v = _mm256_abs_epi32(ld(r + i));
                sto(a + (i - s0), v);
                sum = _mm256_add_epi64(sum, _mm256_add_epi64(_mm256_and_si256(v, lo32), _mm256_srli_epi64(v, 32)));
                mxv = _mm256_max_epu32(mxv, v);
            }
            alignas(32) uint64_t t4[4];
            alignas(32) uint32_t t8[8];
            sto(t4, sum);
            sto(t8, mxv);
            uint64_t s = t4[0] + t4[1] + t4[2] + t4[3];
            uint32_t mx = 0;
            for (uint32_t const v : t8) mx = std::max(mx, v);
            for (; i < s1; ++i) {
                a[i - s0] = static_cast<uint32_t>(std::abs(r[i]));
                s += a[i - s0];
                mx = std::max(mx, a[i - s0]);
            }
            int m = rans::fast_mu_to_center_m(static_cast<double>(s) / static_cast<double>(s1 - s0));
            if (prev >= 0 && std::abs(m - prev) <= hyst) m = prev;
            prev = m;
            scale[b] = static_cast<uint8_t>(m);
            int kb = 0, li = 0;
            rans::fast_mode_to_kb_lut(m, kb, li);
            uint32_t const base = static_cast<uint32_t>(li) << 5;
            uint32_t const km = (1u << kb) - 1u;
            unsigned const kbu = static_cast<unsigned>(kb);
            if ((mx >> kb) < 256u) {
                for (i = s0; i < s1; ++i) {
                    uint32_t const v = a[i - s0], q = v >> kb;
                    uint32_t const t = T.tok[q];
                    idx[i] = static_cast<uint16_t>(base | (t & 0xFFu));
                    unsigned const eb = t >> 8;
                    uint64_t bits = q & ((1u << eb) - 1u);
                    bits |= static_cast<uint64_t>(v & km) << eb;
                    bits |= static_cast<uint64_t>(static_cast<uint32_t>(r[i]) >> 31) << (eb + kbu);
                    B.put(bits, eb + kbu + (v != 0 ? 1u : 0u));
                }
            } else {
                for (i = s0; i < s1; ++i) {
                    uint32_t const v = a[i - s0], q = v >> kb;
                    if (q < 256u) {
                        uint32_t const t = T.tok[q];
                        idx[i] = static_cast<uint16_t>(base | (t & 0xFFu));
                        B.put(q & ((1u << (t >> 8)) - 1u), t >> 8);
                    } else {
                        unsigned const bw = 32u - static_cast<unsigned>(__builtin_clz(q));
                        idx[i] = static_cast<uint16_t>(base | 24u);
                        B.put(bw - 1u, 6);
                        B.put(q, bw);
                    }
                    B.put(v & km, kbu);
                    if (v != 0) B.put(static_cast<uint32_t>(r[i]) >> 31, 1);
                }
            }
        }
        size_t const xbytes = static_cast<size_t>(B.x - xbase) + ((B.nb + 7) >> 3);
        if (RX(LEANSH, 0) != 0) {
            alignas(32) uint32_t cnt[2][24][32]{};
            uint32_t *const c0 = &cnt[0][0][0], *const c1 = &cnt[1][0][0];
            int k = 0;
            for (; k + 2 <= n; k += 2) {
                ++c0[idx[k]];
                ++c1[idx[k + 1]];
            }
            if (k < n) ++c0[idx[k]];
            for (int j = 0; j < 24 * 32; ++j) c0[j] += c1[j];
            shape = best_shape(cnt[0]);
        }
        tk(5);
        uint32_t st[4] = {65536u, 65536u, 65536u, 65536u};
        uint16_t *w = rend;
        const EncSym *const E = &T.e[shape][0][0];
        int i = n - 1;
        for (; i >= 0 && (i & 3) != 3; --i) st[i & 3] = rstep(st[i & 3], E[idx[i]], w);
        uint32_t a0 = st[0], a1 = st[1], a2 = st[2], a3 = st[3];
        for (; i >= 3; i -= 4) {
            a3 = rstep(a3, E[idx[i]], w);
            a2 = rstep(a2, E[idx[i - 1]], w);
            a1 = rstep(a1, E[idx[i - 2]], w);
            a0 = rstep(a0, E[idx[i - 3]], w);
        }
        tk(6);
        if (reinterpret_cast<uint8_t *>(w) < xbase + xbytes + 16) return 0;
        uint8_t *p = dst;
        *p++ = static_cast<uint8_t>(rans::ResidualMode::FastRans16);
        *p++ = static_cast<uint8_t>(shape | (3 << 3));
        uint8_t *const meta = p;
        Bits M;
        M.x = p + 2;
        M.put(scale[0], 8);
        for (int b = 1; b < segs; ++b) {
            int const d = static_cast<int>(scale[b]) - static_cast<int>(scale[b - 1]), ad = std::abs(d);
            uint64_t const ng = d < 0 ? 1u : 0u;
            if (d == 0) M.put(1, 1);
            else if (ad == 1) M.put(2 | (ng << 2), 3);
            else if (ad == 2) M.put(4 | (ng << 3), 4);
            else if (ad <= 6) M.put(8 | (ng << 4) | (static_cast<uint64_t>(ad - 3) << 5), 7);
            else M.put(static_cast<uint64_t>(scale[b]) << 4, 12);
        }
        p = M.x + ((M.nb + 7) >> 3);
        size_t const mb = static_cast<size_t>(p - meta - 2);
        meta[0] = static_cast<uint8_t>(mb);
        meta[1] = static_cast<uint8_t>(mb >> 8);
        put_le(p, static_cast<uint32_t>(rend - w), 3);
        put_le(p, a0, 4);
        put_le(p, a1, 4);
        put_le(p, a2, 4);
        put_le(p, a3, 4);
        size_t const wb = static_cast<size_t>(rend - w) * 2;
        std::memcpy(p, w, wb);
        p += wb;
        std::memcpy(p, xbase, xbytes);
        p += xbytes;
        tk(7);
        return static_cast<size_t>(p - dst);
    }

    struct Work {
        std::vector<int32_t> sig[4], res, res2, res3, par, r4[4];
        std::vector<double> fx, win;
        std::vector<int16_t> reg;
        std::vector<uint8_t> tmp, out;
        int win_n = 0;
    };

    // Unusual distributions: the released planner chooses the scales by their cost. Empty when the block at hand is smaller.
    inline std::vector<uint8_t> planned(const int32_t *r, int n, int shape, size_t have) {
        int const d = RX(LEANFB, 0);
        if (d == 0 || std::abs(shape - 5) < d) return {};
        std::vector<int64_t> const v(r, r + n);
        std::vector<uint8_t> o = rans::encode_residuals(v.data(), n, 1);
        if (o.size() >= have) o.clear();
        return o;
    }

    // Empty result: the caller takes the released path.
    inline std::vector<uint8_t> encode_stereo(const uint8_t *pcm, int n, bool s24, int force = -1) {
        bool unusual = false;
        std::vector<uint8_t> none;
        if (n < 1024 || !takx::simd::cpu_supports_avx2()) return none;
        thread_local Work W;
        Tick tk;
        int const P = std::min(kMaxP, RX(LEANP, 16)), qbits = 13;
        uint8_t const grid = static_cast<uint8_t>(RX(LEANG, 0));
        size_t const pad = 64, sz = static_cast<size_t>(n) + 2 * pad;
        for (auto &v : W.sig) v.resize(sz);
        W.res.resize(sz);
        W.res2.resize(sz);
        W.fx.resize(sz);
        int32_t *L = W.sig[0].data() + pad, *R = W.sig[1].data() + pad, *M = W.sig[2].data() + pad, *S = W.sig[3].data() + pad;
        const int16_t *in = reinterpret_cast<const int16_t *>(pcm);
        auto at24 = [pcm](int k) {
            const uint8_t *q = pcm + 3 * static_cast<ptrdiff_t>(k);
            return static_cast<int32_t>((static_cast<uint32_t>(q[0]) << 8) | (static_cast<uint32_t>(q[1]) << 16) | (static_cast<uint32_t>(q[2]) << 24)) >> 8;
        };
        __m256i orv = _mm256_setzero_si256(), pk = orv;
        int i = 0;
        uint32_t orr = 0;
        int64_t peak = 0;
        __m256i const u24 = _mm256_setr_epi8(-1, 0, 1, 2, -1, 3, 4, 5, -1, 6, 7, 8, -1, 9, 10, 11, -1, 0, 1, 2, -1, 3, 4, 5, -1, 6, 7, 8, -1, 9, 10, 11);
        __m256i const de = _mm256_setr_epi32(0, 2, 4, 6, 1, 3, 5, 7);
        for (; i + (s24 ? 16 : 8) <= n; i += 8) {
            __m256i v, l, rr;
            if (s24) {
                auto four = [&](const uint8_t *q) {
                    __m256i const w = _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_loadu_si128(reinterpret_cast<const __m128i *>(q))),
                                                              _mm_loadu_si128(reinterpret_cast<const __m128i *>(q + 12)), 1);
                    return _mm256_permutevar8x32_epi32(_mm256_srai_epi32(_mm256_shuffle_epi8(w, u24), 8), de);
                };
                const uint8_t *q = pcm + 6 * static_cast<ptrdiff_t>(i);
                __m256i const a = four(q), b = four(q + 24);
                l = _mm256_permute2x128_si256(a, b, 0x20);
                rr = _mm256_permute2x128_si256(a, b, 0x31);
                v = _mm256_or_si256(l, rr);
            } else {
                v = ld(in + 2 * i);
                l = _mm256_srai_epi32(_mm256_slli_epi32(v, 16), 16);
                rr = _mm256_srai_epi32(v, 16);
            }
            __m256i const s = _mm256_sub_epi32(l, rr), m = _mm256_add_epi32(rr, _mm256_srai_epi32(s, 1));
            sto(L + i, l);
            sto(R + i, rr);
            sto(M + i, m);
            sto(S + i, s);
            orv = _mm256_or_si256(orv, v);
            pk = _mm256_max_epi32(pk, _mm256_max_epi32(_mm256_abs_epi32(s), _mm256_max_epi32(_mm256_abs_epi32(l), _mm256_abs_epi32(rr))));
        }
        alignas(32) uint32_t t8[8];
        sto(t8, orv);
        for (uint32_t const v : t8) orr |= s24 ? v : (v | (v >> 16));
        sto(t8, pk);
        for (uint32_t const v : t8) peak = std::max<int64_t>(peak, v);
        for (; i < n; ++i) {
            L[i] = s24 ? at24(2 * i) : in[2 * i];
            R[i] = s24 ? at24(2 * i + 1) : in[2 * i + 1];
            S[i] = L[i] - R[i];
            M[i] = R[i] + (S[i] >> 1);
            orr |= static_cast<uint32_t>(L[i]) | static_cast<uint32_t>(R[i]);
            peak = std::max(peak, std::max<int64_t>(std::abs(S[i]), std::max(std::abs(L[i]), std::abs(R[i]))));
        }
        if ((orr & 1u) == 0u) return none; // silence or unused low bits
        tk(0);
        if (W.win_n != n) {
            W.win_n = n;
            W.win.assign(sz, 0.0);
            int const edge = std::max(2, n / RX(LEANW, 10));
            double const st = takx::det::kPi / static_cast<double>(edge);
            for (int k = 0; k < n; ++k) {
                double w = 1.0;
                if (k < edge) w = 0.5 * (1.0 - takx::det::det_cos(st * static_cast<double>(k)));
                else if (k >= n - edge) w = 0.5 * (1.0 - takx::det::det_cos(st * static_cast<double>(n - 1 - k)));
                W.win[static_cast<size_t>(k)] = w;
            }
        }
        Fit fit[4], fitd[4];
        double rd[4][kMaxP + 4]{};
        int fd = 0;
        bool const try_fd = RX(LEANFD, 0) != 0;
        for (int pass = 0; pass < 2; ++pass) {
        bool steep = false;
        for (int s = 0; s < 4; ++s) {
            const int32_t *x = W.sig[s].data() + pad;
            double *f = W.fx.data();
            std::memset(f, 0, pad * sizeof(double));
            f += pad;
            for (int k = 0; k < n; k += 4)
                _mm256_storeu_pd(f + k, _mm256_mul_pd(_mm256_cvtepi32_pd(_mm_loadu_si128(reinterpret_cast<const __m128i *>(x + k))), _mm256_loadu_pd(W.win.data() + k)));
            std::memset(f + n, 0, pad * sizeof(double));
            double r[kMaxP + 4]{};
            autocorr(f, n, P + 1, r);
            tk(1);
            if (try_fd && pass == 0) {
                steep |= s < 2 && r[1] > 0.95 * r[0];
                diff_acf(r, P, rd[s]);
            }
            levinson(r, n, P, grid, fit[s]);
            tk(2);
        }
        if (pass == 0 && steep)
            for (int s = 0; s < 4; ++s) levinson(rd[s], n, P, grid, fitd[s]);
        if (pass == 1 || !steep || pair_cost(fitd) + 0.002 * static_cast<double>(n) + 16.0 >= pair_cost(fit)) break;
        fd = 1; // the first difference is smaller: difference both channels and fit again
        peak = 0;
        for (int k = n - 1; k >= 1; --k) {
            L[k] -= L[k - 1];
            R[k] -= R[k - 1];
        }
        for (int k = 0; k < n; ++k) {
            S[k] = L[k] - R[k];
            M[k] = R[k] + (S[k] >> 1);
            peak = std::max(peak, std::max<int64_t>(std::abs(S[k]), std::max(std::abs(L[k]), std::abs(R[k]))));
        }
        }
        // Low bits that one of the signals does not use (the difference of the channels can be even throughout), and silence.
        int tz[4]{};
        bool zero[4]{};
        for (int s = 0; s < 4; ++s) {
            int32_t *x = W.sig[s].data() + pad;
            uint32_t o = 0;
            for (int k = 0; k < n; ++k) o |= static_cast<uint32_t>(x[k]);
            zero[s] = o == 0;
            tz[s] = o == 0 ? 0 : std::countr_zero(o);
            if (tz[s] > 0) {
                for (int k = 0; k < n; ++k) x[k] >>= tz[s];
                fit[s].bits -= static_cast<double>(tz[s]) * static_cast<double>(n);
            }
        }
        double const cost[4] = {fit[0].bits + fit[1].bits, fit[0].bits + fit[3].bits, fit[1].bits + fit[3].bits, fit[2].bits + fit[3].bits};
        int mode = 0;
        for (int m = 1; m < 4; ++m)
            if (cost[m] < cost[mode]) mode = m;
        // The energies say nothing about where in the frame the error lies: compare the residuals themselves.
        bool const by_res = RX(LEANQ, 0) != 0;
        if (by_res) {
            double e4[4];
            for (int s = 0; s < 4; ++s) {
                int32_t cr[kMaxP], prog[kMaxP + 1][kMaxP];
                Fit &f = fit[s];
                while (f.order > 0 && f.q[f.order - 1] == 0) --f.order;
                if (!expand(f, grid, qbits, cr, prog)) return none;
                W.r4[s].resize(sz);
                residual(W.sig[s].data() + pad, n, f.order, cr, prog, qbits, peak, W.r4[s].data() + pad);
                e4[s] = est_bits(W.r4[s].data() + pad, n) + 6.0 * static_cast<double>(f.order);
            }
            double const c2[4] = {e4[0] + e4[1], e4[0] + e4[3], e4[1] + e4[3], e4[2] + e4[3]};
            for (int m = 0; m < 4; ++m)
                if (c2[m] < c2[mode]) mode = m;
            tk(3);
        }
        // Order in the frame: channel 0 first, but for mode 2 channel 1 (R) first.
        if (force >= 0) mode = force;
        static constexpr int kSig[4][2] = {{0, 1}, {0, 3}, {1, 3}, {2, 3}};
        size_t const cap = static_cast<size_t>(n) * 16 + 4096;
        if (W.out.size() < cap) W.out.resize(cap);
        uint8_t *p = W.out.data();
        *p++ = static_cast<uint8_t>(fd << 5);
        *p++ = static_cast<uint8_t>(mode);
        *p++ = 0; // no post filter
        bool const nl = RX(LEANN, 0) != 0;
        const auto &casc = cascade_spec();
        if (nl || !casc.empty()) W.reg.resize(sz + 640);
        if (!casc.empty()) {
            W.res3.resize(sz);
            W.par.resize(sz);
        }
        for (int c = 0; c < 2; ++c) {
            int const s = kSig[mode][c];
            int32_t *x = W.sig[s].data() + pad;
            if (mode == 1 && c == 1)
                for (int k = 0; k < n; ++k) x[k] = -x[k]; // R - L
            Fit &f = fit[s];
            while (f.order > 0 && f.q[f.order - 1] == 0) --f.order;
            int32_t cr[kMaxP], prog[kMaxP + 1][kMaxP];
            if (!expand(f, grid, qbits, cr, prog)) return none;
            int32_t *r = W.res.data() + pad;
            if (by_res && !(mode == 1 && c == 1)) r = W.r4[s].data() + pad;
            else residual(x, n, f.order, cr, prog, qbits, peak, r);
            tk(3);
            if (zero[s]) {
                *p++ = 1;
                if (c == 0 && !casc.empty()) std::memset(W.par.data() + pad, 0, static_cast<size_t>(n) * sizeof(int32_t));
                continue;
            }
            *p++ = static_cast<uint8_t>(tz[s] << 1);
            if (nl) {
                int32_t *r2 = W.res2.data() + pad;
                int const sh = nlms32(r, n, r2, W.reg.data());
                if (sh == 99) return none;
                HuberNlmsStage const st{1u, 3u, 1u, false, static_cast<int8_t>(sh), 4u, 3u};
                std::vector<uint8_t> hb;
                serialize_huber_stage(st, hb);
                *p++ = 0x81;
                for (uint8_t const v : hb) *p++ = v;
                r = r2;
                tk(4);
            } else if (!casc.empty()) {
                bool any_cross = false;
                for (const auto &s2 : casc) any_cross |= kHuberIsCross[s2.tap];
                if (c == 0 && mode != 0 && any_cross) std::memcpy(W.par.data() + pad, r, static_cast<size_t>(n) * sizeof(int32_t));
                const int32_t *par = (c == 1 && mode != 0) ? W.par.data() + pad : nullptr;
                int32_t *o = W.res2.data() + pad, *o2 = W.res3.data() + pad;
                std::vector<uint8_t> hb;
                double best = est_bits(r, n);
                int ns = 0;
                for (const auto &s2 : casc) {
                    if (kHuberIsCross[s2.tap] && par == nullptr) continue;
                    int sh = 0;
                    if (!run_stage(s2, r, par, n, o, W.reg.data(), sh)) continue;
                    double const e = est_bits(o, n);
                    if (e + 32.0 >= best) continue;
                    best = e;
                    HuberNlmsStage const st{static_cast<uint8_t>(s2.tap), static_cast<uint8_t>(s2.mu), static_cast<uint8_t>(s2.batch), false, static_cast<int8_t>(sh), 4u, static_cast<uint8_t>(s2.reg)};
                    serialize_huber_stage(st, hb);
                    ++ns;
                    r = o;
                    std::swap(o, o2);
                }
                *p++ = static_cast<uint8_t>(ns == 0 ? 0 : (0x80 | ns));
                for (uint8_t const v : hb) *p++ = v;
                tk(4);
            } else {
                *p++ = 0;
            }
            *p++ = grid;
            std::vector<int32_t> const qv(f.q, f.q + f.order);
            std::vector<uint8_t> pk2;
            pack_parcor_codes(qv, grid, pk2);
            std::memcpy(p, pk2.data(), pk2.size());
            p += pk2.size();
            uint8_t *lenp = p;
            p += 4;
            int shape = RX(LEANS, 5);
            size_t e = entropy(r, n, shape, p, W.tmp, tk);
            if (e == 0) return none;
            unusual |= RX(LEANFB, 0) != 0 && std::abs(shape - 5) >= RX(LEANFB, 0);
            if (std::vector<uint8_t> const o = planned(r, n, shape, e); !o.empty()) {
                std::memcpy(p, o.data(), o.size());
                e = o.size();
            }
            put_le(lenp, static_cast<uint32_t>(e), 4);
            p += e;
        }
        std::vector<uint8_t> const res_out(W.out.data(), p);
        if (force >= 0 || !unusual) return res_out;
        std::vector<uint8_t> best_out = res_out;
        for (int m = 0; m < 4; ++m)
            if (m != mode)
                if (std::vector<uint8_t> alt = encode_stereo(pcm, n, s24, m); !alt.empty() && alt.size() < best_out.size()) best_out.swap(alt);
        return best_out;
    }
} // namespace takx::detail::lean
#pragma GCC pop_options
