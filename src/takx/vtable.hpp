// SPDX-License-Identifier: MIT
// Experiment only: one table of the sample values that a stream uses. When audio was multiplied after it had been rounded, most values
// never occur; the frames then hold the number of a value in the table (0 = the first value that is not negative) instead of the value.
#pragma once
#include "lean_c.hpp"
#include "takx/det_math.hpp"
#include "takx/takx_rans_decode.hpp"
#include "takx/takx_rans_encode.hpp"
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <istream>
#include <memory>
#include <span>
#include <stdexcept>
#include <vector>

namespace takx::detail {
    constexpr uint8_t kChunkValueTable = 0x04u;
    constexpr uint8_t kFlagHasValueTable = 0x40u;

    struct ValueTable {
        int bytes = 2;              // of a sample
        std::vector<int32_t> value; // ascending
        int64_t zero = 0;           // number of negative values
        std::vector<uint64_t> bits;
        std::vector<uint32_t> before;

        int32_t get(const uint8_t *p) const noexcept {
            if (bytes == 2) return static_cast<int16_t>(static_cast<uint16_t>(p[0] | (p[1] << 8)));
            return static_cast<int32_t>((static_cast<uint32_t>(p[0]) << 8) | (static_cast<uint32_t>(p[1]) << 16) |
                                        (static_cast<uint32_t>(p[2]) << 24)) >> 8;
        }
        void put(uint8_t *p, int32_t v) const noexcept {
            for (int i = 0; i < bytes; ++i) p[i] = static_cast<uint8_t>(static_cast<uint32_t>(v) >> (8 * i));
        }
        uint32_t origin() const noexcept { return 1u << (8 * bytes - 1); }

        // value -> number
        std::vector<uint8_t> number(const std::vector<uint8_t> &raw) const {
            std::vector<uint8_t> o(raw.size());
            size_t const b = static_cast<size_t>(bytes);
            for (size_t i = 0; i + b <= raw.size(); i += b) {
                uint32_t const u = static_cast<uint32_t>(get(raw.data() + i)) + origin();
                uint64_t const w = bits[u >> 6] & ((uint64_t{1} << (u & 63u)) - 1u);
                put(o.data() + i, static_cast<int32_t>(static_cast<int64_t>(before[u >> 6] + static_cast<uint32_t>(std::popcount(w))) - zero));
            }
            return o;
        }
        // number -> value
        void restore(std::vector<uint8_t> &pcm) const {
            size_t const b = static_cast<size_t>(bytes);
            for (size_t i = 0; i + b <= pcm.size(); i += b) {
                int64_t const k = static_cast<int64_t>(get(pcm.data() + i)) + zero;
                if (k < 0 || k >= static_cast<int64_t>(value.size())) throw std::runtime_error("TAK-X: value outside the value table");
                put(pcm.data() + i, value[static_cast<size_t>(k)]);
            }
        }

