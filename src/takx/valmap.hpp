// SPDX-License-Identifier: MIT
// Experiment only: audio that was multiplied by a gain after it had been rounded to integers uses only every g-th value.
// Each channel of a frame may carry a step: value = clamp(sign(k) * floor(|k| * g + c), lo, hi) + e, c = 1/2 or 0 (mode 2: floor for
// negative values too), |e| <= w for audio that was rounded twice or got a little noise. The frame then holds (2w + 1) k + e.
// Integer arithmetic: g is a 32.32 fixed-point number.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstdint>
#include <climits>
#include <span>
#include <stdexcept>
#include <vector>

namespace takx::detail::valmap {
    __extension__ typedef __int128 i128;
    struct Map {
        uint8_t mode = 0; // 0 none, 1 nearest, 2 floor, 3 towards zero
        uint8_t w = 0;    // values on each side of a lattice point
        uint64_t g = 0;
        int32_t lo = 0, hi = 0;
    };
    inline int64_t apply(const Map &m, int64_t y) noexcept {
        int64_t k = y, e = 0;
        if (m.w != 0) {
            int64_t const s = 2 * m.w + 1, b = y + m.w;
            k = b >= 0 ? b / s : -((-b + s - 1) / s);
            e = b - k * s - m.w;
        }
        int64_t v = 0;
        int64_t const g = static_cast<int64_t>(m.g);
        if (m.mode == 2) {
            v = static_cast<int64_t>((static_cast<i128>(k) * g) >> 32);
        } else {
            int64_t const c = (m.mode == 1) ? (1LL << 31) : 0;
            int64_t const a = static_cast<int64_t>((static_cast<i128>(k < 0 ? -k : k) * g + c) >> 32);
            v = k < 0 ? -a : a;
        }
        return std::clamp<int64_t>(v + e, m.lo, m.hi);
    }
    struct Iv {
        double a, b;
    };
    // Every g for which each magnitude in u (ascending, > 0) is reached. [v - x, v - x + 1), widened by w on each side.
    inline std::vector<Iv> steps(const std::vector<int64_t> &u, double x, double gmin, double gmax, int w = 0, size_t lim = 20000) {
        std::vector<Iv> s{{gmin, gmax}}, t;
        for (int64_t const v : u) {
            t.clear();
            if (v <= w) continue;
            double const l = static_cast<double>(v - w) - x, h = l + 1.0 + 2.0 * w;
            for (Iv const &i : s) {
                int64_t const k0 = std::max<int64_t>(1, static_cast<int64_t>(std::floor(l / i.b)));
                int64_t const k1 = static_cast<int64_t>(std::ceil(h / i.a));
                for (int64_t k = k0; k <= k1; ++k) {
                    double const kd = static_cast<double>(k);
                    double const a = std::max(i.a, l / kd), b = std::min(i.b, h / kd);
                    if (a < b) t.push_back({a, b});
                    if (t.size() > lim) return {{gmin, gmax}}; // too many: undecided
                }
            }
            s.swap(t);
            if (s.empty()) return s;
        }
        return s;
    }

    inline bool to_k(const Map &m, const std::vector<int64_t> &x, std::vector<int64_t> &k) {
        double const inv = 4294967296.0 / static_cast<double>(m.g);
        k.resize(x.size());
        if (m.w != 0) {
            Map p = m;
            p.w = 0;
            p.lo = INT32_MIN;
            p.hi = INT32_MAX;
            int64_t const s = 2 * m.w + 1;
            for (size_t i = 0; i < x.size(); ++i) {
                int64_t const c = static_cast<int64_t>(std::floor(static_cast<double>(x[i]) * inv));
                bool ok = false;
                for (int64_t q = c - 1; q <= c + 1 && !ok; ++q) {
                    int64_t const e = x[i] - apply(p, q);
                    if (e >= -m.w && e <= m.w) {
                        k[i] = q * s + e;
                        ok = true;
                    }
                }
                if (!ok || apply(m, k[i]) != x[i]) return false;
            }
            return true;
        }
        for (size_t i = 0; i < x.size(); ++i) {
            int64_t const c = static_cast<int64_t>(std::floor(static_cast<double>(x[i]) * inv));
            int64_t r = c;
            if (apply(m, c) != x[i]) {
                if (apply(m, c + 1) == x[i]) r = c + 1;
                else if (apply(m, c - 1) == x[i]) r = c - 1;
                else return false;
            }
            k[i] = r;
        }
        return true;
    }

