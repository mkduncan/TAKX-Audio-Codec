// How much smaller would the residual be with a backward-adaptive least-squares stage in front of (or behind) an NLMS cascade?
// Written from the literature (recursive least squares with exponential forgetting; cascaded NLMS; sign-LMS combination).
// Double precision: this measures the ceiling, it is not the integer version a decoder would need.
// The residual goes through TAKX's own entropy coder at preset 4, block by block, so the bytes can be compared with a .takx file.
#include "takx/takx_rans.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <vector>
using V = std::vector<double>;
using I = std::vector<int64_t>;
static inline double sgn(double x) { return (x > 0) - (x < 0); }

struct Opt { // name=value pairs
    std::map<std::string, double> m;
    double operator()(const char *k, double d) const { auto i = m.find(k); return i == m.end() ? d : i->second; }
};

struct OLS { // exponentially weighted least squares, weights solved anew every K samples (Cholesky)
    int n, K, cnt = 0; double lam, nu, bp, es = 0; V R, b, w, L; std::vector<double> x;
    OLS(int n_, int K_, double lam_, double nu_, double bp_) : n(n_), K(K_), lam(lam_), nu(nu_), bp(bp_), R(n_ * n_), b(n_), w(n_), L(n_ * n_), x(n_) {}
    double predict() const { double s = 0; for (int i = 0; i < n; ++i) s += w[i] * x[i]; return s; }
    void update(double val, double pred) {
        double const e = std::abs(val - pred);
        es = 0.99 * es + 0.01 * e;
        double const c = bp > 0 ? std::pow(es + 1.0, -bp) : 1.0; // samples in loud passages count less
        double const g = (1 - lam) * c;
        for (int j = 0; j < n; ++j) {
            double *Rj = &R[j * n]; double const xj = g * x[j];
            for (int i = 0; i <= j; ++i) Rj[i] = lam * Rj[i] + xj * x[i];
            b[j] = lam * b[j] + xj * val;
        }
        if (++cnt >= K) { cnt = 0; solve(); }
    }
    void solve() {
        for (int j = 0; j < n; ++j) {
            for (int i = 0; i <= j; ++i) {
                double s = R[j * n + i] + (i == j ? nu : 0.0);
                const double *Lj = &L[j * n], *Li = &L[i * n];
                for (int k = 0; k < i; ++k) s -= Lj[k] * Li[k];
                if (i == j) { if (s <= 1e-9) return; L[j * n + j] = std::sqrt(s); }
                else L[j * n + i] = s / L[i * n + i];
            }
        }
        V y(n);
        for (int i = 0; i < n; ++i) { double s = b[i]; for (int k = 0; k < i; ++k) s -= L[i * n + k] * y[k]; y[i] = s / L[i * n + i]; }
        for (int i = n - 1; i >= 0; --i) { double s = y[i]; for (int k = i + 1; k < n; ++k) s -= L[k * n + i] * w[k]; w[i] = s / L[i * n + i]; }
    }
    void reset() { std::fill(R.begin(), R.end(), 0); std::fill(b.begin(), b.end(), 0); std::fill(w.begin(), w.end(), 0); cnt = 0; es = 0; }
};

struct NLMS {
    int n; double mu; V h, w; int p; double E = 0;
    NLMS(int n_, double mu_) : n(n_), mu(mu_), h(2 * n_), w(n_), p(0) {}
    double predict() const { const double *x = &h[p]; double s = 0; for (int i = 0; i < n; ++i) s += x[i] * w[i]; return s; }
    void update(double val, double err, double hub) {
        double const e = std::clamp(err, -hub, hub), g = mu * e / (E + 1.0 + 0.001 * n);
        const double *x = &h[p]; for (int i = 0; i < n; ++i) w[i] += g * x[i];
        E += val * val - h[p] * h[p]; h[p] = h[p + n] = val; p = (p + 1) % n;   // window oldest..newest
    }
    void reset() { std::fill(h.begin(), h.end(), 0); std::fill(w.begin(), w.end(), 0); E = 0; p = 0; }
};

struct Ch { // one channel: OLS, cascade, combination
    OLS ols; std::vector<NLMS> st; V p, mw; double ea = 1; bool mix; double mum;
    Ch(int n, const Opt &o, const std::vector<std::pair<int, double>> &s)
        : ols(n, (int)o("K", 8), o("lam", 0.998), o("nu", 0.001), o("bp", 0.8)), mix(o("mix", 1) != 0), mum(o("mum", 0.002)) {
        for (auto &q : s) st.emplace_back(q.first, q.second);
        p.resize(st.size()); mw.assign(st.size(), 1.0);
    }
    double p0 = 0, pc = 0;
    double predict() {
        p0 = ols.n ? ols.predict() : 0; pc = 0;
        for (size_t i = 0; i < st.size(); ++i) { p[i] = st[i].predict(); pc += (mix ? mw[i] : 1.0) * p[i]; }
        return p0 + pc;
    }
    void update(double v) {
        if (ols.n) ols.update(v, p0);
        double e = v - p0; double const fin = e - pc; ea += 0.005 * (std::abs(fin) - ea);
        double const E0 = e;
        for (size_t i = 0; i < st.size(); ++i) { double const in = e; e -= p[i]; st[i].update(in, e, 4 * ea + 1); }
        if (mix) { double nrm = 1; for (double q : p) nrm += q * q; double const g = mum * sgn(E0 - pc) / std::sqrt(nrm); for (size_t i = 0; i < p.size(); ++i) mw[i] += g * p[i]; }
    }
    void reset() { ols.reset(); for (auto &s : st) s.reset(); std::fill(mw.begin(), mw.end(), 1.0); }
};