        std::vector<uint8_t> serialize() const {
            std::vector<uint8_t> o{1};
            rans::push_u32_le(o, static_cast<uint32_t>(value.front()));
            rans::push_u32_le(o, static_cast<uint32_t>(value.size()));
            std::vector<int64_t> d(value.size() - 1);
            for (size_t i = 1; i < value.size(); ++i) d[i - 1] = static_cast<int64_t>(value[i]) - value[i - 1] - 1;
            for (size_t s = 0; s < d.size(); s += 65536) {
                int const n = static_cast<int>(std::min<size_t>(65536, d.size() - s));
                std::vector<uint8_t> const e = rans::encode_residuals(d.data() + s, n, 2);
                rans::push_u32_le(o, static_cast<uint32_t>(e.size()));
                o.insert(o.end(), e.begin(), e.end());
            }
            return o;
        }
        static std::shared_ptr<ValueTable> parse(std::span<const uint8_t> p, int bytes) {
            auto bad = []() { return std::runtime_error("TAK-X: invalid value table"); };
            size_t q = 1;
            auto u32 = [&]() {
                if (p.size() - q < 4) throw bad();
                uint32_t v = 0;
                for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(p[q++]) << (8 * i);
                return v;
            };
            if (p.size() < 9 || p[0] != 1 || bytes < 2 || bytes > 3) throw bad();
            auto t = std::make_shared<ValueTable>();
            t->bytes = bytes;
            int64_t const lo = -(int64_t{1} << (8 * bytes - 1)), hi = -lo - 1;
            int64_t v = static_cast<int32_t>(u32());
            uint32_t const n = u32();
            if (n == 0 || n > (1u << (8 * bytes)) || v < lo || v > hi) throw bad();
            t->value.reserve(n);
            t->value.push_back(static_cast<int32_t>(v));
            std::vector<int64_t> d;
            for (size_t left = n - 1; left > 0;) {
                size_t const m = std::min<size_t>(65536, left);
                uint32_t const len = u32();
                if (len > p.size() - q) throw bad();
                d.resize(m);
                (void)rans::decode_residuals(p.subspan(q, len), d.data(), static_cast<int>(m));
                q += len;
                left -= m;
                for (int64_t const g : d) {
                    if (g < 0 || g > hi - v - 1) throw bad();
                    v += g + 1;
                    t->value.push_back(static_cast<int32_t>(v));
                }
            }
            if (q != p.size()) throw bad();
            t->zero = std::lower_bound(t->value.begin(), t->value.end(), 0) - t->value.begin();
            return t;
        }

        // Reads the samples from the present position of a file. Null when a table would not pay. Most files are decided after the first
        // two million samples, because every value near zero has occurred.
        static std::shared_ptr<ValueTable> find(std::istream &in, uint64_t data_bytes, int bytes, std::vector<uint8_t> &payload) {
            auto t = std::make_shared<ValueTable>();
            t->bytes = bytes;
            size_t const b = static_cast<size_t>(bytes), words = size_t{1} << (8 * bytes - 6);
            t->bits.assign(words, 0);
            std::vector<uint8_t> buf(b << 20);
            std::vector<int32_t> pick;
            uint64_t seen = 0;
            uint32_t low = 0; // low bits that are zero in every value are stored without cost by each frame: they are no reason for a table
            uint32_t const org = t->origin();
            auto share = [&]() -> double { // used values near zero as a share of what ordinary audio of this length would use
                std::vector<int32_t> s = pick;
                if (s.size() < 256) return 1.0;
                std::nth_element(s.begin(), s.begin() + static_cast<std::ptrdiff_t>(s.size() / 2), s.end());
                int const tz = low == 0 ? 0 : std::countr_zero(low);
                int64_t const st = int64_t{1} << tz, q = std::max<int64_t>(4 * st, (s[s.size() / 2] >> tz) << tz);
                uint64_t used = 0, inside = 0;
                for (int64_t v = -q; v <= q; v += st) {
                    int64_t const u = v + org;
                    if (u >= 0 && u < 2 * static_cast<int64_t>(org)) used += (t->bits[static_cast<size_t>(u >> 6)] >> (u & 63)) & 1u;
                }
                for (int32_t const v : pick) inside += v <= q ? 1u : 0u;
                double const cells = static_cast<double>(2 * (q >> tz) + 1);
                double const per = static_cast<double>(inside) / static_cast<double>(pick.size()) * static_cast<double>(seen) / cells;
                return static_cast<double>(used) / cells / (1.0 - takx::det::det_exp(-0.6 * per));
            };
            while (data_bytes >= b) {
                size_t const want = static_cast<size_t>(std::min<uint64_t>(buf.size(), data_bytes - data_bytes % b));
                in.read(reinterpret_cast<char *>(buf.data()), static_cast<std::streamsize>(want));
                size_t const got = static_cast<size_t>(in.gcount()) / b * b;
                for (size_t i = 0; i < got; i += b) {
                    uint32_t const u = static_cast<uint32_t>(t->get(buf.data() + i)) + org;
                    low |= u;
                    t->bits[u >> 6] |= uint64_t{1} << (u & 63u);
                }
                for (size_t i = 0; i < got; i += b * 509) pick.push_back(std::abs(t->get(buf.data() + i)));
                seen += got / b;
                data_bytes -= got;
                if (got < want) break;
                if ((seen >> 20) % 2 == 0 && share() > 0.92) return nullptr;
            }
            double const sh = share();
            if (sh > 0.92 || seen < 4096) return nullptr;
            t->before.resize(words);
            uint32_t n = 0;
            for (size_t w = 0; w < words; ++w) {
                t->before[w] = n;
                n += static_cast<uint32_t>(std::popcount(t->bits[w]));
            }
            double const gain = static_cast<double>(seen) * takx::det::det_log2(1.0 / sh) * (0.7 / 8.0); // bytes
            if (static_cast<double>(n) * 0.1 > gain) return nullptr;
            t->value.reserve(n);
            for (size_t w = 0; w < words; ++w)
                for (uint64_t x = t->bits[w]; x != 0; x &= x - 1)
                    t->value.push_back(static_cast<int32_t>(static_cast<int64_t>((w << 6) + static_cast<size_t>(std::countr_zero(x))) - static_cast<int64_t>(org)));
            t->zero = std::lower_bound(t->value.begin(), t->value.end(), 0) - t->value.begin();
            payload = t->serialize();
            if (static_cast<double>(payload.size()) > gain) return nullptr;
            return t;
        }

