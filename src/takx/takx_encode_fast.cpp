// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
//
// Preset 0 computes its predictors once instead of searching for them. 16- and 24-bit stereo frames are written here
// from end to end; for other formats the path of the other presets takes the fit and the cost of a channel from this
// file.
//
// Floating point serves the fit and the comparisons only: double precision, sums in eight lanes that are added in a
// fixed order, no fused multiply-add. Every processor makes the same decisions, with and without vector instructions.
#include "takx/simd_primitives.hpp"
#include "takx_predictor_internal.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#if TAK_X86_SIMD && (defined(__clang__) || defined(__GNUC__))
#define TAKX_FAST_AVX2 __attribute__((target("avx2")))
#define TAKX_FAST_BMI2 __attribute__((target("avx2,bmi,bmi2")))
#else
#define TAKX_FAST_AVX2
#define TAKX_FAST_BMI2
#endif
// The coder's loops are inlined into functions for different processors, so that the compiler uses their shifts.
#if defined(_MSC_VER) && !defined(__clang__)
#define TAKX_FAST_INLINE __forceinline
#else
#define TAKX_FAST_INLINE inline __attribute__((always_inline))
#endif

namespace takx::detail {

    namespace {
        constexpr int kOrder = kFastFitMaxOrder;
        constexpr uint8_t kGrid = 0u;
        constexpr int kQbits = 13;
        constexpr int kSegment = 128;   // samples that share one scale
        constexpr int kSegmentCode = 3; // its code in the residual block
        constexpr int kMaxSegments = 512;
        constexpr int kScales = 24;
        constexpr int kSymbolSlots = 32;
        constexpr int kUsualShape = 5;
        constexpr int kShapeTolerance = 1;
        constexpr std::array<int, 1> kShortOrders{1}; // tried when the shape is unusual
        constexpr int kMinFrame = 1024;
        // The signals (0 left, 1 right, 2 mid, 3 side) of the two channels in each stereo mode.
        constexpr std::array<std::array<uint8_t, 2>, 4> kModeSignals{{{0, 1}, {0, 3}, {1, 3}, {2, 3}}};
        constexpr size_t kPad = 64u; // zeros before and after a windowed signal

        // =========================================================================
        // The coder's loops
        // =========================================================================
        struct EncoderSymbol {
            uint64_t reciprocal = 0u; // 2^43 / frequency, rounded up: exact for every state below frequency * 2^21
            uint32_t limit = 0u;      // states from here on give 16 bits first
            uint32_t start = 0u;
            uint32_t rest = 0u; // 2^11 - frequency
        };

        // Writes up to 57 bits at a time; the buffer needs eight bytes more than the bits take.
        class BitSink {
          public:
            explicit BitSink(uint8_t *out) noexcept : begin_(out), out_(out) {}

            TAKX_FAST_INLINE void put(uint64_t value, uint32_t bits) noexcept {
                acc_ |= value << count_;
                count_ += bits;
                store();
                out_ += count_ >> 3;
                acc_ >>= count_ & ~7u;
                count_ &= 7u;
            }

            [[nodiscard]] size_t finish() noexcept {
                store();
                return static_cast<size_t>(out_ - begin_) + ((count_ + 7u) >> 3);
            }

          private:
            TAKX_FAST_INLINE void store() noexcept {
                if constexpr (std::endian::native == std::endian::little) {
                    std::memcpy(out_, &acc_, sizeof(acc_));
                } else {
                    for (size_t i = 0; i < sizeof(acc_); ++i) out_[i] = static_cast<uint8_t>(acc_ >> (8u * i));
                }
            }

            uint8_t *begin_;
            uint8_t *out_;
            uint64_t acc_ = 0u;
            uint32_t count_ = 0u;
        };

        TAKX_FAST_INLINE uint32_t encode_step(uint32_t state, const EncoderSymbol &e, uint16_t *&words) noexcept {
            uint32_t const give = state >= e.limit ? 1u : 0u;
            words[-1] = static_cast<uint16_t>(state);
            words -= give;
            state >>= give << 4;
            uint32_t const quotient = static_cast<uint32_t>((state * e.reciprocal) >> 43);
            return state + e.start + quotient * e.rest;
        }

        // The magnitudes of one segment, and what the coder needs to know of it
        struct Segment {
            const int32_t *values;
            const uint32_t *magnitudes;
            int length;
            uint32_t low;  // low bits that are stored as they are
            uint32_t base; // first symbol of the scale
            uint32_t largest;
            const uint16_t *tokens; // symbol, and the number of extra bits << 8, of each value below 256
        };

        TAKX_FAST_INLINE void write_tokens_loop(const Segment &seg, int from, uint16_t *symbols,
                                                BitSink &extra) noexcept {
            BitSink out = extra; // in registers
            uint32_t const low = seg.low, low_mask = (1u << low) - 1u, base = seg.base;
            bool const short_tokens = (seg.largest >> low) < 256u;
            for (int i = from; i < seg.length; ++i) {
                uint32_t const v = seg.magnitudes[i], q = v >> low;
                uint32_t const sign = static_cast<uint32_t>(seg.values[i]) >> 31;
                uint32_t const has_sign = v != 0u ? 1u : 0u;
                if (short_tokens || q < 256u) {
                    uint32_t const token = seg.tokens[q], more = token >> 8;
                    symbols[i] = static_cast<uint16_t>(base | (token & 0xFFu));
                    uint64_t const bits = (q & ((1u << more) - 1u)) | (static_cast<uint64_t>(v & low_mask) << more) |
                                          (static_cast<uint64_t>(sign) << (more + low));
                    out.put(bits, more + low + has_sign);
                } else {
                    uint32_t const width = 32u - static_cast<uint32_t>(std::countl_zero(q));
                    symbols[i] = static_cast<uint16_t>(base | 24u);
                    out.put((width - 1u) | (static_cast<uint64_t>(q) << 6), 6u + width);
                    out.put((v & low_mask) | (static_cast<uint64_t>(sign) << low), low + has_sign);
                }
            }
            extra = out;
        }

        // Codes the symbols from the last to the first and returns the start of the words, which grow downwards.
        TAKX_FAST_INLINE uint16_t *write_symbols_loop(const uint16_t *symbols, int n, const EncoderSymbol *table,
                                                      uint16_t *words, uint32_t *state) noexcept {
            int i = n - 1;
            for (; i >= 0 && (i & 3) != 3; --i) state[i & 3] = encode_step(state[i & 3], table[symbols[i]], words);
            uint32_t s0 = state[0], s1 = state[1], s2 = state[2], s3 = state[3];
            for (; i >= 3; i -= 4) {
                s3 = encode_step(s3, table[symbols[i]], words);
                s2 = encode_step(s2, table[symbols[i - 1]], words);
                s1 = encode_step(s1, table[symbols[i - 2]], words);
                s0 = encode_step(s0, table[symbols[i - 3]], words);
            }
            state[0] = s0;
            state[1] = s1;
            state[2] = s2;
            state[3] = s3;
            return words;
        }

        // =========================================================================
        // Kernels: the same results in portable C++, AVX2, and NEON
        // =========================================================================
        struct Kernels {
            uint32_t (*read16)(const uint8_t *pcm, int n, int32_t *l, int32_t *r); // returns all sample values, ORed
            uint32_t (*read24)(const uint8_t *pcm, int n, int32_t *l, int32_t *r);
            int32_t (*mid_side)(const int32_t *l, const int32_t *r, int n, int32_t *m, int32_t *s); // largest |value|
            void (*window)(const int32_t *x, const double *w, int n, double *out);
            void (*autocorr)(const double *x, int n, int max_lag, double *r);
            void (*residual16)(const int32_t *x, int n, const int32_t *c, int order, int32_t *out);
            void (*residual32)(const int32_t *x, int n, const int32_t *c, int order, int32_t *out);
            bool (*residual64)(const int32_t *x, int n, const int32_t *c, int order, int32_t *out); // false: see kFar
            uint64_t (*magnitudes)(const int32_t *r, uint32_t *a,
                                   uint32_t &largest);    // of one segment; returns their sum
            uint64_t (*sum_magnitudes)(const int32_t *r); // of one segment
            void (*write_tokens)(const Segment &seg, uint16_t *symbols, BitSink &extra);
            uint16_t *(*write_symbols)(const uint16_t *symbols, int n, const EncoderSymbol *table, uint16_t *words,
                                       uint32_t *state);
        };

        int32_t sample16(const uint8_t *p) noexcept {
            return static_cast<int16_t>(rans::read_u16_le(p));
        }

        int32_t sample24(const uint8_t *p) noexcept {
            return static_cast<int32_t>(rans::read_u24_le(p) << 8) >> 8;
        }

