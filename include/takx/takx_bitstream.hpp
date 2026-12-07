// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#ifndef TAKX_BITSTREAM_HPP
#define TAKX_BITSTREAM_HPP

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <numeric>
#include <span>
#include <stdexcept>
#include <vector>

namespace takx {
    namespace rans {

        constexpr uint32_t kProbBits = 11u;
        constexpr uint32_t kProbScale = 1u << kProbBits; // 2048 for Empirical Rans1Ctx
        constexpr uint32_t kParamProbBits = 12u;
        constexpr uint32_t kParamProbScale = 1u << kParamProbBits; // 4096 for ParametricGgdRans
        constexpr uint32_t kFastProbBits = 11u;
        constexpr uint32_t kFastProbScale = 1u << kFastProbBits; // 2048 for FastRans16 (8 KiB/scale L1-resident)
        constexpr uint32_t kRansL = 1u << 23;
        constexpr uint32_t kRans16L = 1u << 16; // 16-bit single-instruction renorm for FastRans16
        constexpr int kNumSyms = 64;
        constexpr int kParamSyms = 45; // 0..31 exact, 32..43 half-octave (<2048), 44 = 64-bit escape
        constexpr int kFastSyms = 25;  // 0..15 exact, 16..23 half-octave (<256), 24 = 64-bit escape

        enum class ResidualMode : uint8_t {
            AllZero = 0,
            Constant = 1,
            GolombRice = 2,
            Rans1Ctx = 3,
            ParametricGgdRans = 4,
            FastRans16 = 5,
        };

        inline constexpr std::array<uint8_t, kNumSyms> kExtraBitsTable = []() {
            std::array<uint8_t, kNumSyms> t{};
            for (int s = 0; s < 32; ++s) t[static_cast<size_t>(s)] = 0u;
            for (int s = 32; s < 60; ++s) t[static_cast<size_t>(s)] = static_cast<uint8_t>(4 + ((s - 32) >> 1));
            t[60] = 24u;
            t[61] = 32u;
            t[62] = 40u;
            t[63] = 64u;
            return t;
        }();

        inline constexpr std::array<uint8_t, 48> kParamExtraBitsTable = []() {
            std::array<uint8_t, 48> t{};
            for (int s = 0; s < 32; ++s) t[static_cast<size_t>(s)] = 0u;
            for (int s = 32; s < 44; ++s) t[static_cast<size_t>(s)] = static_cast<uint8_t>(4 + ((s - 32) >> 1));
            return t;
        }();

        inline constexpr std::array<uint8_t, 32> kFastExtraBitsTable = []() {
            std::array<uint8_t, 32> t{};
            for (int s = 0; s < 16; ++s) t[static_cast<size_t>(s)] = 0u;
            for (int s = 16; s < 24; ++s) t[static_cast<size_t>(s)] = static_cast<uint8_t>(3 + ((s - 16) >> 1));
            return t;
        }();

        inline uint64_t zigzag_encode(int64_t r) noexcept {
            uint64_t const u = static_cast<uint64_t>(r);
            uint64_t const sign = static_cast<uint64_t>(r >> 63);
            return (u << 1) ^ sign;
        }

        inline int64_t zigzag_decode(uint64_t u) noexcept {
            return static_cast<int64_t>((u >> 1) ^ (0ULL - (u & 1ULL)));
        }

        inline void encode_token(uint64_t u, uint8_t &sym_out, uint8_t &nbits_out, uint64_t &extra_out) noexcept {
            if (u < 32ULL) {
                sym_out = static_cast<uint8_t>(u);
                nbits_out = 0u;
                extra_out = 0ULL;
                return;
            }
            if (u < (1ULL << 19)) {
                int const msb = 63 - static_cast<int>(std::countl_zero(u));
                uint64_t const sub = (u >> (msb - 1)) & 1ULL;
                sym_out = static_cast<uint8_t>(32 + 2 * (msb - 5) + static_cast<int>(sub));
                nbits_out = static_cast<uint8_t>(msb - 1);
                extra_out = u & ((1ULL << nbits_out) - 1ULL);
                return;
            }
            if (u < (1ULL << 24)) {
                sym_out = 60u;
                nbits_out = 24u;
                extra_out = u;
            } else if (u < (1ULL << 32)) {
                sym_out = 61u;
                nbits_out = 32u;
                extra_out = u;
            } else if (u < (1ULL << 40)) {
                sym_out = 62u;
                nbits_out = 40u;
                extra_out = u;
            } else {
                sym_out = 63u;
                nbits_out = 64u;
                extra_out = u;
            }
        }

