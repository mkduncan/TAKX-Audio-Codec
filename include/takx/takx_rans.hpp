// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#ifndef TAKX_RANS_HPP
#define TAKX_RANS_HPP

#include "takx/takx_rans_tables.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <numeric>
#include <span>
#include <stdexcept>
#include <vector>

namespace takx {

    /**
     * @brief Scale-Mixture-of-Gaussians Parametric & Empirical 4-Way rANS Engine.
     *
     * Modes:
     * - Mode 0 (AllZero): 1 byte for exact-zero channels/blocks.
     * - Mode 1 (Constant): 9 bytes for constant-value blocks.
     * - Mode 2 (GolombRice): Exact optimal Rice coding for short blocks (<= 256 samples).
     * - Mode 3 (Rans1Ctx): Empirical 64-symbol 4-way interleaved rANS (optimal on discrete/sparse
     *   non-GGD distributions such as IEEE-754 float exception layers).
     * - Mode 4 (ParametricGgdRans): Zero-table-overhead 116-mode quarter-octave Generalized-Gaussian
     *   (beta in {1.10, 1.55, 1.95, 2.25}) 4-way rANS (M = 4096) with Viterbi-DP segment scale
     *   trajectories AND optional sample-level causal neighbor / non-causal cross-channel parent
     *   envelope modulation. Precomputed once at startup -> zero per-frame LUT construction cost.
     */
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

        // =========================================================================
        // Precomputed Startup Bank for Mode 4 (ParametricGgdRans, M = 4096)
        // =========================================================================
        struct ParamGgdModel {
            std::array<uint16_t, kParamSyms> freqs{};
            std::array<uint16_t, kParamSyms> cdfs{};
            std::array<uint16_t, kParamSyms> cost_q6{};
            // Packed slot: bits [0..7] = sym, [8..19] = freq-1, [20..31] = bias (slot - cdf)
            std::array<uint32_t, kParamProbScale> dec_slots{};
        };