    // Used values as a share of what ordinary audio would hit. One pass, a few cycles for each sample.
    inline double filled(const std::vector<int64_t> &x) {
        thread_local std::vector<int64_t> s;
        thread_local std::vector<uint64_t> bits;
        s.clear();
        size_t const st = std::max<size_t>(1, x.size() / 2048);
        for (size_t i = 0; i < x.size(); i += st) s.push_back(x[i] < 0 ? -x[i] : x[i]);
        std::nth_element(s.begin(), s.begin() + static_cast<std::ptrdiff_t>(s.size() / 2), s.end());
        int64_t const q = std::max<int64_t>(8, s[s.size() / 2]);
        bits.assign(static_cast<size_t>((2 * q + 64) >> 6), 0);
        uint64_t const span = static_cast<uint64_t>(2 * q);
        size_t n = 0;
        for (int64_t const v : x) {
            uint64_t const i = static_cast<uint64_t>(v + q);
            if (i <= span) {
                bits[i >> 6] |= 1ULL << (i & 63);
                ++n;
            }
        }
        size_t d = 0;
        for (uint64_t const b : bits) d += static_cast<size_t>(__builtin_popcountll(b));
        double const cells = static_cast<double>(2 * q + 1), per = static_cast<double>(n) / cells;
        return n < 64 ? 1.0 : static_cast<double>(d) / (cells * (1.0 - std::exp(-0.6 * per)));
    }

    struct Hint {
        Map m[32];
    };

