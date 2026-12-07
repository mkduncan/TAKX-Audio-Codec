// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#ifndef TAK_DECODER_SIMD_DOT_HPP
#define TAK_DECODER_SIMD_DOT_HPP

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <type_traits>

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#define TAK_X86_SIMD 1
#include <immintrin.h>
#if defined(_MSC_VER) || defined(_WIN32)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#else
#define TAK_X86_SIMD 0
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
#define TAK_ARM_NEON 1
#include <arm_neon.h>
#else
#define TAK_ARM_NEON 0
#endif

namespace takdecomp::simd {

    inline int32_t clip_intp2_13(int32_t a) {
        return std::clamp(a, -8192, 8191);
    }

    inline std::atomic<bool> &simd_disable_state() noexcept {
        static std::atomic<bool> disabled = []() noexcept -> bool {
#if defined(_MSC_VER)
            char *val = nullptr;
            size_t len = 0;
            bool const off =
                (_dupenv_s(&val, &len, "TAKX_DISABLE_SIMD") == 0 && val != nullptr && val[0] != '\0' && val[0] != '0');
            std::free(val);
            return off;
#else
            const char *val = std::getenv("TAKX_DISABLE_SIMD");
            return val != nullptr && val[0] != '\0' && val[0] != '0';
#endif
        }();
        return disabled;
    }

    inline bool simd_disabled() noexcept {
        return simd_disable_state().load(std::memory_order_relaxed);
    }

    inline void set_simd_disabled(bool disable) noexcept {
        simd_disable_state().store(disable, std::memory_order_relaxed);
    }

    inline bool cpu_supports_sse2() {
        if (simd_disabled()) return false;
#if TAK_X86_SIMD
#if defined(__x86_64__) || defined(_M_X64)
        return true;
#else
        static const bool supported = []() -> bool {
#if defined(_MSC_VER) || defined(_WIN32)
            int regs[4]{};
            __cpuid(regs, 0);
            if (regs[0] < 1) return false;
            __cpuid(regs, 1);
            return (regs[3] & (1 << 26)) != 0; // SSE2 is EDX bit 26
#else
            unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
            if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) return false;
            return (edx & (1u << 26)) != 0u;
#endif
        }();
        return supported;
#endif
#else
        return false;
#endif
    }

    inline bool cpu_supports_avx2() {
        if (simd_disabled()) return false;
#if TAK_X86_SIMD
        static const bool supported = []() -> bool {
#if defined(_MSC_VER) || defined(_WIN32)
            int regs[4]{};
            __cpuid(regs, 0);
            if (regs[0] < 7) return false;
            __cpuid(regs, 1);
            // Check OSXSAVE (bit 27) and AVX (bit 28) in ECX
            if ((regs[2] & ((1 << 27) | (1 << 28))) != ((1 << 27) | (1 << 28))) return false;
            unsigned long long const xcr0 = _xgetbv(0);
            // Check OS saves XMM (bit 1) and YMM (bit 2) state
            if ((xcr0 & 0x6ULL) != 0x6ULL) return false;
            __cpuidex(regs, 7, 0);
            return (regs[1] & (1 << 5)) != 0; // AVX2 is EBX bit 5
#else
            unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
            if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) return false;
            if ((ecx & ((1u << 27) | (1u << 28))) != ((1u << 27) | (1u << 28))) return false;
            unsigned int xlo = 0, xhi = 0;
            __asm__ volatile("xgetbv" : "=a"(xlo), "=d"(xhi) : "c"(0));
            if ((xlo & 0x6u) != 0x6u) return false;
            if (!__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)) return false;
            return (ebx & (1u << 5)) != 0u;
#endif
        }();
        return supported;
#else
        return false;
#endif
    }

    inline bool cpu_supports_avx2_fma() {
#if TAK_X86_SIMD
        static const bool supported = []() -> bool {
#if defined(_MSC_VER) || defined(_WIN32)
            int regs[4]{};
            __cpuid(regs, 0);
            if (regs[0] < 7) return false;
            __cpuid(regs, 1);
            // Check OSXSAVE (bit 27), AVX (bit 28), and FMA (bit 12) in ECX
            constexpr int kNeed = (1 << 27) | (1 << 28) | (1 << 12);
            if ((regs[2] & kNeed) != kNeed) return false;
            unsigned long long const xcr0 = _xgetbv(0);
            if ((xcr0 & 0x6ULL) != 0x6ULL) return false;
            __cpuidex(regs, 7, 0);
            return (regs[1] & (1 << 5)) != 0; // AVX2 is EBX bit 5
#else
            unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
            if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) return false;
            constexpr unsigned int kNeed = (1u << 27) | (1u << 28) | (1u << 12);
            if ((ecx & kNeed) != kNeed) return false;
            unsigned int xlo = 0, xhi = 0;
            __asm__ volatile("xgetbv" : "=a"(xlo), "=d"(xhi) : "c"(0));
            if ((xlo & 0x6u) != 0x6u) return false;
            if (!__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)) return false;
            return (ebx & (1u << 5)) != 0u;
#endif
        }();
        return supported;
#else
        return false;
#endif
    }

    inline uint32_t dot_i16_scalar(const int16_t *a, const int16_t *b, int n) {
        uint32_t v0 = 0, v1 = 0, v2 = 0, v3 = 0;
        int j = 0;
        for (; j + 3 < n; j += 4) {
            v0 += static_cast<uint32_t>(static_cast<int32_t>(a[j]) * static_cast<int32_t>(b[j]));
            v1 += static_cast<uint32_t>(static_cast<int32_t>(a[j + 1]) * static_cast<int32_t>(b[j + 1]));
            v2 += static_cast<uint32_t>(static_cast<int32_t>(a[j + 2]) * static_cast<int32_t>(b[j + 2]));
            v3 += static_cast<uint32_t>(static_cast<int32_t>(a[j + 3]) * static_cast<int32_t>(b[j + 3]));
        }
        uint32_t v = (v0 + v1) + (v2 + v3);
        for (; j < n; j++) {
            v += static_cast<uint32_t>(static_cast<int32_t>(a[j]) * static_cast<int32_t>(b[j]));
        }
        return v;
    }

    template <bool ZeroShift>
    inline void reconstruct_subframe_ord4(int32_t *__restrict dec_ptr, int16_t *__restrict residues,
                                          const int16_t *__restrict filter, int filter_quant, int dshift, int rem) {
        uint32_t const round_bias = 1u << (filter_quant - 1);
        uint32_t const f0 = static_cast<uint32_t>(static_cast<int32_t>(filter[0]));
        uint32_t const f1 = static_cast<uint32_t>(static_cast<int32_t>(filter[1]));
        uint32_t const f2 = static_cast<uint32_t>(static_cast<int32_t>(filter[2]));
        uint32_t const f3 = static_cast<uint32_t>(static_cast<int32_t>(filter[3]));
        uint32_t h0 = static_cast<uint32_t>(static_cast<int32_t>(residues[0]));
        uint32_t h1 = static_cast<uint32_t>(static_cast<int32_t>(residues[1]));
        uint32_t h2 = static_cast<uint32_t>(static_cast<int32_t>(residues[2]));
        uint32_t h3 = static_cast<uint32_t>(static_cast<int32_t>(residues[3]));
        for (int i = 0; i < rem; ++i) {
            uint32_t const v = (round_bias + h0 * f0 + h1 * f1 + h2 * f2) + h3 * f3;
            int32_t const clipped = clip_intp2_13(static_cast<int32_t>(v) >> filter_quant);
            int32_t sample = 0;
            int16_t nr = 0;
            if constexpr (ZeroShift) {
                sample = static_cast<int32_t>(static_cast<uint32_t>(clipped) - static_cast<uint32_t>(dec_ptr[i]));
                nr = static_cast<int16_t>(sample);
            } else {
                uint32_t const pred = static_cast<uint32_t>(clipped) << dshift;
                sample = static_cast<int32_t>(pred - static_cast<uint32_t>(dec_ptr[i]));
                nr = static_cast<int16_t>(sample >> dshift);
            }
            dec_ptr[i] = sample;
            h0 = h1;
            h1 = h2;
            h2 = h3;
            h3 = static_cast<uint32_t>(static_cast<int32_t>(nr));
        }
    }