// ideal code length with an adaptive mixture of distributions: many scales (forgetting rates) x shapes, weights from the past only
static double adaptive_bits(const I &r, int reset) {
    static const double rate[] = {1. / 6, 1. / 12, 1. / 24, 1. / 48, 1. / 96, 1. / 256, 1. / 1024};
    constexpr int NR = 7, NS = 3, N = NR * NS; double s[NR], w[N]; double bits = 0;
    auto cdf = [](double x, int k) { // Laplace, logistic, Gauss with mean absolute value 1
        if (k == 0) return x < 0 ? 0.5 * std::exp(x) : 1 - 0.5 * std::exp(-x);
        if (k == 1) return 1 / (1 + std::exp(-x * 1.3862943611));
        return 0.5 * std::erfc(-x * 0.5641895835);
    };
    for (size_t i = 0; i < r.size(); ++i) {
        if (i == 0 || (reset > 0 && i % reset == 0)) { double m = 1; for (size_t k = i; k < std::min(r.size(), i + 32); ++k) m += std::abs((double)r[k]) / 32; for (double &q : s) q = m; for (double &q : w) q = 1.0 / N; bits += 16; }
        double p[N], P = 0; double const v = (double)r[i];
        for (int a = 0; a < NR; ++a) for (int k = 0; k < NS; ++k) {
            double const sc = std::max(s[a], 0.05); double const q = std::max(cdf((v + .5) / sc, k) - cdf((v - .5) / sc, k), 1e-9);
            p[a * NS + k] = q; P += w[a * NS + k] * q;
        }
        bits -= std::log2(P);
        double W = 0; for (int j = 0; j < N; ++j) { w[j] = std::pow(w[j], 0.985) * p[j]; W += w[j]; }
        for (int j = 0; j < N; ++j) w[j] = w[j] / W * 0.999 + 0.001 / N;
        for (int a = 0; a < NR; ++a) s[a] += rate[a] * (std::abs(v) + 0.02 - s[a]);
    }
    return bits;
}
static size_t takx_bytes(const I &r, const I *par, int block) {
    size_t n = 0;
    for (size_t a = 0; a < r.size(); a += block) {
        int const len = (int)std::min<size_t>(block, r.size() - a);
        n += takx::rans::encode_residuals(r.data() + a, len, 4, par ? par->data() + a : nullptr).size() + 8;
    }
    return n;
}

static std::vector<I> read_wav(const char *f) {
    std::ifstream s(f, std::ios::binary); std::vector<uint8_t> d((std::istreambuf_iterator<char>(s)), {});
    auto u32 = [&](size_t p) { return (uint32_t)(d[p] | d[p + 1] << 8 | d[p + 2] << 16 | (uint32_t)d[p + 3] << 24); };
    size_t p = 12; int ch = 0, bps = 0, tag = 0; std::vector<I> x;
    while (p + 8 <= d.size()) {
        uint32_t n = u32(p + 4);
        if (!memcmp(&d[p], "fmt ", 4)) { tag = d[p + 8] | d[p + 9] << 8; ch = d[p + 10]; bps = d[p + 22]; }
        if (!memcmp(&d[p], "data", 4)) {
            if (tag == 3 || ch > 2) return {};
            size_t const B = bps / 8, fr = n / (B * ch); x.assign(ch, I(fr));
            for (size_t i = 0; i < fr; ++i) for (int c = 0; c < ch; ++c) {
                const uint8_t *q = &d[p + 8 + (i * ch + c) * B];
                x[c][i] = B == 1 ? (int64_t)q[0] - 128 : B == 2 ? (int64_t)(int16_t)(q[0] | q[1] << 8) : (int64_t)((int32_t)((uint32_t)(q[0] << 8 | q[1] << 16) | (uint32_t)q[2] << 24) >> 8);
            }
            return x;
        }
        p += 8 + n + (n & 1);
    }
    return x;
}
static std::vector<std::vector<I>> read_dump(const char *f) { // blocks: channel, samples, 32-bit values; returns [ch] joined, [0] parent flags unused
    std::ifstream s(f, std::ios::binary); std::vector<I> r(2); std::vector<I> len(1);
    int32_t h[3];
    while (s.read((char *)h, 12)) { std::vector<int64_t> v(h[1]); s.read((char *)v.data(), (std::streamsize)h[1] * 8); if (h[0] < 2) r[h[0]].insert(r[h[0]].end(), v.begin(), v.end()); if (h[0] == 0) len[0].push_back(h[1]); }
    return {r, len};
}