    inline int &dbg() {
        thread_local int d = 0;
        return d;
    }
    // Finds the step of one channel. prev: the step of the frame before, tried first.
    inline Map find(const std::vector<int64_t> &x, Map prev, std::vector<int64_t> &k, bool thorough) {
        Map none;
        int64_t lo = 0, hi = 0;
        for (int64_t const v : x) {
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        }
        if (hi - lo < 8 || hi > 8388607 || lo < -8388608 || x.size() < 256) return none;
        double const fill = filled(x);
        bool const cand = fill < 0.97;
        if (!cand && !thorough) return none;
        dbg() = cand ? 1 : 0;
        if (prev.mode != 0) {
            prev.lo = static_cast<int32_t>(lo);
            prev.hi = static_cast<int32_t>(hi);
            if (to_k(prev, x, k)) return prev;
        }
        std::vector<int64_t> pos, neg, both;
        auto uniq = [](std::vector<int64_t> &v) {
            std::sort(v.begin(), v.end());
            v.erase(std::unique(v.begin(), v.end()), v.end());
        };
        auto collect = [&](size_t step) {
            pos.clear();
            neg.clear();
            for (size_t i = 0; i < x.size(); i += step) {
                int64_t const v = x[i];
                if (v > 0 && v != hi) pos.push_back(v);
                if (v < 0 && v != lo) neg.push_back(-v);
            }
            uniq(pos);
            uniq(neg);
            both = pos;
            both.insert(both.end(), neg.begin(), neg.end());
            uniq(both);
        };
        // A share r of used values means a step near (2w + 1) / r.
        auto low = [&](int w) { return std::max(w == 0 ? 1.02 : 2.0 * w + 1.5, fill < 0.5 ? 0.5 * (2.0 * w + 1.0) / fill : 0.0); };
        double const gmin = low(0);
        double gmax = 0.0;
        auto top = [&](int w) { // the first value away from zero belongs to k = 1 or more
            for (int64_t const v : both)
                if (v > w) return static_cast<double>(v + w) * 2.0 + 2.0;
            return 0.0;
        };
        static int const maxw = std::getenv("RX_VMW") != nullptr ? std::atoi(std::getenv("RX_VMW")) : 3;
        int w0 = 0;
        // The smallest magnitudes are enough to exclude a step in ordinary audio.
        {
            thread_local std::vector<int64_t> s;
            s.clear();
            size_t const st = std::max<size_t>(1, x.size() / 2048);
            for (size_t i = 0; i < x.size(); i += st) s.push_back(x[i] < 0 ? -x[i] : x[i]);
            size_t const at = s.size() / 12;
            std::nth_element(s.begin(), s.begin() + static_cast<std::ptrdiff_t>(at), s.end());
            int64_t const lim = std::max<int64_t>(64, s[at]);
            pos.clear();
            neg.clear();
            for (int64_t const v : x) {
                if (v > 0 && v <= lim && v != hi) pos.push_back(v);
                if (v < 0 && v >= -lim && v != lo) neg.push_back(-v);
            }
            uniq(pos);
            uniq(neg);
            if (pos.size() > 96) pos.resize(96);
            if (neg.size() > 96) neg.resize(96);
            both = pos;
            both.insert(both.end(), neg.begin(), neg.end());
            uniq(both);
            if (both.size() < 12) return none;
            constexpr size_t kLim = 3000;
            for (; w0 <= (cand ? maxw : 0); ++w0) {
                double const g0 = low(w0);
                gmax = top(w0);
                if (gmax <= g0) continue;
                auto open = [&](const std::vector<Iv> &q) { return !q.empty() && (cand || q[0].a != g0 || q[0].b != gmax); };
                if (open(steps(both, 0.5, g0, gmax, w0, kLim)) || open(steps(both, 0.0, g0, gmax, w0, kLim))) break;
                if (w0 == 0 && open(steps(pos, 0.0, g0, gmax, 0, kLim)) && open(steps(neg, 1.0, g0, gmax, 0, kLim))) break;
            }
            if (w0 > (cand ? maxw : 0)) return none;
        }
        collect(1);
        if (pos.size() + neg.size() < 24) return none;
        gmax = top(0);
        auto fin = [&](uint8_t mode, const std::vector<Iv> &s, int w = 0) -> bool {
            for (size_t q = s.size(); q-- > 0;) { // the largest steps come last or first: take each, longest step wins below
                Map m;
                m.mode = mode;
                m.w = static_cast<uint8_t>(w);
                m.g = static_cast<uint64_t>(std::llround((s[q].a + s[q].b) * 0.5 * 4294967296.0));
                m.lo = static_cast<int32_t>(lo);
                m.hi = static_cast<int32_t>(hi);
                if (to_k(m, x, k)) {
                    none = m;
                    return true;
                }
                if (s.size() - q > 8) break;
            }
            return false;
        };
        auto by_step = [](std::vector<Iv> s) {
            std::sort(s.begin(), s.end(), [](Iv const &p, Iv const &q) { return p.a < q.a; });
            return s;
        };
        if (fin(1, by_step(steps(both, 0.5, gmin, gmax)))) return none;
        if (fin(3, by_step(steps(both, 0.0, gmin, gmax)))) return none;
        // floor for all: positive v in [kg, kg+1), negative -v in (|k|g - 1, |k|g]
        std::vector<Iv> const p = steps(pos, 0.0, gmin, gmax), n = steps(neg, 1.0, gmin, gmax);
        std::vector<Iv> both_iv;
        if (p.size() * n.size() < 100000)
            for (Iv const &a : p)
                for (Iv const &b : n)
                    if (std::max(a.a, b.a) < std::min(a.b, b.b)) both_iv.push_back({std::max(a.a, b.a), std::min(a.b, b.b)});
        if (fin(2, by_step(std::move(both_iv)))) return none;
        for (int w = std::max(1, w0); w <= maxw; ++w) {
            double const g0 = low(w);
            gmax = top(w);
            if (gmax <= g0) continue;
            if (fin(1, by_step(steps(both, 0.5, g0, gmax, w)), w)) return none;
        }
        return none;
    }