#if TAK_X86_SIMD
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("sse2")))
#endif
    inline uint32_t hsum_epi32_128(__m128i s) {
        __m128i const hi64 = _mm_unpackhi_epi64(s, s);
        __m128i const sum64 = _mm_add_epi32(s, hi64);
        __m128i const hi32 = _mm_shuffle_epi32(sum64, _MM_SHUFFLE(1, 1, 1, 1));
        __m128i const sum32 = _mm_add_epi32(sum64, hi32);
        return static_cast<uint32_t>(_mm_cvtsi128_si32(sum32));
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("sse2")))
#endif
    inline uint32_t dot_i16_sse2(const int16_t *a, const int16_t *b, int n) {
        __m128i acc0 = _mm_setzero_si128();
        __m128i acc1 = _mm_setzero_si128();
        int j = 0;
        for (; j + 15 < n; j += 16) {
            __m128i const va0 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(a + j));
            __m128i const vb0 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(b + j));
            __m128i const va1 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(a + j + 8));
            __m128i const vb1 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(b + j + 8));
            acc0 = _mm_add_epi32(acc0, _mm_madd_epi16(va0, vb0));
            acc1 = _mm_add_epi32(acc1, _mm_madd_epi16(va1, vb1));
        }
        acc0 = _mm_add_epi32(acc0, acc1);
        for (; j + 7 < n; j += 8) {
            __m128i const va = _mm_loadu_si128(reinterpret_cast<const __m128i *>(a + j));
            __m128i const vb = _mm_loadu_si128(reinterpret_cast<const __m128i *>(b + j));
            acc0 = _mm_add_epi32(acc0, _mm_madd_epi16(va, vb));
        }
        uint32_t v = hsum_epi32_128(acc0);
        for (; j < n; j++) {
            v += static_cast<uint32_t>(static_cast<int32_t>(a[j]) * static_cast<int32_t>(b[j]));
        }
        return v;
    }

    template <bool ZeroShift>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    inline void reconstruct_subframe_avx2_impl(int32_t *__restrict dec_ptr, int16_t *__restrict residues,
                                               int residues_cap, const int16_t *__restrict filter, int filter_order,
                                               int filter_quant, int dshift, int rem) {
        // Block-Tiled 8-Sample Lookahead AVX2 + Lower-Triangular GPR IIR:
        // Zeroes residues[i+P .. i+P+7] before each 8-sample block so 8 parallel
        // AVX2 rows compute ALL known history taps with 8x fewer filter loads and
        // zero masking, followed by a minimal register-only 8x8 triangular tail.
        int const p_pad = (filter_order == 12) ? 16 : ((filter_order + 7) & ~7);
        int const y = residues_cap - p_pad - 16;
        uint32_t const round_bias = 1u << (filter_quant - 1);
        if (y < 8 || filter_order < 8 || filter_order > 256) {
            int const y_fb = residues_cap - filter_order;
            while (rem > 0) {
                int const tmp = std::min(y_fb, rem);
                for (int i = 0; i < tmp; ++i) {
                    uint32_t const v = round_bias + dot_i16_sse2(residues + i, filter, filter_order);
                    int32_t const clipped = clip_intp2_13(static_cast<int32_t>(v) >> filter_quant);
                    int32_t const sample =
                        ZeroShift
                            ? static_cast<int32_t>(static_cast<uint32_t>(clipped) - static_cast<uint32_t>(*dec_ptr))
                            : static_cast<int32_t>((static_cast<uint32_t>(clipped) << dshift) -
                                                   static_cast<uint32_t>(*dec_ptr));
                    *dec_ptr++ = sample;
                    residues[filter_order + i] =
                        ZeroShift ? static_cast<int16_t>(sample) : static_cast<int16_t>(sample >> dshift);
                }
                rem -= tmp;
                if (rem > 0) {
                    std::memmove(residues, residues + tmp, static_cast<size_t>(2 * filter_order));
                }
            }
            return;
        }

        alignas(32) int16_t fpad[256];
        std::memcpy(fpad, filter, static_cast<size_t>(filter_order) * sizeof(int16_t));
        for (int j = filter_order; j < p_pad; ++j) fpad[j] = 0;

        uint32_t const f1 = static_cast<uint32_t>(static_cast<int32_t>(filter[filter_order - 1]));
        uint32_t const f2 = static_cast<uint32_t>(static_cast<int32_t>(filter[filter_order - 2]));
        uint32_t const f3 = static_cast<uint32_t>(static_cast<int32_t>(filter[filter_order - 3]));
        uint32_t const f4 = static_cast<uint32_t>(static_cast<int32_t>(filter[filter_order - 4]));
        uint32_t const f5 = static_cast<uint32_t>(static_cast<int32_t>(filter[filter_order - 5]));
        uint32_t const f6 = static_cast<uint32_t>(static_cast<int32_t>(filter[filter_order - 6]));
        uint32_t const f7 = static_cast<uint32_t>(static_cast<int32_t>(filter[filter_order - 7]));
        __m128i const v_bias = _mm_set1_epi32(static_cast<int>(round_bias));
        __m128i const v_zero128 = _mm_setzero_si128();
        bool const has_pad_extra = (p_pad > filter_order);

        while (rem > 0) {
            int const tmp = std::min(y, rem);
            int i = 0;
            for (; i + 7 < tmp; i += 8) {
                _mm_storeu_si128(reinterpret_cast<__m128i *>(residues + i + filter_order), v_zero128);
                if (has_pad_extra) {
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(residues + i + filter_order + 8), v_zero128);
                }

                const int16_t *r0 = residues + i;
                __m128i s0, s1, s2, s3, s4, s5, s6, s7;
                int j = 0;
                if (p_pad >= 16) {
                    __m256i a0 = _mm256_setzero_si256();
                    __m256i a1 = _mm256_setzero_si256();
                    __m256i a2 = _mm256_setzero_si256();
                    __m256i a3 = _mm256_setzero_si256();
                    __m256i a4 = _mm256_setzero_si256();
                    __m256i a5 = _mm256_setzero_si256();
                    __m256i a6 = _mm256_setzero_si256();
                    __m256i a7 = _mm256_setzero_si256();
                    for (; j + 15 < p_pad; j += 16) {
                        __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + j));
                        a0 = _mm256_add_epi32(
                            a0,
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 0)), vf));
                        a1 = _mm256_add_epi32(
                            a1,
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 1)), vf));
                        a2 = _mm256_add_epi32(
                            a2,
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 2)), vf));
                        a3 = _mm256_add_epi32(
                            a3,
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 3)), vf));
                        a4 = _mm256_add_epi32(
                            a4,
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 4)), vf));
                        a5 = _mm256_add_epi32(
                            a5,
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 5)), vf));
                        a6 = _mm256_add_epi32(
                            a6,
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 6)), vf));
                        a7 = _mm256_add_epi32(
                            a7,
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 7)), vf));
                    }
                    s0 = _mm_add_epi32(_mm256_castsi256_si128(a0), _mm256_extracti128_si256(a0, 1));
                    s1 = _mm_add_epi32(_mm256_castsi256_si128(a1), _mm256_extracti128_si256(a1, 1));
                    s2 = _mm_add_epi32(_mm256_castsi256_si128(a2), _mm256_extracti128_si256(a2, 1));
                    s3 = _mm_add_epi32(_mm256_castsi256_si128(a3), _mm256_extracti128_si256(a3, 1));
                    s4 = _mm_add_epi32(_mm256_castsi256_si128(a4), _mm256_extracti128_si256(a4, 1));
                    s5 = _mm_add_epi32(_mm256_castsi256_si128(a5), _mm256_extracti128_si256(a5, 1));
                    s6 = _mm_add_epi32(_mm256_castsi256_si128(a6), _mm256_extracti128_si256(a6, 1));
                    s7 = _mm_add_epi32(_mm256_castsi256_si128(a7), _mm256_extracti128_si256(a7, 1));
                } else {
                    s0 = s1 = s2 = s3 = s4 = s5 = s6 = s7 = v_zero128;
                }
                if (j < p_pad) {
                    __m128i const vf128 = _mm_load_si128(reinterpret_cast<const __m128i *>(fpad + j));
                    s0 = _mm_add_epi32(
                        s0, _mm_madd_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i *>(r0 + j + 0)), vf128));
                    s1 = _mm_add_epi32(
                        s1, _mm_madd_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i *>(r0 + j + 1)), vf128));
                    s2 = _mm_add_epi32(
                        s2, _mm_madd_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i *>(r0 + j + 2)), vf128));
                    s3 = _mm_add_epi32(
                        s3, _mm_madd_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i *>(r0 + j + 3)), vf128));
                    s4 = _mm_add_epi32(
                        s4, _mm_madd_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i *>(r0 + j + 4)), vf128));
                    s5 = _mm_add_epi32(
                        s5, _mm_madd_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i *>(r0 + j + 5)), vf128));
                    s6 = _mm_add_epi32(
                        s6, _mm_madd_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i *>(r0 + j + 6)), vf128));
                    s7 = _mm_add_epi32(
                        s7, _mm_madd_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i *>(r0 + j + 7)), vf128));
                }

                __m128i const p03 =
                    _mm_add_epi32(_mm_hadd_epi32(_mm_hadd_epi32(s0, s1), _mm_hadd_epi32(s2, s3)), v_bias);
                __m128i const p47 =
                    _mm_add_epi32(_mm_hadd_epi32(_mm_hadd_epi32(s4, s5), _mm_hadd_epi32(s6, s7)), v_bias);
                alignas(16) uint32_t p[8];
                _mm_store_si128(reinterpret_cast<__m128i *>(p), p03);
                _mm_store_si128(reinterpret_cast<__m128i *>(p + 4), p47);

                auto step = [&](uint32_t v, int k) -> uint32_t {
                    int32_t const clipped = clip_intp2_13(static_cast<int32_t>(v) >> filter_quant);
                    int32_t sample = 0;
                    int16_t nr = 0;
                    if constexpr (ZeroShift) {
                        sample =
                            static_cast<int32_t>(static_cast<uint32_t>(clipped) - static_cast<uint32_t>(dec_ptr[k]));
                        nr = static_cast<int16_t>(sample);
                    } else {
                        uint32_t const pred = static_cast<uint32_t>(clipped) << dshift;
                        sample = static_cast<int32_t>(pred - static_cast<uint32_t>(dec_ptr[k]));
                        nr = static_cast<int16_t>(sample >> dshift);
                    }
                    dec_ptr[k] = sample;
                    residues[i + filter_order + k] = nr;
                    return static_cast<uint32_t>(static_cast<int32_t>(nr));
                };

                uint32_t const nr0 = step(p[0], 0);
                p[1] += nr0 * f1;
                p[2] += nr0 * f2;
                p[3] += nr0 * f3;
                p[4] += nr0 * f4;
                p[5] += nr0 * f5;
                p[6] += nr0 * f6;
                p[7] += nr0 * f7;

                uint32_t const nr1 = step(p[1], 1);
                p[2] += nr1 * f1;
                p[3] += nr1 * f2;
                p[4] += nr1 * f3;
                p[5] += nr1 * f4;
                p[6] += nr1 * f5;
                p[7] += nr1 * f6;

                uint32_t const nr2 = step(p[2], 2);
                p[3] += nr2 * f1;
                p[4] += nr2 * f2;
                p[5] += nr2 * f3;
                p[6] += nr2 * f4;
                p[7] += nr2 * f5;

                uint32_t const nr3 = step(p[3], 3);
                p[4] += nr3 * f1;
                p[5] += nr3 * f2;
                p[6] += nr3 * f3;
                p[7] += nr3 * f4;

                uint32_t const nr4 = step(p[4], 4);
                p[5] += nr4 * f1;
                p[6] += nr4 * f2;
                p[7] += nr4 * f3;

                uint32_t const nr5 = step(p[5], 5);
                p[6] += nr5 * f1;
                p[7] += nr5 * f2;

                uint32_t const nr6 = step(p[6], 6);
                p[7] += nr6 * f1;

                (void)step(p[7], 7);
                dec_ptr += 8;
            }
            for (; i < tmp; ++i) {
                uint32_t const v = round_bias + dot_i16_sse2(residues + i, filter, filter_order);
                int32_t const clipped = clip_intp2_13(static_cast<int32_t>(v) >> filter_quant);
                int32_t sample = 0;
                int16_t nr = 0;
                if constexpr (ZeroShift) {
                    sample = static_cast<int32_t>(static_cast<uint32_t>(clipped) - static_cast<uint32_t>(*dec_ptr));
                    nr = static_cast<int16_t>(sample);
                } else {
                    uint32_t const pred = static_cast<uint32_t>(clipped) << dshift;
                    sample = static_cast<int32_t>(pred - static_cast<uint32_t>(*dec_ptr));
                    nr = static_cast<int16_t>(sample >> dshift);
                }
                *dec_ptr++ = sample;
                residues[filter_order + i] = nr;
            }
            rem -= tmp;
            if (rem > 0) {
                std::memmove(residues, residues + tmp, static_cast<size_t>(2 * filter_order));
            }
        }
    }

    inline void reconstruct_subframe_avx2(int32_t *__restrict dec_ptr, int16_t *__restrict residues, int residues_cap,
                                          const int16_t *__restrict filter, int filter_order, int filter_quant,
                                          int dshift, int x) {
        if (dshift == 0) {
            reconstruct_subframe_avx2_impl<true>(dec_ptr, residues, residues_cap, filter, filter_order, filter_quant, 0,
                                                 x);
        } else {
            reconstruct_subframe_avx2_impl<false>(dec_ptr, residues, residues_cap, filter, filter_order, filter_quant,
                                                  dshift, x);
        }
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    inline void decorrelate_fir_avx2(int32_t *__restrict p1, const int32_t *__restrict p2, int16_t *__restrict residues,
                                     int residues_cap, const int16_t *__restrict filter, int filter_order, int dshift,
                                     int length2) {
        int const x = residues_cap - filter_order;
        __m128i const v_round = _mm_set1_epi32(1 << 9);
        __m128i const v_min13 = _mm_set1_epi32(-8192);
        __m128i const v_max13 = _mm_set1_epi32(8191);
        __m128i const v_dshift = _mm_cvtsi32_si128(dshift);
        __m256i const vf256 = (filter_order == 16) ? _mm256_loadu_si256(reinterpret_cast<const __m256i *>(filter))
                                                   : _mm256_setzero_si256();
        __m128i const vf128 =
            (filter_order == 8) ? _mm_loadu_si128(reinterpret_cast<const __m128i *>(filter)) : _mm_setzero_si128();

        while (length2 > 0) {
            int const tmp = std::min(length2, x);
            int const load_cnt = tmp - (tmp == length2 ? 1 : 0);
            int li = 0;
            for (; li + 7 < load_cnt; li += 8) {
                __m128i const lo = _mm_sra_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i *>(p2 + li)), v_dshift);
                __m128i const hi =
                    _mm_sra_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i *>(p2 + li + 4)), v_dshift);
                _mm_storeu_si128(reinterpret_cast<__m128i *>(residues + filter_order + li), _mm_packs_epi32(lo, hi));
            }
            for (; li < load_cnt; ++li) {
                residues[filter_order + li] = static_cast<int16_t>(std::clamp(p2[li] >> dshift, -32768, 32767));
            }
            p2 += load_cnt;

            int i = 0;
            if (filter_order == 16) {
                for (; i + 3 < tmp; i += 4) {
                    const int16_t *r = residues + i;
                    __m256i const a0 =
                        _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r + 0)), vf256);
                    __m256i const a1 =
                        _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r + 1)), vf256);
                    __m256i const a2 =
                        _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r + 2)), vf256);
                    __m256i const a3 =
                        _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r + 3)), vf256);
                    __m128i const s0 = _mm_add_epi32(_mm256_castsi256_si128(a0), _mm256_extracti128_si256(a0, 1));
                    __m128i const s1 = _mm_add_epi32(_mm256_castsi256_si128(a1), _mm256_extracti128_si256(a1, 1));
                    __m128i const s2 = _mm_add_epi32(_mm256_castsi256_si128(a2), _mm256_extracti128_si256(a2, 1));
                    __m128i const s3 = _mm_add_epi32(_mm256_castsi256_si128(a3), _mm256_extracti128_si256(a3, 1));
                    __m128i const sums = _mm_hadd_epi32(_mm_hadd_epi32(s0, s1), _mm_hadd_epi32(s2, s3));
                    __m128i hist = _mm_srai_epi32(_mm_add_epi32(sums, v_round), 10);
                    hist = _mm_max_epi32(v_min13, _mm_min_epi32(v_max13, hist));
                    __m128i const pred = _mm_sll_epi32(hist, v_dshift);
                    __m128i const cur = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p1 + i));
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(p1 + i), _mm_sub_epi32(pred, cur));
                }
            } else if (filter_order == 8) {
                for (; i + 3 < tmp; i += 4) {
                    const int16_t *r = residues + i;
                    __m128i const s0 = _mm_madd_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i *>(r + 0)), vf128);
                    __m128i const s1 = _mm_madd_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i *>(r + 1)), vf128);
                    __m128i const s2 = _mm_madd_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i *>(r + 2)), vf128);
                    __m128i const s3 = _mm_madd_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i *>(r + 3)), vf128);
                    __m128i const sums = _mm_hadd_epi32(_mm_hadd_epi32(s0, s1), _mm_hadd_epi32(s2, s3));
                    __m128i hist = _mm_srai_epi32(_mm_add_epi32(sums, v_round), 10);
                    hist = _mm_max_epi32(v_min13, _mm_min_epi32(v_max13, hist));
                    __m128i const pred = _mm_sll_epi32(hist, v_dshift);
                    __m128i const cur = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p1 + i));
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(p1 + i), _mm_sub_epi32(pred, cur));
                }
            }
            for (; i < tmp; ++i) {
                uint32_t v = (1u << 9) + dot_i16_sse2(residues + i, filter, filter_order);
                int32_t const hist = static_cast<int32_t>(v) >> 10;
                v = (static_cast<uint32_t>(clip_intp2_13(hist)) << dshift) - static_cast<uint32_t>(p1[i]);
                p1[i] = static_cast<int32_t>(v);
            }
            p1 += tmp;
            length2 -= tmp;
            if (length2 > 0) {
                std::memmove(residues, residues + tmp, static_cast<size_t>(2 * filter_order));
            }
        }
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    inline void pack_stereo_i16_avx2(const int32_t *__restrict c0, const int32_t *__restrict c1, int n,
                                     uint8_t *__restrict dst) {
        __m256i const mask = _mm256_set1_epi32(0x0000FFFF);
        int i = 0;
        for (; i + 7 < n; i += 8) {
            __m256i const a = _mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(c0 + i)), mask);
            __m256i const b = _mm256_slli_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(c1 + i)), 16);
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(dst + i * 4), _mm256_or_si256(a, b));
        }
        for (; i < n; ++i) {
            uint32_t const v0 = static_cast<uint32_t>(c0[i]);
            uint32_t const v1 = static_cast<uint32_t>(c1[i]);
            dst[i * 4 + 0] = static_cast<uint8_t>(v0 & 0xFFu);
            dst[i * 4 + 1] = static_cast<uint8_t>((v0 >> 8) & 0xFFu);
            dst[i * 4 + 2] = static_cast<uint8_t>(v1 & 0xFFu);
            dst[i * 4 + 3] = static_cast<uint8_t>((v1 >> 8) & 0xFFu);
        }
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    inline void pack_mono_i16_avx2(const int32_t *__restrict c0, int n, uint8_t *__restrict dst) {
        int i = 0;
        for (; i + 15 < n; i += 16) {
            __m256i const v0 = _mm256_srai_epi32(
                _mm256_slli_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(c0 + i)), 16), 16);
            __m256i const v1 = _mm256_srai_epi32(
                _mm256_slli_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(c0 + i + 8)), 16), 16);
            __m256i const p = _mm256_permute4x64_epi64(_mm256_packs_epi32(v0, v1), _MM_SHUFFLE(3, 1, 2, 0));
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(dst + i * 2), p);
        }
        for (; i < n; ++i) {
            uint32_t const v0 = static_cast<uint32_t>(c0[i]);
            dst[i * 2 + 0] = static_cast<uint8_t>(v0 & 0xFFu);
            dst[i * 2 + 1] = static_cast<uint8_t>((v0 >> 8) & 0xFFu);
        }
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    inline uint64_t compute_residuals_avx2(const int32_t *__restrict decoded, int eff_size,
                                           const int16_t *__restrict filter, int filter_order, int filter_quant,
                                           int dshift, int32_t *__restrict residuals_out) {
        // L1-resident chunked buffer pre-shifted upfront so the 4-row parallel FIR
        // kernel incurs zero store-to-load forwarding stalls and 4x fewer filter loads.
        constexpr int kBufCap = 4096;
        alignas(32) int16_t residues[kBufCap];
        for (int i = 0; i < filter_order; i++) {
            residues[i] = static_cast<int16_t>(decoded[i] >> dshift);
        }

        int const y = kBufCap - filter_order;
        int x = eff_size - filter_order;
        int out_idx = 0;
        uint32_t const round_bias = 1u << (filter_quant - 1);
        uint64_t sum_zz = 0;

        while (x > 0) {
            int const tmp = std::min(y, x);
            const int32_t *dec_chunk = decoded + filter_order + out_idx;
            for (int i = 0; i < tmp; i++) {
                residues[filter_order + i] = static_cast<int16_t>(dec_chunk[i] >> dshift);
            }

            int i = 0;
            for (; i + 3 < tmp; i += 4) {
                const int16_t *r0 = residues + i;
                __m256i a0 = _mm256_setzero_si256();
                __m256i a1 = _mm256_setzero_si256();
                __m256i a2 = _mm256_setzero_si256();
                __m256i a3 = _mm256_setzero_si256();
                int j = 0;
                for (; j + 15 < filter_order; j += 16) {
                    __m256i const vf = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(filter + j));
                    a0 = _mm256_add_epi32(
                        a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j)), vf));
                    a1 = _mm256_add_epi32(
                        a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 1 + j)), vf));
                    a2 = _mm256_add_epi32(
                        a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 2 + j)), vf));
                    a3 = _mm256_add_epi32(
                        a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 3 + j)), vf));
                }
                __m128i s0 = _mm_add_epi32(_mm256_castsi256_si128(a0), _mm256_extracti128_si256(a0, 1));
                __m128i s1 = _mm_add_epi32(_mm256_castsi256_si128(a1), _mm256_extracti128_si256(a1, 1));
                __m128i s2 = _mm_add_epi32(_mm256_castsi256_si128(a2), _mm256_extracti128_si256(a2, 1));
                __m128i s3 = _mm_add_epi32(_mm256_castsi256_si128(a3), _mm256_extracti128_si256(a3, 1));
                for (; j + 7 < filter_order; j += 8) {
                    __m128i const vf = _mm_loadu_si128(reinterpret_cast<const __m128i *>(filter + j));
                    s0 = _mm_add_epi32(s0,
                                       _mm_madd_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i *>(r0 + j)), vf));
                    s1 = _mm_add_epi32(
                        s1, _mm_madd_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i *>(r0 + 1 + j)), vf));
                    s2 = _mm_add_epi32(
                        s2, _mm_madd_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i *>(r0 + 2 + j)), vf));
                    s3 = _mm_add_epi32(
                        s3, _mm_madd_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i *>(r0 + 3 + j)), vf));
                }
                __m128i const t01 = _mm_hadd_epi32(s0, s1);
                __m128i const t23 = _mm_hadd_epi32(s2, s3);
                __m128i const sums = _mm_hadd_epi32(t01, t23);
                alignas(16) uint32_t v[4];
                _mm_store_si128(reinterpret_cast<__m128i *>(v), sums);
                for (; j < filter_order; j++) {
                    int32_t const fj = filter[j];
                    v[0] += static_cast<uint32_t>(static_cast<int32_t>(r0[j]) * fj);
                    v[1] += static_cast<uint32_t>(static_cast<int32_t>(r0[1 + j]) * fj);
                    v[2] += static_cast<uint32_t>(static_cast<int32_t>(r0[2 + j]) * fj);
                    v[3] += static_cast<uint32_t>(static_cast<int32_t>(r0[3 + j]) * fj);
                }
                for (int k = 0; k < 4; k++) {
                    int32_t const clipped = clip_intp2_13(static_cast<int32_t>(round_bias + v[k]) >> filter_quant);
                    uint32_t const pred = static_cast<uint32_t>(clipped) << dshift;
                    int32_t const actual = decoded[filter_order + out_idx];
                    int32_t const res = static_cast<int32_t>(pred - static_cast<uint32_t>(actual));
                    residuals_out[out_idx] = res;
                    sum_zz += (static_cast<uint32_t>(res) << 1) ^ (res < 0 ? ~0u : 0u);
                    out_idx++;
                }
            }
            for (; i < tmp; i++) {
                const int16_t *rptr = residues + i;
                __m256i acc0 = _mm256_setzero_si256();
                int j = 0;
                for (; j + 15 < filter_order; j += 16) {
                    __m256i const va = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rptr + j));
                    __m256i const vb = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(filter + j));
                    acc0 = _mm256_add_epi32(acc0, _mm256_madd_epi16(va, vb));
                }
                __m128i s128 = _mm_add_epi32(_mm256_castsi256_si128(acc0), _mm256_extracti128_si256(acc0, 1));
                for (; j + 7 < filter_order; j += 8) {
                    __m128i const va = _mm_loadu_si128(reinterpret_cast<const __m128i *>(rptr + j));
                    __m128i const vb = _mm_loadu_si128(reinterpret_cast<const __m128i *>(filter + j));
                    s128 = _mm_add_epi32(s128, _mm_madd_epi16(va, vb));
                }
                uint32_t v = round_bias + hsum_epi32_128(s128);
                for (; j < filter_order; j++) {
                    v += static_cast<uint32_t>(static_cast<int32_t>(rptr[j]) * static_cast<int32_t>(filter[j]));
                }
                int32_t const clipped = clip_intp2_13(static_cast<int32_t>(v) >> filter_quant);
                uint32_t const pred = static_cast<uint32_t>(clipped) << dshift;
                int32_t const actual = decoded[filter_order + out_idx];
                int32_t const res = static_cast<int32_t>(pred - static_cast<uint32_t>(actual));
                residuals_out[out_idx] = res;
                sum_zz += (static_cast<uint32_t>(res) << 1) ^ (res < 0 ? ~0u : 0u);
                out_idx++;
            }
            x -= tmp;
            if (x > 0) {
                std::memmove(residues, residues + tmp, static_cast<size_t>(2 * filter_order));
            }
        }
        return sum_zz;
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2,fma")))
#endif
    inline double hsum_pd_256(__m256d v) {
        __m128d const lo = _mm256_castpd256_pd128(v);
        __m128d const hi = _mm256_extractf128_pd(v, 1);
        __m128d const s = _mm_add_pd(lo, hi);
        __m128d const hi64 = _mm_unpackhi_pd(s, s);
        return _mm_cvtsd_f64(_mm_add_sd(s, hi64));
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2,fma")))
#endif
    inline void autocorr_range_d_avx2_fma(const double *__restrict data, int len, double *__restrict r, int lag_lo,
                                          int lag_hi) {
        int k = lag_lo;
        for (; k + 3 <= lag_hi; k += 4) {
            int const n_common = len - (k + 3);
            __m256d c0 = _mm256_setzero_pd();
            __m256d c1 = _mm256_setzero_pd();
            __m256d c2 = _mm256_setzero_pd();
            __m256d c3 = _mm256_setzero_pd();
            const double *a0 = data + k;
            const double *a1 = data + k + 1;
            const double *a2 = data + k + 2;
            const double *a3 = data + k + 3;
            int i = 0;
            for (; i + 3 < n_common; i += 4) {
                __m256d const vb = _mm256_loadu_pd(data + i);
                c0 = _mm256_fmadd_pd(_mm256_loadu_pd(a0 + i), vb, c0);
                c1 = _mm256_fmadd_pd(_mm256_loadu_pd(a1 + i), vb, c1);
                c2 = _mm256_fmadd_pd(_mm256_loadu_pd(a2 + i), vb, c2);
                c3 = _mm256_fmadd_pd(_mm256_loadu_pd(a3 + i), vb, c3);
            }
            double s0 = hsum_pd_256(c0);
            double s1 = hsum_pd_256(c1);
            double s2 = hsum_pd_256(c2);
            double s3 = hsum_pd_256(c3);
            for (int j = i; j < len - k; j++) s0 += a0[j] * data[j];
            for (int j = i; j < len - (k + 1); j++) s1 += a1[j] * data[j];
            for (int j = i; j < len - (k + 2); j++) s2 += a2[j] * data[j];
            for (int j = i; j < len - (k + 3); j++) s3 += a3[j] * data[j];
            r[k] = s0;
            r[k + 1] = s1;
            r[k + 2] = s2;
            r[k + 3] = s3;
        }
        for (; k <= lag_hi; k++) {
            const double *a = data + k;
            int const n = len - k;
            __m256d c0 = _mm256_setzero_pd();
            __m256d c1 = _mm256_setzero_pd();
            int i = 0;
            for (; i + 7 < n; i += 8) {
                c0 = _mm256_fmadd_pd(_mm256_loadu_pd(a + i), _mm256_loadu_pd(data + i), c0);
                c1 = _mm256_fmadd_pd(_mm256_loadu_pd(a + i + 4), _mm256_loadu_pd(data + i + 4), c1);
            }
            for (; i + 3 < n; i += 4) {
                c0 = _mm256_fmadd_pd(_mm256_loadu_pd(a + i), _mm256_loadu_pd(data + i), c0);
            }
            double sum = hsum_pd_256(_mm256_add_pd(c0, c1));
            for (; i < n; i++) sum += a[i] * data[i];
            r[k] = sum;
        }
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2,fma")))
#endif
    inline void burg_dot_d_avx2_fma(const double *__restrict fp, const double *__restrict bp,
                                    const double *__restrict wp, int n, double &num_out, double &den_out) {
        __m256d n0 = _mm256_setzero_pd();
        __m256d n1 = _mm256_setzero_pd();
        __m256d d0 = _mm256_setzero_pd();
        __m256d d1 = _mm256_setzero_pd();
        int i = 0;
        if (wp == nullptr) {
            for (; i + 7 < n; i += 8) {
                __m256d const f0 = _mm256_loadu_pd(fp + i);
                __m256d const b0 = _mm256_loadu_pd(bp + i);
                __m256d const f1 = _mm256_loadu_pd(fp + i + 4);
                __m256d const b1 = _mm256_loadu_pd(bp + i + 4);
                n0 = _mm256_fmadd_pd(f0, b0, n0);
                n1 = _mm256_fmadd_pd(f1, b1, n1);
                d0 = _mm256_fmadd_pd(f0, f0, _mm256_fmadd_pd(b0, b0, d0));
                d1 = _mm256_fmadd_pd(f1, f1, _mm256_fmadd_pd(b1, b1, d1));
            }
            for (; i + 3 < n; i += 4) {
                __m256d const f0 = _mm256_loadu_pd(fp + i);
                __m256d const b0 = _mm256_loadu_pd(bp + i);
                n0 = _mm256_fmadd_pd(f0, b0, n0);
                d0 = _mm256_fmadd_pd(f0, f0, _mm256_fmadd_pd(b0, b0, d0));
            }
            double num = hsum_pd_256(_mm256_add_pd(n0, n1));
            double den = hsum_pd_256(_mm256_add_pd(d0, d1));
            for (; i < n; i++) {
                double const fi = fp[i], bi = bp[i];
                num += fi * bi;
                den += fi * fi + bi * bi;
            }
            num_out = num;
            den_out = den;
        } else {
            for (; i + 7 < n; i += 8) {
                __m256d const w0 = _mm256_loadu_pd(wp + i);
                __m256d const f0 = _mm256_loadu_pd(fp + i);
                __m256d const b0 = _mm256_loadu_pd(bp + i);
                __m256d const wf0 = _mm256_mul_pd(w0, f0);
                __m256d const wb0 = _mm256_mul_pd(w0, b0);
                n0 = _mm256_fmadd_pd(wf0, b0, n0);
                d0 = _mm256_fmadd_pd(wf0, f0, _mm256_fmadd_pd(wb0, b0, d0));

                __m256d const w1 = _mm256_loadu_pd(wp + i + 4);
                __m256d const f1 = _mm256_loadu_pd(fp + i + 4);
                __m256d const b1 = _mm256_loadu_pd(bp + i + 4);
                __m256d const wf1 = _mm256_mul_pd(w1, f1);
                __m256d const wb1 = _mm256_mul_pd(w1, b1);
                n1 = _mm256_fmadd_pd(wf1, b1, n1);
                d1 = _mm256_fmadd_pd(wf1, f1, _mm256_fmadd_pd(wb1, b1, d1));
            }
            for (; i + 3 < n; i += 4) {
                __m256d const w0 = _mm256_loadu_pd(wp + i);
                __m256d const f0 = _mm256_loadu_pd(fp + i);
                __m256d const b0 = _mm256_loadu_pd(bp + i);
                __m256d const wf0 = _mm256_mul_pd(w0, f0);
                __m256d const wb0 = _mm256_mul_pd(w0, b0);
                n0 = _mm256_fmadd_pd(wf0, b0, n0);
                d0 = _mm256_fmadd_pd(wf0, f0, _mm256_fmadd_pd(wb0, b0, d0));
            }
            double num = hsum_pd_256(_mm256_add_pd(n0, n1));
            double den = hsum_pd_256(_mm256_add_pd(d0, d1));
            for (; i < n; i++) {
                double const wi = wp[i], fi = fp[i], bi = bp[i];
                num += wi * fi * bi;
                den += wi * (fi * fi + bi * bi);
            }
            num_out = num;
            den_out = den;
        }
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2,fma")))
#endif
    inline double burg_update_d_avx2_fma(double *__restrict f_out, const double *__restrict bp,
                                         double *__restrict b_out, int n, double k) {
        __m256d const vk = _mm256_set1_pd(k);
        __m256d sq0 = _mm256_setzero_pd();
        __m256d sq1 = _mm256_setzero_pd();
        int j = 0;
        for (; j + 7 < n; j += 8) {
            __m256d const f0 = _mm256_loadu_pd(f_out + j);
            __m256d const b0 = _mm256_loadu_pd(bp + j);
            __m256d const fn0 = _mm256_fmadd_pd(vk, b0, f0);
            __m256d const bn0 = _mm256_fmadd_pd(vk, f0, b0);
            _mm256_storeu_pd(f_out + j, fn0);
            _mm256_storeu_pd(b_out + j, bn0);
            sq0 = _mm256_fmadd_pd(fn0, fn0, sq0);

            __m256d const f1 = _mm256_loadu_pd(f_out + j + 4);
            __m256d const b1 = _mm256_loadu_pd(bp + j + 4);
            __m256d const fn1 = _mm256_fmadd_pd(vk, b1, f1);
            __m256d const bn1 = _mm256_fmadd_pd(vk, f1, b1);
            _mm256_storeu_pd(f_out + j + 4, fn1);
            _mm256_storeu_pd(b_out + j + 4, bn1);
            sq1 = _mm256_fmadd_pd(fn1, fn1, sq1);
        }
        for (; j + 3 < n; j += 4) {
            __m256d const f0 = _mm256_loadu_pd(f_out + j);
            __m256d const b0 = _mm256_loadu_pd(bp + j);
            __m256d const fn0 = _mm256_fmadd_pd(vk, b0, f0);
            __m256d const bn0 = _mm256_fmadd_pd(vk, f0, b0);
            _mm256_storeu_pd(f_out + j, fn0);
            _mm256_storeu_pd(b_out + j, bn0);
            sq0 = _mm256_fmadd_pd(fn0, fn0, sq0);
        }
        double f_sq = hsum_pd_256(_mm256_add_pd(sq0, sq1));
        for (; j < n; j++) {
            double const fi = f_out[j];
            double const bi = bp[j];
            double const fn = fi + k * bi;
            f_out[j] = fn;
            b_out[j] = bi + k * fi;
            f_sq += fn * fn;
        }
        return f_sq;
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    inline int calc_bits_needed_avx2(const int32_t *__restrict data, int len, int init, uint32_t escape,
                                     uint32_t aescape_minus_escape, uint32_t bias_thresh, int shift, bool is_div3,
                                     int k_inf) {
        auto div_scale = [shift, is_div3](uint32_t val) -> uint32_t {
            uint32_t const shifted = val >> shift;
            if (!is_div3) return shifted;
            return static_cast<uint32_t>((static_cast<uint64_t>(shifted) * 0xAAAAAAABull) >> 33);
        };

        __m256i const kSign = _mm256_set1_epi32(static_cast<int>(0x80000000u));
        __m256i const v_esc_m1 = _mm256_set1_epi32(static_cast<int>((escape - 1u) ^ 0x80000000u));
        __m256i const v_aesc_m1 = _mm256_set1_epi32(static_cast<int>((aescape_minus_escape - 1u) ^ 0x80000000u));
        __m256i acc_ones = _mm256_setzero_si256();
        int64_t extra_bits = static_cast<int64_t>(len) * static_cast<int64_t>(init);

        int i = 0;
        for (; i + 7 < len; i += 8) {
            __m256i const v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(data + i));
            __m256i const x = _mm256_xor_si256(_mm256_slli_epi32(v, 1), _mm256_srai_epi32(v, 31));
            __m256i const xu = _mm256_xor_si256(x, kSign);
            __m256i const ge_esc = _mm256_cmpgt_epi32(xu, v_esc_m1);
            __m256i const ge_aesc = _mm256_cmpgt_epi32(xu, v_aesc_m1);
            acc_ones = _mm256_sub_epi32(acc_ones, ge_esc);

            uint32_t mask = static_cast<uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(ge_aesc)));
            if (mask != 0u) {
                alignas(32) uint32_t lanes[8];
                _mm256_store_si256(reinterpret_cast<__m256i *>(lanes), x);
                while (mask != 0u) {
                    int const lane = std::countr_zero(mask);
                    mask &= mask - 1u;
                    uint32_t const xv = lanes[lane];
                    if (xv >= bias_thresh) {
                        uint32_t const scale = div_scale(xv - bias_thresh);
                        if (scale > 0u) {
                            uint32_t const s = scale - 1u;
                            int const scale_bits = (s == 0u) ? 1 : (32 - std::countl_zero(s));
                            if (scale_bits > 29) return k_inf;
                            extra_bits += 9 + (scale_bits >= 7 ? 8 : 3) + scale_bits;
                        } else {
                            extra_bits += 12;
                        }
                    } else {
                        uint32_t const scale = div_scale(xv - aescape_minus_escape);
                        extra_bits += 1 + static_cast<int64_t>(scale);
                    }
                }
            }
        }

        __m128i const ones128 = _mm_add_epi32(_mm256_castsi256_si128(acc_ones), _mm256_extracti128_si256(acc_ones, 1));
        extra_bits += static_cast<int64_t>(hsum_epi32_128(ones128));

        for (; i < len; i++) {
            uint32_t const xv = (static_cast<uint32_t>(data[i]) << 1) ^ (data[i] < 0 ? ~0u : 0u);
            if (xv < escape) continue;
            if (xv < aescape_minus_escape) {
                extra_bits += 1;
                continue;
            }
            if (xv >= bias_thresh) {
                uint32_t const scale = div_scale(xv - bias_thresh);
                if (scale > 0u) {
                    uint32_t const s = scale - 1u;
                    int const scale_bits = (s == 0u) ? 1 : (32 - std::countl_zero(s));
                    if (scale_bits > 29) return k_inf;
                    extra_bits += 10 + (scale_bits >= 7 ? 8 : 3) + scale_bits;
                } else {
                    extra_bits += 13;
                }
            } else {
                uint32_t const scale = div_scale(xv - aescape_minus_escape);
                extra_bits += 2 + static_cast<int64_t>(scale);
            }
        }
        return (extra_bits >= static_cast<int64_t>(k_inf)) ? k_inf : static_cast<int>(extra_bits);
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("sse2")))
#endif
    inline void reconstruct_subframe_sse2(int32_t *__restrict dec_ptr, int16_t *__restrict residues, int residues_cap,
                                          const int16_t *__restrict filter, int filter_order, int filter_quant,
                                          int dshift, int x) {
        int const y = residues_cap - filter_order;
        uint32_t const round_bias = 1u << (filter_quant - 1);

        while (x > 0) {
            int const tmp = std::min(y, x);
            for (int i = 0; i < tmp; i++) {
                uint32_t const v = round_bias + dot_i16_sse2(residues + i, filter, filter_order);
                uint32_t const pred = static_cast<uint32_t>(clip_intp2_13(static_cast<int32_t>(v) >> filter_quant))
                                      << dshift;
                int32_t const sample = static_cast<int32_t>(pred - static_cast<uint32_t>(*dec_ptr));
                *dec_ptr++ = sample;
                residues[filter_order + i] = static_cast<int16_t>(sample >> dshift);
            }
            x -= tmp;
            if (x > 0) {
                std::memmove(residues, residues + y, static_cast<size_t>(2 * filter_order));
            }
        }
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("sse2")))
#endif
    inline uint64_t compute_residuals_sse2(const int32_t *__restrict decoded, int eff_size,
                                           const int16_t *__restrict filter, int filter_order, int filter_quant,
                                           int dshift, int32_t *__restrict residuals_out) {
        alignas(16) int16_t residues[544];
        for (int i = 0; i < filter_order; i++) {
            residues[i] = static_cast<int16_t>(decoded[i] >> dshift);
        }

        int const y = 544 - filter_order;
        int x = eff_size - filter_order;
        int out_idx = 0;
        uint32_t const round_bias = 1u << (filter_quant - 1);
        uint64_t sum_zz = 0;

        while (x > 0) {
            int const tmp = std::min(y, x);
            for (int i = 0; i < tmp; i++) {
                uint32_t const v = round_bias + dot_i16_sse2(residues + i, filter, filter_order);
                int32_t const clipped = clip_intp2_13(static_cast<int32_t>(v) >> filter_quant);
                uint32_t const pred = static_cast<uint32_t>(clipped) << dshift;
                int32_t const actual = decoded[filter_order + out_idx];
                int32_t const res = static_cast<int32_t>(pred - static_cast<uint32_t>(actual));
                residuals_out[out_idx] = res;
                sum_zz += (static_cast<uint32_t>(res) << 1) ^ (res < 0 ? ~0u : 0u);
                residues[filter_order + i] = static_cast<int16_t>(actual >> dshift);
                out_idx++;
            }
            x -= tmp;
            if (x > 0) {
                std::memmove(residues, residues + y, static_cast<size_t>(2 * filter_order));
            }
        }
        return sum_zz;
    }