        template <int Bytes> uint32_t read_from(const uint8_t *pcm, int i, int n, int32_t *l, int32_t *r) noexcept {
            uint32_t used = 0u;
            for (; i < n; ++i) {
                const uint8_t *p = pcm + static_cast<size_t>(i) * (size_t{2} * size_t{Bytes});
                l[i] = Bytes == 2 ? sample16(p) : sample24(p);
                r[i] = Bytes == 2 ? sample16(p + Bytes) : sample24(p + Bytes);
                used |= static_cast<uint32_t>(l[i]) | static_cast<uint32_t>(r[i]);
            }
            return used;
        }

        int32_t mid_side_from(const int32_t *l, const int32_t *r, int i, int n, int32_t *m, int32_t *s) noexcept {
            int32_t peak = 0;
            for (; i < n; ++i) {
                s[i] = l[i] - r[i];
                m[i] = r[i] + (s[i] >> 1);
                peak = std::max({peak, std::abs(l[i]), std::abs(r[i]), std::abs(s[i])});
            }
            return peak;
        }

        // False when a prediction is not below 2^30: then its difference from a sample may leave 32 bits.
        constexpr int64_t kFar = int64_t{1} << (30 + kQbits);
        bool residual_from(const int32_t *x, int i, int n, const int32_t *c, int order, int32_t *out) noexcept {
            uint64_t over = 0u;
            for (; i < n; ++i) {
                int64_t sum = int64_t{1} << (kQbits - 1);
                const int32_t *h = x + (i - order);
                for (int j = 0; j < order; ++j) sum += static_cast<int64_t>(c[j]) * h[j];
                out[i] = static_cast<int32_t>(x[i] - (sum >> kQbits));
                over |= static_cast<uint64_t>(sum + kFar) >> (31 + kQbits);
            }
            return over == 0u;
        }

        uint32_t read16_portable(const uint8_t *pcm, int n, int32_t *l, int32_t *r) {
            return read_from<2>(pcm, 0, n, l, r);
        }

        uint32_t read24_portable(const uint8_t *pcm, int n, int32_t *l, int32_t *r) {
            return read_from<3>(pcm, 0, n, l, r);
        }

        int32_t mid_side_portable(const int32_t *l, const int32_t *r, int n, int32_t *m, int32_t *s) {
            return mid_side_from(l, r, 0, n, m, s);
        }

        void window_portable(const int32_t *x, const double *w, int n, double *out) {
            for (int i = 0; i < n; ++i) out[i] = static_cast<double>(x[i]) * w[i];
        }

        void autocorr_portable(const double *x, int n, int max_lag, double *r) {
            for (int lag = 0; lag <= max_lag; ++lag) {
                double t[8]{};
                const double *y = x - lag;
                for (int i = 0; i < n; i += 8) {
                    for (int j = 0; j < 8; ++j) t[j] += x[i + j] * y[i + j];
                }
                r[lag] = ((t[0] + t[4]) + (t[1] + t[5])) + ((t[2] + t[6]) + (t[3] + t[7]));
            }
        }

        void residual32_portable(const int32_t *x, int n, const int32_t *c, int order, int32_t *out) {
            int i = order;
            for (; i + 16 <= n; i += 16) {
                uint32_t sum[16];
                for (uint32_t &v : sum) v = 1u << (kQbits - 1);
                const int32_t *h = x + (i - order);
                for (int j = 0; j < order; ++j) {
                    uint32_t const cj = static_cast<uint32_t>(c[j]);
                    for (int k = 0; k < 16; ++k) sum[k] += cj * static_cast<uint32_t>(h[j + k]);
                }
                for (int k = 0; k < 16; ++k) out[i + k] = x[i + k] - (static_cast<int32_t>(sum[k]) >> kQbits);
            }
            residual_from(x, i, n, c, order, out);
        }

        bool residual64_portable(const int32_t *x, int n, const int32_t *c, int order, int32_t *out) {
            return residual_from(x, order, n, c, order, out);
        }

        uint64_t magnitudes_portable(const int32_t *r, uint32_t *a, uint32_t &largest) {
            uint64_t sum = 0u;
            uint32_t top = 0u;
            for (int i = 0; i < kSegment; ++i) {
                a[i] = static_cast<uint32_t>(std::abs(r[i]));
                sum += a[i];
                top = std::max(top, a[i]);
            }
            largest = top;
            return sum;
        }

        uint64_t sum_magnitudes_portable(const int32_t *r) {
            uint64_t sum = 0u;
            for (int i = 0; i < kSegment; ++i) sum += static_cast<uint32_t>(std::abs(r[i]));
            return sum;
        }

        void write_tokens_portable(const Segment &seg, uint16_t *symbols, BitSink &extra) {
            write_tokens_loop(seg, 0, symbols, extra);
        }

        uint16_t *write_symbols_portable(const uint16_t *symbols, int n, const EncoderSymbol *table, uint16_t *words,
                                         uint32_t *state) {
            return write_symbols_loop(symbols, n, table, words, state);
        }

        constexpr Kernels kPortable{read16_portable,         read24_portable,       mid_side_portable,
                                    window_portable,         autocorr_portable,     residual32_portable,
                                    residual32_portable,     residual64_portable,   magnitudes_portable,
                                    sum_magnitudes_portable, write_tokens_portable, write_symbols_portable};

#if TAK_X86_SIMD
        TAKX_FAST_AVX2 inline __m256i load(const void *p) noexcept {
            return _mm256_loadu_si256(static_cast<const __m256i *>(p));
        }

        TAKX_FAST_AVX2 inline void store(void *p, __m256i v) noexcept {
            _mm256_storeu_si256(static_cast<__m256i *>(p), v);
        }

        TAKX_FAST_AVX2 inline uint32_t or_all(__m256i v) noexcept {
            alignas(32) std::array<uint32_t, 8> t;
            store(t.data(), v);
            return t[0] | t[1] | t[2] | t[3] | t[4] | t[5] | t[6] | t[7];
        }

        TAKX_FAST_AVX2 inline uint32_t max_all(__m256i v) noexcept {
            alignas(32) std::array<uint32_t, 8> t;
            store(t.data(), v);
            return *std::max_element(t.begin(), t.end());
        }

        TAKX_FAST_AVX2 inline uint64_t sum_all64(__m256i v) noexcept {
            alignas(32) std::array<uint64_t, 4> t;
            store(t.data(), v);
            return t[0] + t[1] + t[2] + t[3];
        }

        TAKX_FAST_AVX2 uint32_t read16_avx2(const uint8_t *pcm, int n, int32_t *l, int32_t *r) {
            __m256i used = _mm256_setzero_si256();
            int i = 0;
            for (; i + 8 <= n; i += 8) {
                __m256i const v = load(pcm + static_cast<size_t>(i) * 4u);
                __m256i const vl = _mm256_srai_epi32(_mm256_slli_epi32(v, 16), 16);
                __m256i const vr = _mm256_srai_epi32(v, 16);
                store(l + i, vl);
                store(r + i, vr);
                used = _mm256_or_si256(used, _mm256_or_si256(vl, vr));
            }
            return or_all(used) | read_from<2>(pcm, i, n, l, r);
        }

