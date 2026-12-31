// SPDX-License-Identifier: MIT
// Experiment only: the short preset 0 path of lean.hpp in portable C++, without intrinsics. It must give the same bytes.
// Floating point is used for the autocorrelation, the recursion and the comparisons only: double precision, a fixed order of
// the sums (eight lanes), no fused multiply-add, own logarithm and cosine.
#pragma once
#include "takx/rx.hpp"
#include "takx/takx_rans_encode.hpp"
#include "takx_predictor_internal.hpp"
#include <bit>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace takx::detail::lean_c {
    constexpr int kMaxP = 32;
    struct Fit {
        int32_t q[kMaxP + 1]{};
        int order = 0;
        double bits = 0.0;
    };

    inline void autocorr(const double *x, int n, int P, double *r) {
        for (int k = 0; k <= P; ++k) {
            double s[8]{};
            const double *y = x - k;
            for (int i = 0; i < n; i += 8)
                for (int j = 0; j < 8; ++j) s[j] += x[i + j] * y[i + j];
            r[k] = ((s[0] + s[4]) + (s[1] + s[5])) + ((s[2] + s[6]) + (s[3] + s[7]));
        }
    }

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
            int const w = mx == 0 ? 2 : 33 - std::countl_zero(mx);
            int const gb = ((parcor_code_limit(g0, grid) <= 127) ? 3 : 4) + 4 * w;
            double const bits = 0.5 * takx::det::det_log2(std::max(1e-3, err / n_d) + 0.02) * n_d + static_cast<double>(hdr + gb);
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

    inline void residual(const int32_t *x, int n, int P, const int32_t *c, const int32_t (*prog)[kMaxP], int qbits, int32_t *r) {
        int64_t const bias = 1LL << (qbits - 1);
        if (P == 0) {
            std::memcpy(r, x, sizeof(int32_t) * static_cast<size_t>(n));
            return;
        }
        r[0] = x[0];
        for (int i = 1; i < n; ++i) {
            int const m = std::min(i, P);
            const int32_t *cf = i < P ? prog[i] : c;
            int64_t s = bias;
            for (int j = 0; j < m; ++j) s += static_cast<int64_t>(cf[j]) * x[i - m + j];
            r[i] = static_cast<int32_t>(x[i] - (s >> qbits));
        }
    }

    inline double est_bits(const int32_t *r, int n) {
        double b = 0.0;
        for (int s = 0; s + 128 <= n; s += 128) {
            int64_t a = 0;
            for (int i = 0; i < 128; ++i) a += std::abs(r[s + i]);
            b += takx::det::det_log2(static_cast<double>(a) * (1.0 / 128.0) + 0.25);
        }
        return b * 128.0;
    }

    struct StageSpec {
        int tap, mu, batch, reg;
    };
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

    // One stage of the format in plain integers. False when a value leaves the range of the short path.
    inline bool run_stage(const StageSpec &st, const int32_t *in, const int32_t *par, int n, int32_t *out, std::vector<int16_t> &regv, int &sh) {
        int const T = kHuberTaps[st.tap];
        bool const cross = kHuberIsCross[st.tap];
        int const B = (st.tap == 0 && st.batch == 0) ? 1 : 8;
        int const step = n > 4096 ? 2 : 1;
        int64_t sum = 0;
        int32_t peak = 0;
        int cnt = 0;
        for (int i = 0; i < n; i += step, ++cnt) {
            int32_t a = std::abs(in[i]);
            if (cross) a = std::max(a, std::abs(par[i]));
            sum += a;
            peak = std::max(peak, a);
        }
        double const target = std::max(static_cast<double>(sum) / static_cast<double>(cnt) * 8.0, static_cast<double>(peak) * 0.25);
        sh = target <= 1.0 ? -6 : std::clamp(takx::det::ceil_log2_pos(target) - 12, -8, 24);
        if (sh >= 15) return false;
        int const off = cross ? T / 2 : T;
        regv.assign(static_cast<size_t>(n + T + 64), 0);
        int16_t *reg = regv.data();
        const int32_t *src = cross ? par : in;
        for (int i = 0; i < n; ++i) reg[off + i] = scale_reg16_bi(src[i], sh);
        int16_t w[512]{};
        uint64_t E = 0, ema = 256;
        if (cross)
            for (int j = 0; j < T; ++j) E += static_cast<uint64_t>(static_cast<int64_t>(reg[j]) * reg[j]);
        int64_t const mu = kHuberMu[st.mu];
        uint64_t const eps = 16ULL << st.reg;
        int const rsh = 15 - sh;
        for (int i = 0; i < n; i += B) {
            int const c8 = std::min(B, n - i);
            uint64_t const Eb = (E >> 6) + eps;
            int const bw = static_cast<int>(std::bit_width(Eb));
            int64_t const inv = mu * kRecipQ15[(Eb >> (bw - 5)) & 15u];
            int64_t const th = std::max<int64_t>(4, static_cast<int64_t>((ema * 12) >> 6));
            const int16_t *h = reg + i;
            uint64_t as = 0;
            int32_t g[8]{};
            int any = 0;
            for (int k = 0; k < c8; ++k) {
                int64_t s = 0;
                for (int j = 0; j < T; ++j) s += static_cast<int64_t>(static_cast<int32_t>(w[j]) * h[k + j]);
                int64_t const rv = in[i + k] - ((s + (1LL << (rsh - 1))) >> rsh);
                if (std::abs(rv) >= (1LL << 30)) return false;
                out[i + k] = static_cast<int32_t>(rv);
                int64_t const rs = scale_err_bi(rv, sh);
                as += static_cast<uint64_t>(std::abs(rs));
                int64_t const rc = std::clamp(rs, -th, th);
                g[k] = static_cast<int32_t>(std::clamp<int64_t>((rc * inv) >> bw, -4096, 4096));
                if (rc == 0) g[k] = 0;
                any |= g[k];
                int64_t const xo = h[k], xi = h[T + k];
                E += static_cast<uint64_t>(xi * xi) - static_cast<uint64_t>(xo * xo);
            }
            if (c8 == B) ema = B == 8 ? (ema * 3 + (as << 1) + 2) >> 2 : (ema * 31 + (as << 4) + 16) >> 5;
            if (any != 0)
                for (int j = 0; j < T; ++j) {
                    int32_t d = 0;
                    for (int k = 0; k < c8; ++k) d += (static_cast<int32_t>(h[k + j]) * g[k] + 16384) >> 15;
                    w[j] = static_cast<int16_t>(std::clamp<int32_t>(w[j] + d, -16384, 16384));
                }
        }
        return true;
    }

    struct Bits {
        std::vector<uint8_t> o;
        uint64_t acc = 0;
        unsigned nb = 0;
        void put(uint64_t v, unsigned c) {
            acc |= v << nb;
            nb += c;
            while (nb >= 8) {
                o.push_back(static_cast<uint8_t>(acc));
                acc >>= 8;
                nb -= 8;
            }
        }
        void end() {
            if (nb > 0) o.push_back(static_cast<uint8_t>(acc));
            acc = 0;
            nb = 0;
        }
    };
    inline void put_le(std::vector<uint8_t> &p, uint32_t v, int bytes) {
        for (int i = 0; i < bytes; ++i) p.push_back(static_cast<uint8_t>(v >> (8 * i)));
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

    inline std::vector<uint8_t> entropy(const int32_t *r, int n, int &shape) {
        std::vector<uint8_t> none;
        constexpr int SL = 128;
        int const segs = (n + SL - 1) / SL;
        if (segs > 512) return none;
        const auto &bank = rans::get_fast_ggd_bank();
        std::vector<uint8_t> sym(static_cast<size_t>(n)), sc(static_cast<size_t>(n));
        std::vector<int> scale(static_cast<size_t>(segs));
        Bits B;
        int prev = -1;
        for (int b = 0; b < segs; ++b) {
            int const s0 = b * SL, s1 = std::min(n, s0 + SL);
            uint64_t s = 0;
            for (int i = s0; i < s1; ++i) s += static_cast<uint64_t>(std::abs(static_cast<int64_t>(r[i])));
            int m = rans::fast_mu_to_center_m(static_cast<double>(s) / static_cast<double>(s1 - s0));
            if (prev >= 0 && std::abs(m - prev) <= 1) m = prev;
            prev = m;
            scale[static_cast<size_t>(b)] = m;
            int kb = 0, li = 0;
            rans::fast_mode_to_kb_lut(m, kb, li);
            unsigned const kbu = static_cast<unsigned>(kb);
            for (int i = s0; i < s1; ++i) {
                uint32_t const v = static_cast<uint32_t>(std::abs(r[i])), q = v >> kb;
                uint32_t t = 0;
                if (q < 16) {
                    t = q;
                } else if (q < 256) {
                    uint32_t const lg = 31u - static_cast<uint32_t>(std::countl_zero(q));
                    t = 16u + 2u * (lg - 4u) + ((q >> (lg - 1u)) & 1u);
                    B.put(q & ((1u << (lg - 1u)) - 1u), lg - 1u);
                } else {
                    unsigned const bw = 32u - static_cast<unsigned>(std::countl_zero(q));
                    t = 24;
                    B.put(bw - 1u, 6);
                    B.put(q, bw);
                }
                B.put(v & ((1u << kb) - 1u), kbu);
                if (v != 0) B.put(r[i] < 0 ? 1 : 0, 1);
                sym[static_cast<size_t>(i)] = static_cast<uint8_t>(t);
                sc[static_cast<size_t>(i)] = static_cast<uint8_t>(li);
            }
        }
        B.end();
        if (RX(LEANSH, 0) != 0) {
            uint32_t cnt[24][32]{};
            for (size_t i = 0; i < static_cast<size_t>(n); ++i) ++cnt[sc[i]][sym[i]];
            shape = best_shape(cnt);
        }
        uint32_t st[4] = {65536u, 65536u, 65536u, 65536u};
        std::vector<uint16_t> w;
        for (int i = n - 1; i >= 0; --i) {
            const auto &e = bank[static_cast<size_t>(shape)][sc[static_cast<size_t>(i)]];
            uint32_t const f = e.freqs[sym[static_cast<size_t>(i)]], c = e.cdfs[sym[static_cast<size_t>(i)]];
            uint32_t &x = st[i & 3];
            if (x >= (f << 21)) {
                w.push_back(static_cast<uint16_t>(x));
                x >>= 16;
            }
            x = ((x / f) << 11) + (x % f) + c;
        }
        std::vector<uint8_t> o;
        o.push_back(static_cast<uint8_t>(rans::ResidualMode::FastRans16));
        o.push_back(static_cast<uint8_t>(shape | (3 << 3)));
        Bits M;
        M.put(static_cast<uint64_t>(scale[0]), 8);
        for (int b = 1; b < segs; ++b) {
            int const d = scale[static_cast<size_t>(b)] - scale[static_cast<size_t>(b - 1)], ad = std::abs(d);
            uint64_t const ng = d < 0 ? 1u : 0u;
            if (d == 0) M.put(1, 1);
            else if (ad == 1) M.put(2 | (ng << 2), 3);
            else if (ad == 2) M.put(4 | (ng << 3), 4);
            else if (ad <= 6) M.put(8 | (ng << 4) | (static_cast<uint64_t>(ad - 3) << 5), 7);
            else M.put(static_cast<uint64_t>(scale[static_cast<size_t>(b)]) << 4, 12);
        }
        M.end();
        put_le(o, static_cast<uint32_t>(M.o.size()), 2);
        o.insert(o.end(), M.o.begin(), M.o.end());
        put_le(o, static_cast<uint32_t>(w.size()), 3);
        for (uint32_t const x : st) put_le(o, x, 4);
        for (size_t i = w.size(); i-- > 0;) put_le(o, w[i], 2);
        o.insert(o.end(), B.o.begin(), B.o.end());
        return o;
    }

    // Unusual distributions: the released planner chooses the scales by their cost. Empty when the block at hand is smaller.
    inline std::vector<uint8_t> planned(const int32_t *r, int n, int shape, size_t have) {
        int const d = RX(LEANFB, 0);
        if (d == 0 || std::abs(shape - 5) < d) return {};
        std::vector<int64_t> const v(r, r + n);
        std::vector<uint8_t> o = rans::encode_residuals(v.data(), n, 1);
        if (o.size() >= have) o.clear();
        return o;
    }

    inline std::vector<uint8_t> encode_stereo(const uint8_t *pcm, int n, bool s24, int force = -1) {
        bool unusual = false;
        std::vector<uint8_t> none;
        if (n < 1024) return none;
        int const P = std::min(kMaxP, RX(LEANP, 16)), qbits = 13;
        uint8_t const grid = static_cast<uint8_t>(RX(LEANG, 0));
        size_t const un = static_cast<size_t>(n);
        std::vector<int32_t> sig[4];
        for (auto &v : sig) v.resize(un);
        uint32_t orr = 0;
        auto at = [&](int k) -> int32_t {
            if (!s24) {
                const uint8_t *q = pcm + 2 * static_cast<size_t>(k);
                return static_cast<int16_t>(static_cast<uint16_t>(q[0] | (q[1] << 8)));
            }
            const uint8_t *q = pcm + 3 * static_cast<size_t>(k);
            return static_cast<int32_t>((static_cast<uint32_t>(q[0]) << 8) | (static_cast<uint32_t>(q[1]) << 16) | (static_cast<uint32_t>(q[2]) << 24)) >> 8;
        };
        for (int i = 0; i < n; ++i) {
            size_t const u = static_cast<size_t>(i);
            int32_t const l = at(2 * i), rr = at(2 * i + 1);
            sig[0][u] = l;
            sig[1][u] = rr;
            sig[3][u] = l - rr;
            sig[2][u] = rr + ((l - rr) >> 1);
            orr |= static_cast<uint32_t>(l) | static_cast<uint32_t>(rr);
        }
        if ((orr & 1u) == 0u) return none;
        std::vector<double> win(un + 128, 0.0), fx(un + 128, 0.0);
        int const edge = std::max(2, n / RX(LEANW, 10));
        double const stp = takx::det::kPi / static_cast<double>(edge);
        for (int k = 0; k < n; ++k) {
            double w = 1.0;
            if (k < edge) w = 0.5 * (1.0 - takx::det::det_cos(stp * static_cast<double>(k)));
            else if (k >= n - edge) w = 0.5 * (1.0 - takx::det::det_cos(stp * static_cast<double>(n - 1 - k)));
            win[static_cast<size_t>(k)] = w;
        }
        Fit fit[4], fitd[4];
        double rd[4][kMaxP + 4]{};
        int fd = 0;
        bool const try_fd = RX(LEANFD, 0) != 0;
        for (int pass = 0; pass < 2; ++pass) {
        bool steep = false;
        for (int s = 0; s < 4; ++s) {
            for (size_t k = 0; k < un; ++k) fx[64 + k] = static_cast<double>(sig[s][k]) * win[k];
            double r[kMaxP + 4]{};
            autocorr(fx.data() + 64, n, P + 1, r);
            if (try_fd && pass == 0) {
                steep |= s < 2 && r[1] > 0.95 * r[0];
                diff_acf(r, P, rd[s]);
            }
            levinson(r, n, P, grid, fit[s]);
        }
        if (pass == 0 && steep)
            for (int s = 0; s < 4; ++s) levinson(rd[s], n, P, grid, fitd[s]);
        if (pass == 1 || !steep || pair_cost(fitd) + 0.002 * static_cast<double>(n) + 16.0 >= pair_cost(fit)) break;
        fd = 1;
        for (size_t k = un - 1; k >= 1; --k) {
            sig[0][k] -= sig[0][k - 1];
            sig[1][k] -= sig[1][k - 1];
        }
        for (size_t k = 0; k < un; ++k) {
            sig[3][k] = sig[0][k] - sig[1][k];
            sig[2][k] = sig[1][k] + (sig[3][k] >> 1);
        }
        }
        // Low bits that one of the signals does not use (the difference of the channels can be even throughout), and silence.
        int tz[4]{};
        bool zero[4]{};
        for (int s = 0; s < 4; ++s) {
            int32_t *x = sig[s].data();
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
        std::vector<int32_t> res(un), a(un), b(un), par;
        int32_t cr[kMaxP], prog[kMaxP + 1][kMaxP];
        if (RX(LEANQ, 0) != 0) {
            double e4[4];
            for (int s = 0; s < 4; ++s) {
                Fit &f = fit[s];
                while (f.order > 0 && f.q[f.order - 1] == 0) --f.order;
                if (!expand(f, grid, qbits, cr, prog)) return none;
                residual(sig[s].data(), n, f.order, cr, prog, qbits, res.data());
                e4[s] = est_bits(res.data(), n) + 6.0 * static_cast<double>(f.order);
            }
            double const c2[4] = {e4[0] + e4[1], e4[0] + e4[3], e4[1] + e4[3], e4[2] + e4[3]};
            for (int m = 0; m < 4; ++m)
                if (c2[m] < c2[mode]) mode = m;
        }
        if (force >= 0) mode = force;
        static constexpr int kSig[4][2] = {{0, 1}, {0, 3}, {1, 3}, {2, 3}};
        std::vector<uint8_t> o{static_cast<uint8_t>(fd << 5), static_cast<uint8_t>(mode), 0};
        std::vector<int16_t> reg;
        const auto &casc = cascade_spec();
        for (int c = 0; c < 2; ++c) {
            int const s = kSig[mode][c];
            if (mode == 1 && c == 1)
                for (int32_t &v : sig[s]) v = -v;
            Fit &f = fit[s];
            while (f.order > 0 && f.q[f.order - 1] == 0) --f.order;
            if (!expand(f, grid, qbits, cr, prog)) return none;
            residual(sig[s].data(), n, f.order, cr, prog, qbits, res.data());
            if (c == 0) par = res;
            if (zero[s]) {
                o.push_back(1);
                continue;
            }
            o.push_back(static_cast<uint8_t>(tz[s] << 1));
            std::vector<uint8_t> hb;
            int ns = 0;
            if (!casc.empty()) {
                double best = est_bits(res.data(), n);
                a = res;
                for (const auto &s2 : casc) {
                    if (kHuberIsCross[s2.tap] && !(c == 1 && mode != 0)) continue;
                    int sh = 0;
                    if (!run_stage(s2, a.data(), par.data(), n, b.data(), reg, sh)) continue;
                    double const e = est_bits(b.data(), n);
                    if (e + 32.0 >= best) continue;
                    best = e;
                    HuberNlmsStage const st{static_cast<uint8_t>(s2.tap), static_cast<uint8_t>(s2.mu), static_cast<uint8_t>(s2.batch), false,
                                            static_cast<int8_t>(sh), 4u, static_cast<uint8_t>(s2.reg)};
                    serialize_huber_stage(st, hb);
                    ++ns;
                    a.swap(b);
                }
                res = a;
            }
            o.push_back(static_cast<uint8_t>(ns == 0 ? 0 : (0x80 | ns)));
            o.insert(o.end(), hb.begin(), hb.end());
            o.push_back(grid);
            std::vector<int32_t> const qv(f.q, f.q + f.order);
            std::vector<uint8_t> pk2;
            pack_parcor_codes(qv, grid, pk2);
            o.insert(o.end(), pk2.begin(), pk2.end());
            int shape = RX(LEANS, 5);
            std::vector<uint8_t> e = entropy(res.data(), n, shape);
            if (e.empty()) return none;
            unusual |= RX(LEANFB, 0) != 0 && std::abs(shape - 5) >= RX(LEANFB, 0);
            if (std::vector<uint8_t> o = planned(res.data(), n, shape, e.size()); !o.empty()) e.swap(o);
            put_le(o, static_cast<uint32_t>(e.size()), 4);
            o.insert(o.end(), e.begin(), e.end());
        }
        std::vector<uint8_t> const &res_out = o;
        if (force >= 0 || !unusual) return res_out;
        std::vector<uint8_t> best_out = res_out;
        for (int m = 0; m < 4; ++m)
            if (m != mode)
                if (std::vector<uint8_t> alt = encode_stereo(pcm, n, s24, m); !alt.empty() && alt.size() < best_out.size()) best_out.swap(alt);
        return best_out;
    }
} // namespace takx::detail::lean_c