#endif // TAK_X86_SIMD

#if TAK_ARM_NEON
    inline uint32_t dot_i16_neon(const int16_t *__restrict a, const int16_t *__restrict b, int n) {
        int32x4_t acc0 = vdupq_n_s32(0);
        int32x4_t acc1 = vdupq_n_s32(0);
        int i = 0;
        for (; i + 16 <= n; i += 16) {
            int16x8_t a0 = vld1q_s16(a + i);
            int16x8_t b0 = vld1q_s16(b + i);
            int16x8_t a1 = vld1q_s16(a + i + 8);
            int16x8_t b1 = vld1q_s16(b + i + 8);
            acc0 = vmlal_s16(acc0, vget_low_s16(a0), vget_low_s16(b0));
            acc1 = vmlal_high_s16(acc1, a0, b0);
            acc0 = vmlal_s16(acc0, vget_low_s16(a1), vget_low_s16(b1));
            acc1 = vmlal_high_s16(acc1, a1, b1);
        }
        for (; i + 8 <= n; i += 8) {
            int16x8_t a0 = vld1q_s16(a + i);
            int16x8_t b0 = vld1q_s16(b + i);
            acc0 = vmlal_s16(acc0, vget_low_s16(a0), vget_low_s16(b0));
            acc1 = vmlal_high_s16(acc1, a0, b0);
        }
        uint32_t sum = static_cast<uint32_t>(vaddvq_s32(vaddq_s32(acc0, acc1)));
        for (; i < n; ++i) {
            sum += static_cast<uint32_t>(static_cast<int32_t>(a[i]) * static_cast<int32_t>(b[i]));
        }
        return sum;
    }

    inline void autocorr_range_d_neon(const double *__restrict data, int len, double *__restrict r, int lag_lo,
                                      int lag_hi) {
        for (int k = lag_lo; k <= lag_hi; ++k) {
            const double *a = data + k;
            const double *b = data;
            int const n = len - k;
            float64x2_t acc0 = vdupq_n_f64(0.0);
            float64x2_t acc1 = vdupq_n_f64(0.0);
            int i = 0;
            for (; i + 3 < n; i += 4) {
                acc0 = vfmaq_f64(acc0, vld1q_f64(a + i), vld1q_f64(b + i));
                acc1 = vfmaq_f64(acc1, vld1q_f64(a + i + 2), vld1q_f64(b + i + 2));
            }
            double sum = vaddvq_f64(vaddq_f64(acc0, acc1));
            for (; i < n; ++i) sum += a[i] * b[i];
            r[k] = sum;
        }
    }

    inline void burg_dot_d_neon(const double *__restrict fp, const double *__restrict bp, const double *__restrict wp,
                                int n, double &num_out, double &den_out) {
        float64x2_t vnum = vdupq_n_f64(0.0);
        float64x2_t vden = vdupq_n_f64(0.0);
        int i = 0;
        if (wp == nullptr) {
            for (; i + 1 < n; i += 2) {
                float64x2_t f = vld1q_f64(fp + i);
                float64x2_t b = vld1q_f64(bp + i);
                vnum = vfmaq_f64(vnum, f, b);
                vden = vfmaq_f64(vden, f, f);
                vden = vfmaq_f64(vden, b, b);
            }
            double num = vaddvq_f64(vnum);
            double den = vaddvq_f64(vden);
            for (; i < n; ++i) {
                num += fp[i] * bp[i];
                den += fp[i] * fp[i] + bp[i] * bp[i];
            }
            num_out = num;
            den_out = den;
        } else {
            for (; i + 1 < n; i += 2) {
                float64x2_t w = vld1q_f64(wp + i);
                float64x2_t f = vld1q_f64(fp + i);
                float64x2_t b = vld1q_f64(bp + i);
                float64x2_t wf = vmulq_f64(w, f);
                vnum = vfmaq_f64(vnum, wf, b);
                vden = vfmaq_f64(vden, wf, f);
                vden = vfmaq_f64(vden, vmulq_f64(w, b), b);
            }
            double num = vaddvq_f64(vnum);
            double den = vaddvq_f64(vden);
            for (; i < n; ++i) {
                num += wp[i] * fp[i] * bp[i];
                den += wp[i] * (fp[i] * fp[i] + bp[i] * bp[i]);
            }
            num_out = num;
            den_out = den;
        }
    }

    inline double burg_update_d_neon(double *__restrict f_out, const double *__restrict bp, double *__restrict b_out,
                                     int n, double k) {
        float64x2_t vk = vdupq_n_f64(k);
        float64x2_t vfsq = vdupq_n_f64(0.0);
        int j = 0;
        for (; j + 1 < n; j += 2) {
            float64x2_t fi = vld1q_f64(f_out + j);
            float64x2_t bi = vld1q_f64(bp + j);
            float64x2_t fn = vfmaq_f64(fi, vk, bi);
            float64x2_t bn = vfmaq_f64(bi, vk, fi);
            vst1q_f64(f_out + j, fn);
            vst1q_f64(b_out + j, bn);
            vfsq = vfmaq_f64(vfsq, fn, fn);
        }
        double f_sq = vaddvq_f64(vfsq);
        for (; j < n; ++j) {
            double const fi = f_out[j], bi = bp[j];
            double const fn = fi + k * bi;
            f_out[j] = fn;
            b_out[j] = bi + k * fi;
            f_sq += fn * fn;
        }
        return f_sq;
    }