        TAKX_FAST_AVX2 uint32_t read24_avx2(const uint8_t *pcm, int n, int32_t *l, int32_t *r) {
            // Four samples of three bytes in each half, moved to the upper bytes of 32-bit lanes.
            __m256i const spread = _mm256_setr_epi8(-1, 0, 1, 2, -1, 3, 4, 5, -1, 6, 7, 8, -1, 9, 10, 11, //
                                                    -1, 0, 1, 2, -1, 3, 4, 5, -1, 6, 7, 8, -1, 9, 10, 11);
            __m256i const channels = _mm256_setr_epi32(0, 2, 4, 6, 1, 3, 5, 7);
            __m256i used = _mm256_setzero_si256();
            int i = 0;
            for (; i + 9 <= n; i += 8) { // reads 52 bytes of 54
                __m256i half[2];
                for (size_t k = 0; k < 2u; ++k) {
                    const uint8_t *p = pcm + static_cast<size_t>(i) * 6u + k * 24u;
                    __m128i const lo = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p));
                    __m128i const hi = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p + 12));
                    __m256i const v = _mm256_inserti128_si256(_mm256_castsi128_si256(lo), hi, 1);
                    half[k] =
                        _mm256_permutevar8x32_epi32(_mm256_srai_epi32(_mm256_shuffle_epi8(v, spread), 8), channels);
                }
                __m256i const vl = _mm256_permute2x128_si256(half[0], half[1], 0x20);
                __m256i const vr = _mm256_permute2x128_si256(half[0], half[1], 0x31);
                store(l + i, vl);
                store(r + i, vr);
                used = _mm256_or_si256(used, _mm256_or_si256(vl, vr));
            }
            return or_all(used) | read_from<3>(pcm, i, n, l, r);
        }

        TAKX_FAST_AVX2 int32_t mid_side_avx2(const int32_t *l, const int32_t *r, int n, int32_t *m, int32_t *s) {
            __m256i peak = _mm256_setzero_si256();
            int i = 0;
            for (; i + 8 <= n; i += 8) {
                __m256i const vl = load(l + i), vr = load(r + i);
                __m256i const vs = _mm256_sub_epi32(vl, vr);
                store(s + i, vs);
                store(m + i, _mm256_add_epi32(vr, _mm256_srai_epi32(vs, 1)));
                peak = _mm256_max_epi32(peak, _mm256_abs_epi32(vs));
                peak = _mm256_max_epi32(peak, _mm256_max_epi32(_mm256_abs_epi32(vl), _mm256_abs_epi32(vr)));
            }
            return std::max(static_cast<int32_t>(max_all(peak)), mid_side_from(l, r, i, n, m, s));
        }

        TAKX_FAST_AVX2 void window_avx2(const int32_t *x, const double *w, int n, double *out) {
            int i = 0;
            for (; i + 4 <= n; i += 4) {
                __m256d const v = _mm256_cvtepi32_pd(_mm_loadu_si128(reinterpret_cast<const __m128i *>(x + i)));
                _mm256_storeu_pd(out + i, _mm256_mul_pd(v, _mm256_loadu_pd(w + i)));
            }
            for (; i < n; ++i) out[i] = static_cast<double>(x[i]) * w[i];
        }

        TAKX_FAST_AVX2 void autocorr_avx2(const double *x, int n, int max_lag, double *r) {
            for (int first = 0; first <= max_lag; first += 4) {
                __m256d a0 = _mm256_setzero_pd(), a1 = a0, a2 = a0, a3 = a0, b0 = a0, b1 = a0, b2 = a0, b3 = a0;
                const double *y = x - first;
                for (int i = 0; i < n; i += 8) {
                    __m256d const u = _mm256_loadu_pd(x + i), v = _mm256_loadu_pd(x + i + 4);
                    a0 = _mm256_add_pd(a0, _mm256_mul_pd(u, _mm256_loadu_pd(y + i)));
                    a1 = _mm256_add_pd(a1, _mm256_mul_pd(u, _mm256_loadu_pd(y + i - 1)));
                    a2 = _mm256_add_pd(a2, _mm256_mul_pd(u, _mm256_loadu_pd(y + i - 2)));
                    a3 = _mm256_add_pd(a3, _mm256_mul_pd(u, _mm256_loadu_pd(y + i - 3)));
                    b0 = _mm256_add_pd(b0, _mm256_mul_pd(v, _mm256_loadu_pd(y + i + 4)));
                    b1 = _mm256_add_pd(b1, _mm256_mul_pd(v, _mm256_loadu_pd(y + i + 3)));
                    b2 = _mm256_add_pd(b2, _mm256_mul_pd(v, _mm256_loadu_pd(y + i + 2)));
                    b3 = _mm256_add_pd(b3, _mm256_mul_pd(v, _mm256_loadu_pd(y + i + 1)));
                }
                __m256d const sums[4] = {_mm256_add_pd(a0, b0), _mm256_add_pd(a1, b1), _mm256_add_pd(a2, b2),
                                         _mm256_add_pd(a3, b3)};
                for (int k = 0; k < 4 && first + k <= max_lag; ++k) {
                    alignas(32) std::array<double, 4> t;
                    _mm256_store_pd(t.data(), sums[k]);
                    r[first + k] = (t[0] + t[1]) + (t[2] + t[3]);
                }
            }
        }

        TAKX_FAST_AVX2 void residual32_avx2(const int32_t *x, int n, const int32_t *c, int order, int32_t *out) {
            int i = order;
            __m256i const half = _mm256_set1_epi32(1 << (kQbits - 1));
            for (; i + 16 <= n; i += 16) {
                __m256i s0 = half, s1 = half;
                const int32_t *h = x + (i - order);
                for (int j = 0; j < order; ++j) {
                    __m256i const cj = _mm256_set1_epi32(c[j]);
                    s0 = _mm256_add_epi32(s0, _mm256_mullo_epi32(cj, load(h + j)));
                    s1 = _mm256_add_epi32(s1, _mm256_mullo_epi32(cj, load(h + j + 8)));
                }
                store(out + i, _mm256_sub_epi32(load(x + i), _mm256_srai_epi32(s0, kQbits)));
                store(out + i + 8, _mm256_sub_epi32(load(x + i + 8), _mm256_srai_epi32(s1, kQbits)));
            }
            residual_from(x, i, n, c, order, out);
        }

        // For values and coefficients of 16 bits: one multiplication takes two coefficients.
        TAKX_FAST_AVX2 void residual16_avx2(const int32_t *x, int n, const int32_t *c, int order, int32_t *out) {
            thread_local std::vector<uint32_t> tl;
            if (tl.size() < static_cast<size_t>(n)) tl.resize(static_cast<size_t>(n));
            uint32_t *const pairs = tl.data(); // each value, and the one after it in the upper half
            int i = 0;
            for (; i + 9 <= n; i += 8)
                store(pairs + i, _mm256_blend_epi16(load(x + i), _mm256_slli_epi32(load(x + i + 1), 16), 0xAA));
            for (; i < n; ++i)
                pairs[i] =
                    (static_cast<uint32_t>(x[i]) & 0xFFFFu) | (i + 1 < n ? static_cast<uint32_t>(x[i + 1]) << 16 : 0u);
            __m256i factors[(kOrder + 1) / 2];
            int const count = (order + 1) / 2;
            for (int j = 0; j < count; ++j) {
                uint32_t const second = 2 * j + 1 < order ? static_cast<uint32_t>(c[2 * j + 1]) : 0u;
                factors[j] = _mm256_set1_epi32(
                    static_cast<int32_t>((static_cast<uint32_t>(c[2 * j]) & 0xFFFFu) | (second << 16)));
            }
            __m256i const half = _mm256_set1_epi32(1 << (kQbits - 1));
            for (i = order; i + 16 <= n; i += 16) {
                __m256i s0 = half, s1 = half;
                const uint32_t *h = pairs + (i - order);
                for (int j = 0; j < count; ++j) {
                    __m256i const f = factors[j];
                    s0 = _mm256_add_epi32(s0, _mm256_madd_epi16(f, load(h + 2 * j)));
                    s1 = _mm256_add_epi32(s1, _mm256_madd_epi16(f, load(h + 2 * j + 8)));
                }
                store(out + i, _mm256_sub_epi32(load(x + i), _mm256_srai_epi32(s0, kQbits)));
                store(out + i + 8, _mm256_sub_epi32(load(x + i + 8), _mm256_srai_epi32(s1, kQbits)));
            }
            residual_from(x, i, n, c, order, out);
        }

        TAKX_FAST_AVX2 bool residual64_avx2(const int32_t *x, int n, const int32_t *c, int order, int32_t *out) {
            int i = order;
            __m256i const half = _mm256_set1_epi64x(int64_t{1} << (kQbits - 1)), limit = _mm256_set1_epi64x(kFar);
            __m256i over = _mm256_setzero_si256();
            for (; i + 8 <= n; i += 8) {
                __m256i even = half, odd = half;
                const int32_t *h = x + (i - order);
                for (int j = 0; j < order; ++j) {
                    __m256i const cj = _mm256_set1_epi32(c[j]);
                    __m256i const v = load(h + j);
                    even = _mm256_add_epi64(even, _mm256_mul_epi32(cj, v));
                    odd = _mm256_add_epi64(odd, _mm256_mul_epi32(cj, _mm256_srli_epi64(v, 32)));
                }
                over =
                    _mm256_or_si256(over, _mm256_or_si256(_mm256_add_epi64(even, limit), _mm256_add_epi64(odd, limit)));
                // When the prediction fits 32 bits, the lower half of a logical shift is that of an arithmetic one.
                even = _mm256_srli_epi64(even, kQbits);
                odd = _mm256_slli_epi64(_mm256_srli_epi64(odd, kQbits), 32);
                store(out + i, _mm256_sub_epi32(load(x + i), _mm256_blend_epi32(even, odd, 0xAA)));
            }
            bool const inside = or_all(_mm256_srli_epi64(over, 31 + kQbits)) == 0u;
            return residual_from(x, i, n, c, order, out) && inside;
        }

        TAKX_FAST_AVX2 uint64_t magnitudes_avx2(const int32_t *r, uint32_t *a, uint32_t &largest) {
            __m256i const low = _mm256_set1_epi64x(0xFFFFFFFFLL);
            __m256i sum = _mm256_setzero_si256(), top = sum;
            for (int i = 0; i < kSegment; i += 8) {
                __m256i const v = _mm256_abs_epi32(load(r + i));
                store(a + i, v);
                sum = _mm256_add_epi64(sum, _mm256_add_epi64(_mm256_and_si256(v, low), _mm256_srli_epi64(v, 32)));
                top = _mm256_max_epu32(top, v);
            }
            largest = max_all(top);
            return sum_all64(sum);
        }

        TAKX_FAST_AVX2 uint64_t sum_magnitudes_avx2(const int32_t *r) {
            __m256i const low = _mm256_set1_epi64x(0xFFFFFFFFLL);
            __m256i sum = _mm256_setzero_si256();
            for (int i = 0; i < kSegment; i += 8) {
                __m256i const v = _mm256_abs_epi32(load(r + i));
                sum = _mm256_add_epi64(sum, _mm256_add_epi64(_mm256_and_si256(v, low), _mm256_srli_epi64(v, 32)));
            }
            return sum_all64(sum);
        }

        // Eight values at a time while each takes at most 28 bits
        TAKX_FAST_BMI2 void write_tokens_avx2(const Segment &seg, uint16_t *symbols, BitSink &extra) {
            int i = 0;
            if ((seg.largest >> seg.low) < 256u && seg.low <= 21u) {
                BitSink out = extra; // in registers
                __m128i const low = _mm_cvtsi32_si128(static_cast<int>(seg.low));
                __m256i const low_bits = _mm256_set1_epi32(static_cast<int>(seg.low));
                __m256i const low_mask = _mm256_set1_epi32(static_cast<int>((1u << seg.low) - 1u));
                __m256i const base = _mm256_set1_epi32(static_cast<int>(seg.base));
                __m256i const first = _mm256_set1_epi64x(0xFFFFFFFFLL), all = _mm256_set1_epi32(-1);
                for (; i + 8 <= seg.length; i += 8) {
                    __m256i const v = load(seg.magnitudes + i), q = _mm256_srl_epi32(v, low);
                    // From 16 on, the exponent of the value and the bit below its highest one give the symbol.
                    __m256i const e = _mm256_srli_epi32(_mm256_castps_si256(_mm256_cvtepi32_ps(q)), 22);
                    __m256i const large = _mm256_cmpgt_epi32(q, _mm256_set1_epi32(15));
                    __m256i const symbol = _mm256_blendv_epi8(q, _mm256_sub_epi32(e, _mm256_set1_epi32(246)), large);
                    __m256i const more =
                        _mm256_and_si256(large, _mm256_sub_epi32(_mm256_srli_epi32(e, 1), _mm256_set1_epi32(128)));
                    __m256i const row = _mm256_or_si256(base, symbol);
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(symbols + i),
                                     _mm_packus_epi32(_mm256_castsi256_si128(row), _mm256_extracti128_si256(row, 1)));
                    // The extra bits of the symbol, the low bits, and the sign of a value that is not zero
                    __m256i const sign_at = _mm256_add_epi32(more, low_bits);
                    __m256i const sign = _mm256_srli_epi32(load(seg.values + i), 31);
                    __m256i bits = _mm256_andnot_si256(_mm256_sllv_epi32(all, more), q);
                    bits = _mm256_or_si256(bits, _mm256_sllv_epi32(_mm256_and_si256(v, low_mask), more));
                    bits = _mm256_or_si256(bits, _mm256_sllv_epi32(sign, sign_at));
                    __m256i const is_zero = _mm256_cmpeq_epi32(v, _mm256_setzero_si256());
                    __m256i const size = _mm256_add_epi32(_mm256_sub_epi32(sign_at, all), is_zero);
                    // Two values in each half, or all four when they fit
                    __m256i size2 = _mm256_and_si256(size, first);
                    __m256i bits2 = _mm256_or_si256(_mm256_and_si256(bits, first),
                                                    _mm256_sllv_epi64(_mm256_srli_epi64(bits, 32), size2));
                    size2 = _mm256_add_epi64(size2, _mm256_srli_epi64(size, 32));
                    alignas(32) std::array<uint64_t, 4> b, s;
                    if (seg.low <= 7u) {
                        bits2 = _mm256_or_si256(bits2, _mm256_sllv_epi64(_mm256_unpackhi_epi64(bits2, bits2), size2));
                        size2 = _mm256_add_epi64(size2, _mm256_unpackhi_epi64(size2, size2));
                        store(b.data(), bits2);
                        store(s.data(), size2);
                        out.put(b[0], static_cast<uint32_t>(s[0]));
                        out.put(b[2], static_cast<uint32_t>(s[2]));
                    } else {
                        store(b.data(), bits2);
                        store(s.data(), size2);
                        for (size_t k = 0; k < 4u; ++k) out.put(b[k], static_cast<uint32_t>(s[k]));
                    }
                }
                extra = out;
            }
            write_tokens_loop(seg, i, symbols, extra);
        }

        TAKX_FAST_BMI2 uint16_t *write_symbols_bmi2(const uint16_t *symbols, int n, const EncoderSymbol *table,
                                                    uint16_t *words, uint32_t *state) {
            return write_symbols_loop(symbols, n, table, words, state);
        }

        constexpr Kernels kAvx2{read16_avx2,     read24_avx2,         mid_side_avx2,     window_avx2,
                                autocorr_avx2,   residual16_avx2,     residual32_avx2,   residual64_avx2,
                                magnitudes_avx2, sum_magnitudes_avx2, write_tokens_avx2, write_symbols_bmi2};