        // Codes 32 frames, spread over the stream, with and without the table: gaps near zero alone do not prove that a table pays.
        bool pays(std::istream &in, std::streamoff start, uint64_t data_bytes, size_t payload) const {
            constexpr int N = 16384, K = 32;
            uint64_t const block = static_cast<uint64_t>(bytes) * 2u, frames = data_bytes / block;
            if (frames < static_cast<uint64_t>(N)) return true;
            auto code = [this](std::vector<uint8_t> x) {
                size_t const w = static_cast<size_t>(bytes);
                uint32_t low = 0; // unused low bits cost nothing in a frame, but the short path leaves such frames to the released one
                for (size_t i = 0; i < x.size(); i += w) low |= static_cast<uint32_t>(get(x.data() + i));
                int const tz = low == 0 ? 0 : std::countr_zero(low);
                if (tz > 0)
                    for (size_t i = 0; i < x.size(); i += w) put(x.data() + i, get(x.data() + i) >> tz);
                return lean_c::encode_stereo(x.data(), N, bytes == 3).size();
            };
            std::vector<uint8_t> raw(static_cast<size_t>(block) * N);
            double without = 0.0, with = 0.0;
            int bad = 0;
            for (int j = 0; j < K; ++j) {
                uint64_t const at = (frames - N) * static_cast<uint64_t>(j) / (K - 1);
                in.clear();
                in.seekg(start + static_cast<std::streamoff>(at * block), std::ios::beg);
                in.read(reinterpret_cast<char *>(raw.data()), static_cast<std::streamsize>(raw.size()));
                if (static_cast<size_t>(in.gcount()) != raw.size()) break;
                size_t const a = code(raw), b = code(number(raw));
                if (a == 0 || b == 0) {
                    ++bad;
                    continue;
                }
                without += static_cast<double>(a);
                with += static_cast<double>(b);
            }
            if (RX(VTABV, 0) != 0) std::fprintf(stderr, "sample frames: %.0f bytes without, %.0f with the table, %d not compared, table %zu bytes\n", without, with, bad, payload);
            double const scale = static_cast<double>(frames) / (static_cast<double>(N) * K);
            return with * std::max(1.0, scale) + static_cast<double>(payload) < 0.997 * without * std::max(1.0, scale);
        }
    };
} // namespace takx::detail