    inline void put64(std::vector<uint8_t> &o, uint64_t v, int n) {
        for (int i = 0; i < n; ++i) o.push_back(static_cast<uint8_t>(v >> (8 * i)));
    }

    // Prefix of a frame: 0x80, then for each channel the mode and, if there is one, step and limits. Empty: nothing found.
    inline std::vector<uint8_t> analyse(std::vector<std::vector<int64_t>> &planar, Hint &hint, bool thorough) {
        std::vector<uint8_t> out;
        std::vector<Map> maps;
        std::vector<std::vector<int64_t>> ks(planar.size());
        bool any = false;
        for (size_t c = 0; c < planar.size(); ++c) {
            dbg() = 0;
            Map m = find(planar[c], hint.m[c], ks[c], thorough);
            static bool const show = std::getenv("RX_VMDBG") != nullptr;
            if (show) {
                std::fprintf(stderr, "VM ch %zu n %zu candidate %d mode %d w %d step %.6f", c, planar[c].size(), dbg(), m.mode, m.w, static_cast<double>(m.g) / 4294967296.0);
                if (dbg() != 0 && m.mode == 0) {
                    std::vector<int64_t> u;
                    for (int64_t const v : planar[c])
                        if (v != 0) u.push_back(v < 0 ? -v : v);
                    std::sort(u.begin(), u.end());
                    u.erase(std::unique(u.begin(), u.end()), u.end());
                    std::fprintf(stderr, " values %zu:", u.size());
                    for (size_t i = 0; i < u.size() && i < 24; ++i) std::fprintf(stderr, " %lld", static_cast<long long>(u[i]));
                }
                std::fprintf(stderr, "%c", 10);
            }
            if (m.mode == 0 && c > 0 && maps[0].mode != 0) {
                Map t = maps[0];
                t.lo = -8388608;
                t.hi = 8388607;
                if (to_k(t, planar[c], ks[c])) m = t; // a quiet channel: the step of the first one fits
            }
            maps.push_back(m);
            any = any || m.mode != 0;
        }
        if (!any) return out;
        out.push_back(0x80);
        for (size_t c = 0; c < planar.size(); ++c) {
            hint.m[c] = maps[c];
            out.push_back(static_cast<uint8_t>(maps[c].mode | (maps[c].w << 2)));
            if (maps[c].mode == 0) continue;
            put64(out, maps[c].g, 8);
            put64(out, static_cast<uint32_t>(maps[c].lo), 4);
            put64(out, static_cast<uint32_t>(maps[c].hi), 4);
            planar[c] = std::move(ks[c]);
        }
        return out;
    }

    inline size_t parse(std::span<const uint8_t> p, int channels, std::vector<Map> &maps) {
        size_t q = 1;
        auto get = [&](int n) {
            if (q + static_cast<size_t>(n) > p.size()) throw std::runtime_error("TAK-X truncated value map");
            uint64_t v = 0;
            for (int i = 0; i < n; ++i) v |= static_cast<uint64_t>(p[q++]) << (8 * i);
            return v;
        };
        maps.assign(static_cast<size_t>(channels), Map{});
        for (Map &m : maps) {
            uint8_t const h = static_cast<uint8_t>(get(1));
            m.mode = h & 3u;
            m.w = h >> 2;
            if (h > 15) throw std::runtime_error("TAK-X invalid value map");
            if (m.mode == 0) continue;
            m.g = get(8);
            m.lo = static_cast<int32_t>(static_cast<uint32_t>(get(4)));
            m.hi = static_cast<int32_t>(static_cast<uint32_t>(get(4)));
            if (m.g < (1ULL << 32) || m.g > (1ULL << 56) || m.lo > m.hi) throw std::runtime_error("TAK-X invalid value map");
        }
        return q;
    }
} // namespace takx::detail::valmap