#endif // TAK_X86_SIMD

#if TAK_ARM_NEON
        uint32_t read16_neon(const uint8_t *pcm, int n, int32_t *l, int32_t *r) {
            uint32x4_t used = vdupq_n_u32(0u);
            int i = 0;
            for (; i + 8 <= n; i += 8) {
                uint8x16x2_t const raw = vld1q_u8_x2(pcm + static_cast<size_t>(i) * 4u);
                int16x8_t const lo = vreinterpretq_s16_u8(raw.val[0]), hi = vreinterpretq_s16_u8(raw.val[1]);
                int16x8_t const vl = vuzp1q_s16(lo, hi), vr = vuzp2q_s16(lo, hi);
                int32x4_t const l0 = vmovl_s16(vget_low_s16(vl)), l1 = vmovl_high_s16(vl);
                int32x4_t const r0 = vmovl_s16(vget_low_s16(vr)), r1 = vmovl_high_s16(vr);
                vst1q_s32(l + i, l0);
                vst1q_s32(l + i + 4, l1);
                vst1q_s32(r + i, r0);
                vst1q_s32(r + i + 4, r1);
                used = vorrq_u32(used, vreinterpretq_u32_s32(vorrq_s32(vorrq_s32(l0, l1), vorrq_s32(r0, r1))));
            }
            std::array<uint32_t, 4> t{};
            vst1q_u32(t.data(), used);
            return t[0] | t[1] | t[2] | t[3] | read_from<2>(pcm, i, n, l, r);
        }

        uint32_t read24_neon(const uint8_t *pcm, int n, int32_t *l, int32_t *r) {
            uint32x4_t used = vdupq_n_u32(0u);
            int i = 0;
            for (; i + 8 <= n; i += 8) {
                uint8x16x3_t const raw = vld3q_u8(pcm + static_cast<size_t>(i) * 6u);
                int8x16_t const top = vreinterpretq_s8_u8(raw.val[2]);
                int16x8_t const lo0 = vreinterpretq_s16_u8(vzip1q_u8(raw.val[0], raw.val[1]));
                int16x8_t const lo1 = vreinterpretq_s16_u8(vzip2q_u8(raw.val[0], raw.val[1]));
                int16x8_t const hi0 = vmovl_s8(vget_low_s8(top)), hi1 = vmovl_high_s8(top);
                int32x4_t const a0 = vreinterpretq_s32_s16(vzip1q_s16(lo0, hi0));
                int32x4_t const a1 = vreinterpretq_s32_s16(vzip2q_s16(lo0, hi0));
                int32x4_t const a2 = vreinterpretq_s32_s16(vzip1q_s16(lo1, hi1));
                int32x4_t const a3 = vreinterpretq_s32_s16(vzip2q_s16(lo1, hi1));
                vst1q_s32(l + i, vuzp1q_s32(a0, a1));
                vst1q_s32(l + i + 4, vuzp1q_s32(a2, a3));
                vst1q_s32(r + i, vuzp2q_s32(a0, a1));
                vst1q_s32(r + i + 4, vuzp2q_s32(a2, a3));
                used = vorrq_u32(used, vreinterpretq_u32_s32(vorrq_s32(vorrq_s32(a0, a1), vorrq_s32(a2, a3))));
            }
            std::array<uint32_t, 4> t{};
            vst1q_u32(t.data(), used);
            return t[0] | t[1] | t[2] | t[3] | read_from<3>(pcm, i, n, l, r);
        }

        int32_t mid_side_neon(const int32_t *l, const int32_t *r, int n, int32_t *m, int32_t *s) {
            int32x4_t peak = vdupq_n_s32(0);
            int i = 0;
            for (; i + 4 <= n; i += 4) {
                int32x4_t const vl = vld1q_s32(l + i), vr = vld1q_s32(r + i);
                int32x4_t const vs = vsubq_s32(vl, vr);
                vst1q_s32(s + i, vs);
                vst1q_s32(m + i, vaddq_s32(vr, vshrq_n_s32(vs, 1)));
                peak = vmaxq_s32(peak, vmaxq_s32(vabsq_s32(vs), vmaxq_s32(vabsq_s32(vl), vabsq_s32(vr))));
            }
            return std::max(vmaxvq_s32(peak), mid_side_from(l, r, i, n, m, s));
        }

        void window_neon(const int32_t *x, const double *w, int n, double *out) {
            int i = 0;
            for (; i + 4 <= n; i += 4) {
                int32x4_t const v = vld1q_s32(x + i);
                vst1q_f64(out + i, vmulq_f64(vcvtq_f64_s64(vmovl_s32(vget_low_s32(v))), vld1q_f64(w + i)));
                vst1q_f64(out + i + 2, vmulq_f64(vcvtq_f64_s64(vmovl_high_s32(v)), vld1q_f64(w + i + 2)));
            }
            for (; i < n; ++i) out[i] = static_cast<double>(x[i]) * w[i];
        }

        void autocorr_neon(const double *x, int n, int max_lag, double *r) {
            for (int first = 0; first <= max_lag; first += 3) {
                float64x2_t t[3][4];
                for (auto &lanes : t) {
                    for (float64x2_t &v : lanes) v = vdupq_n_f64(0.0);
                }
                const double *y0 = x - first, *y1 = y0 - 1, *y2 = y0 - 2;
                for (int i = 0; i < n; i += 8) {
                    float64x2_t const v0 = vld1q_f64(x + i), v1 = vld1q_f64(x + i + 2);
                    float64x2_t const v2 = vld1q_f64(x + i + 4), v3 = vld1q_f64(x + i + 6);
                    t[0][0] = vaddq_f64(t[0][0], vmulq_f64(v0, vld1q_f64(y0 + i)));
                    t[0][1] = vaddq_f64(t[0][1], vmulq_f64(v1, vld1q_f64(y0 + i + 2)));
                    t[0][2] = vaddq_f64(t[0][2], vmulq_f64(v2, vld1q_f64(y0 + i + 4)));
                    t[0][3] = vaddq_f64(t[0][3], vmulq_f64(v3, vld1q_f64(y0 + i + 6)));
                    t[1][0] = vaddq_f64(t[1][0], vmulq_f64(v0, vld1q_f64(y1 + i)));
                    t[1][1] = vaddq_f64(t[1][1], vmulq_f64(v1, vld1q_f64(y1 + i + 2)));
                    t[1][2] = vaddq_f64(t[1][2], vmulq_f64(v2, vld1q_f64(y1 + i + 4)));
                    t[1][3] = vaddq_f64(t[1][3], vmulq_f64(v3, vld1q_f64(y1 + i + 6)));
                    t[2][0] = vaddq_f64(t[2][0], vmulq_f64(v0, vld1q_f64(y2 + i)));
                    t[2][1] = vaddq_f64(t[2][1], vmulq_f64(v1, vld1q_f64(y2 + i + 2)));
                    t[2][2] = vaddq_f64(t[2][2], vmulq_f64(v2, vld1q_f64(y2 + i + 4)));
                    t[2][3] = vaddq_f64(t[2][3], vmulq_f64(v3, vld1q_f64(y2 + i + 6)));
                }
                for (int k = 0; k < 3 && first + k <= max_lag; ++k) {
                    r[first + k] = vaddvq_f64(vaddq_f64(t[k][0], t[k][2])) + vaddvq_f64(vaddq_f64(t[k][1], t[k][3]));
                }
            }
        }

        void residual32_neon(const int32_t *x, int n, const int32_t *c, int order, int32_t *out) {
            int i = order;
            int32x4_t const half = vdupq_n_s32(1 << (kQbits - 1));
            for (; i + 16 <= n; i += 16) {
                int32x4_t s0 = half, s1 = half, s2 = half, s3 = half;
                const int32_t *h = x + (i - order);
                for (int j = 0; j < order; ++j) {
                    s0 = vmlaq_n_s32(s0, vld1q_s32(h + j), c[j]);
                    s1 = vmlaq_n_s32(s1, vld1q_s32(h + j + 4), c[j]);
                    s2 = vmlaq_n_s32(s2, vld1q_s32(h + j + 8), c[j]);
                    s3 = vmlaq_n_s32(s3, vld1q_s32(h + j + 12), c[j]);
                }
                vst1q_s32(out + i, vsubq_s32(vld1q_s32(x + i), vshrq_n_s32(s0, kQbits)));
                vst1q_s32(out + i + 4, vsubq_s32(vld1q_s32(x + i + 4), vshrq_n_s32(s1, kQbits)));
                vst1q_s32(out + i + 8, vsubq_s32(vld1q_s32(x + i + 8), vshrq_n_s32(s2, kQbits)));
                vst1q_s32(out + i + 12, vsubq_s32(vld1q_s32(x + i + 12), vshrq_n_s32(s3, kQbits)));
            }
            residual_from(x, i, n, c, order, out);
        }

        bool residual64_neon(const int32_t *x, int n, const int32_t *c, int order, int32_t *out) {
            int i = order;
            int64x2_t const half = vdupq_n_s64(int64_t{1} << (kQbits - 1)), limit = vdupq_n_s64(kFar);
            int64x2_t over = vdupq_n_s64(0);
            for (; i + 8 <= n; i += 8) {
                int64x2_t s0 = half, s1 = half, s2 = half, s3 = half;
                const int32_t *h = x + (i - order);
                for (int j = 0; j < order; ++j) {
                    int32x4_t const v0 = vld1q_s32(h + j), v1 = vld1q_s32(h + j + 4);
                    s0 = vmlal_n_s32(s0, vget_low_s32(v0), c[j]);
                    s1 = vmlal_high_n_s32(s1, v0, c[j]);
                    s2 = vmlal_n_s32(s2, vget_low_s32(v1), c[j]);
                    s3 = vmlal_high_n_s32(s3, v1, c[j]);
                }
                over = vorrq_s64(over, vorrq_s64(vaddq_s64(s0, limit), vaddq_s64(s1, limit)));
                over = vorrq_s64(over, vorrq_s64(vaddq_s64(s2, limit), vaddq_s64(s3, limit)));
                int32x4_t const p0 = vcombine_s32(vshrn_n_s64(s0, kQbits), vshrn_n_s64(s1, kQbits));
                int32x4_t const p1 = vcombine_s32(vshrn_n_s64(s2, kQbits), vshrn_n_s64(s3, kQbits));
                vst1q_s32(out + i, vsubq_s32(vld1q_s32(x + i), p0));
                vst1q_s32(out + i + 4, vsubq_s32(vld1q_s32(x + i + 4), p1));
            }
            uint64_t const all = static_cast<uint64_t>(vgetq_lane_s64(over, 0) | vgetq_lane_s64(over, 1));
            return residual_from(x, i, n, c, order, out) && (all >> (31 + kQbits)) == 0u;
        }

        uint64_t magnitudes_neon(const int32_t *r, uint32_t *a, uint32_t &largest) {
            uint64x2_t sum = vdupq_n_u64(0u);
            uint32x4_t top = vdupq_n_u32(0u);
            for (int i = 0; i < kSegment; i += 8) {
                uint32x4_t const v0 = vreinterpretq_u32_s32(vabsq_s32(vld1q_s32(r + i)));
                uint32x4_t const v1 = vreinterpretq_u32_s32(vabsq_s32(vld1q_s32(r + i + 4)));
                vst1q_u32(a + i, v0);
                vst1q_u32(a + i + 4, v1);
                sum = vpadalq_u32(vpadalq_u32(sum, v0), v1);
                top = vmaxq_u32(top, vmaxq_u32(v0, v1));
            }
            largest = vmaxvq_u32(top);
            return vaddvq_u64(sum);
        }

        uint64_t sum_magnitudes_neon(const int32_t *r) {
            uint64x2_t sum = vdupq_n_u64(0u);
            for (int i = 0; i < kSegment; i += 8) {
                sum = vpadalq_u32(sum, vreinterpretq_u32_s32(vabsq_s32(vld1q_s32(r + i))));
                sum = vpadalq_u32(sum, vreinterpretq_u32_s32(vabsq_s32(vld1q_s32(r + i + 4))));
            }
            return vaddvq_u64(sum);
        }

        constexpr Kernels kNeon{read16_neon,     read24_neon,         mid_side_neon,         window_neon,
                                autocorr_neon,   residual32_neon,     residual32_neon,       residual64_neon,
                                magnitudes_neon, sum_magnitudes_neon, write_tokens_portable, write_symbols_portable};