        inline uint8_t token_extra_bits(uint8_t sym) noexcept {
            return kExtraBitsTable[sym & 63u];
        }

        inline uint64_t decode_token(uint8_t sym, uint64_t extra) noexcept {
            if (sym < 32u) return sym;
            if (sym < 60u) {
                uint32_t const idx = static_cast<uint32_t>(sym - 32u);
                return ((2ULL | (idx & 1u)) << (4u + (idx >> 1))) | extra;
            }
            return extra;
        }

        // Parametric GGD quotient tokenizer (0..31 exact, 32..43 half-octave < 2048, 44 = full 64-bit escape).
        inline void encode_ptoken(uint64_t q, uint8_t &sym_out, uint8_t &nbits_out, uint64_t &extra_out) noexcept {
            if (q < 32ULL) {
                sym_out = static_cast<uint8_t>(q);
                nbits_out = 0u;
                extra_out = 0ULL;
                return;
            }
            if (q < 2048ULL) {
                int const msb = 63 - static_cast<int>(std::countl_zero(q)); // 5..10
                uint64_t const sub = (q >> (msb - 1)) & 1ULL;
                sym_out = static_cast<uint8_t>(32 + 2 * (msb - 5) + static_cast<int>(sub)); // 32..43
                nbits_out = static_cast<uint8_t>(msb - 1);                                  // 4..9
                extra_out = q & ((1ULL << nbits_out) - 1ULL);
                return;
            }
            sym_out = 44u;
            nbits_out = 0u;
            extra_out = q;
        }

        // FastRans16 magnitude quotient tokenizer (0..15 exact, 16..23 half-octave < 256, 24 = 64-bit escape).
        inline void encode_ftoken(uint64_t q, uint8_t &sym_out, uint8_t &nbits_out, uint64_t &extra_out) noexcept {
            if (q < 16ULL) {
                sym_out = static_cast<uint8_t>(q);
                nbits_out = 0u;
                extra_out = 0ULL;
                return;
            }
            if (q < 256ULL) {
                int const msb = 63 - static_cast<int>(std::countl_zero(q)); // 4..7
                uint64_t const sub = (q >> (msb - 1)) & 1ULL;
                sym_out = static_cast<uint8_t>(16 + 2 * (msb - 4) + static_cast<int>(sub)); // 16..23
                nbits_out = static_cast<uint8_t>(msb - 1);                                  // 3..6
                extra_out = q & ((1ULL << nbits_out) - 1ULL);
                return;
            }
            sym_out = 24u;
            nbits_out = 0u;
            extra_out = q;
        }

        inline uint64_t abs_i64_u64(int64_t v) noexcept {
            return (v < 0) ? (0ULL - static_cast<uint64_t>(v)) : static_cast<uint64_t>(v);
        }

        inline uint16_t read_u16_le(const uint8_t *p) noexcept {
            return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
        }

        inline void push_u16_le(std::vector<uint8_t> &out, uint16_t v) {
            out.push_back(static_cast<uint8_t>(v & 0xFFu));
            out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        }

        inline void push_u24_le(std::vector<uint8_t> &out, uint32_t v) {
            out.push_back(static_cast<uint8_t>(v & 0xFFu));
            out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
            out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
        }

        inline void push_u32_le(std::vector<uint8_t> &out, uint32_t v) {
            out.push_back(static_cast<uint8_t>(v & 0xFFu));
            out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
            out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
            out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
        }

        inline void push_u64_le(std::vector<uint8_t> &out, uint64_t v) {
            for (int i = 0; i < 8; ++i) {
                out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
            }
        }

        inline uint32_t read_u24_le(const uint8_t *p) noexcept {
            return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                   (static_cast<uint32_t>(p[2]) << 16);
        }