int main(int c, char **v) { // oracle <wav or -residual dump> <dump or -> <name:key=val,key=val,s=256@0.002+32@0.004> ...
    std::vector<I> x = read_wav(v[1]); if (x.empty()) return 0;
    size_t const N = x[0].size(); int const ch = (int)x.size();
    std::vector<I> d; if (strcmp(v[2], "-")) { d = read_dump(v[2])[0]; if (ch == 1) d.resize(1); }
    if (!d.empty()) {
        size_t t = 0; double a = 0; for (int k = 0; k < ch; ++k) { t += takx_bytes(d[k], nullptr, 49152); a += adaptive_bits(d[k], 49152); }
        printf("p4m_residual rans %zu adaptive %.0f\n", t, a / 8);
    }
    for (int q = 3; q < c; ++q) {
        std::string a = v[q]; Opt o; std::vector<std::pair<int, double>> st; std::string name = a.substr(0, a.find(':')); a = a.substr(a.find(':') + 1);
        for (size_t p = 0; p < a.size();) { size_t e = a.find(',', p); if (e == std::string::npos) e = a.size(); std::string kv = a.substr(p, e - p); p = e + 1; size_t g = kv.find('=');
            if (kv[0] == 's' && kv[1] == '=') { const char *z = kv.c_str() + 2; while (*z) { int n; double mu; int used; if (sscanf(z, "%d@%lf%n", &n, &mu, &used) != 2) break; st.push_back({n, mu}); z += used; if (*z == '+') ++z; } }
            else o.m[kv.substr(0, g)] = atof(kv.c_str() + g + 1); }
        bool const post = o("post", 0) != 0; if (post && d.empty()) continue;
        std::vector<I> const &src = post ? d : x;
        int const n0 = (int)o("n0", 32), n1 = (int)o("n1", 16), f = (int)o("f", 0), reset = (int)o("reset", 0);
        double best = 1e300; size_t bestb = 0; int bo = 0; double besta = 0;
        for (int ord = 0; ord < (ch == 2 ? (int)o("orders", 2) : 1); ++ord) {
            const I *X[2] = {&src[ord], ch == 2 ? &src[1 - ord] : nullptr};
            std::vector<I> r(ch, I(N));
            // channel 0 is known completely before channel 1: n1 taps of it end f samples ahead; channel 0 sees the past of channel 1
            Ch A(n0 + (ch == 2 ? n1 : 0), o, st), B(ch == 2 ? n0 + n1 : 0, o, st);
            auto at = [&](const I *s, long i) -> double { return (i >= 0 && i < (long)N) ? (double)(*s)[i] : 0.0; };
            for (size_t i = 0; i < N; ++i) {
                if (reset > 0 && i % reset == 0) { A.reset(); B.reset(); }
                size_t const lo = reset > 0 ? i - i % reset : 0; size_t const hi = reset > 0 ? std::min(N, lo + reset) : N;
                auto g = [&](const I *s, long j) { return (j >= (long)lo && j < (long)hi) ? at(s, j) : 0.0; };
                if (A.ols.n) { for (int k = 0; k < n0; ++k) A.ols.x[k] = g(X[0], (long)i - 1 - k); if (ch == 2) for (int k = 0; k < n1; ++k) A.ols.x[n0 + k] = g(X[1], (long)i - 1 - k); }
                double pr = A.predict(); int64_t pi = std::llround(pr); r[0][i] = (*X[0])[i] - pi; A.update((double)(*X[0])[i]);
                if (ch == 2) {
                    if (B.ols.n) { for (int k = 0; k < n0; ++k) B.ols.x[k] = g(X[1], (long)i - 1 - k); for (int k = 0; k < n1; ++k) B.ols.x[n0 + k] = g(X[0], (long)i + f - k); }
                    pr = B.predict(); pi = std::llround(pr); r[1][i] = (*X[1])[i] - pi; B.update((double)(*X[1])[i]);
                }
            }
            size_t t = takx_bytes(r[0], nullptr, 49152) + (ch == 2 ? takx_bytes(r[1], &r[0], 49152) : 0);
            if ((double)t < best) { best = (double)t; bestb = t; bo = ord; besta = o("ad", 0) != 0 ? (adaptive_bits(r[0], 0) + (ch == 2 ? adaptive_bits(r[1], 0) : 0)) / 8 : 0; }
        }
        printf("%s rans %zu adaptive %.0f order %d\n", name.c_str(), bestb, besta, bo); fflush(stdout);
    }
}