#endif // TAK_ARM_NEON

    inline uint32_t dot_i16_fast(const int16_t *a, const int16_t *b, int n) {
#if TAK_X86_SIMD
        if (cpu_supports_sse2()) {
            return dot_i16_sse2(a, b, n);
        }
        return dot_i16_scalar(a, b, n);
#elif TAK_ARM_NEON
        return dot_i16_neon(a, b, n);
#else
        return dot_i16_scalar(a, b, n);
#endif
    }

    inline void reconstruct_subframe(int32_t *__restrict dec_ptr, int16_t *__restrict residues, int residues_cap,
                                     const int16_t *__restrict filter, int filter_order, int filter_quant, int dshift,
                                     int x) {
        if (filter_order == 4) {
            if (dshift == 0) {
                reconstruct_subframe_ord4<true>(dec_ptr, residues, filter, filter_quant, 0, x);
            } else {
                reconstruct_subframe_ord4<false>(dec_ptr, residues, filter, filter_quant, dshift, x);
            }
            return;
        }
#if TAK_X86_SIMD
        if (filter_order >= 8 && cpu_supports_avx2()) {
            reconstruct_subframe_avx2(dec_ptr, residues, residues_cap, filter, filter_order, filter_quant, dshift, x);
            return;
        }
        if (cpu_supports_sse2()) {
            reconstruct_subframe_sse2(dec_ptr, residues, residues_cap, filter, filter_order, filter_quant, dshift, x);
            return;
        }
#endif
        int const y = residues_cap - filter_order;
        uint32_t const round_bias = 1u << (filter_quant - 1);
        while (x > 0) {
            int const tmp = std::min(y, x);
            for (int i = 0; i < tmp; i++) {
                uint32_t const v = round_bias + dot_i16_fast(residues + i, filter, filter_order);
                uint32_t const pred = static_cast<uint32_t>(clip_intp2_13(static_cast<int32_t>(v) >> filter_quant))
                                      << dshift;
                int32_t const sample = static_cast<int32_t>(pred - static_cast<uint32_t>(*dec_ptr));
                *dec_ptr++ = sample;
                residues[filter_order + i] = static_cast<int16_t>(sample >> dshift);
            }
            x -= tmp;
            if (x > 0) {
                std::memmove(residues, residues + y, static_cast<size_t>(2 * filter_order));
            }
        }
    }

    inline void pack_stereo_i16_fast(const int32_t *__restrict c0, const int32_t *__restrict c1, int n,
                                     uint8_t *__restrict dst) {
#if TAK_X86_SIMD
        if (n >= 8 && cpu_supports_avx2()) {
            pack_stereo_i16_avx2(c0, c1, n, dst);
            return;
        }
#endif
        for (int s = 0; s < n; ++s) {
            uint32_t const v0 = static_cast<uint32_t>(c0[s]);
            uint32_t const v1 = static_cast<uint32_t>(c1[s]);
            dst[0] = static_cast<uint8_t>(v0 & 0xFFu);
            dst[1] = static_cast<uint8_t>((v0 >> 8) & 0xFFu);
            dst[2] = static_cast<uint8_t>(v1 & 0xFFu);
            dst[3] = static_cast<uint8_t>((v1 >> 8) & 0xFFu);
            dst += 4;
        }
    }

    inline void pack_mono_i16_fast(const int32_t *__restrict c0, int n, uint8_t *__restrict dst) {
#if TAK_X86_SIMD
        if (n >= 16 && cpu_supports_avx2()) {
            pack_mono_i16_avx2(c0, n, dst);
            return;
        }
#endif
        for (int s = 0; s < n; ++s) {
            uint32_t const v0 = static_cast<uint32_t>(c0[s]);
            dst[0] = static_cast<uint8_t>(v0 & 0xFFu);
            dst[1] = static_cast<uint8_t>((v0 >> 8) & 0xFFu);
            dst += 2;
        }
    }

    inline uint64_t compute_filter_residuals_simd(const int32_t *__restrict decoded, int eff_size,
                                                  const int16_t *__restrict filter, int filter_order, int filter_quant,
                                                  int dshift, int32_t *__restrict residuals_out) {
#if TAK_X86_SIMD
        if (filter_order >= 4 && cpu_supports_avx2()) {
            return compute_residuals_avx2(decoded, eff_size, filter, filter_order, filter_quant, dshift, residuals_out);
        }
        if (cpu_supports_sse2()) {
            return compute_residuals_sse2(decoded, eff_size, filter, filter_order, filter_quant, dshift, residuals_out);
        }
#endif
        int16_t residues[544];
        for (int i = 0; i < filter_order; i++) {
            residues[i] = static_cast<int16_t>(decoded[i] >> dshift);
        }
        int const y = 544 - filter_order;
        int x = eff_size - filter_order;
        int out_idx = 0;
        uint32_t const round_bias = 1u << (filter_quant - 1);
        uint64_t sum_zz = 0;
        while (x > 0) {
            int const tmp = std::min(y, x);
            for (int i = 0; i < tmp; i++) {
                uint32_t const v = round_bias + dot_i16_fast(residues + i, filter, filter_order);
                int32_t const clipped = clip_intp2_13(static_cast<int32_t>(v) >> filter_quant);
                uint32_t const pred = static_cast<uint32_t>(clipped) << dshift;
                int32_t const actual = decoded[filter_order + out_idx];
                int32_t const res = static_cast<int32_t>(pred - static_cast<uint32_t>(actual));
                residuals_out[out_idx] = res;
                sum_zz += (static_cast<uint32_t>(res) << 1) ^ (res < 0 ? ~0u : 0u);
                residues[filter_order + i] = static_cast<int16_t>(actual >> dshift);
                out_idx++;
            }
            x -= tmp;
            if (x > 0) {
                std::memmove(residues, residues + y, static_cast<size_t>(2 * filter_order));
            }
        }
        return sum_zz;
    }

    inline void autocorr_range_d_simd(const double *__restrict data, int len, double *__restrict r, int lag_lo,
                                      int lag_hi) {
#if TAK_X86_SIMD
        if (cpu_supports_avx2_fma()) {
            autocorr_range_d_avx2_fma(data, len, r, lag_lo, lag_hi);
            return;
        }
#elif TAK_ARM_NEON
        autocorr_range_d_neon(data, len, r, lag_lo, lag_hi);
        return;
#endif
        for (int k = lag_lo; k <= lag_hi; k++) {
            double s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0;
            const double *a = data + k;
            const double *b = data;
            int const n = len - k;
            int i = 0;
            for (; i + 3 < n; i += 4) {
                s0 += a[i] * b[i];
                s1 += a[i + 1] * b[i + 1];
                s2 += a[i + 2] * b[i + 2];
                s3 += a[i + 3] * b[i + 3];
            }
            double sum = (s0 + s1) + (s2 + s3);
            for (; i < n; i++) sum += a[i] * b[i];
            r[k] = sum;
        }
    }

    inline void burg_dot_d_simd(const double *__restrict fp, const double *__restrict bp, const double *__restrict wp,
                                int n, double &num_out, double &den_out) {
#if TAK_X86_SIMD
        if (cpu_supports_avx2_fma()) {
            burg_dot_d_avx2_fma(fp, bp, wp, n, num_out, den_out);
            return;
        }
#elif TAK_ARM_NEON
        burg_dot_d_neon(fp, bp, wp, n, num_out, den_out);
        return;
#endif
        double num = 0.0, den = 0.0;
        if (wp == nullptr) {
            double n0 = 0.0, n1 = 0.0, n2 = 0.0, n3 = 0.0;
            double d0 = 0.0, d1 = 0.0, d2 = 0.0, d3 = 0.0;
            int i = 0;
            for (; i + 3 < n; i += 4) {
                double const f0 = fp[i], b0 = bp[i];
                double const f1 = fp[i + 1], b1 = bp[i + 1];
                double const f2 = fp[i + 2], b2 = bp[i + 2];
                double const f3 = fp[i + 3], b3 = bp[i + 3];
                n0 += f0 * b0;
                n1 += f1 * b1;
                n2 += f2 * b2;
                n3 += f3 * b3;
                d0 += f0 * f0 + b0 * b0;
                d1 += f1 * f1 + b1 * b1;
                d2 += f2 * f2 + b2 * b2;
                d3 += f3 * f3 + b3 * b3;
            }
            num = (n0 + n1) + (n2 + n3);
            den = (d0 + d1) + (d2 + d3);
            for (; i < n; i++) {
                double const fi = fp[i], bi = bp[i];
                num += fi * bi;
                den += fi * fi + bi * bi;
            }
        } else {
            double n0 = 0.0, n1 = 0.0, n2 = 0.0, n3 = 0.0;
            double d0 = 0.0, d1 = 0.0, d2 = 0.0, d3 = 0.0;
            int i = 0;
            for (; i + 3 < n; i += 4) {
                double const w0 = wp[i], f0 = fp[i], b0 = bp[i];
                double const w1 = wp[i + 1], f1 = fp[i + 1], b1 = bp[i + 1];
                double const w2 = wp[i + 2], f2 = fp[i + 2], b2 = bp[i + 2];
                double const w3 = wp[i + 3], f3 = fp[i + 3], b3 = bp[i + 3];
                n0 += w0 * f0 * b0;
                n1 += w1 * f1 * b1;
                n2 += w2 * f2 * b2;
                n3 += w3 * f3 * b3;
                d0 += w0 * (f0 * f0 + b0 * b0);
                d1 += w1 * (f1 * f1 + b1 * b1);
                d2 += w2 * (f2 * f2 + b2 * b2);
                d3 += w3 * (f3 * f3 + b3 * b3);
            }
            num = (n0 + n1) + (n2 + n3);
            den = (d0 + d1) + (d2 + d3);
            for (; i < n; i++) {
                double const wi = wp[i], fi = fp[i], bi = bp[i];
                num += wi * fi * bi;
                den += wi * (fi * fi + bi * bi);
            }
        }
        num_out = num;
        den_out = den;
    }

    inline double burg_update_d_simd(double *__restrict f_out, const double *__restrict bp, double *__restrict b_out,
                                     int n, double k) {
#if TAK_X86_SIMD
        if (cpu_supports_avx2_fma()) {
            return burg_update_d_avx2_fma(f_out, bp, b_out, n, k);
        }
#elif TAK_ARM_NEON
        return burg_update_d_neon(f_out, bp, b_out, n, k);
#endif
        double f_sq = 0.0;
        for (int j = 0; j < n; j++) {
            double const fi = f_out[j];
            double const bi = bp[j];
            double const fn = fi + k * bi;
            f_out[j] = fn;
            b_out[j] = bi + k * fi;
            f_sq += fn * fn;
        }
        return f_sq;
    }

} // namespace takdecomp::simd

#endif // TAK_DECODER_SIMD_DOT_HPP