        inline uint32_t read_u32_le(const uint8_t *p) noexcept {
            return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                   (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
        }

        inline uint64_t read_u64_le(const uint8_t *p) noexcept {
            uint64_t raw = 0;
            std::memcpy(&raw, p, sizeof(raw));
            if constexpr (std::endian::native == std::endian::big) {
                raw = ((raw & 0x00000000000000FFULL) << 56) | ((raw & 0x000000000000FF00ULL) << 40) |
                      ((raw & 0x0000000000FF0000ULL) << 24) | ((raw & 0x00000000FF000000ULL) << 8) |
                      ((raw & 0x000000FF00000000ULL) >> 8) | ((raw & 0x0000FF0000000000ULL) >> 24) |
                      ((raw & 0x00FF000000000000ULL) >> 40) | ((raw & 0xFF00000000000000ULL) >> 56);
            }
            return raw;
        }

        class FastBitWriter {
          public:
            void reserve_bytes(size_t n) { data_.reserve(n); }

            void write_bits(uint64_t val, int nbits) {
                if (nbits <= 0) return;
                if (nbits > 32) {
                    write_bits(val & 0xFFFFFFFFULL, 32);
                    write_bits(val >> 32, nbits - 32);
                    return;
                }
                uint64_t const mask = (nbits == 32) ? 0xFFFFFFFFULL : ((1ULL << nbits) - 1ULL);
                buf_ |= (val & mask) << count_;
                count_ += nbits;
                if (count_ >= 32) {
                    push_u32_le(data_, static_cast<uint32_t>(buf_ & 0xFFFFFFFFULL));
                    buf_ >>= 32;
                    count_ -= 32;
                }
            }

            void flush() {
                while (count_ > 0) {
                    data_.push_back(static_cast<uint8_t>(buf_ & 0xFFu));
                    buf_ >>= 8;
                    count_ -= 8;
                }
                buf_ = 0;
            }

            [[nodiscard]] const std::vector<uint8_t> &data() const noexcept { return data_; }

          private:
            std::vector<uint8_t> data_;
            uint64_t buf_ = 0;
            int count_ = 0;
        };

        class FastBitReader {
          public:
            explicit FastBitReader(std::span<const uint8_t> data) noexcept : ptr_(data.data()), size_(data.size()) {}

            uint64_t read_bits(int nbits) {
                if (nbits <= 0) return 0ULL;
                if (nbits > 32) [[unlikely]] {
                    uint64_t const lo = read_bits(32);
                    uint64_t const hi = read_bits(nbits - 32);
                    return lo | (hi << 32);
                }
                if (avail_ < nbits) {
                    refill();
                    if (avail_ < nbits) [[unlikely]] {
                        throw std::runtime_error("TAK-X bitstream truncated");
                    }
                }
                uint64_t const mask = (nbits == 32) ? 0xFFFFFFFFULL : ((1ULL << nbits) - 1ULL);
                uint64_t const out = buf_ & mask;
                buf_ >>= nbits;
                avail_ -= nbits;
                bits_read_ += static_cast<size_t>(nbits);
                return out;
            }

            uint32_t read_unary_zeros(uint32_t max_zeros) {
                uint32_t q = 0;
                while (q <= max_zeros) {
                    if (avail_ == 0) {
                        refill();
                        if (avail_ == 0) throw std::runtime_error("TAK-X Rice stream truncated");
                    }
                    if ((buf_ & 1ULL) != 0ULL) {
                        buf_ >>= 1;
                        avail_ -= 1;
                        bits_read_ += 1u;
                        return q;
                    }
                    int const tz = std::min(avail_, static_cast<int>(std::countr_zero(buf_)));
                    if (q + static_cast<uint32_t>(tz) > max_zeros) {
                        throw std::runtime_error("TAK-X Rice quotient overflow");
                    }
                    q += static_cast<uint32_t>(tz);
                    buf_ >>= tz;
                    avail_ -= tz;
                    bits_read_ += static_cast<size_t>(tz);
                }
                throw std::runtime_error("TAK-X Rice quotient exceeded limit");
            }

            [[nodiscard]] size_t bytes_consumed() const noexcept { return (bits_read_ + 7u) / 8u; }

          private:
            void refill() noexcept {
                if (size_ - pos_ >= 8u) {
                    uint64_t const next = read_u64_le(ptr_ + pos_);
                    int const bytes = (63 - avail_) >> 3;
                    int const bbits = bytes << 3;
                    buf_ |= (next & ((1ULL << bbits) - 1ULL)) << avail_;
                    pos_ += static_cast<size_t>(bytes);
                    avail_ += bbits;
                } else {
                    while (avail_ <= 55 && pos_ < size_) {
                        buf_ |= static_cast<uint64_t>(ptr_[pos_++]) << avail_;
                        avail_ += 8;
                    }
                }
            }

            const uint8_t *ptr_ = nullptr;
            size_t size_ = 0;
            size_t pos_ = 0;
            uint64_t buf_ = 0;
            int avail_ = 0;
            size_t bits_read_ = 0;
        };

        // =========================================================================
        // Empirical 1-Context rANS Helpers (Mode 3)
        // =========================================================================
        inline void normalize_freqs(const std::array<uint32_t, kNumSyms> &counts, std::array<uint16_t, kNumSyms> &freqs,
                                    std::array<uint16_t, kNumSyms> &cdf) {
            freqs.fill(0);
            cdf.fill(0);
            uint64_t total = 0;
            int active = 0;
            for (int s = 0; s < kNumSyms; ++s) {
                if (counts[static_cast<size_t>(s)] > 0) {
                    total += counts[static_cast<size_t>(s)];
                    active++;
                }
            }
            if (total == 0 || active == 0) {
                freqs[0] = static_cast<uint16_t>(kProbScale);
                cdf[0] = 0;
                return;
            }
            if (active == 1) {
                for (int s = 0; s < kNumSyms; ++s) {
                    if (counts[static_cast<size_t>(s)] > 0) {
                        freqs[static_cast<size_t>(s)] = static_cast<uint16_t>(kProbScale);
                        break;
                    }
                }
                uint16_t cum = 0;
                for (int s = 0; s < kNumSyms; ++s) {
                    cdf[static_cast<size_t>(s)] = cum;
                    cum = static_cast<uint16_t>(cum + freqs[static_cast<size_t>(s)]);
                }
                return;
            }

            uint32_t sum_f = 0;
            for (int s = 0; s < kNumSyms; ++s) {
                uint32_t const c = counts[static_cast<size_t>(s)];
                if (c == 0) continue;
                double const e = static_cast<double>(c) * static_cast<double>(kProbScale) / static_cast<double>(total);
                // NOLINTNEXTLINE(bugprone-incorrect-roundings) -- frozen v2 Mode 3 rounding
                uint32_t const f = std::max<uint32_t>(1u, static_cast<uint32_t>(e + 0.5));
                freqs[static_cast<size_t>(s)] = static_cast<uint16_t>(f);
                sum_f += f;
            }

            while (sum_f > kProbScale) {
                int best_s = -1;
                double best_loss = 1e30;
                for (int s = 0; s < kNumSyms; ++s) {
                    uint16_t const f = freqs[static_cast<size_t>(s)];
                    if (f <= 1u) continue;
                    double const loss = static_cast<double>(counts[static_cast<size_t>(s)]) /
                                        static_cast<double>(static_cast<uint32_t>(f) * (f - 1u));
                    if (loss < best_loss) {
                        best_loss = loss;
                        best_s = s;
                    }
                }
                if (best_s < 0) break;
                freqs[static_cast<size_t>(best_s)]--;
                sum_f--;
            }
            while (sum_f < kProbScale) {
                int best_s = -1;
                double best_gain = -1.0;
                for (int s = 0; s < kNumSyms; ++s) {
                    uint16_t const f = freqs[static_cast<size_t>(s)];
                    if (f == 0u) continue;
                    double const gain = static_cast<double>(counts[static_cast<size_t>(s)]) /
                                        static_cast<double>(static_cast<uint32_t>(f) * (f + 1u));
                    if (gain > best_gain) {
                        best_gain = gain;
                        best_s = s;
                    }
                }
                if (best_s < 0) break;
                freqs[static_cast<size_t>(best_s)]++;
                sum_f++;
            }

            uint16_t cum = 0;
            for (int s = 0; s < kNumSyms; ++s) {
                cdf[static_cast<size_t>(s)] = cum;
                cum = static_cast<uint16_t>(cum + freqs[static_cast<size_t>(s)]);
            }
        }

        inline void write_freq_table(std::vector<uint8_t> &out, const std::array<uint16_t, kNumSyms> &freqs) {
            int max_s = 0;
            int active_cnt = 0;
            int last_s = 0;
            for (int s = 0; s < kNumSyms; ++s) {
                if (freqs[static_cast<size_t>(s)] > 0) {
                    max_s = s;
                    last_s = s;
                    active_cnt++;
                }
            }
            if (active_cnt <= 1) {
                out.push_back(static_cast<uint8_t>(0x80u | static_cast<uint8_t>(last_s & 0x3Fu)));
                return;
            }
            out.push_back(static_cast<uint8_t>(max_s));
            int const mask_bytes = (max_s + 8) / 8;
            size_t const mask_off = out.size();
            out.resize(mask_off + static_cast<size_t>(mask_bytes), 0);
            for (int s = 0; s <= max_s; ++s) {
                if (freqs[static_cast<size_t>(s)] > 0) {
                    out[mask_off + static_cast<size_t>(s >> 3)] |= static_cast<uint8_t>(1u << (s & 7));
                }
            }
            for (int s = 0; s <= max_s; ++s) {
                uint16_t const f = freqs[static_cast<size_t>(s)];
                if (f == 0) continue;
                uint16_t const v = static_cast<uint16_t>(f - 1u);
                if (v < 128u) {
                    out.push_back(static_cast<uint8_t>(v));
                } else {
                    out.push_back(static_cast<uint8_t>(0x80u | (v & 0x7Fu)));
                    out.push_back(static_cast<uint8_t>(v >> 7));
                }
            }
        }

        struct DecodeLut2048 {
            std::array<uint32_t, kProbScale> slots{};
        };

        inline size_t read_freq_table(std::span<const uint8_t> data, size_t off, DecodeLut2048 &lut) {
            if (off >= data.size()) throw std::runtime_error("TAK-X truncated rANS table");
            uint8_t const hdr = data[off++];
            if ((hdr & 0x80u) != 0u) {
                uint8_t const s = hdr & 0x7Fu;
                if (s >= kNumSyms) throw std::runtime_error("TAK-X invalid single-sym rANS table");
                for (uint32_t j = 0; j < kProbScale; ++j) {
                    lut.slots[j] = static_cast<uint32_t>(s) | ((kProbScale - 1u) << 8) | (j << 19);
                }
                return off;
            }
            int const max_s = static_cast<int>(hdr);
            if (max_s >= kNumSyms) throw std::runtime_error("TAK-X invalid rANS max_sym");
            int const mask_bytes = (max_s + 8) / 8;
            if (static_cast<size_t>(mask_bytes) > data.size() - off) {
                throw std::runtime_error("TAK-X truncated rANS bitmask");
            }
            const uint8_t *mask = data.data() + off;
            off += static_cast<size_t>(mask_bytes);

            uint32_t cum = 0;
            for (int s = 0; s <= max_s; ++s) {
                if ((mask[s >> 3] & (1u << (s & 7))) == 0u) continue;
                if (off >= data.size()) throw std::runtime_error("TAK-X truncated rANS freq");
                uint8_t const b0 = data[off++];
                uint32_t v = b0;
                if ((b0 & 0x80u) != 0u) {
                    if (off >= data.size()) throw std::runtime_error("TAK-X truncated rANS freq hi");
                    v = static_cast<uint32_t>(b0 & 0x7Fu) | (static_cast<uint32_t>(data[off++]) << 7);
                }
                uint32_t const f = v + 1u;
                if (cum + f > kProbScale) throw std::runtime_error("TAK-X rANS freq sum overflow");
                uint32_t const base_slot = static_cast<uint32_t>(s) | ((f - 1u) << 8);
                for (uint32_t j = 0; j < f; ++j) lut.slots[cum + j] = base_slot | (j << 19);
                cum += f;
            }
            if (cum != kProbScale) throw std::runtime_error("TAK-X rANS freq sum != 2048");
            return off;
        }

    } // namespace rans
} // namespace takx

#endif // TAKX_BITSTREAM_HPP