#endif // TAK_ARM_NEON

        const Kernels &kernels() noexcept {
#if TAK_X86_SIMD
            if (takx::simd::cpu_supports_avx2_bmi2()) return kAvx2;
#elif TAK_ARM_NEON
            if (!takx::simd::simd_disabled()) return kNeon;
#endif
            return kPortable;
        }

        // =========================================================================
        // The fit
        // =========================================================================

        // A window that rises and falls over a tenth of the signal each.
        const double *tapered_window(int len) {
            struct Window {
                int len = 0;
                std::vector<double> w;
            };
            thread_local Window tl;
            if (tl.len == len) return tl.w.data();
            tl.len = 0;
            tl.w.assign(static_cast<size_t>(len), 0.0);
            int const edge = std::max(2, len / 10);
            double const step = takx::det::kPi / static_cast<double>(edge);
            for (int i = 0; i < len; ++i) {
                double v = 1.0;
                if (i < edge)
                    v = 0.5 * (1.0 - takx::det::det_cos(step * static_cast<double>(i)));
                else if (i >= len - edge)
                    v = 0.5 * (1.0 - takx::det::det_cos(step * static_cast<double>(len - 1 - i)));
                tl.w[static_cast<size_t>(i)] = v;
            }
            tl.len = len;
            return tl.w.data();
        }

        double error_bits(double energy, double len) noexcept {
            return 0.5 * takx::det::det_log2(std::max(1e-3, energy / len) + 0.02) * len;
        }

        // Levinson-Durbin recursion in which each coefficient is the best one for the quantised ones before it. The
        // order is the one with the fewest bits for prediction error and coefficients. r: lags 0 to max_order.
        FastFit solve_fit(const double *r, int len, int max_order) noexcept {
            FastFit fit;
            double const n = static_cast<double>(len);
            fit.mean_error = r[0] / n;
            if (r[0] <= 1e-9) return fit;
            double const r0 = r[0] * 1.000000000001; // keeps the error of a pure tone above zero
            double error = r0;
            double best = error_bits(error, n);
            std::array<double, static_cast<size_t>(kOrder) + 1u> p{}, next{};
            p[0] = 1.0;
            std::array<double, size_t{2} * static_cast<size_t>(kOrder) + 1u> lags{}; // from -kOrder to kOrder
            double *const lag0 = lags.data() + kOrder;
            for (int i = 0; i <= max_order; ++i) lag0[i] = lag0[-i] = i == 0 ? r0 : r[i];
            int full_groups = 0; // bits of the complete groups of four coefficients
            for (int m = 1; m <= max_order; ++m) {
                std::array<double, static_cast<size_t>(kOrder)> s{};
                for (int j = 0; j < m; ++j) {
                    double const pj = p[static_cast<size_t>(j)];
                    const double *row = lag0 + (j - m);
                    for (int i = 0; i < m; ++i) s[static_cast<size_t>(i)] += pj * row[i];
                }
                double c = 0.0;
                for (int i = 0; i < m; ++i) c += p[static_cast<size_t>(i)] * s[static_cast<size_t>(i)];
                if (!(error > r0 * 1e-13)) break;
                int32_t const q = quant_parcor_code(m - 1, std::clamp(-c / error, -0.99985, 0.99985), kGrid);
                fit.q[static_cast<size_t>(m - 1)] = q;
                double const k = static_cast<double>(dequant_parcor_q15(m - 1, q, kGrid)) * (1.0 / 32768.0);
                for (int j = 0; j <= m; ++j)
                    next[static_cast<size_t>(j)] = p[static_cast<size_t>(j)] + k * p[static_cast<size_t>(m - j)];
                p = next;
                error = error * (1.0 + k * k) + 2.0 * k * c;
                fit.mean_error = std::min(fit.mean_error, error / n);

                int const first = (m - 1) & ~3;
                uint32_t magnitudes = 0u;
                for (int j = first; j < m; ++j) {
                    int32_t const v = fit.q[static_cast<size_t>(j)];
                    magnitudes |= static_cast<uint32_t>(v < 0 ? ~v : v);
                }
                int const width = magnitudes == 0u ? 2 : 33 - static_cast<int>(std::countl_zero(magnitudes));
                int const group = (parcor_code_limit(first, kGrid) <= 127 ? 3 : 4) + 4 * width;
                double const bits = error_bits(error, n) + static_cast<double>(full_groups + group);
                if ((m & 3) == 0) full_groups += group;
                if (bits < best) {
                    best = bits;
                    fit.order = m;
                }
            }
            fit.bits = best;
            while (fit.order > 0 && fit.q[static_cast<size_t>(fit.order - 1)] == 0) --fit.order;
            return fit;
        }

        // The windowed signal with zeros around it; `fill` writes its `len` samples.
        template <typename Fill> const double *windowed(int len, Fill fill) {
            thread_local std::vector<double> tl;
            size_t const n = static_cast<size_t>(len);
            if (tl.size() < n + 2u * kPad) tl.resize(n + 2u * kPad);
            std::fill_n(tl.data(), kPad, 0.0);
            double *const x = tl.data() + kPad;
            fill(x);
            std::fill_n(x + n, kPad, 0.0);
            return x;
        }

        // =========================================================================
        // The residual block (mode 5 without modulation)
        // =========================================================================
        struct CoderTables {
            std::array<std::array<EncoderSymbol, size_t{kScales} * size_t{kSymbolSlots}>, 8> symbols{};
            std::array<uint16_t, 256> tokens{}; // symbol, and the number of extra bits << 8

            CoderTables() noexcept {
                const auto &bank = rans::get_fast_ggd_bank();
                for (size_t shape = 0; shape < 8u; ++shape) {
                    for (size_t scale = 0; scale < size_t{kScales}; ++scale) {
                        for (size_t s = 0; s < static_cast<size_t>(rans::kFastSyms); ++s) {
                            uint32_t const f = bank[shape][scale].freqs[s];
                            EncoderSymbol &e = symbols[shape][scale * size_t{kSymbolSlots} + s];
                            e.reciprocal = ((uint64_t{1} << 43) + f - 1u) / f;
                            e.limit = f << 21; // f is below 2^11, because each symbol has at least one slot
                            e.start = bank[shape][scale].cdfs[s];
                            e.rest = rans::kFastProbScale - f;
                        }
                    }
                }
                for (size_t q = 0; q < tokens.size(); ++q) {
                    uint8_t symbol = 0u, extra_bits = 0u;
                    uint64_t extra = 0u;
                    rans::encode_ftoken(q, symbol, extra_bits, extra);
                    tokens[q] = static_cast<uint16_t>(symbol | (static_cast<uint32_t>(extra_bits) << 8));
                }
            }
        };

        const CoderTables &coder_tables() {
            static const CoderTables *const tables = new CoderTables();
            return *tables;
        }

        struct FastWork {
            std::array<std::vector<int32_t>, 4> signals, residuals;
            std::vector<int32_t> negated, negated_residual, spare;
            std::vector<uint16_t> symbols, words;
            std::vector<uint8_t> extra;
            std::vector<int64_t> wide;
            ExpandedLpc lpc;
        };

        // The shape of the distribution with the lowest cost. `scales` has a bit for each scale that occurs.
        int cheapest_shape(const uint32_t *counts, uint32_t scales) noexcept {
            const auto &bank = rans::get_fast_ggd_bank();
            std::array<uint64_t, 8> cost{};
            for (; scales != 0u; scales &= scales - 1u) {
                size_t const scale = static_cast<size_t>(std::countr_zero(scales));
                const uint32_t *row = counts + scale * size_t{kSymbolSlots};
                for (size_t k = 0; k < 8u; ++k) {
                    const auto &cost_q6 = bank[k][scale].cost_q6;
                    for (size_t s = 0; s < static_cast<size_t>(rans::kFastSyms); ++s)
                        cost[k] += static_cast<uint64_t>(row[s]) * cost_q6[s];
                }
            }
            return static_cast<int>(std::min_element(cost.begin(), cost.end()) - cost.begin());
        }

        // Appends the residual block of `n` values and returns the shape of their distribution.
        int append_residual_block(const Kernels &kern, const int32_t *r, int n, FastWork &work,
                                  std::vector<uint8_t> &out) {
            const CoderTables &tables = coder_tables();
            size_t const count = static_cast<size_t>(n);
            int const segments = (n + kSegment - 1) / kSegment;
            if (work.symbols.size() < count) {
                work.symbols.resize(count);
                work.words.resize(count + 1u);
                work.extra.resize(count * 5u + 16u); // at most 39 bits for each value
            }
            uint16_t *const symbols = work.symbols.data();
            std::array<uint8_t, kMaxSegments> scales;
            BitSink extra(work.extra.data());
            int previous = -1;
            uint32_t used_scales = 0u;
            for (int b = 0; b < segments; ++b) {
                int const begin = b * kSegment, len = std::min(kSegment, n - begin);
                alignas(32) std::array<uint32_t, kSegment> a;
                uint32_t largest = 0u;
                uint64_t sum = 0u;
                if (len == kSegment) {
                    sum = kern.magnitudes(r + begin, a.data(), largest);
                } else {
                    for (int i = 0; i < len; ++i) {
                        uint32_t const v = static_cast<uint32_t>(std::abs(r[begin + i]));
                        a[static_cast<size_t>(i)] = v;
                        sum += v;
                        largest = std::max(largest, v);
                    }
                }
                // A scale next to the one before costs more to write than it saves.
                int scale = rans::fast_mu_to_center_m(static_cast<double>(sum) / static_cast<double>(len));
                if (previous >= 0 && std::abs(scale - previous) <= 1) scale = previous;
                previous = scale;
                scales[static_cast<size_t>(b)] = static_cast<uint8_t>(scale);
                int low_bits = 0, row = 0;
                rans::fast_mode_to_kb_lut(scale, low_bits, row);
                used_scales |= 1u << row;
                kern.write_tokens({r + begin, a.data(), len, static_cast<uint32_t>(low_bits),
                                   static_cast<uint32_t>(row) * uint32_t{kSymbolSlots}, largest, tables.tokens.data()},
                                  symbols + begin, extra);
            }
            size_t const extra_bytes = extra.finish();

            alignas(32) std::array<uint32_t, size_t{2} * size_t{kScales} * size_t{kSymbolSlots}> counts{};
            constexpr size_t kTable = size_t{kScales} * size_t{kSymbolSlots};
            size_t k = 0;
            for (; k + 2u <= count; k += 2u) {
                ++counts[symbols[k]];
                ++counts[kTable + symbols[k + 1u]];
            }
            if (k < count) ++counts[symbols[k]];
            for (size_t i = 0; i < kTable; ++i) counts[i] += counts[kTable + i];
            int const shape = cheapest_shape(counts.data(), used_scales);

            const EncoderSymbol *const table = tables.symbols[static_cast<size_t>(shape)].data();
            uint16_t *const words_end = work.words.data() + count + 1u;
            std::array<uint32_t, 4> state{rans::kRans16L, rans::kRans16L, rans::kRans16L, rans::kRans16L};
            const uint16_t *const words = kern.write_symbols(symbols, n, table, words_end, state.data());

            std::array<uint8_t, size_t{kMaxSegments} * 3u / 2u + 16u> scale_bytes;
            BitSink steps(scale_bytes.data());
            steps.put(scales[0], 8u);
            for (size_t b = 1; b < static_cast<size_t>(segments); ++b) {
                int const d = static_cast<int>(scales[b]) - static_cast<int>(scales[b - 1u]);
                uint64_t const down = d < 0 ? 1u : 0u, size = static_cast<uint64_t>(std::abs(d));
                if (size == 0u)
                    steps.put(1u, 1u);
                else if (size == 1u)
                    steps.put(2u | (down << 2), 3u);
                else if (size == 2u)
                    steps.put(4u | (down << 3), 4u);
                else if (size <= 6u)
                    steps.put(8u | (down << 4) | ((size - 3u) << 5), 7u);
                else
                    steps.put(static_cast<uint64_t>(scales[b]) << 4, 12u);
            }
            size_t const step_bytes = steps.finish();

            size_t const word_count = static_cast<size_t>(words_end - words);
            out.reserve(out.size() + 23u + step_bytes + 2u * word_count + extra_bytes);
            out.push_back(static_cast<uint8_t>(rans::ResidualMode::FastRans16));
            out.push_back(static_cast<uint8_t>(shape | (kSegmentCode << 3)));
            rans::push_u16_le(out, static_cast<uint16_t>(step_bytes));
            out.insert(out.end(), scale_bytes.data(), scale_bytes.data() + step_bytes);
            rans::push_u24_le(out, static_cast<uint32_t>(word_count));
            for (uint32_t const s : state) rans::push_u32_le(out, s);
            if constexpr (std::endian::native == std::endian::little) {
                size_t const at = out.size();
                out.resize(at + 2u * word_count);
                if (word_count != 0u) std::memcpy(out.data() + at, words, 2u * word_count);
            } else {
                for (size_t w = 0; w < word_count; ++w) rans::push_u16_le(out, words[w]);
            }
            out.insert(out.end(), work.extra.data(), work.extra.data() + extra_bytes);
            return shape;
        }

        // =========================================================================
        // The frame
        // =========================================================================

        bool is_unusual(int shape) noexcept {
            return std::abs(shape - kUsualShape) > kShapeTolerance;
        }

        // Residual of a signal whose values are at most `peak`. False when it might leave 32 bits.
        bool predict(const Kernels &kern, const int32_t *x, int n, const FastFit &fit, int32_t peak, ExpandedLpc &lpc,
                     int32_t *out) {
            int const order = fit.order;
            if (order == 0) {
                std::copy_n(x, n, out);
                return true;
            }
            std::vector<int32_t> const q(fit.q.begin(), fit.q.begin() + order);
            if (!try_expand_parcor_levinson(q, kGrid, true, lpc, kQbits)) return false;
            out[0] = x[0];
            for (int i = 1; i < order; ++i)
                if (!residual_from(x, i, i + 1, lpc.prog_rev_row(i), i, out)) return false;
            bool const narrow = lpc.sum_abs * peak + (int64_t{1} << (kQbits - 1)) <= int64_t{0x7FFFFFFF};
            const int32_t *c = lpc.c_rev32.data();
            bool const small =
                peak <= 32767 && std::all_of(c, c + order, [](int32_t v) { return std::abs(v) <= 32767; });
            count_lpc_cand(static_cast<uint64_t>(order) * static_cast<uint64_t>(n));
            if (!narrow) return kern.residual64(x, n, c, order, out);
            (small ? kern.residual16 : kern.residual32)(x, n, c, order, out);
            return true;
        }

        double residual_bits(const Kernels &kern, const int32_t *r, int n) {
            double bits = 0.0;
            for (int s = 0; s + kSegment <= n; s += kSegment)
                bits += takx::det::det_log2(static_cast<double>(kern.sum_magnitudes(r + s)) * (1.0 / kSegment) + 0.25);
            return bits * kSegment;
        }
    } // namespace

    FastFit fit_fast_parcor(const int64_t *x, int len, int max_order) {
        int const order = std::min({max_order, kFastFitMaxOrder, len - 1});
        if (order < 1) return {};
        const double *w = tapered_window(len);
        const double *f = windowed(len, [&](double *out) {
            for (int i = 0; i < len; ++i) out[i] = static_cast<double>(x[i]) * w[i];
        });
        std::array<double, static_cast<size_t>(kFastFitMaxOrder) + 1u> r{};
        kernels().autocorr(f, len, order, r.data());
        count_lpc_search_macs(static_cast<uint64_t>(len) * static_cast<uint64_t>(order + 1));
        return solve_fit(r.data(), len, order);
    }

    double fast_channel_cost(const int64_t *x, int len) {
        if (len < 32) return rans::estimate_residual_bits(x, len);
        double const e = fit_fast_parcor(x, len, kFastFitMaxOrder).mean_error;
        if (e <= 0.0) return 8.0;
        return static_cast<double>(len) * std::max(0.1, 0.5 * takx::det::det_log2(std::max(e, 0.02)) + 2.05) + 48.0;
    }

    std::vector<uint8_t> encode_fast_stereo_frame(const uint8_t *pcm, int n_samples, int bytes_per_sample,
                                                  FrameStats *stats_out) {
        int const n = n_samples;
        if (n < kMinFrame || n > kMaxSegments * kSegment) return {};
        const Kernels &kern = kernels();
        EncoderWorkCounter frame_work{};
        ScopedEncWork const work_guard(&frame_work);
        thread_local FastWork work;
        size_t const count = static_cast<size_t>(n);
        for (size_t s = 0; s < 4u; ++s) {
            if (work.signals[s].size() < count) work.signals[s].resize(count);
            if (work.residuals[s].size() < count) work.residuals[s].resize(count);
        }
        int32_t *const left = work.signals[0].data(), *const right = work.signals[1].data();
        int32_t *const mid = work.signals[2].data(), *const side = work.signals[3].data();

        uint32_t const used = (bytes_per_sample == 2 ? kern.read16 : kern.read24)(pcm, n, left, right);
        if (used == 0u) return {};
        int const unused_bits = static_cast<int>(std::countr_zero(used));
        if (unused_bits > 0) {
            for (int i = 0; i < n; ++i) left[i] >>= unused_bits;
            for (int i = 0; i < n; ++i) right[i] >>= unused_bits;
        }
        int32_t peak = kern.mid_side(left, right, n, mid, side);

        // Left, right, mid and side: one fit each. When the spectrum falls steeply, the first difference of the samples
        // may leave less; its autocorrelation follows from that of the samples.
        std::array<FastFit, 4> fits;
        auto pair_bits = [](const std::array<FastFit, 4> &f) {
            return std::min(
                {f[0].bits + f[1].bits, f[0].bits + f[3].bits, f[1].bits + f[3].bits, f[2].bits + f[3].bits});
        };
        const double *w = tapered_window(n);
        int frame_diff = 0;
        for (;;) {
            constexpr size_t kLags = static_cast<size_t>(kOrder) + 2u;
            std::array<std::array<double, kLags>, 4> r{};
            auto correlate = [&](size_t s) {
                const double *f = windowed(n, [&](double *out) { kern.window(work.signals[s].data(), w, n, out); });
                kern.autocorr(f, n, kOrder + 1, r[s].data());
                count_lpc_search_macs(static_cast<uint64_t>(n) * static_cast<uint64_t>(kLags));
            };
            for (size_t const s : {size_t{0}, size_t{1}, size_t{3}}) correlate(s);
            // That of the mid follows from those of left, right, and side, unless hardly anything is left of it.
            for (size_t k = 0; k < kLags; ++k) r[2][k] = 0.25 * (2.0 * (r[0][k] + r[1][k]) - r[3][k]);
            if (!(r[2][0] > 1e-3 * (r[0][0] + r[1][0]))) correlate(2u);
            for (size_t s = 0; s < 4u; ++s) fits[s] = solve_fit(r[s].data(), n, kOrder);
            if (frame_diff == 1 || !(r[0][1] > 0.95 * r[0][0] || r[1][1] > 0.95 * r[1][0])) break;
            std::array<FastFit, 4> diff_fits;
            for (size_t s = 0; s < 4u; ++s) {
                std::array<double, kLags> d{};
                for (size_t k = 0; k + 1u < kLags; ++k)
                    d[k] = 2.0 * r[s][k] - r[s][k == 0u ? 1u : k - 1u] - r[s][k + 1u];
                diff_fits[s] = solve_fit(d.data(), n, kOrder);
            }
            if (pair_bits(diff_fits) + 0.002 * static_cast<double>(n) + 16.0 >= pair_bits(fits)) break;
            frame_diff = 1;
            for (int i = n - 1; i >= 1; --i) left[i] -= left[i - 1];
            for (int i = n - 1; i >= 1; --i) right[i] -= right[i - 1];
            peak = kern.mid_side(left, right, n, mid, side);
        }

        // Low bits that a single signal does not use: the side of two odd channels is even throughout.
        std::array<uint8_t, 4> shifts{};
        std::array<bool, 4> silent{};
        for (size_t s = 0; s < 4u; ++s) {
            int32_t *x = work.signals[s].data();
            uint32_t bits = 0u;
            for (int i = 0; i < n; ++i) bits |= static_cast<uint32_t>(x[i]);
            silent[s] = bits == 0u;
            int const shift = silent[s] ? 0 : static_cast<int>(std::countr_zero(bits));
            shifts[s] = static_cast<uint8_t>(shift);
            if (shift == 0) continue;
            for (int i = 0; i < n; ++i) x[i] >>= shift;
            fits[s].bits -= static_cast<double>(shift) * static_cast<double>(n);
        }

        // The stereo mode: first from the energies of the fits, then from the residuals themselves, which also show
        // where in the frame the errors are.
        auto cheapest_mode = [](const std::array<double, 4> &bits, int mode) {
            std::array<double, 4> const pairs{bits[0] + bits[1], bits[0] + bits[3], bits[1] + bits[3],
                                              bits[2] + bits[3]};
            for (int m = 0; m < 4; ++m)
                if (pairs[static_cast<size_t>(m)] < pairs[static_cast<size_t>(mode)]) mode = m;
            return mode;
        };
        int mode = cheapest_mode({fits[0].bits, fits[1].bits, fits[2].bits, fits[3].bits}, 0);
        std::array<double, 4> bits{};
        for (size_t s = 0; s < 4u; ++s) {
            if (!predict(kern, work.signals[s].data(), n, fits[s], peak, work.lpc, work.residuals[s].data())) return {};
            bits[s] = residual_bits(kern, work.residuals[s].data(), n) + 6.0 * static_cast<double>(fits[s].order);
        }
        mode = cheapest_mode(bits, mode);

        bool unusual = false;
        bool in_range = true;
        std::array<size_t, 4> coded{}; // bytes of the residual block of each signal
        auto code_frame = [&](int stereo_mode, bool plan) {
            std::vector<uint8_t> out;
            out.push_back(static_cast<uint8_t>((frame_diff << 5) | unused_bits));
            out.push_back(static_cast<uint8_t>(stereo_mode));
            out.push_back(0u); // no filter between the residuals
            for (size_t c = 0; c < 2u; ++c) {
                size_t const s = kModeSignals[static_cast<size_t>(stereo_mode)][c];
                if (silent[s]) {
                    out.push_back(1u);
                    continue;
                }
                const int32_t *r = work.residuals[s].data();
                if (stereo_mode == 1 && c == 1u) { // this mode stores right - left
                    if (work.negated.size() < count) {
                        work.negated.resize(count);
                        work.negated_residual.resize(count);
                    }
                    for (size_t i = 0; i < count; ++i) work.negated[i] = -side[i];
                    int32_t *const nr = work.negated_residual.data();
                    in_range = in_range && predict(kern, work.negated.data(), n, fits[s], peak, work.lpc, nr);
                    if (!in_range) return out;
                    r = nr;
                }
                out.push_back(static_cast<uint8_t>(shifts[s] << 1));
                out.push_back(0u); // no adaptive stages
                out.push_back(kGrid);
                pack_parcor_codes({fits[s].q.begin(), fits[s].q.begin() + fits[s].order}, kGrid, out);
                size_t const length_at = out.size();
                rans::push_u32_le(out, 0u);
                size_t const block_at = out.size();
                bool const unusual_shape = is_unusual(append_residual_block(kern, r, n, work, out));
                frame_work.rans_candidates += 1u;
                frame_work.rans_eval_samples += count;
                coded[s] = out.size() - block_at;
                unusual = unusual || unusual_shape;
                if (plan && unusual_shape) { // the planner of the other presets chooses the scales by their cost
                    work.wide.assign(r, r + n);
                    std::vector<uint8_t> const planned = rans::encode_residuals(
                        work.wide.data(), n, 1, nullptr, &frame_work.rans_candidates, &frame_work.rans_eval_samples);
                    if (planned.size() < out.size() - block_at) {
                        out.resize(block_at);
                        out.insert(out.end(), planned.begin(), planned.end());
                    }
                }
                uint32_t const length = static_cast<uint32_t>(out.size() - block_at);
                for (size_t i = 0; i < 4u; ++i) out[length_at + i] = static_cast<uint8_t>(length >> (8u * i));
            }
            return out;
        };

        std::vector<uint8_t> frame = code_frame(mode, false);
        if (unusual && in_range) { // the estimates say little here: compare what the coder makes of each signal
            std::vector<uint8_t> other;
            auto coded_size = [&](const std::vector<int32_t> &residual) {
                other.clear();
                (void)append_residual_block(kern, residual.data(), n, work, other);
                frame_work.rans_candidates += 1u;
                frame_work.rans_eval_samples += count;
                return other.size();
            };
            if (work.spare.size() < count) work.spare.resize(count);
            for (size_t s = 0; s < 4u; ++s) {
                if (silent[s]) continue;
                if (coded[s] == 0u) coded[s] = coded_size(work.residuals[s]);
                // Clicks and clipped samples disturb a long predictor: try short ones.
                FastFit const whole = fits[s];
                for (int const order : kShortOrders) {
                    FastFit part = whole;
                    part.order = order;
                    if (order >= whole.order ||
                        !predict(kern, work.signals[s].data(), n, part, peak, work.lpc, work.spare.data()))
                        continue;
                    size_t const size = coded_size(work.spare);
                    if (size >= coded[s]) continue;
                    coded[s] = size;
                    fits[s] = part;
                    work.residuals[s].swap(work.spare);
                }
            }
            std::array<double, 4> bytes{};
            for (size_t s = 0; s < 4u; ++s) bytes[s] = static_cast<double>(coded[s]);
            mode = cheapest_mode(bytes, mode);
            frame = code_frame(mode, true);
        }
        if (!in_range) return {};
        if (stats_out != nullptr) {
            *stats_out = {};
            const auto &pair = kModeSignals[static_cast<size_t>(mode)];
            stats_out->decode_macs = 0.5 * static_cast<double>(fits[pair[0]].order + fits[pair[1]].order);
            stats_out->enc_work = frame_work;
        }
        return frame;
    }

} // namespace takx::detail
