// SPDX-License-Identifier: MIT
// Experiment only: audio that was multiplied by a gain after it had been rounded to integers uses only every g-th value.
// Each channel of a frame may carry a step: value = clamp(sign(k) * floor(|k| * g + c), lo, hi), c = 1/2 or 0 (mode 2: floor for
// negative values too). The frame then holds k. Integer arithmetic: g is a 32.32 fixed-point number.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <stdexcept>
#include <vector>

namespace takx::detail::valmap {
    __extension__ typedef __int128 i128;
    struct Map {
        uint8_t mode = 0; // 0 none, 1 nearest, 2 floor, 3 towards zero
        uint64_t g = 0;
        int32_t lo = 0, hi = 0;
    };
    inline int64_t apply(const Map &m, int64_t k) noexcept {
        int64_t v = 0;
        int64_t const g = static_cast<int64_t>(m.g);
        if (m.mode == 2) {
            v = static_cast<int64_t>((static_cast<i128>(k) * g) >> 32);
        } else {
            int64_t const c = (m.mode == 1) ? (1LL << 31) : 0;
            int64_t const a = static_cast<int64_t>((static_cast<i128>(k < 0 ? -k : k) * g + c) >> 32);
            v = k < 0 ? -a : a;
        }
        return std::clamp<int64_t>(v, m.lo, m.hi);
    }
    struct Iv {
        double a, b;
    };
    // Every g for which each magnitude in u (ascending, > 0) is reached. off = lower end of [v - x, v - x + 1).
    inline std::vector<Iv> steps(const std::vector<int64_t> &u, double x, double gmin, double gmax) {
        std::vector<Iv> s{{gmin, gmax}}, t;
        for (int64_t const v : u) {
            t.clear();
            double const l = static_cast<double>(v) - x, h = l + 1.0;
            for (Iv const &i : s) {
                int64_t const k0 = std::max<int64_t>(1, static_cast<int64_t>(std::floor(l / i.b)));
                int64_t const k1 = static_cast<int64_t>(std::ceil(h / i.a));
                for (int64_t k = k0; k <= k1; ++k) {
                    double const kd = static_cast<double>(k);
                    double const a = std::max(i.a, l / kd), b = std::min(i.b, h / kd);
                    if (a < b) t.push_back({a, b});
                    if (t.size() > 20000) return {{gmin, gmax}}; // too many: undecided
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

    struct Hint {
        Map m[32];
    };

    // Finds the step of one channel. prev: the step of the frame before, tried first.
    inline Map find(const std::vector<int64_t> &x, Map prev, std::vector<int64_t> &k) {
        Map none;
        int64_t lo = 0, hi = 0;
        uint8_t seen[65]{};
        for (int64_t const v : x) {
            lo = std::min(lo, v);
            hi = std::max(hi, v);
            int64_t const a = v < 0 ? -v : v;
            if (a <= 64) seen[a] = 1;
        }
        if (hi - lo < 8 || hi > 8388607 || lo < -8388608) return none;
        int have = 0;
        for (int i = 1; i <= 64; ++i) have += seen[i];
        if (have == 64) return none; // no step above 1.016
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
        double const gmin = 1.02;
        double gmax = 0.0;
        // A few hundred values are enough to exclude a step in ordinary audio.
        if (x.size() >= 4096) {
            collect(x.size() / 512);
            if (both.empty()) return none;
            gmax = static_cast<double>(both[0]) * 2.0 + 2.0;
            if (steps(both, 0.5, gmin, gmax).empty() && steps(both, 0.0, gmin, gmax).empty() &&
                (steps(pos, 0.0, gmin, gmax).empty() || steps(neg, 1.0, gmin, gmax).empty()))
                return none;
        }
        collect(1);
        if (pos.size() + neg.size() < 24) return none;
        gmax = static_cast<double>(both[0]) * 2.0 + 2.0;
        auto fin = [&](uint8_t mode, const std::vector<Iv> &s) -> bool {
            for (size_t q = s.size(); q-- > 0;) { // the largest steps come last or first: take each, longest step wins below
                Map m;
                m.mode = mode;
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
        (void)fin(2, by_step(std::move(both_iv)));
        return none;
    }

    inline void put64(std::vector<uint8_t> &o, uint64_t v, int n) {
        for (int i = 0; i < n; ++i) o.push_back(static_cast<uint8_t>(v >> (8 * i)));
    }

    // Prefix of a frame: 0x80, then for each channel the mode and, if there is one, step and limits. Empty: nothing found.
    inline std::vector<uint8_t> analyse(std::vector<std::vector<int64_t>> &planar, Hint &hint) {
        std::vector<uint8_t> out;
        std::vector<Map> maps;
        std::vector<std::vector<int64_t>> ks(planar.size());
        bool any = false;
        for (size_t c = 0; c < planar.size(); ++c) {
            Map m = find(planar[c], hint.m[c], ks[c]);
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
            out.push_back(maps[c].mode);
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
            m.mode = static_cast<uint8_t>(get(1));
            if (m.mode > 3) throw std::runtime_error("TAK-X invalid value map");
            if (m.mode == 0) continue;
            m.g = get(8);
            m.lo = static_cast<int32_t>(static_cast<uint32_t>(get(4)));
            m.hi = static_cast<int32_t>(static_cast<uint32_t>(get(4)));
            if (m.g < (1ULL << 32) || m.g > (1ULL << 56) || m.lo > m.hi) throw std::runtime_error("TAK-X invalid value map");
        }
        return q;
    }
} // namespace takx::detail::valmap