        // Precomputed exact normalized frequencies (sum = 4096) for 4 Generalized-Gaussian shapes
        // (beta in {1.10, 1.55, 1.95, 2.25}) x 16 quarter-octave scales -> zero startup pow/exp cost
        // and IEEE/libm-independent bit-exactness across every CPU/OS.
        inline constexpr uint16_t kParamGgdFreqs[4][16][45] = {
            {
                {3544, 245, 245, 11, 11, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {3208, 388, 388, 34, 34, 3, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {2828, 528, 528, 77, 77, 10, 10, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {2440, 641, 641, 137, 137, 27, 27, 5, 5, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {2030, 719, 719, 216, 216, 61, 61, 16, 16, 4, 4, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,   1,   1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {1648, 744, 744, 294, 294, 110, 110, 40, 40, 14, 14, 5, 5, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {1338, 722, 722, 350, 350, 163, 163, 74, 74, 33, 33, 14, 14, 6, 6, 3, 3, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1},
                {1074, 668, 668, 381, 381, 211, 211, 114, 114, 61, 61, 32, 32, 17, 17, 9, 9, 4, 4, 2, 2, 1, 1,
                 1,    1,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1},
                {864, 599, 599, 386, 386, 243, 243, 151, 151, 92, 92, 56, 56, 34, 34, 20, 20, 12, 12, 7, 7, 4, 4,
                 2,   2,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1, 1, 1},
                {693, 523, 523, 371, 371, 258, 258, 177, 177, 121, 121, 82, 82, 55, 55, 37, 37, 24, 24, 16, 16, 11, 11,
                 7,   7,   5,   5,   3,   3,   2,   2,   1,   6,   1,   1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1},
                {560, 451, 451, 344, 344, 258, 258, 192, 192, 142, 142, 104, 104, 76, 76,
                 55,  55,  40,  40,  29,  29,  21,  21,  15,  15,  11,  11,  7,   7,  5,
                 5,   4,   20,  1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1},
                {488, 406, 406, 321, 321, 252, 252, 195, 195, 151, 151, 115, 115, 88, 88,
                 67,  67,  51,  51,  38,  38,  29,  29,  22,  22,  16,  16,  12,  12, 9,
                 9,   7,   42,  4,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1},
                {433, 368, 368, 300, 300, 243, 243, 194, 194, 155, 155, 123, 123, 97, 97,
                 77,  77,  60,  60,  47,  47,  37,  37,  29,  29,  22,  22,  17,  17, 13,
                 13,  10,  70,  8,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1},
                {364, 322, 322, 272, 272, 227, 227, 189, 189, 156, 156, 129, 129, 106, 106,
                 87,  87,  71,  71,  58,  58,  47,  47,  38,  38,  31,  31,  25,  25,  20,
                 20,  16,  125, 21,  4,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {310, 280, 280, 243, 243, 209, 209, 179, 179, 153, 153, 130, 130, 111, 111,
                 94,  94,  79,  79,  67,  67,  56,  56,  47,  47,  40,  40,  33,  33,  28,
                 28,  23,  198, 45,  12,  1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {268, 242, 242, 215, 215, 190, 190, 167, 167, 147, 147, 128, 128, 112, 112,
                 97,  97,  85,  85,  73,  73,  64,  64,  55,  55,  48,  48,  41,  41,  35,
                 35,  31,  276, 83,  29,  2,   1,   1,   1,   1,   1,   1,   1,   1,   1},
            },
            {
                {3514, 269, 269, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {3128, 453, 453, 11, 11, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {2674, 650, 650, 41, 41, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {2214, 804, 804, 110, 110, 8, 8, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,   1,   1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {1758, 884, 884, 226, 226, 37, 37, 4, 4, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {1378, 871, 871, 344, 344, 100, 100, 23, 23, 4, 4, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,   1,   1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {1088, 800, 800, 420, 420, 179, 179, 64, 64, 20, 20, 5, 5, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {854, 700, 700, 449, 449, 249, 249, 122, 122, 54, 54, 22, 22, 8, 8, 3, 3, 1, 1, 1, 1, 1, 1,
                 1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1},
                {684, 597, 597, 437, 437, 289, 289, 175, 175, 99, 99, 52, 52, 26, 26, 12, 12, 5, 5, 2, 2, 1, 1,
                 1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1,  1,  1,  1,  1, 1, 1, 1, 1},
                {542, 500, 500, 402, 402, 300, 300, 211, 211, 141, 141, 90, 90, 55, 55, 32, 32, 18, 18, 10, 10, 5, 5,
                 3,   3,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1},
                {443, 417, 417, 356, 356, 289, 289, 224, 224, 168, 168, 121, 121, 85, 85,
                 58,  58,  38,  38,  25,  25,  16,  16,  10,  10,  6,   6,   3,   3,  2,
                 2,   1,   4,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1},
                {380, 367, 367, 324, 324, 274, 274, 224, 224, 177, 177, 137, 137, 103, 103,
                 76,  76,  54,  54,  38,  38,  27,  27,  18,  18,  12,  12,  8,   8,   5,
                 5,   3,   13,  1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {336, 328, 328, 295, 295, 257, 257, 218, 218, 180, 180, 145, 145, 115, 115,
                 89,  89,  68,  68,  51,  51,  38,  38,  27,  27,  20,  20,  14,  14,  10,
                 10,  7,   31,  1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {282, 281, 281, 260, 260, 233, 233, 205, 205, 177, 177, 150, 150, 125, 125,
                 103, 103, 83,  83,  67,  67,  53,  53,  41,  41,  32,  32,  24,  24,  18,
                 18,  14,  80,  5,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {242, 241, 241, 226, 226, 208, 208, 188, 188, 168, 168, 148, 148, 129, 129,
                 110, 110, 94,  94,  79,  79,  66,  66,  54,  54,  44,  44,  36,  36,  29,
                 29,  23,  162, 18,  1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {211, 205, 205, 196, 196, 184, 184, 170, 170, 156, 156, 141, 141, 126, 126,
                 112, 112, 99,  99,  87,  87,  75,  75,  65,  65,  56,  56,  47,  47,  40,
                 40,  34,  267, 49,  7,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
            },
            {
                {3508, 273, 273, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {3106, 473, 473, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {2598, 712, 712, 17, 17, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {2092, 904, 904, 78, 78, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {1618, 981, 981, 220, 220, 19, 19, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {1252, 933, 933, 375, 375, 85, 85, 11, 11, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,   1,   1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {980, 826, 826, 468, 468, 185, 185, 52, 52, 10, 10, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {766, 700, 700, 490, 490, 275, 275, 124, 124, 45, 45, 13, 13, 3, 3, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1},
                {608, 582, 582, 464, 464, 320, 320, 192, 192, 101, 101, 46, 46, 18, 18, 6, 6, 2, 2, 1, 1, 1, 1,
                 1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1},
                {488, 478, 478, 413, 413, 325, 325, 234, 234, 154, 154, 93, 93, 51, 51, 26, 26, 12, 12, 5, 5, 2, 2,
                 1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1,  1,  1,  1,  1, 1, 1},
                {392, 393, 393, 356, 356, 305, 305, 245, 245, 186, 186, 134, 134, 91, 91,
                 58,  58,  35,  35,  20,  20,  11,  11,  6,   6,   3,   3,   1,   1,  1,
                 1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1},
                {344, 343, 343, 319, 319, 283, 283, 240, 240, 195, 195, 152, 152, 113, 113,
                 81,  81,  55,  55,  36,  36,  23,  23,  14,  14,  8,   8,   4,   4,   2,
                 2,   1,   3,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {302, 302, 303, 287, 287, 262, 262, 230, 230, 196, 196, 161, 161, 128, 128,
                 98,  98,  73,  73,  52,  52,  36,  36,  25,  25,  16,  16,  10,  10,  6,
                 6,   4,   13,  1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {257, 258, 258, 249, 249, 233, 233, 212, 212, 188, 188, 163, 163, 138, 138,
                 114, 114, 92,  92,  72,  72,  56,  56,  42,  42,  31,  31,  22,  22,  15,
                 15,  10,  47,  1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {217, 218, 218, 214, 214, 204, 204, 191, 191, 175, 175, 158, 158, 140, 140,
                 122, 122, 104, 104, 88,  88,  72,  72,  59,  59,  47,  47,  37,  37,  28,
                 28,  22,  126, 6,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {189, 187, 187, 183, 183, 177, 177, 169, 169, 159, 159, 147, 147, 135, 135,
                 122, 122, 109, 109, 96,  96,  84,  84,  72,  72,  61,  61,  51,  51,  43,
                 43,  35,  245, 26,  1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
            },
            {
                {3508, 273, 273, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {3100, 477, 477, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {2572, 736, 736, 6, 6, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {2022, 962, 962, 55, 55, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {1542, 1035, 1035, 212, 212, 11, 11, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,    1,    1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {1184, 963, 963, 395, 395, 74, 74, 6, 6, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {924, 835, 835, 498, 498, 188, 188, 42, 42, 6, 6, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,   1,   1,   1,   1,   1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {726, 695, 695, 514, 514, 291, 291, 123, 123, 38, 38, 8, 8, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {574, 571, 571, 477, 477, 340, 340, 203, 203, 100, 100, 40, 40, 13, 13, 3, 3, 1, 1, 1, 1, 1, 1,
                 1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1},
                {462, 462, 462, 417, 417, 340, 340, 249, 249, 163, 163, 94, 94, 48, 48, 21, 21, 8, 8, 3, 3, 1, 1,
                 1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1,  1,  1, 1, 1, 1, 1},
                {376, 377, 377, 354, 354, 312, 312, 258, 258, 198, 198, 142, 142, 93, 93, 57, 57, 32, 32, 16, 16, 8, 8,
                 3,   3,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1,  1,  1,  1,  1},
                {326, 326, 326, 314, 314, 287, 287, 250, 250, 206, 206, 162, 162, 120, 120,
                 84,  84,  55,  55,  34,  34,  20,  20,  11,  11,  5,   5,   3,   3,   1,
                 1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {288, 288, 288, 281, 281, 263, 263, 237, 237, 205, 205, 171, 171, 136, 136,
                 104, 104, 76,  76,  52,  52,  35,  35,  22,  22,  13,  13,  7,   7,   4,
                 4,   2,   6,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {245, 245, 246, 242, 242, 231, 231, 215, 215, 195, 195, 171, 171, 146, 146,
                 121, 121, 98,  98,  76,  76,  57,  57,  41,  41,  29,  29,  20,  20,  13,
                 13,  8,   30,  1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {207, 208, 208, 207, 207, 201, 201, 191, 191, 178, 178, 163, 163, 147, 147,
                 129, 129, 111, 111, 93,  93,  77,  77,  61,  61,  48,  48,  37,  37,  27,
                 27,  20,  100, 2,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {179, 179, 179, 177, 177, 173, 173, 167, 167, 159, 159, 147, 147, 136, 136,
                 124, 124, 112, 112, 99,  99,  87,  87,  75,  75,  64,  64,  54,  54,  45,
                 45,  37,  237, 16,  1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
            },
        };

        inline const std::array<std::array<ParamGgdModel, 16>, 4> &get_param_ggd_bank() noexcept {
            // Construct directly in static storage (~1.06 MiB) to avoid blowing
            // Windows MSVC's 1 MiB default thread stack during lazy initialization.
            struct BankHolder {
                std::array<std::array<ParamGgdModel, 16>, 4> bank{};
                BankHolder() noexcept {
                    for (size_t sh = 0; sh < 4u; ++sh) {
                        for (size_t sc = 0; sc < 16u; ++sc) {
                            auto &pm = bank[sh][sc];
                            uint32_t cum = 0;
                            for (size_t s = 0; s < static_cast<size_t>(kParamSyms); ++s) {
                                uint16_t const f = kParamGgdFreqs[sh][sc][s];
                                pm.freqs[s] = f;
                                pm.cdfs[s] = static_cast<uint16_t>(cum);
                                double const bits = 12.0 - std::log2(static_cast<double>(f)) +
                                                    static_cast<double>(s < 44u ? kParamExtraBitsTable[s] : 20u);
                                pm.cost_q6[s] = static_cast<uint16_t>(std::llround(bits * 64.0));
                                uint32_t const base_slot =
                                    static_cast<uint32_t>(s) | ((static_cast<uint32_t>(f) - 1u) << 8);
                                for (uint32_t j = 0; j < f; ++j) {
                                    pm.dec_slots[cum + j] = base_slot | (j << 20);
                                }
                                cum += f;
                            }
                        }
                    }
                }
            };
            static const BankHolder kHolder;
            return kHolder.bank;
        }

        inline const std::array<std::array<uint32_t, kParamProbScale>, 16> &
        get_param_ggd_dec_slots(int shape) noexcept {
            using ShapeSlots = std::array<std::array<uint32_t, kParamProbScale>, 16>;
            struct SlotHolder {
                ShapeSlots slots{};
                explicit SlotHolder(size_t sh) noexcept {
                    for (size_t sc = 0; sc < 16u; ++sc) {
                        uint32_t cum = 0;
                        for (size_t s = 0; s < static_cast<size_t>(kParamSyms); ++s) {
                            uint16_t const f = kParamGgdFreqs[sh][sc][s];
                            uint32_t const base_slot =
                                static_cast<uint32_t>(s) | ((static_cast<uint32_t>(f) - 1u) << 8);
                            for (uint32_t j = 0; j < f; ++j) {
                                slots[sc][cum + j] = base_slot | (j << 20);
                            }
                            cum += f;
                        }
                    }
                }
            };
            switch (shape & 3) {
            case 0: {
                static const SlotHolder h(0);
                return h.slots;
            }
            case 1: {
                static const SlotHolder h(1);
                return h.slots;
            }
            case 2: {
                static const SlotHolder h(2);
                return h.slots;
            }
            default: {
                static const SlotHolder h(3);
                return h.slots;
            }
            }
        }

        inline void param_mode_to_kb_lut(int mode, int &kb, int &lut_idx) noexcept {
            if (mode < 16) {
                kb = 0;
                lut_idx = mode;
            } else {
                kb = (mode - 12) >> 2;
                lut_idx = 12 + ((mode - 12) & 3);
            }
        }

        // Expected zigzag magnitude in Q4 units (16 * mu) for mode 0..115 (used for cross-ch parent comparison).
        inline uint64_t param_mode_mu_q4(int mode) noexcept {
            static constexpr uint16_t kBaseMuQ4[16] = {3,  6,  9,  13,  18,  26,  34,  46,
                                                       59, 76, 96, 112, 128, 152, 181, 215};
            if (mode < 16) return kBaseMuQ4[mode];
            int const kb = (mode - 12) >> 2;
            int const li = 12 + ((mode - 12) & 3);
            return static_cast<uint64_t>(kBaseMuQ4[li]) << std::min(kb, 30);
        }

        inline uint64_t parent_env_q4_at(const int64_t *par, int len, int idx) noexcept {
            uint64_t const u0 = std::min<uint64_t>(zigzag_encode(par[idx > 0 ? (idx - 1) : 0]), 1ULL << 36);
            uint64_t const u1 = std::min<uint64_t>(zigzag_encode(par[idx]), 1ULL << 36);
            uint64_t const u2 =
                std::min<uint64_t>(zigzag_encode(par[(idx + 1 < len) ? (idx + 1) : (len - 1)]), 1ULL << 36);
            return (u0 + 2ULL * u1 + u2) << 2; // Q4
        }

        inline int modulate_param_mode(int base_m, uint8_t mod_mode, uint64_t prev_q, uint64_t scaled_par_q4) noexcept {
            int m = base_m;
            if (mod_mode == 1u) {
                if (prev_q >= 22ULL)
                    m = std::min(115, m + 1);
                else if (prev_q <= 2ULL && m >= 4)
                    m = std::max(0, m - 1);
            } else if (mod_mode == 2u) {
                uint64_t const ref_q4 = param_mode_mu_q4(base_m);
                if (scaled_par_q4 > (ref_q4 << 1))
                    m = std::min(115, m + 2);
                else if (scaled_par_q4 > ref_q4 + (ref_q4 >> 1))
                    m = std::min(115, m + 1);
                else if ((scaled_par_q4 << 1) < ref_q4 && m >= 4)
                    m = std::max(0, m - 1);
            }
            return m;
        }

        inline constexpr std::array<int, 4> kSegLengths = {32, 64, 128, 256};

        inline std::vector<uint8_t> encode_rice(const int64_t *res, int len) {
            uint64_t sum_u = 0;
            for (int i = 0; i < len; ++i) sum_u += zigzag_encode(res[i]);
            uint64_t const mean_u = sum_u / static_cast<uint64_t>(std::max(1, len));
            int est_k = (mean_u > 0) ? (63 - static_cast<int>(std::countl_zero(mean_u))) : 0;
            est_k = std::clamp(est_k, 0, 31);

            int best_k = est_k;
            uint64_t best_bits = UINT64_MAX;
            for (int k = std::max(0, est_k - 2); k <= std::min(31, est_k + 2); ++k) {
                uint64_t bits = 0;
                bool ok = true;
                for (int i = 0; i < len; ++i) {
                    uint64_t const q = zigzag_encode(res[i]) >> k;
                    if (q > 4096ULL) {
                        ok = false;
                        break;
                    }
                    bits += q + 1ULL + static_cast<uint64_t>(k);
                }
                if (ok && bits < best_bits) {
                    best_bits = bits;
                    best_k = k;
                }
            }
            if (best_bits == UINT64_MAX) return {};

            std::vector<uint8_t> out;
            out.push_back(static_cast<uint8_t>(ResidualMode::GolombRice));
            out.push_back(static_cast<uint8_t>(best_k));
            FastBitWriter bw;
            bw.reserve_bytes(static_cast<size_t>((best_bits + 7ULL) / 8ULL) + 4u);
            for (int i = 0; i < len; ++i) {
                uint64_t const u = zigzag_encode(res[i]);
                uint64_t const q = u >> best_k;
                for (uint64_t z = 0; z < q; ++z) bw.write_bits(0, 1);
                bw.write_bits(1, 1);
                bw.write_bits(u, best_k);
            }
            bw.flush();
            out.insert(out.end(), bw.data().begin(), bw.data().end());
            return out;
        }

        // Empirical 1-context rANS (Mode 3: optimal for non-GGD discrete/sparse layers).
        inline std::vector<uint8_t> encode_rans_1ctx(const int64_t *res, int len) {
            int const base_len = len / 4;
            int const rem = len - 4 * base_len;

            std::vector<uint8_t> syms(static_cast<size_t>(len));
            std::vector<uint8_t> nbits(static_cast<size_t>(len));
            std::vector<uint64_t> extras(static_cast<size_t>(len));
            std::array<uint32_t, kNumSyms> counts{};

            for (int i = 0; i < len; ++i) {
                encode_token(zigzag_encode(res[i]), syms[static_cast<size_t>(i)], nbits[static_cast<size_t>(i)],
                             extras[static_cast<size_t>(i)]);
                counts[syms[static_cast<size_t>(i)]]++;
            }

            std::array<uint16_t, kNumSyms> freqs{};
            std::array<uint16_t, kNumSyms> cdfs{};
            normalize_freqs(counts, freqs, cdfs);

            FastBitWriter extra_bw;
            extra_bw.reserve_bytes(static_cast<size_t>(len));
            for (int k = 0; k < base_len; ++k) {
                for (int l = 0; l < 4; ++l) {
                    int const idx = l * base_len + k;
                    extra_bw.write_bits(extras[static_cast<size_t>(idx)], nbits[static_cast<size_t>(idx)]);
                }
            }
            for (int r = 0; r < rem; ++r) {
                int const idx = 4 * base_len + r;
                extra_bw.write_bits(extras[static_cast<size_t>(idx)], nbits[static_cast<size_t>(idx)]);
            }
            extra_bw.flush();

            std::array<uint32_t, 4> state{kRansL, kRansL, kRansL, kRansL};
            std::vector<uint8_t> rans_rev;
            rans_rev.reserve(static_cast<size_t>(len));

            auto rans_put = [&](uint32_t &st, uint8_t s) {
                uint32_t const f = freqs[s];
                uint32_t const b = cdfs[s];
                uint32_t const x_max = ((kRansL >> kProbBits) << 8) * f;
                while (st >= x_max) {
                    rans_rev.push_back(static_cast<uint8_t>(st & 0xFFu));
                    st >>= 8;
                }
                st = ((st / f) << kProbBits) + b + (st % f);
            };

            for (int r = rem - 1; r >= 0; --r) {
                rans_put(state[3], syms[static_cast<size_t>(4 * base_len + r)]);
            }
            for (int k = base_len - 1; k >= 0; --k) {
                for (int l = 3; l >= 0; --l) {
                    rans_put(state[static_cast<size_t>(l)], syms[static_cast<size_t>(l * base_len + k)]);
                }
            }

            std::vector<uint8_t> out;
            out.reserve(48u + rans_rev.size() + extra_bw.data().size());
            out.push_back(static_cast<uint8_t>(ResidualMode::Rans1Ctx));
            write_freq_table(out, freqs);
            push_u24_le(out, static_cast<uint32_t>(rans_rev.size()));
            for (int l = 0; l < 4; ++l) push_u32_le(out, state[static_cast<size_t>(l)]);
            for (auto it = rans_rev.rbegin(); it != rans_rev.rend(); ++it) out.push_back(*it);
            out.insert(out.end(), extra_bw.data().begin(), extra_bw.data().end());
            return out;
        }

        // Mode 4: Scale-Mixture-of-Gaussians Parametric GGD 116-Mode Viterbi + Causal/Cross-Ch rANS.
        inline std::vector<uint8_t> encode_param_ggd_rans(const int64_t *res, int len, int seg_idx, int shape,
                                                          uint8_t mod_mode, const std::vector<uint64_t> &us,
                                                          const int64_t *parent_res = nullptr) {
            if (parent_res == nullptr && mod_mode == 2u) mod_mode = 0u;
            int const seg_shift = 5 + (seg_idx & 3);
            int const seg_len = 1 << seg_shift;
            int const num_segs = (len + seg_len - 1) >> seg_shift;
            int const base_len = len / 4;
            int const rem = len - 4 * base_len;
            const auto &bank_sh = get_param_ggd_bank()[static_cast<size_t>(shape & 3)];

            uint8_t par_gain = 64u;
            if (mod_mode == 2u) {
                double sum_c = 0.0, sum_p = 0.0;
                for (int i = 0; i < len; ++i) {
                    sum_c += static_cast<double>(std::min<uint64_t>(us[static_cast<size_t>(i)], 1ULL << 36));
                    sum_p += static_cast<double>(std::min<uint64_t>(zigzag_encode(parent_res[i]), 1ULL << 36));
                }
                double const ratio = (sum_p > 1e-6) ? (sum_c / sum_p) : 1.0;
                par_gain = static_cast<uint8_t>(std::clamp(static_cast<int>(std::llround(ratio * 64.0)), 1, 255));
            }

            std::vector<int> center_m(static_cast<size_t>(num_segs), 0);
            for (int b = 0; b < num_segs; ++b) {
                int const s0 = b * seg_len;
                int const s1 = std::min(len, s0 + seg_len);
                double sum_u = 0.0;
                for (int i = s0; i < s1; ++i) sum_u += static_cast<double>(us[static_cast<size_t>(i)]);
                double const mu = sum_u / static_cast<double>(s1 - s0);
                int m = 0;
                if (mu <= 8.0) {
                    constexpr double kMus[13] = {0.20, 0.35, 0.55, 0.80, 1.15, 1.60, 2.15,
                                                 2.85, 3.70, 4.75, 6.00, 7.00, 8.00};
                    for (int j = 0; j < 13; ++j) {
                        if (mu >= kMus[j]) m = j;
                    }
                } else {
                    m = std::clamp(12 + static_cast<int>(std::llround(4.0 * std::log2(mu / 8.0))), 12, 115);
                }
                center_m[static_cast<size_t>(b)] = m;
            }

            auto trans_q6 = [](int pm, int cm) noexcept -> uint32_t {
                int const d = cm - pm;
                if (d == 0) return 64u;
                if (d == 1 || d == -1) return 3u * 64u;
                if (d == 2 || d == -2) return 4u * 64u;
                if (d >= -4 && d <= 4) return 6u * 64u;
                return 11u * 64u;
            };

            std::vector<std::vector<int>> cands(static_cast<size_t>(num_segs));
            std::vector<std::vector<uint64_t>> dp(static_cast<size_t>(num_segs));
            std::vector<std::vector<int>> par(static_cast<size_t>(num_segs));

            for (int b = 0; b < num_segs; ++b) {
                int const s0 = b * seg_len;
                int const s1 = std::min(len, s0 + seg_len);
                int const lo = std::max(0, center_m[static_cast<size_t>(b)] - 3);
                int const hi = std::min(115, center_m[static_cast<size_t>(b)] + 3);
                for (int m = lo; m <= hi; ++m) {
                    int kb = 0, li = 0;
                    param_mode_to_kb_lut(m, kb, li);
                    const auto &cq = bank_sh[static_cast<size_t>(li)].cost_q6;
                    uint64_t cost = static_cast<uint64_t>((s1 - s0) * kb) * 64ULL;
                    for (int i = s0; i < s1; ++i) {
                        uint64_t const q = us[static_cast<size_t>(i)] >> kb;
                        uint8_t sym = 0, nb = 0;
                        uint64_t ex = 0;
                        encode_ptoken(q, sym, nb, ex);
                        if (sym == 44u) {
                            int const bw = static_cast<int>(std::bit_width(q));
                            cost += static_cast<uint64_t>(12 + 6 + bw) * 64ULL;
                        } else {
                            cost += cq[sym];
                        }
                    }
                    cands[static_cast<size_t>(b)].push_back(m);
                    dp[static_cast<size_t>(b)].push_back(cost);
                }
                par[static_cast<size_t>(b)].assign(cands[static_cast<size_t>(b)].size(), -1);
                if (b > 0) {
                    size_t const cn = cands[static_cast<size_t>(b)].size();
                    size_t const pn = cands[static_cast<size_t>(b - 1)].size();
                    for (size_t j = 0; j < cn; ++j) {
                        uint64_t best_v = UINT64_MAX;
                        int best_p = 0;
                        for (size_t p = 0; p < pn; ++p) {
                            uint64_t const v =
                                dp[static_cast<size_t>(b - 1)][p] +
                                trans_q6(cands[static_cast<size_t>(b - 1)][p], cands[static_cast<size_t>(b)][j]);
                            if (v < best_v) {
                                best_v = v;
                                best_p = static_cast<int>(p);
                            }
                        }
                        dp[static_cast<size_t>(b)][j] += best_v;
                        par[static_cast<size_t>(b)][j] = best_p;
                    }
                }
            }

            int best_j = 0;
            for (size_t j = 1; j < dp[static_cast<size_t>(num_segs - 1)].size(); ++j) {
                if (dp[static_cast<size_t>(num_segs - 1)][j] <
                    dp[static_cast<size_t>(num_segs - 1)][static_cast<size_t>(best_j)]) {
                    best_j = static_cast<int>(j);
                }
            }
            std::vector<int> seg_m(static_cast<size_t>(num_segs));
            for (int b = num_segs - 1; b >= 0; --b) {
                seg_m[static_cast<size_t>(b)] = cands[static_cast<size_t>(b)][static_cast<size_t>(best_j)];
                best_j = par[static_cast<size_t>(b)][static_cast<size_t>(best_j)];
            }

            // Pack compact segment scale trajectory.
            FastBitWriter mbw;
            mbw.reserve_bytes(static_cast<size_t>(num_segs / 2 + 4));
            mbw.write_bits(static_cast<uint64_t>(seg_m[0]), 7);
            for (int b = 1; b < num_segs; ++b) {
                int const d = seg_m[static_cast<size_t>(b)] - seg_m[static_cast<size_t>(b - 1)];
                if (d == 0) {
                    mbw.write_bits(1, 1); // 1 -> stay (1 bit)
                } else if (d == 1 || d == -1) {
                    mbw.write_bits(0b10, 2);
                    mbw.write_bits(d < 0 ? 1ULL : 0ULL, 1); // 010/110 (3 bits)
                } else if (d == 2 || d == -2) {
                    mbw.write_bits(0b100, 3);
                    mbw.write_bits(d < 0 ? 1ULL : 0ULL, 1); // 0100/1100 (4 bits)
                } else if (d >= -4 && d <= 4) {
                    mbw.write_bits(0b1000, 4);
                    uint64_t const sub = static_cast<uint64_t>((std::abs(d) - 3) | (d < 0 ? 2 : 0));
                    mbw.write_bits(sub, 2); // 6 bits
                } else {
                    mbw.write_bits(0, 4); // 0000 + 7-bit abs (11 bits)
                    mbw.write_bits(static_cast<uint64_t>(seg_m[static_cast<size_t>(b)]), 7);
                }
            }
            mbw.flush();

            std::vector<uint8_t> syms(static_cast<size_t>(len));
            std::vector<uint8_t> nbits(static_cast<size_t>(len));
            std::vector<uint8_t> kbs(static_cast<size_t>(len));
            std::vector<uint8_t> luts(static_cast<size_t>(len));
            std::vector<uint64_t> extras(static_cast<size_t>(len));

            for (int l = 0; l < 4; ++l) {
                int const start = l * base_len;
                int const l_len = (l == 3) ? (base_len + rem) : base_len;
                uint64_t prev_q = 8ULL;
                for (int k = 0; k < l_len; ++k) {
                    int const idx = start + k;
                    int const base_m = seg_m[static_cast<size_t>(idx >> seg_shift)];
                    uint64_t const scaled_pe =
                        (mod_mode == 2u)
                            ? ((parent_env_q4_at(parent_res, len, idx) * static_cast<uint64_t>(par_gain) + 32ULL) >> 6)
                            : 0ULL;
                    int const m = modulate_param_mode(base_m, mod_mode, prev_q, scaled_pe);
                    int kb = 0, li = 0;
                    param_mode_to_kb_lut(m, kb, li);
                    uint64_t const q = us[static_cast<size_t>(idx)] >> kb;
                    kbs[static_cast<size_t>(idx)] = static_cast<uint8_t>(kb);
                    luts[static_cast<size_t>(idx)] = static_cast<uint8_t>(li);
                    encode_ptoken(q, syms[static_cast<size_t>(idx)], nbits[static_cast<size_t>(idx)],
                                  extras[static_cast<size_t>(idx)]);
                    prev_q = (prev_q + std::min<uint64_t>(q, 1024ULL) + 1ULL) >> 1;
                }
            }

            FastBitWriter ebw;
            ebw.reserve_bytes(static_cast<size_t>(len));
            auto emit_ex = [&](int idx) {
                uint8_t const s = syms[static_cast<size_t>(idx)];
                uint8_t const kb = kbs[static_cast<size_t>(idx)];
                if (s == 44u) {
                    uint64_t const q = extras[static_cast<size_t>(idx)]; // >= 2048
                    int const bw = static_cast<int>(std::bit_width(q));  // 12..64
                    ebw.write_bits(static_cast<uint64_t>(bw - 1), 6);
                    ebw.write_bits(q, bw);
                } else if (nbits[static_cast<size_t>(idx)] > 0u) {
                    ebw.write_bits(extras[static_cast<size_t>(idx)], nbits[static_cast<size_t>(idx)]);
                }
                if (kb > 0u) {
                    ebw.write_bits(us[static_cast<size_t>(idx)], kb);
                }
            };
            for (int k = 0; k < base_len; ++k) {
                for (int l = 0; l < 4; ++l) emit_ex(l * base_len + k);
            }
            for (int r = 0; r < rem; ++r) emit_ex(4 * base_len + r);
            ebw.flush();

            std::array<uint32_t, 4> state{kRansL, kRansL, kRansL, kRansL};
            std::vector<uint8_t> rrev;
            rrev.reserve(static_cast<size_t>(len));

            auto rput = [&](uint32_t &st, uint8_t li, uint8_t s) {
                uint32_t const f = bank_sh[li].freqs[s];
                uint32_t const b = bank_sh[li].cdfs[s];
                uint32_t const x_max = ((kRansL >> kParamProbBits) << 8) * f;
                while (st >= x_max) {
                    rrev.push_back(static_cast<uint8_t>(st & 0xFFu));
                    st >>= 8;
                }
                st = ((st / f) << kParamProbBits) + b + (st % f);
            };
            for (int r = rem - 1; r >= 0; --r) {
                int const idx = 4 * base_len + r;
                rput(state[3], luts[static_cast<size_t>(idx)], syms[static_cast<size_t>(idx)]);
            }
            for (int k = base_len - 1; k >= 0; --k) {
                for (int l = 3; l >= 0; --l) {
                    int const idx = l * base_len + k;
                    rput(state[static_cast<size_t>(l)], luts[static_cast<size_t>(idx)], syms[static_cast<size_t>(idx)]);
                }
            }
            (void)res;

            std::vector<uint8_t> out;
            out.reserve(32u + mbw.data().size() + rrev.size() + ebw.data().size());
            out.push_back(static_cast<uint8_t>(ResidualMode::ParametricGgdRans));
            uint8_t const flags = static_cast<uint8_t>((shape & 3) | ((seg_idx & 3) << 2) | ((mod_mode & 3u) << 4));
            out.push_back(flags);
            if (mod_mode == 2u) out.push_back(par_gain);
            push_u16_le(out, static_cast<uint16_t>(mbw.data().size()));
            out.insert(out.end(), mbw.data().begin(), mbw.data().end());
            push_u24_le(out, static_cast<uint32_t>(rrev.size()));
            for (int l = 0; l < 4; ++l) push_u32_le(out, state[static_cast<size_t>(l)]);
            for (auto it = rrev.rbegin(); it != rrev.rend(); ++it) out.push_back(*it);
            out.insert(out.end(), ebw.data().begin(), ebw.data().end());
            return out;
        }

        // =========================================================================
        // Mode 5: FastRans16 (16-bit Renorm, Mag+Sign, 8 Shapes x 1/8-Octave Scales)
        // =========================================================================
        struct FastGgdModel {
            std::array<uint16_t, kFastSyms> freqs{};
            std::array<uint16_t, kFastSyms> cdfs{};
            std::array<uint16_t, kFastSyms> cost_q6{};
        };

        inline const std::array<std::array<FastGgdModel, 24>, 8> &get_fast_ggd_bank() noexcept {
            struct BankHolder {
                std::array<std::array<FastGgdModel, 24>, 8> bank{};
                BankHolder() noexcept {
                    for (size_t sh = 0; sh < 8u; ++sh) {
                        for (size_t sc = 0; sc < 24u; ++sc) {
                            auto &fm = bank[sh][sc];
                            uint32_t cum = 0;
                            for (size_t s = 0; s < static_cast<size_t>(kFastSyms); ++s) {
                                uint16_t const f = kFastGgdFreqs[sh][sc][s];
                                fm.freqs[s] = f;
                                fm.cdfs[s] = static_cast<uint16_t>(cum);
                                double const bits = 11.0 - std::log2(static_cast<double>(f)) +
                                                    static_cast<double>(s < 24u ? kFastExtraBitsTable[s] : 18u);
                                fm.cost_q6[s] = static_cast<uint16_t>(std::llround(bits * 64.0));
                                cum += f;
                            }
                        }
                    }
                }
            };
            static const BankHolder kHolder;
            return kHolder.bank;
        }

        // Packed slot (32-bit, 8 KiB per scale):
        // bits [0..4] = sym (0..24), bits [5..15] = freq - 1 (0..2047), bits [16..26] = bias (0..2047)
        inline const std::array<std::array<uint32_t, kFastProbScale>, 24> &get_fast_ggd_dec_slots(int shape) noexcept {
            using ShapeSlots = std::array<std::array<uint32_t, kFastProbScale>, 24>;
            struct SlotHolder {
                ShapeSlots slots{};
                explicit SlotHolder(size_t sh) noexcept {
                    for (size_t sc = 0; sc < 24u; ++sc) {
                        uint32_t cum = 0;
                        for (size_t s = 0; s < static_cast<size_t>(kFastSyms); ++s) {
                            uint16_t const f = kFastGgdFreqs[sh][sc][s];
                            uint32_t const base_slot =
                                static_cast<uint32_t>(s) | ((static_cast<uint32_t>(f) - 1u) << 5);
                            for (uint32_t j = 0; j < f; ++j) {
                                slots[sc][cum + j] = base_slot | (j << 16);
                            }
                            cum += f;
                        }
                    }
                }
            };
            switch (shape & 7) {
            case 0: {
                static const SlotHolder h(0);
                return h.slots;
            }
            case 1: {
                static const SlotHolder h(1);
                return h.slots;
            }
            case 2: {
                static const SlotHolder h(2);
                return h.slots;
            }
            case 3: {
                static const SlotHolder h(3);
                return h.slots;
            }
            case 4: {
                static const SlotHolder h(4);
                return h.slots;
            }
            case 5: {
                static const SlotHolder h(5);
                return h.slots;
            }
            case 6: {
                static const SlotHolder h(6);
                return h.slots;
            }
            default: {
                static const SlotHolder h(7);
                return h.slots;
            }
            }
        }

        inline void fast_mode_to_kb_lut(int mode, int &kb, int &lut_idx) noexcept {
            if (mode < 16) {
                kb = 0;
                lut_idx = mode;
            } else {
                kb = 1 + ((mode - 16) >> 3);
                lut_idx = 16 + ((mode - 16) & 7);
            }
        }

        inline uint64_t fast_mode_mu_q4(int mode) noexcept {
            static constexpr uint16_t kBaseMuQ4[24] = {1,  1,  2,  4,  5,  8,  11, 15, 19, 24, 30, 36,
                                                       44, 52, 62, 73, 40, 44, 48, 52, 57, 62, 67, 73};
            if (mode < 16) return kBaseMuQ4[mode];
            int const kb = 1 + ((mode - 16) >> 3);
            int const li = 16 + ((mode - 16) & 7);
            return static_cast<uint64_t>(kBaseMuQ4[li]) << std::min(kb, 30);
        }

        template <typename T> inline uint64_t fast_parent_env_q4_at(const T *par, int len, int idx) noexcept {
            auto abs_t = [](T v) noexcept -> uint64_t {
                int64_t const v64 = static_cast<int64_t>(v);
                return std::min<uint64_t>((v64 < 0) ? (0ULL - static_cast<uint64_t>(v64)) : static_cast<uint64_t>(v64),
                                          1ULL << 36);
            };
            uint64_t const a0 = abs_t(par[idx > 0 ? (idx - 1) : 0]);
            uint64_t const a1 = abs_t(par[idx]);
            uint64_t const a2 = abs_t(par[(idx + 1 < len) ? (idx + 1) : (len - 1)]);
            return (a0 + 2ULL * a1 + a2) << 2; // Q4 mean magnitude
        }

        inline int modulate_fast_mode(int base_m, uint8_t mod_mode, uint32_t lane_ema,
                                      uint64_t scaled_par_q4) noexcept {
            int m = base_m;
            if (mod_mode == 1u) {
                if (lane_ema >= 12u)
                    m = std::min(255, m + 3);
                else if (lane_ema >= 8u)
                    m = std::min(255, m + 2);
                else if (lane_ema >= 6u)
                    m = std::min(255, m + 1);
                else if (lane_ema <= 1u && m >= 8)
                    m = std::max(0, m - 2);
                else if (lane_ema <= 2u && m >= 6)
                    m = std::max(0, m - 1);
            } else if (mod_mode == 2u) {
                uint64_t const ref_q4 = fast_mode_mu_q4(base_m);
                if (scaled_par_q4 > (ref_q4 << 1))
                    m = std::min(255, m + 4);
                else if (scaled_par_q4 > ref_q4 + (ref_q4 >> 1))
                    m = std::min(255, m + 2);
                else if (scaled_par_q4 > ref_q4 + (ref_q4 >> 2))
                    m = std::min(255, m + 1);
                else if ((scaled_par_q4 << 2) < ref_q4 && m >= 8)
                    m = std::max(0, m - 3);
                else if ((scaled_par_q4 << 1) < ref_q4 && m >= 6)
                    m = std::max(0, m - 2);
                else if (scaled_par_q4 * 3ULL < (ref_q4 << 1) && m >= 4)
                    m = std::max(0, m - 1);
            }
            return m;
        }

        inline constexpr std::array<int, 4> kFastSegLengths = {16, 32, 64, 128};

        inline int fast_mu_to_center_m(double mu) noexcept {
            if (mu < 5.00) {
                static constexpr double kMus[16] = {0.04, 0.08, 0.14, 0.22, 0.33, 0.48, 0.68, 0.92,
                                                    1.20, 1.52, 1.88, 2.28, 2.74, 3.26, 3.86, 4.55};
                int m = 0;
                for (int j = 1; j < 16; ++j) {
                    if (mu >= 0.5 * (kMus[j - 1] + kMus[j])) m = j;
                }
                if (mu >= 4.78) m = 16;
                return m;
            }
            return std::clamp(16 + static_cast<int>(std::llround(8.0 * std::log2(mu / 5.00))), 16, 255);
        }

        // Ultra-fast 8-shape ranking via a single (lut_idx, sym) histogram pass (~10 us for 16k samples).
        inline void rank_fast_ggd_shapes(const uint64_t *abs_r, int len, int &best_shape_out,
                                         int &second_shape_out) noexcept {
            constexpr int kSegShift = 6; // 64
            constexpr int kSegLen = 64;
            int const num_segs = (len + kSegLen - 1) >> kSegShift;
            uint32_t hist[24][kFastSyms]{};
            for (int b = 0; b < num_segs; ++b) {
                int const s0 = b << kSegShift;
                int const s1 = std::min(len, s0 + kSegLen);
                double sum_a = 0.0;
                for (int i = s0; i < s1; ++i) sum_a += static_cast<double>(abs_r[i]);
                int const cm = fast_mu_to_center_m(sum_a / static_cast<double>(s1 - s0));
                int kb = 0, li = 0;
                fast_mode_to_kb_lut(cm, kb, li);
                uint32_t *h = hist[li];
                for (int i = s0; i < s1; ++i) {
                    uint64_t const q = abs_r[i] >> kb;
                    uint8_t sym = 0, nb = 0;
                    uint64_t ex = 0;
                    encode_ftoken(q, sym, nb, ex);
                    h[sym]++;
                }
            }
            const auto &bank = get_fast_ggd_bank();
            uint64_t best0 = UINT64_MAX, best1 = UINT64_MAX;
            int s0 = 4, s1 = 3;
            for (int sh = 0; sh < 8; ++sh) {
                uint64_t cost = 0;
                for (int li = 0; li < 24; ++li) {
                    const auto &cq = bank[static_cast<size_t>(sh)][static_cast<size_t>(li)].cost_q6;
                    const uint32_t *h = hist[li];
                    for (int s = 0; s < kFastSyms; ++s) {
                        cost += static_cast<uint64_t>(h[s]) * static_cast<uint64_t>(cq[static_cast<size_t>(s)]);
                    }
                }
                if (cost < best0) {
                    best1 = best0;
                    s1 = s0;
                    best0 = cost;
                    s0 = sh;
                } else if (cost < best1) {
                    best1 = cost;
                    s1 = sh;
                }
            }
            best_shape_out = s0;
            second_shape_out = s1;
        }

        // Mode 5 (FastRans16): 4-way contiguous 16-bit-renorm Mag+Sign GGD rANS with 8 shapes x 1/8-octave scales.
        inline std::vector<uint8_t> encode_fast_rans16(const int64_t *res, int len, int seg_idx, int shape,
                                                       uint8_t mod_mode, const uint64_t *abs_r,
                                                       const int64_t *parent_res = nullptr) {
            const auto &bank_sh = get_fast_ggd_bank()[static_cast<size_t>(shape & 7)];
            int const seg_shift = 4 + (seg_idx & 3); // 16, 32, 64, 128
            int const seg_len = 1 << seg_shift;
            int const num_segs = (len + seg_len - 1) >> seg_shift;

            uint8_t par_gain = 64u;
            if (mod_mode == 2u && parent_res != nullptr) {
                double sum_cur = 0.0, sum_par = 0.0;
                for (int i = 0; i < len; ++i) {
                    sum_cur += static_cast<double>(abs_r[i]);
                    sum_par += static_cast<double>(abs_i64_u64(parent_res[i]));
                }
                if (sum_par > 1.0 && sum_cur > 1.0) {
                    double const ratio = (sum_cur / sum_par) * 64.0;
                    par_gain = static_cast<uint8_t>(std::clamp(static_cast<int>(std::llround(ratio)), 1, 255));
                }
            }

            std::vector<int> center_m(static_cast<size_t>(num_segs));
            for (int b = 0; b < num_segs; ++b) {
                int const s0 = b << seg_shift;
                int const s1 = std::min(len, s0 + seg_len);
                double sum_a = 0.0;
                for (int i = s0; i < s1; ++i) sum_a += static_cast<double>(abs_r[i]);
                center_m[static_cast<size_t>(b)] = fast_mu_to_center_m(sum_a / static_cast<double>(s1 - s0));
            }

            auto trans_q6 = [](int pm, int cm) noexcept -> uint32_t {
                int const d = cm - pm;
                if (d == 0) return 64u;
                if (d == 1 || d == -1) return 3u * 64u;
                if (d == 2 || d == -2) return 4u * 64u;
                if (d >= -6 && d <= 6) return 7u * 64u;
                return 12u * 64u;
            };

            // Compact flat Viterbi DP (max 9 candidates per segment -> zero nested vector allocations).
            constexpr int kMaxCand = 9;
            std::vector<int> c_mode(static_cast<size_t>(num_segs * kMaxCand));
            std::vector<int> c_cnt(static_cast<size_t>(num_segs));
            std::vector<uint64_t> dp(static_cast<size_t>(num_segs * kMaxCand));
            std::vector<int> par(static_cast<size_t>(num_segs * kMaxCand), -1);

            for (int b = 0; b < num_segs; ++b) {
                int const s0 = b << seg_shift;
                int const s1 = std::min(len, s0 + seg_len);
                int const lo = std::max(0, center_m[static_cast<size_t>(b)] - 4);
                int const hi = std::min(255, center_m[static_cast<size_t>(b)] + 4);
                int cnt = 0;
                int const base_off = b * kMaxCand;
                for (int m = lo; m <= hi; ++m) {
                    int kb = 0, li = 0;
                    fast_mode_to_kb_lut(m, kb, li);
                    const auto &cq = bank_sh[static_cast<size_t>(li)].cost_q6;
                    uint64_t cost = static_cast<uint64_t>((s1 - s0) * kb) * 64ULL;
                    for (int i = s0; i < s1; ++i) {
                        uint64_t const q = abs_r[i] >> kb;
                        if (q < 16ULL) {
                            cost += cq[static_cast<size_t>(q)];
                        } else if (q < 256ULL) {
                            int const msb = 63 - static_cast<int>(std::countl_zero(q));
                            uint64_t const sub = (q >> (msb - 1)) & 1ULL;
                            cost += cq[static_cast<size_t>(16 + 2 * (msb - 4) + static_cast<int>(sub))];
                        } else {
                            int const bw = static_cast<int>(std::bit_width(q));
                            cost += static_cast<uint64_t>(11 + 6 + bw) * 64ULL;
                        }
                    }
                    c_mode[static_cast<size_t>(base_off + cnt)] = m;
                    dp[static_cast<size_t>(base_off + cnt)] = cost;
                    ++cnt;
                }
                c_cnt[static_cast<size_t>(b)] = cnt;
                if (b > 0) {
                    int const prev_off = (b - 1) * kMaxCand;
                    int const pcnt = c_cnt[static_cast<size_t>(b - 1)];
                    for (int j = 0; j < cnt; ++j) {
                        int const cm = c_mode[static_cast<size_t>(base_off + j)];
                        uint64_t best_v = UINT64_MAX;
                        int best_p = 0;
                        for (int p = 0; p < pcnt; ++p) {
                            uint64_t const v = dp[static_cast<size_t>(prev_off + p)] +
                                               trans_q6(c_mode[static_cast<size_t>(prev_off + p)], cm);
                            if (v < best_v) {
                                best_v = v;
                                best_p = p;
                            }
                        }
                        dp[static_cast<size_t>(base_off + j)] += best_v;
                        par[static_cast<size_t>(base_off + j)] = best_p;
                    }
                }
            }

            int best_j = 0;
            {
                int const last_off = (num_segs - 1) * kMaxCand;
                int const lcnt = c_cnt[static_cast<size_t>(num_segs - 1)];
                for (int j = 1; j < lcnt; ++j) {
                    if (dp[static_cast<size_t>(last_off + j)] < dp[static_cast<size_t>(last_off + best_j)]) {
                        best_j = j;
                    }
                }
            }
            std::vector<uint8_t> seg_m(static_cast<size_t>(num_segs));
            for (int b = num_segs - 1; b >= 0; --b) {
                seg_m[static_cast<size_t>(b)] =
                    static_cast<uint8_t>(c_mode[static_cast<size_t>(b * kMaxCand + best_j)]);
                best_j = par[static_cast<size_t>(b * kMaxCand + best_j)];
            }

            // Pack compact 8-bit segment scale trajectory.
            FastBitWriter mbw;
            mbw.reserve_bytes(static_cast<size_t>(num_segs / 2 + 4));
            mbw.write_bits(static_cast<uint64_t>(seg_m[0]), 8);
            for (int b = 1; b < num_segs; ++b) {
                int const d = static_cast<int>(seg_m[static_cast<size_t>(b)]) -
                              static_cast<int>(seg_m[static_cast<size_t>(b - 1)]);
                if (d == 0) {
                    mbw.write_bits(1, 1); // 1 -> stay (1 bit)
                } else if (d == 1 || d == -1) {
                    mbw.write_bits(0b10, 2);
                    mbw.write_bits(d < 0 ? 1ULL : 0ULL, 1); // 3 bits
                } else if (d == 2 || d == -2) {
                    mbw.write_bits(0b100, 3);
                    mbw.write_bits(d < 0 ? 1ULL : 0ULL, 1); // 4 bits
                } else if (d >= -6 && d <= 6) {
                    mbw.write_bits(0b1000, 4);
                    mbw.write_bits(d < 0 ? 1ULL : 0ULL, 1);
                    mbw.write_bits(static_cast<uint64_t>(std::abs(d) - 3), 2); // 7 bits
                } else {
                    mbw.write_bits(0, 4);
                    mbw.write_bits(static_cast<uint64_t>(seg_m[static_cast<size_t>(b)]), 8); // 12 bits
                }
            }
            mbw.flush();

            std::vector<uint8_t> syms(static_cast<size_t>(len));
            std::vector<uint8_t> luts(static_cast<size_t>(len));
            FastBitWriter ebw;
            ebw.reserve_bytes(static_cast<size_t>(len));

            std::array<uint32_t, 4> lane_ema{4u, 4u, 4u, 4u};
            for (int i = 0; i < len; ++i) {
                int const base_m = static_cast<int>(seg_m[static_cast<size_t>(i >> seg_shift)]);
                int m = base_m;
                int const lane = i & 3;
                if (mod_mode == 1u) {
                    m = modulate_fast_mode(base_m, 1u, lane_ema[static_cast<size_t>(lane)], 0ULL);
                } else if (mod_mode == 2u) {
                    uint64_t const scaled_pe =
                        (fast_parent_env_q4_at(parent_res, len, i) * static_cast<uint64_t>(par_gain) + 32ULL) >> 6;
                    m = modulate_fast_mode(base_m, 2u, 0u, scaled_pe);
                }
                int kb = 0, li = 0;
                fast_mode_to_kb_lut(m, kb, li);
                uint64_t const a = abs_r[i];
                uint64_t const q = a >> kb;
                uint8_t sym = 0, nb = 0;
                uint64_t ex = 0;
                encode_ftoken(q, sym, nb, ex);
                syms[static_cast<size_t>(i)] = sym;
                luts[static_cast<size_t>(i)] = static_cast<uint8_t>(li);

                if (sym == 24u) {
                    int const bw = static_cast<int>(std::bit_width(q)); // 9..64
                    ebw.write_bits(static_cast<uint64_t>(bw - 1), 6);
                    ebw.write_bits(q, bw);
                } else if (nb > 0u) {
                    ebw.write_bits(ex, nb);
                }
                if (kb > 0) {
                    ebw.write_bits(a, kb);
                }
                if (a != 0ULL) {
                    ebw.write_bits(res[i] < 0 ? 1ULL : 0ULL, 1);
                }
                if (mod_mode == 1u) {
                    lane_ema[static_cast<size_t>(lane)] = (lane_ema[static_cast<size_t>(lane)] +
                                                           static_cast<uint32_t>(std::min<uint64_t>(q, 512ULL)) + 1u) >>
                                                          1;
                }
            }
            ebw.flush();

            std::array<uint32_t, 4> state{kRans16L, kRans16L, kRans16L, kRans16L};
            std::vector<uint16_t> rrev16;
            rrev16.reserve(static_cast<size_t>(len / 2 + 8));

            for (int i = len - 1; i >= 0; --i) {
                uint32_t &st = state[static_cast<size_t>(i & 3)];
                uint8_t const li = luts[static_cast<size_t>(i)];
                uint8_t const s = syms[static_cast<size_t>(i)];
                uint32_t const f = bank_sh[li].freqs[s];
                uint32_t const b = bank_sh[li].cdfs[s];
                uint32_t const x_max = f << 21; // ((kRans16L >> 11) << 16) * f
                if (st >= x_max) {
                    rrev16.push_back(static_cast<uint16_t>(st & 0xFFFFu));
                    st >>= 16;
                }
                st = ((st / f) << kFastProbBits) + b + (st % f);
            }

            std::vector<uint8_t> out;
            out.reserve(32u + mbw.data().size() + rrev16.size() * 2u + ebw.data().size());
            out.push_back(static_cast<uint8_t>(ResidualMode::FastRans16));
            uint8_t const flags = static_cast<uint8_t>((shape & 7) | ((seg_idx & 3) << 3) | ((mod_mode & 3u) << 5));
            out.push_back(flags);
            if (mod_mode == 2u) out.push_back(par_gain);
            push_u16_le(out, static_cast<uint16_t>(mbw.data().size()));
            out.insert(out.end(), mbw.data().begin(), mbw.data().end());
            push_u24_le(out, static_cast<uint32_t>(rrev16.size()));
            for (int l = 0; l < 4; ++l) push_u32_le(out, state[static_cast<size_t>(l)]);
            for (auto it = rrev16.rbegin(); it != rrev16.rend(); ++it) push_u16_le(out, *it);
            out.insert(out.end(), ebw.data().begin(), ebw.data().end());
            return out;
        }

        // Exact-byte residual encoder competing AllZero, Constant, GolombRice, Rans1Ctx,
        // and ultra-fast Mode 5 FastRans16 (8 GGD shapes x 1/8-octave scales, 16-bit renorm).
        inline std::vector<uint8_t> encode_residuals(const int64_t *res, int len, int preset = 2,
                                                     const int64_t *parent_res = nullptr) {
            if (len <= 0) {
                return {static_cast<uint8_t>(ResidualMode::AllZero)};
            }
            bool all_zero = true;
            bool all_const = true;
            int64_t const first = res[0];
            for (int i = 0; i < len; ++i) {
                if (res[i] != 0) all_zero = false;
                if (res[i] != first) {
                    all_const = false;
                    if (!all_zero) break;
                }
            }
            if (all_zero) {
                return {static_cast<uint8_t>(ResidualMode::AllZero)};
            }
            if (all_const) {
                std::vector<uint8_t> out;
                out.push_back(static_cast<uint8_t>(ResidualMode::Constant));
                push_u64_le(out, static_cast<uint64_t>(first));
                return out;
            }

            std::vector<uint8_t> best;
            if (len < 64) {
                best = encode_rans_1ctx(res, len);
                std::vector<uint8_t> rice = encode_rice(res, len);
                if (!rice.empty() && rice.size() < best.size()) best = std::move(rice);
                return best;
            }

            std::vector<uint64_t> abs_r(static_cast<size_t>(len));
            for (int i = 0; i < len; ++i) abs_r[static_cast<size_t>(i)] = abs_i64_u64(res[i]);

            if (preset == 0) {
                // Ultra-fast preset 0: single-pass FastRans16 shape=5 (beta=1.80), seg=128 (seg_idx=3).
                best = encode_fast_rans16(res, len, 3, 5, 0u, abs_r.data(), nullptr);
                if (len < 256) {
                    auto r1 = encode_rans_1ctx(res, len);
                    if (r1.size() < best.size()) best = std::move(r1);
                }
            } else if (preset == 1) {
                int sh0 = 4, sh1 = 3;
                rank_fast_ggd_shapes(abs_r.data(), len, sh0, sh1);
                best = encode_fast_rans16(res, len, 2, sh0, 0u, abs_r.data(), nullptr);
                if (parent_res != nullptr) {
                    auto pp = encode_fast_rans16(res, len, 2, sh0, 2u, abs_r.data(), parent_res);
                    if (pp.size() < best.size()) best = std::move(pp);
                }
                if (len < 512) {
                    auto r1 = encode_rans_1ctx(res, len);
                    if (r1.size() < best.size()) best = std::move(r1);
                }
            } else {
                int sh0 = 4, sh1 = 3;
                rank_fast_ggd_shapes(abs_r.data(), len, sh0, sh1);
                int best_sh = sh0;
                int best_sidx = 2; // seg=64
                best = encode_fast_rans16(res, len, 2, sh0, 0u, abs_r.data(), nullptr);
                if (sh1 != sh0) {
                    auto c1 = encode_fast_rans16(res, len, 2, sh1, 0u, abs_r.data(), nullptr);
                    if (c1.size() < best.size()) {
                        best = std::move(c1);
                        best_sh = sh1;
                    }
                }
                // Sweep segment lengths: {16, 32, 128} at -p2+
                auto try_seg = [&](int sidx) {
                    if (len < kFastSegLengths[static_cast<size_t>(sidx)] * 2) return;
                    auto cand = encode_fast_rans16(res, len, sidx, best_sh, 0u, abs_r.data(), nullptr);
                    if (cand.size() < best.size()) {
                        best = std::move(cand);
                        best_sidx = sidx;
                    }
                };
                try_seg(1);                  // 32
                try_seg(3);                  // 128
                if (len >= 1024) try_seg(0); // 16

                // Causal volatility modulation (mod=1)
                auto m1 = encode_fast_rans16(res, len, best_sidx, best_sh, 1u, abs_r.data(), nullptr);
                if (m1.size() < best.size()) best = std::move(m1);
                if (preset >= 3 && best_sidx != 2) {
                    auto m1_64 = encode_fast_rans16(res, len, 2, best_sh, 1u, abs_r.data(), nullptr);
                    if (m1_64.size() < best.size()) best = std::move(m1_64);
                }

                // Cross-channel parent envelope modulation (mod=2)
                if (parent_res != nullptr) {
                    auto mp = encode_fast_rans16(res, len, best_sidx, best_sh, 2u, abs_r.data(), parent_res);
                    if (mp.size() < best.size()) best = std::move(mp);
                    if (best_sidx != 2) {
                        auto mp64 = encode_fast_rans16(res, len, 2, best_sh, 2u, abs_r.data(), parent_res);
                        if (mp64.size() < best.size()) best = std::move(mp64);
                    }
                    if (preset >= 3 && best_sidx != 1) {
                        auto mp32 = encode_fast_rans16(res, len, 1, best_sh, 2u, abs_r.data(), parent_res);
                        if (mp32.size() < best.size()) best = std::move(mp32);
                    }
                }

                // Also compete empirical Rans1Ctx (can win on discrete/sparse/float exception layers)
                auto r1 = encode_rans_1ctx(res, len);
                if (r1.size() < best.size()) best = std::move(r1);
            }

            if (len <= 256) {
                std::vector<uint8_t> rice = encode_rice(res, len);
                if (!rice.empty() && rice.size() < best.size()) best = std::move(rice);
            }
            return best;
        }

        // Ultra-fast calibrated Mode 5 FastRans16 byte estimator (~15 us for 16k samples) for monotonic RD gating.
        inline size_t quick_ggd_bytes(const int64_t *res, int len) {
            if (len <= 0) return 1u;
            bool all_zero = true;
            for (int i = 0; i < len; ++i) {
                if (res[i] != 0) {
                    all_zero = false;
                    break;
                }
            }
            if (all_zero) return 1u;
            if (len < 64) {
                std::vector<uint8_t> r = encode_rans_1ctx(res, len);
                return r.size();
            }
            constexpr int kSegShift = 6; // 64
            constexpr int kSegLen = 64;
            int const num_segs = (len + kSegLen - 1) >> kSegShift;
            uint32_t hist[24][kFastSyms]{};
            uint64_t fixed_bits_q6 = 0;
            int prev_m = -1;
            uint64_t meta_bits = 8ULL;
            for (int b = 0; b < num_segs; ++b) {
                int const s0 = b << kSegShift;
                int const s1 = std::min(len, s0 + kSegLen);
                double sum_a = 0.0;
                uint64_t nz_cnt = 0;
                for (int i = s0; i < s1; ++i) {
                    uint64_t const a = abs_i64_u64(res[i]);
                    sum_a += static_cast<double>(a);
                    nz_cnt += (a != 0ULL) ? 1ULL : 0ULL;
                }
                int const cm = fast_mu_to_center_m(sum_a / static_cast<double>(s1 - s0));
                if (prev_m >= 0) {
                    int const d = std::abs(cm - prev_m);
                    meta_bits += (d == 0) ? 1ULL : (d == 1 ? 3ULL : (d == 2 ? 4ULL : (d <= 6 ? 7ULL : 12ULL)));
                }
                prev_m = cm;
                int kb = 0, li = 0;
                fast_mode_to_kb_lut(cm, kb, li);
                fixed_bits_q6 += (static_cast<uint64_t>((s1 - s0) * kb) + nz_cnt) * 64ULL;
                uint32_t *h = hist[li];
                for (int i = s0; i < s1; ++i) {
                    uint64_t const q = abs_i64_u64(res[i]) >> kb;
                    if (q < 16ULL) {
                        h[q]++;
                    } else if (q < 256ULL) {
                        int const msb = 63 - static_cast<int>(std::countl_zero(q));
                        uint64_t const sub = (q >> (msb - 1)) & 1ULL;
                        h[16 + 2 * (msb - 4) + static_cast<int>(sub)]++;
                    } else {
                        h[24]++;
                        int const bw = static_cast<int>(std::bit_width(q));
                        fixed_bits_q6 += static_cast<uint64_t>(6 + bw) * 64ULL;
                    }
                }
            }
            const auto &bank = get_fast_ggd_bank();
            uint64_t best_sym_q6 = UINT64_MAX;
            for (int sh = 0; sh < 8; ++sh) {
                uint64_t cost = 0;
                for (int li = 0; li < 24; ++li) {
                    const auto &cq = bank[static_cast<size_t>(sh)][static_cast<size_t>(li)].cost_q6;
                    const uint32_t *h = hist[li];
                    for (int s = 0; s < 24; ++s) {
                        cost += static_cast<uint64_t>(h[s]) * static_cast<uint64_t>(cq[static_cast<size_t>(s)]);
                    }
                    cost += static_cast<uint64_t>(h[24]) * (11ULL * 64ULL);
                }
                if (cost < best_sym_q6) best_sym_q6 = cost;
            }
            uint64_t const total_bits = ((fixed_bits_q6 + best_sym_q6 + 32ULL) >> 6) + meta_bits + 24ULL * 8ULL;
            return static_cast<size_t>((total_bits + 7ULL) >> 3);
        }

        // Fast 128-sample local-Gaussian residual bit-cost estimator calibrated to ParametricGgdRans.
        inline double estimate_residual_bits(const int64_t *res, int len) noexcept {
            if (len <= 0) return 0.0;
            constexpr int kSeg = 128;
            double bits = 24.0;
            bool all_zero = true;
            for (int s0 = 0; s0 < len; s0 += kSeg) {
                int const s1 = std::min(len, s0 + kSeg);
                int const cnt = s1 - s0;
                double sum_abs = 0.0;
                for (int i = s0; i < s1; ++i) {
                    int64_t const v = res[i];
                    if (v != 0) all_zero = false;
                    sum_abs += static_cast<double>(v >= 0 ? v : -v);
                }
                double const mean_abs = sum_abs / static_cast<double>(cnt);
                // Differential entropy of Gaussian with E[|r|] = m (sigma = m * sqrt(pi/2)) is log2(m) + 2.373
                double const bps = (mean_abs < 0.25) ? (mean_abs * 4.3 + 0.10) : (std::log2(mean_abs + 0.30) + 2.36);
                bits += static_cast<double>(cnt) * bps + 2.0; // +2 bits Viterbi mode delta
            }
            return all_zero ? 8.0 : bits;
        }

        // Templated zero-table-overhead residual decoder supporting both int32_t and int64_t buffers.
        // Modes 0..4 remain 100% backwards-compatible with TAK-X v2; Mode 5 (FastRans16) delivers
        // >2,000x RT single-threaded decode throughput with 8 GGD shapes and 1/8-octave precision.
        template <typename OutT>
        inline size_t decode_residuals_impl(std::span<const uint8_t> data, OutT *__restrict out, int len,
                                            const OutT *parent_res = nullptr) {
            if (data.empty()) throw std::runtime_error("TAK-X empty residual block");
            if (len <= 0) return 1u;

            auto const mode = static_cast<ResidualMode>(data[0]);
            size_t off = 1u;

            if (mode == ResidualMode::AllZero) {
                std::memset(out, 0, static_cast<size_t>(len) * sizeof(OutT));
                return off;
            }
            if (mode == ResidualMode::Constant) {
                if (data.size() - off < 8u) throw std::runtime_error("TAK-X truncated constant residual");
                int64_t const v = static_cast<int64_t>(read_u64_le(data.data() + off));
                OutT const ov = static_cast<OutT>(v);
                for (int i = 0; i < len; ++i) out[i] = ov;
                return off + 8u;
            }
            if (mode == ResidualMode::GolombRice) {
                if (off >= data.size()) throw std::runtime_error("TAK-X truncated Rice header");
                int const k = static_cast<int>(data[off++]);
                if (k > 31) throw std::runtime_error("TAK-X invalid Rice parameter");
                FastBitReader br(data.subspan(off));
                for (int i = 0; i < len; ++i) {
                    uint32_t const q = br.read_unary_zeros(4096u);
                    uint64_t const rem_bits = br.read_bits(k);
                    uint64_t const u = (static_cast<uint64_t>(q) << k) | rem_bits;
                    out[i] = static_cast<OutT>(zigzag_decode(u));
                }
                return off + br.bytes_consumed();
            }
            if (mode == ResidualMode::Rans1Ctx) {
                DecodeLut2048 lut0;
                off = read_freq_table(data, off, lut0);
                if (data.size() - off < 19u) throw std::runtime_error("TAK-X truncated Rans1Ctx header");
                uint32_t const rans_bytes = read_u24_le(data.data() + off);
                off += 3u;
                std::array<uint32_t, 4> state{};
                for (int l = 0; l < 4; ++l) {
                    state[static_cast<size_t>(l)] = read_u32_le(data.data() + off + static_cast<size_t>(l) * 4u);
                    if (state[static_cast<size_t>(l)] < kRansL) {
                        throw std::runtime_error("TAK-X invalid Rans1Ctx initial state");
                    }
                }
                off += 16u;
                if (static_cast<size_t>(rans_bytes) > data.size() - off) {
                    throw std::runtime_error("TAK-X truncated Rans1Ctx payload");
                }
                size_t const extra_bytes = data.size() - off - static_cast<size_t>(rans_bytes);
                const uint8_t *rptr = data.data() + off;
                const uint8_t *const rend = rptr + rans_bytes;
                FastBitReader extra_br(data.subspan(off + rans_bytes, extra_bytes));

                auto rans_get = [&](uint32_t &st) -> uint8_t {
                    uint32_t const slot = lut0.slots[st & (kProbScale - 1u)];
                    uint8_t const sym = static_cast<uint8_t>(slot & 0xFFu);
                    uint32_t const freq = ((slot >> 8) & 0x7FFu) + 1u;
                    uint32_t const bias = slot >> 19;
                    st = freq * (st >> kProbBits) + bias;
                    while (st < kRansL) {
                        if (rptr >= rend) [[unlikely]]
                            throw std::runtime_error("TAK-X Rans1Ctx underrun");
                        st = (st << 8) | static_cast<uint32_t>(*rptr++);
                    }
                    return sym;
                };

                int const base_len = len / 4;
                int const rem = len - 4 * base_len;
                for (int k = 0; k < base_len; ++k) {
                    for (int l = 0; l < 4; ++l) {
                        uint8_t const sym = rans_get(state[static_cast<size_t>(l)]);
                        uint8_t const nb = token_extra_bits(sym);
                        uint64_t const ex = (nb > 0u) ? extra_br.read_bits(nb) : 0ULL;
                        out[l * base_len + k] = static_cast<OutT>(zigzag_decode(decode_token(sym, ex)));
                    }
                }
                for (int r = 0; r < rem; ++r) {
                    uint8_t const sym = rans_get(state[3]);
                    uint8_t const nb = token_extra_bits(sym);
                    uint64_t const ex = (nb > 0u) ? extra_br.read_bits(nb) : 0ULL;
                    out[4 * base_len + r] = static_cast<OutT>(zigzag_decode(decode_token(sym, ex)));
                }
                return data.size();
            }
            if (mode == ResidualMode::ParametricGgdRans) {
                if (off >= data.size()) throw std::runtime_error("TAK-X truncated ParametricGgdRans flags");
                uint8_t const flags = data[off++];
                if ((flags & 0xC0u) != 0u) throw std::runtime_error("TAK-X invalid ParametricGgdRans reserved flags");
                int const shape = static_cast<int>(flags & 0x03u);
                int const seg_idx = static_cast<int>((flags >> 2) & 0x03u);
                uint8_t const mod_mode = static_cast<uint8_t>((flags >> 4) & 0x03u);
                if (mod_mode > 2u) throw std::runtime_error("TAK-X invalid ParametricGgdRans mod_mode");

                uint8_t par_gain = 64u;
                if (mod_mode == 2u) {
                    if (parent_res == nullptr) {
                        throw std::runtime_error("TAK-X cross-channel ParametricGgdRans missing parent channel");
                    }
                    if (off >= data.size()) throw std::runtime_error("TAK-X truncated ParametricGgdRans par_gain");
                    par_gain = data[off++];
                    if (par_gain == 0u) throw std::runtime_error("TAK-X invalid zero par_gain");
                }

                if (data.size() - off < 2u) throw std::runtime_error("TAK-X truncated ParametricGgdRans meta len");
                uint16_t const meta_bytes = read_u16_le(data.data() + off);
                off += 2u;
                if (static_cast<size_t>(meta_bytes) + 19u > data.size() - off) {
                    throw std::runtime_error("TAK-X truncated ParametricGgdRans stream header");
                }

                int const seg_shift = 5 + (seg_idx & 3);
                int const seg_len = 1 << seg_shift;
                int const num_segs = (len + seg_len - 1) >> seg_shift;
                std::vector<uint8_t> seg_m(static_cast<size_t>(num_segs));
                {
                    FastBitReader mbr(data.subspan(off, meta_bytes));
                    int cur_m = static_cast<int>(mbr.read_bits(7));
                    if (cur_m > 115) throw std::runtime_error("TAK-X invalid ParametricGgdRans init mode");
                    seg_m[0] = static_cast<uint8_t>(cur_m);
                    for (int b = 1; b < num_segs; ++b) {
                        if (mbr.read_bits(1) == 1ULL) {
                            // stay
                        } else if (mbr.read_bits(1) == 1ULL) {
                            int const neg = static_cast<int>(mbr.read_bits(1));
                            cur_m += neg ? -1 : 1;
                        } else if (mbr.read_bits(1) == 1ULL) {
                            int const neg = static_cast<int>(mbr.read_bits(1));
                            cur_m += neg ? -2 : 2;
                        } else if (mbr.read_bits(1) == 1ULL) {
                            uint32_t const sub = static_cast<uint32_t>(mbr.read_bits(2));
                            int const mag = 3 + static_cast<int>(sub & 1u);
                            cur_m += ((sub & 2u) != 0u) ? -mag : mag;
                        } else {
                            cur_m = static_cast<int>(mbr.read_bits(7));
                        }
                        if (cur_m < 0 || cur_m > 115) {
                            throw std::runtime_error("TAK-X invalid ParametricGgdRans mode transition");
                        }
                        seg_m[static_cast<size_t>(b)] = static_cast<uint8_t>(cur_m);
                    }
                }
                off += meta_bytes;

                uint32_t const rans_bytes = read_u24_le(data.data() + off);
                off += 3u;
                std::array<uint32_t, 4> state{};
                for (int l = 0; l < 4; ++l) {
                    state[static_cast<size_t>(l)] = read_u32_le(data.data() + off + static_cast<size_t>(l) * 4u);
                    if (state[static_cast<size_t>(l)] < kRansL) {
                        throw std::runtime_error("TAK-X invalid ParametricGgdRans initial state");
                    }
                }
                off += 16u;
                if (static_cast<size_t>(rans_bytes) > data.size() - off) {
                    throw std::runtime_error("TAK-X truncated ParametricGgdRans payload");
                }
                const uint8_t *rptr = data.data() + off;
                const uint8_t *const rend = rptr + rans_bytes;
                const uint8_t *eptr = rend;
                const uint8_t *const eend = data.data() + data.size();
                uint64_t eb_buf = 0;
                int eb_avail = 0;

                auto safe_eb32 = [&](int nbits) -> uint64_t {
                    if (nbits <= 0) return 0ULL;
                    if (eb_avail < nbits) {
                        if ((eend - eptr) >= 8) {
                            uint64_t const next = read_u64_le(eptr);
                            int const bytes = (63 - eb_avail) >> 3;
                            int const bbits = bytes << 3;
                            eb_buf |= (next & ((1ULL << bbits) - 1ULL)) << eb_avail;
                            eptr += bytes;
                            eb_avail += bbits;
                        } else {
                            while (eb_avail <= 55 && eptr < eend) {
                                eb_buf |= static_cast<uint64_t>(*eptr++) << eb_avail;
                                eb_avail += 8;
                            }
                        }
                        if (eb_avail < nbits) [[unlikely]] {
                            throw std::runtime_error("TAK-X ParametricGgdRans bitstream truncated");
                        }
                    }
                    uint64_t const mask = (nbits == 32) ? 0xFFFFFFFFULL : ((1ULL << nbits) - 1ULL);
                    uint64_t const val = eb_buf & mask;
                    eb_buf >>= nbits;
                    eb_avail -= nbits;
                    return val;
                };
                auto safe_eb = [&](int nbits) -> uint64_t {
                    if (nbits <= 32) return safe_eb32(nbits);
                    uint64_t const lo = safe_eb32(32);
                    uint64_t const hi = safe_eb32(nbits - 32);
                    return lo | (hi << 32);
                };

                const auto &dec_bank_sh = get_param_ggd_dec_slots(shape);
                auto rans_get = [&](uint32_t &st, int li) -> uint8_t {
                    uint32_t const slot = dec_bank_sh[static_cast<size_t>(li)][st & (kParamProbScale - 1u)];
                    uint8_t const sym = static_cast<uint8_t>(slot & 0xFFu);
                    uint32_t const freq = ((slot >> 8) & 0xFFFu) + 1u;
                    uint32_t const bias = slot >> 20;
                    st = freq * (st >> kParamProbBits) + bias;
                    while (st < kRansL) {
                        if (rptr >= rend) [[unlikely]]
                            throw std::runtime_error("TAK-X ParametricGgdRans underrun");
                        st = (st << 8) | static_cast<uint32_t>(*rptr++);
                    }
                    return sym;
                };

                int const base_len = len / 4;
                int const rem = len - 4 * base_len;
                std::array<uint64_t, 4> prev_qs{8ULL, 8ULL, 8ULL, 8ULL};

                if (mod_mode == 0u) {
                    std::vector<uint8_t> seg_kb(static_cast<size_t>(num_segs));
                    std::vector<uint8_t> seg_li(static_cast<size_t>(num_segs));
                    for (int b = 0; b < num_segs; ++b) {
                        int kb = 0, li = 0;
                        param_mode_to_kb_lut(seg_m[static_cast<size_t>(b)], kb, li);
                        seg_kb[static_cast<size_t>(b)] = static_cast<uint8_t>(kb);
                        seg_li[static_cast<size_t>(b)] = static_cast<uint8_t>(li);
                    }
                    uint32_t s0 = state[0], s1 = state[1], s2 = state[2], s3 = state[3];
                    auto decode_fast = [&](uint32_t &st, int idx) {
                        int const seg = idx >> seg_shift;
                        int const kb = seg_kb[static_cast<size_t>(seg)];
                        int const li = seg_li[static_cast<size_t>(seg)];
                        uint8_t const sym = rans_get(st, li);
                        uint64_t q = 0;
                        if (sym < 32u) {
                            q = sym;
                        } else if (sym < 44u) {
                            uint32_t const tidx = static_cast<uint32_t>(sym - 32u);
                            int const nb = 4 + static_cast<int>(tidx >> 1);
                            q = ((2ULL | (tidx & 1u)) << nb) | safe_eb(nb);
                        } else {
                            int const bw = static_cast<int>(safe_eb(6)) + 1;
                            q = safe_eb(bw);
                        }
                        uint64_t const lo = (kb > 0) ? safe_eb(kb) : 0ULL;
                        out[idx] = static_cast<OutT>(zigzag_decode((q << kb) | lo));
                    };
                    int const o1 = base_len;
                    int const o2 = 2 * base_len;
                    int const o3 = 3 * base_len;
                    for (int k = 0; k < base_len; ++k) {
                        decode_fast(s0, k);
                        decode_fast(s1, o1 + k);
                        decode_fast(s2, o2 + k);
                        decode_fast(s3, o3 + k);
                    }
                    for (int r = 0; r < rem; ++r) decode_fast(s3, 4 * base_len + r);
                } else {
                    auto parent_q4_t = [&](int idx) noexcept -> uint64_t {
                        uint64_t const u0 = std::min<uint64_t>(
                            zigzag_encode(static_cast<int64_t>(parent_res[idx > 0 ? (idx - 1) : 0])), 1ULL << 36);
                        uint64_t const u1 =
                            std::min<uint64_t>(zigzag_encode(static_cast<int64_t>(parent_res[idx])), 1ULL << 36);
                        uint64_t const u2 = std::min<uint64_t>(
                            zigzag_encode(static_cast<int64_t>(parent_res[(idx + 1 < len) ? (idx + 1) : (len - 1)])),
                            1ULL << 36);
                        return (u0 + 2ULL * u1 + u2) << 2;
                    };
                    auto decode_mod = [&](int l, int idx) {
                        int const base_m = seg_m[static_cast<size_t>(idx >> seg_shift)];
                        uint64_t const scaled_pe =
                            (mod_mode == 2u) ? ((parent_q4_t(idx) * static_cast<uint64_t>(par_gain) + 32ULL) >> 6)
                                             : 0ULL;
                        int const m = modulate_param_mode(base_m, mod_mode, prev_qs[static_cast<size_t>(l)], scaled_pe);
                        int kb = 0, li = 0;
                        param_mode_to_kb_lut(m, kb, li);
                        uint8_t const sym = rans_get(state[static_cast<size_t>(l)], li);
                        uint64_t q = 0;
                        if (sym < 32u) {
                            q = sym;
                        } else if (sym < 44u) {
                            uint32_t const tidx = static_cast<uint32_t>(sym - 32u);
                            int const nb = 4 + static_cast<int>(tidx >> 1);
                            q = ((2ULL | (tidx & 1u)) << nb) | safe_eb(nb);
                        } else {
                            int const bw = static_cast<int>(safe_eb(6)) + 1;
                            q = safe_eb(bw);
                        }
                        uint64_t const lo = (kb > 0) ? safe_eb(kb) : 0ULL;
                        out[idx] = static_cast<OutT>(zigzag_decode((q << kb) | lo));
                        prev_qs[static_cast<size_t>(l)] =
                            (prev_qs[static_cast<size_t>(l)] + std::min<uint64_t>(q, 1024ULL) + 1ULL) >> 1;
                    };
                    for (int k = 0; k < base_len; ++k) {
                        for (int l = 0; l < 4; ++l) decode_mod(l, l * base_len + k);
                    }
                    for (int r = 0; r < rem; ++r) decode_mod(3, 4 * base_len + r);
                }

                return data.size();
            }
            if (mode == ResidualMode::FastRans16) {
                if (off >= data.size()) throw std::runtime_error("TAK-X truncated FastRans16 flags");
                uint8_t const flags = data[off++];
                if ((flags & 0x80u) != 0u) throw std::runtime_error("TAK-X invalid FastRans16 reserved flags");
                int const shape = static_cast<int>(flags & 0x07u);
                int const seg_idx = static_cast<int>((flags >> 3) & 0x03u);
                uint8_t const mod_mode = static_cast<uint8_t>((flags >> 5) & 0x03u);
                if (mod_mode > 2u) throw std::runtime_error("TAK-X invalid FastRans16 mod_mode");

                uint8_t par_gain = 64u;
                if (mod_mode == 2u) {
                    if (parent_res == nullptr) {
                        throw std::runtime_error("TAK-X cross-channel FastRans16 missing parent channel");
                    }
                    if (off >= data.size()) throw std::runtime_error("TAK-X truncated FastRans16 par_gain");
                    par_gain = data[off++];
                    if (par_gain == 0u) throw std::runtime_error("TAK-X invalid zero FastRans16 par_gain");
                }

                if (data.size() - off < 2u) throw std::runtime_error("TAK-X truncated FastRans16 meta len");
                uint16_t const meta_bytes = read_u16_le(data.data() + off);
                off += 2u;
                if (static_cast<size_t>(meta_bytes) + 19u > data.size() - off) {
                    throw std::runtime_error("TAK-X truncated FastRans16 stream header");
                }

                int const seg_shift = 4 + (seg_idx & 3); // 16, 32, 64, 128
                int const seg_len = 1 << seg_shift;
                int const num_segs = (len + seg_len - 1) >> seg_shift;
                // Stack-allocate up to 1024 segments (16k..128k samples -> zero heap allocs!)
                uint8_t seg_m_stack[1024];
                std::vector<uint8_t> seg_m_heap;
                uint8_t *seg_m = seg_m_stack;
                if (num_segs > 1024) {
                    seg_m_heap.resize(static_cast<size_t>(num_segs));
                    seg_m = seg_m_heap.data();
                }
                {
                    FastBitReader mbr(data.subspan(off, meta_bytes));
                    int cur_m = static_cast<int>(mbr.read_bits(8));
                    seg_m[0] = static_cast<uint8_t>(cur_m);
                    for (int b = 1; b < num_segs; ++b) {
                        if (mbr.read_bits(1) == 1ULL) {
                            // stay
                        } else if (mbr.read_bits(1) == 1ULL) {
                            int const neg = static_cast<int>(mbr.read_bits(1));
                            cur_m += neg ? -1 : 1;
                        } else if (mbr.read_bits(1) == 1ULL) {
                            int const neg = static_cast<int>(mbr.read_bits(1));
                            cur_m += neg ? -2 : 2;
                        } else if (mbr.read_bits(1) == 1ULL) {
                            int const neg = static_cast<int>(mbr.read_bits(1));
                            int const mag = 3 + static_cast<int>(mbr.read_bits(2));
                            cur_m += neg ? -mag : mag;
                        } else {
                            cur_m = static_cast<int>(mbr.read_bits(8));
                        }
                        if (cur_m < 0 || cur_m > 255) {
                            throw std::runtime_error("TAK-X invalid FastRans16 mode transition");
                        }
                        seg_m[b] = static_cast<uint8_t>(cur_m);
                    }
                }
                off += meta_bytes;

                uint32_t const rans_words = read_u24_le(data.data() + off);
                off += 3u;
                size_t const rans_bytes = static_cast<size_t>(rans_words) * 2u;
                uint32_t s0 = read_u32_le(data.data() + off + 0u);
                uint32_t s1 = read_u32_le(data.data() + off + 4u);
                uint32_t s2 = read_u32_le(data.data() + off + 8u);
                uint32_t s3 = read_u32_le(data.data() + off + 12u);
                if (s0 < kRans16L || s1 < kRans16L || s2 < kRans16L || s3 < kRans16L) {
                    throw std::runtime_error("TAK-X invalid FastRans16 initial state");
                }
                off += 16u;
                if (rans_bytes > data.size() - off) {
                    throw std::runtime_error("TAK-X truncated FastRans16 payload");
                }

                const uint8_t *rptr = data.data() + off;
                const uint8_t *const rend = rptr + rans_bytes;
                const uint8_t *eptr = rend;
                const uint8_t *const eend = data.data() + data.size();
                uint64_t eb_buf = 0;
                int eb_avail = 0;

                auto safe_eb32 = [&](int nbits) -> uint64_t {
                    if (nbits <= 0) return 0ULL;
                    if (eb_avail < nbits) {
                        if ((eend - eptr) >= 8) {
                            uint64_t const next = read_u64_le(eptr);
                            int const bytes = (63 - eb_avail) >> 3;
                            int const bbits = bytes << 3;
                            eb_buf |= (next & ((1ULL << bbits) - 1ULL)) << eb_avail;
                            eptr += bytes;
                            eb_avail += bbits;
                        } else {
                            while (eb_avail <= 55 && eptr < eend) {
                                eb_buf |= static_cast<uint64_t>(*eptr++) << eb_avail;
                                eb_avail += 8;
                            }
                        }
                        if (eb_avail < nbits) [[unlikely]] {
                            throw std::runtime_error("TAK-X FastRans16 bitstream truncated");
                        }
                    }
                    uint64_t const mask = (nbits == 32) ? 0xFFFFFFFFULL : ((1ULL << nbits) - 1ULL);
                    uint64_t const val = eb_buf & mask;
                    eb_buf >>= nbits;
                    eb_avail -= nbits;
                    return val;
                };
                auto safe_eb = [&](int nbits) -> uint64_t {
                    if (nbits <= 32) return safe_eb32(nbits);
                    uint64_t const lo = safe_eb32(32);
                    uint64_t const hi = safe_eb32(nbits - 32);
                    return lo | (hi << 32);
                };

                auto safe_rans16 = [&](uint32_t &st, const uint32_t *lut) -> uint32_t {
                    uint32_t const slot = lut[st & (kFastProbScale - 1u)];
                    uint32_t const sym = slot & 31u;
                    uint32_t const freq = ((slot >> 5) & 2047u) + 1u;
                    uint32_t const bias = slot >> 16;
                    st = freq * (st >> kFastProbBits) + bias;
                    if (st < kRans16L) {
                        if ((rend - rptr) < 2) [[unlikely]]
                            throw std::runtime_error("TAK-X FastRans16 underrun");
                        st = (st << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                        rptr += 2;
                    }
                    return sym;
                };

                auto safe_finish = [&](uint32_t sym, int kb) -> OutT {
                    uint64_t q = 0;
                    if (sym < 16u) {
                        q = sym;
                    } else if (sym < 24u) {
                        uint32_t const tidx = sym - 16u;
                        int const nb = 3 + static_cast<int>(tidx >> 1);
                        q = ((2ULL | (tidx & 1u)) << nb) | safe_eb(nb);
                    } else {
                        int const bw = static_cast<int>(safe_eb(6)) + 1;
                        q = safe_eb(bw);
                    }
                    uint64_t const lo = (kb > 0) ? safe_eb(kb) : 0ULL;
                    uint64_t const mag = (q << kb) | lo;
                    uint64_t const neg = (mag != 0ULL) ? safe_eb(1) : 0ULL;
                    return static_cast<OutT>((mag ^ (0ULL - neg)) + neg);
                };

                const auto &dec_bank = get_fast_ggd_dec_slots(shape);

                if (mod_mode == 0u) {
                    // Ultra-fast segment-hoisted 4-way contiguous 16-bit-renorm loop.
                    // All 4 lanes share one 8 KiB L1-resident LUT across the entire segment.
                    for (int b = 0; b < num_segs; ++b) {
                        int const seg_s0 = b << seg_shift;
                        int const seg_s1 = std::min(len, seg_s0 + seg_len);
                        int kb = 0, li = 0;
                        fast_mode_to_kb_lut(static_cast<int>(seg_m[b]), kb, li);
                        const uint32_t *__restrict lut = dec_bank[static_cast<size_t>(li)].data();
                        uint64_t const lo_mask = (1ULL << kb) - 1ULL;

                        int i = seg_s0;
                        for (; i + 3 < seg_s1 && (rend - rptr) >= 8 && (eend - eptr) >= 32; i += 4) {
                            uint32_t const sl0 = lut[s0 & 2047u];
                            uint32_t const sl1 = lut[s1 & 2047u];
                            uint32_t const sl2 = lut[s2 & 2047u];
                            uint32_t const sl3 = lut[s3 & 2047u];
                            s0 = (((sl0 >> 5) & 2047u) + 1u) * (s0 >> 11) + (sl0 >> 16);
                            s1 = (((sl1 >> 5) & 2047u) + 1u) * (s1 >> 11) + (sl1 >> 16);
                            s2 = (((sl2 >> 5) & 2047u) + 1u) * (s2 >> 11) + (sl2 >> 16);
                            s3 = (((sl3 >> 5) & 2047u) + 1u) * (s3 >> 11) + (sl3 >> 16);
                            if (s0 < kRans16L) {
                                s0 = (s0 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }
                            if (s1 < kRans16L) {
                                s1 = (s1 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }
                            if (s2 < kRans16L) {
                                s2 = (s2 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }
                            if (s3 < kRans16L) {
                                s3 = (s3 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }

                            uint32_t const y0 = sl0 & 31u;
                            uint32_t const y1 = sl1 & 31u;
                            uint32_t const y2 = sl2 & 31u;
                            uint32_t const y3 = sl3 & 31u;

                            if (((y0 < 24u) & (y1 < 24u) & (y2 < 24u) & (y3 < 24u)) != 0) [[likely]] {
                                auto fast_finish_noesc = [&](uint32_t sym) noexcept -> OutT {
                                    if (eb_avail < 37) {
                                        int const bytes = (63 - eb_avail) >> 3;
                                        uint64_t const next = read_u64_le(eptr);
                                        int const bbits = bytes << 3;
                                        eb_buf |= (next & ((1ULL << bbits) - 1ULL)) << eb_avail;
                                        eptr += bytes;
                                        eb_avail += bbits;
                                    }
                                    uint64_t q = sym;
                                    if (sym >= 16u) [[unlikely]] {
                                        uint32_t const tidx = sym - 16u;
                                        int const nb = 3 + static_cast<int>(tidx >> 1);
                                        uint64_t const ex = eb_buf & ((1ULL << nb) - 1ULL);
                                        eb_buf >>= nb;
                                        eb_avail -= nb;
                                        q = ((2ULL | (tidx & 1u)) << nb) | ex;
                                    }
                                    uint64_t const lo = eb_buf & lo_mask;
                                    eb_buf >>= kb;
                                    eb_avail -= kb;
                                    uint64_t const mag = (q << kb) | lo;
                                    uint64_t const nz = static_cast<uint64_t>(mag != 0ULL);
                                    uint64_t const neg = eb_buf & nz;
                                    eb_buf >>= nz;
                                    eb_avail -= static_cast<int>(nz);
                                    return static_cast<OutT>((mag ^ (0ULL - neg)) + neg);
                                };
                                out[i + 0] = fast_finish_noesc(y0);
                                out[i + 1] = fast_finish_noesc(y1);
                                out[i + 2] = fast_finish_noesc(y2);
                                out[i + 3] = fast_finish_noesc(y3);
                            } else {
                                out[i + 0] = safe_finish(y0, kb);
                                out[i + 1] = safe_finish(y1, kb);
                                out[i + 2] = safe_finish(y2, kb);
                                out[i + 3] = safe_finish(y3, kb);
                            }
                        }

                        uint32_t st_arr[4] = {s0, s1, s2, s3};
                        for (; i < seg_s1; ++i) {
                            uint32_t const sym = safe_rans16(st_arr[i & 3], lut);
                            out[i] = safe_finish(sym, kb);
                        }
                        s0 = st_arr[0];
                        s1 = st_arr[1];
                        s2 = st_arr[2];
                        s3 = st_arr[3];
                    }
                } else if (mod_mode == 1u) {
                    uint32_t e0 = 4u, e1 = 4u, e2 = 4u, e3 = 4u;
                    auto finish_noesc_kb = [&](uint32_t sym, int kb, uint64_t &q_out) noexcept -> OutT {
                        if (eb_avail < 37) {
                            int const bytes = (63 - eb_avail) >> 3;
                            uint64_t const next = read_u64_le(eptr);
                            int const bbits = bytes << 3;
                            eb_buf |= (next & ((1ULL << bbits) - 1ULL)) << eb_avail;
                            eptr += bytes;
                            eb_avail += bbits;
                        }
                        uint64_t q = sym;
                        if (sym >= 16u) [[unlikely]] {
                            uint32_t const tidx = sym - 16u;
                            int const nb = 3 + static_cast<int>(tidx >> 1);
                            uint64_t const ex = eb_buf & ((1ULL << nb) - 1ULL);
                            eb_buf >>= nb;
                            eb_avail -= nb;
                            q = ((2ULL | (tidx & 1u)) << nb) | ex;
                        }
                        q_out = q;
                        uint64_t const lo = eb_buf & ((1ULL << kb) - 1ULL);
                        eb_buf >>= kb;
                        eb_avail -= kb;
                        uint64_t const mag = (q << kb) | lo;
                        uint64_t const nz = static_cast<uint64_t>(mag != 0ULL);
                        uint64_t const neg = eb_buf & nz;
                        eb_buf >>= nz;
                        eb_avail -= static_cast<int>(nz);
                        return static_cast<OutT>((mag ^ (0ULL - neg)) + neg);
                    };
                    auto safe_finish_q = [&](uint32_t sym, int kb, uint64_t &q_out) -> OutT {
                        uint64_t q = 0;
                        if (sym < 16u) {
                            q = sym;
                        } else if (sym < 24u) {
                            uint32_t const tidx = sym - 16u;
                            int const nb = 3 + static_cast<int>(tidx >> 1);
                            q = ((2ULL | (tidx & 1u)) << nb) | safe_eb(nb);
                        } else {
                            int const bw = static_cast<int>(safe_eb(6)) + 1;
                            q = safe_eb(bw);
                        }
                        q_out = q;
                        uint64_t const lo = (kb > 0) ? safe_eb(kb) : 0ULL;
                        uint64_t const mag = (q << kb) | lo;
                        uint64_t const neg = (mag != 0ULL) ? safe_eb(1) : 0ULL;
                        return static_cast<OutT>((mag ^ (0ULL - neg)) + neg);
                    };
                    for (int b = 0; b < num_segs; ++b) {
                        int const seg_s0 = b << seg_shift;
                        int const seg_s1 = std::min(len, seg_s0 + seg_len);
                        int const base_m = static_cast<int>(seg_m[b]);
                        int kb_tab[13];
                        const uint32_t *lut_tab[13];
                        for (uint32_t e = 0; e <= 12u; ++e) {
                            int kb = 0, li = 0;
                            fast_mode_to_kb_lut(modulate_fast_mode(base_m, 1u, e, 0ULL), kb, li);
                            kb_tab[e] = kb;
                            lut_tab[e] = dec_bank[static_cast<size_t>(li)].data();
                        }
                        int i = seg_s0;
                        for (; i + 3 < seg_s1 && (rend - rptr) >= 8 && (eend - eptr) >= 32; i += 4) {
                            uint32_t const idx0 = (e0 < 12u) ? e0 : 12u;
                            uint32_t const idx1 = (e1 < 12u) ? e1 : 12u;
                            uint32_t const idx2 = (e2 < 12u) ? e2 : 12u;
                            uint32_t const idx3 = (e3 < 12u) ? e3 : 12u;
                            int const kb0 = kb_tab[idx0], kb1 = kb_tab[idx1], kb2 = kb_tab[idx2], kb3 = kb_tab[idx3];

                            uint32_t const sl0 = lut_tab[idx0][s0 & 2047u];
                            uint32_t const sl1 = lut_tab[idx1][s1 & 2047u];
                            uint32_t const sl2 = lut_tab[idx2][s2 & 2047u];
                            uint32_t const sl3 = lut_tab[idx3][s3 & 2047u];
                            s0 = (((sl0 >> 5) & 2047u) + 1u) * (s0 >> 11) + (sl0 >> 16);
                            s1 = (((sl1 >> 5) & 2047u) + 1u) * (s1 >> 11) + (sl1 >> 16);
                            s2 = (((sl2 >> 5) & 2047u) + 1u) * (s2 >> 11) + (sl2 >> 16);
                            s3 = (((sl3 >> 5) & 2047u) + 1u) * (s3 >> 11) + (sl3 >> 16);
                            if (s0 < kRans16L) {
                                s0 = (s0 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }
                            if (s1 < kRans16L) {
                                s1 = (s1 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }
                            if (s2 < kRans16L) {
                                s2 = (s2 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }
                            if (s3 < kRans16L) {
                                s3 = (s3 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }

                            uint32_t const y0 = sl0 & 31u, y1 = sl1 & 31u, y2 = sl2 & 31u, y3 = sl3 & 31u;
                            uint64_t q0 = 0, q1 = 0, q2 = 0, q3 = 0;
                            if (((y0 < 24u) & (y1 < 24u) & (y2 < 24u) & (y3 < 24u)) != 0) [[likely]] {
                                out[i + 0] = finish_noesc_kb(y0, kb0, q0);
                                out[i + 1] = finish_noesc_kb(y1, kb1, q1);
                                out[i + 2] = finish_noesc_kb(y2, kb2, q2);
                                out[i + 3] = finish_noesc_kb(y3, kb3, q3);
                            } else {
                                out[i + 0] = safe_finish_q(y0, kb0, q0);
                                out[i + 1] = safe_finish_q(y1, kb1, q1);
                                out[i + 2] = safe_finish_q(y2, kb2, q2);
                                out[i + 3] = safe_finish_q(y3, kb3, q3);
                            }
                            e0 = (e0 + static_cast<uint32_t>(std::min<uint64_t>(q0, 512ULL)) + 1u) >> 1;
                            e1 = (e1 + static_cast<uint32_t>(std::min<uint64_t>(q1, 512ULL)) + 1u) >> 1;
                            e2 = (e2 + static_cast<uint32_t>(std::min<uint64_t>(q2, 512ULL)) + 1u) >> 1;
                            e3 = (e3 + static_cast<uint32_t>(std::min<uint64_t>(q3, 512ULL)) + 1u) >> 1;
                        }
                        uint32_t st_arr[4] = {s0, s1, s2, s3};
                        uint32_t ea[4] = {e0, e1, e2, e3};
                        for (; i < seg_s1; ++i) {
                            int const lane = i & 3;
                            uint32_t const idx = (ea[lane] < 12u) ? ea[lane] : 12u;
                            uint32_t const sym = safe_rans16(st_arr[lane], lut_tab[idx]);
                            uint64_t q = 0;
                            out[i] = safe_finish_q(sym, kb_tab[idx], q);
                            ea[lane] = (ea[lane] + static_cast<uint32_t>(std::min<uint64_t>(q, 512ULL)) + 1u) >> 1;
                        }
                        s0 = st_arr[0];
                        s1 = st_arr[1];
                        s2 = st_arr[2];
                        s3 = st_arr[3];
                        e0 = ea[0];
                        e1 = ea[1];
                        e2 = ea[2];
                        e3 = ea[3];
                    }
                } else {
                    // mod_mode == 2u: segment-hoisted 4-lane cross-channel parent envelope modulation.
                    auto finish_noesc_kb = [&](uint32_t sym, int kb) noexcept -> OutT {
                        if (eb_avail < 37) {
                            int const bytes = (63 - eb_avail) >> 3;
                            uint64_t const next = read_u64_le(eptr);
                            int const bbits = bytes << 3;
                            eb_buf |= (next & ((1ULL << bbits) - 1ULL)) << eb_avail;
                            eptr += bytes;
                            eb_avail += bbits;
                        }
                        uint64_t q = sym;
                        if (sym >= 16u) [[unlikely]] {
                            uint32_t const tidx = sym - 16u;
                            int const nb = 3 + static_cast<int>(tidx >> 1);
                            uint64_t const ex = eb_buf & ((1ULL << nb) - 1ULL);
                            eb_buf >>= nb;
                            eb_avail -= nb;
                            q = ((2ULL | (tidx & 1u)) << nb) | ex;
                        }
                        uint64_t const lo = eb_buf & ((1ULL << kb) - 1ULL);
                        eb_buf >>= kb;
                        eb_avail -= kb;
                        uint64_t const mag = (q << kb) | lo;
                        uint64_t const nz = static_cast<uint64_t>(mag != 0ULL);
                        uint64_t const neg = eb_buf & nz;
                        eb_buf >>= nz;
                        eb_avail -= static_cast<int>(nz);
                        return static_cast<OutT>((mag ^ (0ULL - neg)) + neg);
                    };
                    auto abs_par = [](OutT v) noexcept -> uint64_t {
                        int64_t const v64 = static_cast<int64_t>(v);
                        return std::min<uint64_t>(
                            (v64 < 0) ? (0ULL - static_cast<uint64_t>(v64)) : static_cast<uint64_t>(v64), 1ULL << 36);
                    };
                    uint64_t const pgain = static_cast<uint64_t>(par_gain);
                    for (int b = 0; b < num_segs; ++b) {
                        int const seg_s0 = b << seg_shift;
                        int const seg_s1 = std::min(len, seg_s0 + seg_len);
                        int const base_m = static_cast<int>(seg_m[b]);
                        uint64_t const ref_q4 = fast_mode_mu_q4(base_m);
                        uint64_t const t_hi4 = ref_q4 << 1;
                        uint64_t const t_hi2 = ref_q4 + (ref_q4 >> 1);
                        uint64_t const t_hi1 = ref_q4 + (ref_q4 >> 2);
                        uint64_t const t_lo1_rhs = ref_q4 << 1;
                        // Precompute the 7 possible (kb, lut) outcomes once per segment.
                        // Slots: 0=base, 1=+1, 2=+2, 3=+4, 4=-1, 5=-2, 6=-3
                        static constexpr int kDeltas[7] = {0, 1, 2, 4, -1, -2, -3};
                        int kb_tab[7];
                        const uint32_t *lut_tab[7];
                        for (int k = 0; k < 7; ++k) {
                            int const mk = std::clamp(base_m + kDeltas[k], 0, 255);
                            int kb = 0, li = 0;
                            fast_mode_to_kb_lut(mk, kb, li);
                            kb_tab[k] = kb;
                            lut_tab[k] = dec_bank[static_cast<size_t>(li)].data();
                        }
                        auto pick_slot = [&](uint64_t sp) noexcept -> int {
                            if (sp > t_hi1) {
                                if (sp > t_hi4) return 3;
                                return (sp > t_hi2) ? 2 : 1;
                            }
                            if (sp * 3ULL < t_lo1_rhs && base_m >= 4) {
                                if ((sp << 1) < ref_q4 && base_m >= 6) {
                                    return ((sp << 2) < ref_q4 && base_m >= 8) ? 6 : 5;
                                }
                                return 4;
                            }
                            return 0;
                        };

                        int i = seg_s0;
                        for (; i + 3 < seg_s1 && (rend - rptr) >= 8 && (eend - eptr) >= 32; i += 4) {
                            uint64_t p0, p1, p2, p3;
                            if (i > 0 && i + 4 < len) [[likely]] {
                                uint64_t const am1 = abs_par(parent_res[i - 1]);
                                uint64_t const a0 = abs_par(parent_res[i + 0]);
                                uint64_t const a1 = abs_par(parent_res[i + 1]);
                                uint64_t const a2 = abs_par(parent_res[i + 2]);
                                uint64_t const a3 = abs_par(parent_res[i + 3]);
                                uint64_t const a4 = abs_par(parent_res[i + 4]);
                                p0 = (((am1 + (a0 << 1) + a1) << 2) * pgain + 32ULL) >> 6;
                                p1 = (((a0 + (a1 << 1) + a2) << 2) * pgain + 32ULL) >> 6;
                                p2 = (((a1 + (a2 << 1) + a3) << 2) * pgain + 32ULL) >> 6;
                                p3 = (((a2 + (a3 << 1) + a4) << 2) * pgain + 32ULL) >> 6;
                            } else {
                                p0 = (fast_parent_env_q4_at(parent_res, len, i + 0) * pgain + 32ULL) >> 6;
                                p1 = (fast_parent_env_q4_at(parent_res, len, i + 1) * pgain + 32ULL) >> 6;
                                p2 = (fast_parent_env_q4_at(parent_res, len, i + 2) * pgain + 32ULL) >> 6;
                                p3 = (fast_parent_env_q4_at(parent_res, len, i + 3) * pgain + 32ULL) >> 6;
                            }
                            int const k0 = pick_slot(p0), k1 = pick_slot(p1), k2 = pick_slot(p2), k3 = pick_slot(p3);
                            int const kb0 = kb_tab[k0], kb1 = kb_tab[k1], kb2 = kb_tab[k2], kb3 = kb_tab[k3];

                            uint32_t const sl0 = lut_tab[k0][s0 & 2047u];
                            uint32_t const sl1 = lut_tab[k1][s1 & 2047u];
                            uint32_t const sl2 = lut_tab[k2][s2 & 2047u];
                            uint32_t const sl3 = lut_tab[k3][s3 & 2047u];
                            s0 = (((sl0 >> 5) & 2047u) + 1u) * (s0 >> 11) + (sl0 >> 16);
                            s1 = (((sl1 >> 5) & 2047u) + 1u) * (s1 >> 11) + (sl1 >> 16);
                            s2 = (((sl2 >> 5) & 2047u) + 1u) * (s2 >> 11) + (sl2 >> 16);
                            s3 = (((sl3 >> 5) & 2047u) + 1u) * (s3 >> 11) + (sl3 >> 16);
                            if (s0 < kRans16L) {
                                s0 = (s0 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }
                            if (s1 < kRans16L) {
                                s1 = (s1 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }
                            if (s2 < kRans16L) {
                                s2 = (s2 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }
                            if (s3 < kRans16L) {
                                s3 = (s3 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }

                            uint32_t const y0 = sl0 & 31u, y1 = sl1 & 31u, y2 = sl2 & 31u, y3 = sl3 & 31u;
                            if (((y0 < 24u) & (y1 < 24u) & (y2 < 24u) & (y3 < 24u)) != 0) [[likely]] {
                                out[i + 0] = finish_noesc_kb(y0, kb0);
                                out[i + 1] = finish_noesc_kb(y1, kb1);
                                out[i + 2] = finish_noesc_kb(y2, kb2);
                                out[i + 3] = finish_noesc_kb(y3, kb3);
                            } else {
                                out[i + 0] = safe_finish(y0, kb0);
                                out[i + 1] = safe_finish(y1, kb1);
                                out[i + 2] = safe_finish(y2, kb2);
                                out[i + 3] = safe_finish(y3, kb3);
                            }
                        }
                        uint32_t st_arr[4] = {s0, s1, s2, s3};
                        for (; i < seg_s1; ++i) {
                            uint64_t const sp = (fast_parent_env_q4_at(parent_res, len, i) * pgain + 32ULL) >> 6;
                            int const kk = pick_slot(sp);
                            uint32_t const sym = safe_rans16(st_arr[i & 3], lut_tab[kk]);
                            out[i] = safe_finish(sym, kb_tab[kk]);
                        }
                        s0 = st_arr[0];
                        s1 = st_arr[1];
                        s2 = st_arr[2];
                        s3 = st_arr[3];
                    }
                }
                return data.size();
            }

            throw std::runtime_error("TAK-X unknown residual entropy mode");
        }

        // Public int64_t residual decoder entry point.
        inline size_t decode_residuals(std::span<const uint8_t> data, int64_t *out, int len,
                                       const int64_t *parent_res = nullptr) {
            return decode_residuals_impl<int64_t>(data, out, len, parent_res);
        }

    } // namespace rans
} // namespace takx

#endif // TAKX_RANS_HPP
