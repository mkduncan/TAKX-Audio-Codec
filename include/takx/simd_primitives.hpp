// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#ifndef TAKX_SIMD_PRIMITIVES_HPP
#define TAKX_SIMD_PRIMITIVES_HPP

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#ifndef TAK_X86_SIMD
#define TAK_X86_SIMD 1
#endif
#include <immintrin.h>
#if defined(_MSC_VER) || defined(_WIN32)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#else
#ifndef TAK_X86_SIMD
#define TAK_X86_SIMD 0
#endif
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
#ifndef TAK_ARM_NEON
#define TAK_ARM_NEON 1
#endif
#include <arm_neon.h>
#else
#ifndef TAK_ARM_NEON
#define TAK_ARM_NEON 0
#endif
#endif

namespace takx::simd {

    namespace detail {
        inline bool init_simd_disabled() noexcept {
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
        }

        inline bool detect_cpu_sse2() noexcept {
#if TAK_X86_SIMD
#if defined(__x86_64__) || defined(_M_X64)
            return true;
#else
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
#endif
#else
            return false;
#endif
        }

        inline bool detect_cpu_avx2() noexcept {
#if TAK_X86_SIMD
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
#else
            return false;
#endif
        }

        inline bool detect_cpu_avx2_fma() noexcept {
#if TAK_X86_SIMD
#if defined(_MSC_VER) || defined(_WIN32)
            int regs[4]{};
            __cpuid(regs, 0);
            if (regs[0] < 7) return false;
            __cpuid(regs, 1);
            constexpr int kNeed = (1 << 27) | (1 << 28) | (1 << 12);
            if ((regs[2] & kNeed) != kNeed) return false;
            unsigned long long const xcr0 = _xgetbv(0);
            if ((xcr0 & 0x6ULL) != 0x6ULL) return false;
            __cpuidex(regs, 7, 0);
            return (regs[1] & (1 << 5)) != 0;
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
#else
            return false;
#endif
        }

        inline bool detect_cpu_avx2_bmi2() noexcept {
#if TAK_X86_SIMD
            if (!detect_cpu_avx2()) return false;
            constexpr unsigned int kNeed = (1u << 3) | (1u << 8); // BMI1 and BMI2
#if defined(_MSC_VER) || defined(_WIN32)
            int regs[4]{};
            __cpuidex(regs, 7, 0);
            return (static_cast<unsigned int>(regs[1]) & kNeed) == kNeed;
#else
            unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
            return __get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx) != 0 && (ebx & kNeed) == kNeed;
#endif
#else
            return false;
#endif
        }
    } // namespace detail

    inline std::atomic<bool> g_simd_disabled{detail::init_simd_disabled()};
    inline const bool g_cpu_has_sse2 = detail::detect_cpu_sse2();
    inline const bool g_cpu_has_avx2 = detail::detect_cpu_avx2();
    inline const bool g_cpu_has_avx2_fma = detail::detect_cpu_avx2_fma();
    inline const bool g_cpu_has_avx2_bmi2 = detail::detect_cpu_avx2_bmi2();

    inline std::atomic<bool> &simd_disable_state() noexcept {
        return g_simd_disabled;
    }

    inline bool simd_disabled() noexcept {
        return g_simd_disabled.load(std::memory_order_relaxed);
    }

    inline void set_simd_disabled(bool disable) noexcept {
        g_simd_disabled.store(disable, std::memory_order_relaxed);
    }

    inline bool cpu_supports_sse2() noexcept {
        return !simd_disabled() && g_cpu_has_sse2;
    }

    inline bool cpu_supports_avx2() noexcept {
        return !simd_disabled() && g_cpu_has_avx2;
    }

    inline bool cpu_supports_avx2_fma() noexcept {
        return !simd_disabled() && g_cpu_has_avx2_fma;
    }

    inline bool cpu_supports_avx2_bmi2() noexcept {
        return !simd_disabled() && g_cpu_has_avx2_bmi2;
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
    __attribute__((target("avx2")))
#endif
    inline double hsum_pd_256_ordered(__m256d v) {
        // Matches scalar (v[0] + v[1]) + (v[2] + v[3]) bit-for-bit across architectures.
        __m256d const h = _mm256_hadd_pd(v, v);
        __m128d const lo = _mm256_castpd256_pd128(h);
        __m128d const hi = _mm256_extractf128_pd(h, 1);
        return _mm_cvtsd_f64(_mm_add_sd(lo, hi));
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    inline void autocorr_range_d_avx2(const double *__restrict data, int len, double *__restrict r, int lag_lo,
                                      int lag_hi) {
        for (int k = lag_lo; k <= lag_hi; ++k) {
            const double *a = data + k;
            const double *b = data;
            int const n = len - k;
            __m256d acc = _mm256_setzero_pd();
            int i = 0;
            for (; i + 3 < n; i += 4) {
                __m256d const va = _mm256_loadu_pd(a + i);
                __m256d const vb = _mm256_loadu_pd(b + i);
                acc = _mm256_add_pd(acc, _mm256_mul_pd(va, vb));
            }
            double sum = hsum_pd_256_ordered(acc);
            for (; i < n; ++i) sum += a[i] * b[i];
            r[k] = sum;
        }
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    inline void burg_dot_d_avx2(const double *__restrict fp, const double *__restrict bp, const double *__restrict wp,
                                int n, double &num_out, double &den_out) {
        __m256d n_acc = _mm256_setzero_pd();
        __m256d d_acc = _mm256_setzero_pd();
        int i = 0;
        if (wp == nullptr) {
            for (; i + 3 < n; i += 4) {
                __m256d const f0 = _mm256_loadu_pd(fp + i);
                __m256d const b0 = _mm256_loadu_pd(bp + i);
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(f0, b0));
                __m256d const sq = _mm256_add_pd(_mm256_mul_pd(f0, f0), _mm256_mul_pd(b0, b0));
                d_acc = _mm256_add_pd(d_acc, sq);
            }
            double num = hsum_pd_256_ordered(n_acc);
            double den = hsum_pd_256_ordered(d_acc);
            for (; i < n; ++i) {
                double const fi = fp[i], bi = bp[i];
                num += fi * bi;
                den += fi * fi + bi * bi;
            }
            num_out = num;
            den_out = den;
        } else {
            for (; i + 3 < n; i += 4) {
                __m256d const w0 = _mm256_loadu_pd(wp + i);
                __m256d const f0 = _mm256_loadu_pd(fp + i);
                __m256d const b0 = _mm256_loadu_pd(bp + i);
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(_mm256_mul_pd(w0, f0), b0));
                __m256d const sq = _mm256_add_pd(_mm256_mul_pd(f0, f0), _mm256_mul_pd(b0, b0));
                d_acc = _mm256_add_pd(d_acc, _mm256_mul_pd(w0, sq));
            }
            double num = hsum_pd_256_ordered(n_acc);
            double den = hsum_pd_256_ordered(d_acc);
            for (; i < n; ++i) {
                double const wi = wp[i], fi = fp[i], bi = bp[i];
                num += wi * fi * bi;
                den += wi * (fi * fi + bi * bi);
            }
            num_out = num;
            den_out = den;
        }
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    inline double add_pd4_seq_reg(double acc, __m256d v) noexcept {
        __m128d const lo = _mm256_castpd256_pd128(v);
        __m128d const hi = _mm256_extractf128_pd(v, 1);
        acc += _mm_cvtsd_f64(lo);
        acc += _mm_cvtsd_f64(_mm_unpackhi_pd(lo, lo));
        acc += _mm_cvtsd_f64(hi);
        acc += _mm_cvtsd_f64(_mm_unpackhi_pd(hi, hi));
        return acc;
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    inline double burg_update_d_avx2(double *__restrict f_out, const double *__restrict bp, double *__restrict b_out,
                                     int n, double k) {
        __m256d const vk = _mm256_set1_pd(k);
        double f_sq = 0.0;
        int j = 0;
        for (; j + 3 < n; j += 4) {
            __m256d const f0 = _mm256_loadu_pd(f_out + j);
            __m256d const b0 = _mm256_loadu_pd(bp + j);
            __m256d const fn = _mm256_add_pd(f0, _mm256_mul_pd(vk, b0));
            __m256d const bn = _mm256_add_pd(b0, _mm256_mul_pd(vk, f0));
            _mm256_storeu_pd(f_out + j, fn);
            _mm256_storeu_pd(b_out + j, bn);
            f_sq = add_pd4_seq_reg(f_sq, _mm256_mul_pd(fn, fn));
        }
        for (; j < n; ++j) {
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
    inline double burg_update_and_dot_d_avx2(double *__restrict f_out, const double *__restrict bp,
                                             double *__restrict b_out, const double *__restrict wp_next, int n,
                                             double k, double &next_num_out, double &next_den_out) {
        if (n < 5) {
            double const f_sq = burg_update_d_avx2(f_out, bp, b_out, n, k);
            if (n > 1) {
                burg_dot_d_avx2(f_out + 1, b_out, wp_next, n - 1, next_num_out, next_den_out);
            } else {
                next_num_out = 0.0;
                next_den_out = 0.0;
            }
            return f_sq;
        }
        __m256d const vk = _mm256_set1_pd(k);
        double f_sq = 0.0;
        __m256d n_acc = _mm256_setzero_pd();
        __m256d d_acc = _mm256_setzero_pd();

        __m256d fn_prev, bn_prev, fn_sq_prev;
        {
            __m256d const f0 = _mm256_loadu_pd(f_out);
            __m256d const b0 = _mm256_loadu_pd(bp);
            fn_prev = _mm256_add_pd(f0, _mm256_mul_pd(vk, b0));
            bn_prev = _mm256_add_pd(b0, _mm256_mul_pd(vk, f0));
            _mm256_storeu_pd(f_out, fn_prev);
            _mm256_storeu_pd(b_out, bn_prev);
            fn_sq_prev = _mm256_mul_pd(fn_prev, fn_prev);
            f_sq = add_pd4_seq_reg(f_sq, fn_sq_prev);
        }

        int j = 4;
        if (wp_next == nullptr) {
            for (; j + 3 < n; j += 4) {
                __m256d const f0 = _mm256_loadu_pd(f_out + j);
                __m256d const b0 = _mm256_loadu_pd(bp + j);
                __m256d const fn_cur = _mm256_add_pd(f0, _mm256_mul_pd(vk, b0));
                __m256d const bn_cur = _mm256_add_pd(b0, _mm256_mul_pd(vk, f0));
                _mm256_storeu_pd(f_out + j, fn_cur);
                _mm256_storeu_pd(b_out + j, bn_cur);
                __m256d const fn_sq_cur = _mm256_mul_pd(fn_cur, fn_cur);
                f_sq = add_pd4_seq_reg(f_sq, fn_sq_cur);

                __m256d const blend = _mm256_permute2f128_pd(fn_prev, fn_cur, 0x21);
                __m256d const fn_sh = _mm256_shuffle_pd(fn_prev, blend, 0x5);
                __m256d const sq_blend = _mm256_permute2f128_pd(fn_sq_prev, fn_sq_cur, 0x21);
                __m256d const fn_sq_sh = _mm256_shuffle_pd(fn_sq_prev, sq_blend, 0x5);
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(fn_sh, bn_prev));
                __m256d const sq = _mm256_add_pd(fn_sq_sh, _mm256_mul_pd(bn_prev, bn_prev));
                d_acc = _mm256_add_pd(d_acc, sq);

                fn_prev = fn_cur;
                bn_prev = bn_cur;
                fn_sq_prev = fn_sq_cur;
            }
        } else {
            for (; j + 3 < n; j += 4) {
                __m256d const f0 = _mm256_loadu_pd(f_out + j);
                __m256d const b0 = _mm256_loadu_pd(bp + j);
                __m256d const fn_cur = _mm256_add_pd(f0, _mm256_mul_pd(vk, b0));
                __m256d const bn_cur = _mm256_add_pd(b0, _mm256_mul_pd(vk, f0));
                _mm256_storeu_pd(f_out + j, fn_cur);
                _mm256_storeu_pd(b_out + j, bn_cur);
                __m256d const fn_sq_cur = _mm256_mul_pd(fn_cur, fn_cur);
                f_sq = add_pd4_seq_reg(f_sq, fn_sq_cur);

                __m256d const w0 = _mm256_loadu_pd(wp_next + (j - 4));
                __m256d const blend = _mm256_permute2f128_pd(fn_prev, fn_cur, 0x21);
                __m256d const fn_sh = _mm256_shuffle_pd(fn_prev, blend, 0x5);
                __m256d const sq_blend = _mm256_permute2f128_pd(fn_sq_prev, fn_sq_cur, 0x21);
                __m256d const fn_sq_sh = _mm256_shuffle_pd(fn_sq_prev, sq_blend, 0x5);
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(_mm256_mul_pd(w0, fn_sh), bn_prev));
                __m256d const sq = _mm256_add_pd(fn_sq_sh, _mm256_mul_pd(bn_prev, bn_prev));
                d_acc = _mm256_add_pd(d_acc, _mm256_mul_pd(w0, sq));

                fn_prev = fn_cur;
                bn_prev = bn_cur;
                fn_sq_prev = fn_sq_cur;
            }
        }

        int const j_done = j;
        for (; j < n; ++j) {
            double const fi = f_out[j];
            double const bi = bp[j];
            double const fn = fi + k * bi;
            f_out[j] = fn;
            b_out[j] = bi + k * fi;
            f_sq += fn * fn;
        }

        int dot_i = j_done - 4;
        if (j_done < n) {
            __m256d const fn_sh = _mm256_loadu_pd(f_out + (j_done - 3));
            if (wp_next == nullptr) {
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(fn_sh, bn_prev));
                __m256d const sq = _mm256_add_pd(_mm256_mul_pd(fn_sh, fn_sh), _mm256_mul_pd(bn_prev, bn_prev));
                d_acc = _mm256_add_pd(d_acc, sq);
            } else {
                __m256d const w0 = _mm256_loadu_pd(wp_next + (j_done - 4));
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(_mm256_mul_pd(w0, fn_sh), bn_prev));
                __m256d const sq = _mm256_add_pd(_mm256_mul_pd(fn_sh, fn_sh), _mm256_mul_pd(bn_prev, bn_prev));
                d_acc = _mm256_add_pd(d_acc, _mm256_mul_pd(w0, sq));
            }
            dot_i = j_done;
        }

        double num = hsum_pd_256_ordered(n_acc);
        double den = hsum_pd_256_ordered(d_acc);
        int const n_dot = n - 1;
        if (wp_next == nullptr) {
            for (int i = dot_i; i < n_dot; ++i) {
                double const fi = f_out[i + 1], bi = b_out[i];
                num += fi * bi;
                den += fi * fi + bi * bi;
            }
        } else {
            for (int i = dot_i; i < n_dot; ++i) {
                double const wi = wp_next[i], fi = f_out[i + 1], bi = b_out[i];
                num += wi * fi * bi;
                den += wi * (fi * fi + bi * bi);
            }
        }
        next_num_out = num;
        next_den_out = den;
        return f_sq;
    }

    template <bool ExactSq>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    inline double burg_update_inplace_d_avx2(double *__restrict f_inout, double *__restrict b_inout, int n, double k) {
        __m256d const vk = _mm256_set1_pd(k);
        double f_sq = 0.0;
        __m256d fsq_acc = _mm256_setzero_pd();
        int j = 0;
        for (; j + 3 < n; j += 4) {
            __m256d const f0 = _mm256_loadu_pd(f_inout + j);
            __m256d const b0 = _mm256_loadu_pd(b_inout + j);
            __m256d const fn = _mm256_add_pd(f0, _mm256_mul_pd(vk, b0));
            __m256d const bn = _mm256_add_pd(b0, _mm256_mul_pd(vk, f0));
            _mm256_storeu_pd(f_inout + j, fn);
            _mm256_storeu_pd(b_inout + j, bn);
            __m256d const fn_sq = _mm256_mul_pd(fn, fn);
            if constexpr (ExactSq) {
                f_sq = add_pd4_seq_reg(f_sq, fn_sq);
            } else {
                fsq_acc = _mm256_add_pd(fsq_acc, fn_sq);
            }
        }
        if constexpr (!ExactSq) {
            f_sq = hsum_pd_256_ordered(fsq_acc);
        }
        for (; j < n; ++j) {
            double const fi = f_inout[j];
            double const bi = b_inout[j];
            double const fn = fi + k * bi;
            f_inout[j] = fn;
            b_inout[j] = bi + k * fi;
            f_sq += fn * fn;
        }
        return f_sq;
    }

    template <bool ExactSq>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    inline double burg_update_and_dot_inplace_d_avx2(double *__restrict f_inout, double *__restrict b_inout,
                                                     const double *__restrict wp_next, int n, double k,
                                                     double &next_num_out, double &next_den_out) {
        if (n < 5) {
            double const f_sq = burg_update_inplace_d_avx2<ExactSq>(f_inout, b_inout, n, k);
            if (n > 1) {
                burg_dot_d_avx2(f_inout + 1, b_inout, wp_next, n - 1, next_num_out, next_den_out);
            } else {
                next_num_out = 0.0;
                next_den_out = 0.0;
            }
            return f_sq;
        }
        __m256d const vk = _mm256_set1_pd(k);
        double f_sq = 0.0;
        __m256d fsq_acc = _mm256_setzero_pd();
        __m256d n_acc = _mm256_setzero_pd();
        __m256d d_acc = _mm256_setzero_pd();

        __m256d fn_prev, bn_prev;
        {
            __m256d const f0 = _mm256_loadu_pd(f_inout);
            __m256d const b0 = _mm256_loadu_pd(b_inout);
            fn_prev = _mm256_add_pd(f0, _mm256_mul_pd(vk, b0));
            bn_prev = _mm256_add_pd(b0, _mm256_mul_pd(vk, f0));
            _mm256_storeu_pd(f_inout, fn_prev);
            _mm256_storeu_pd(b_inout, bn_prev);
            __m256d const fn_sq0 = _mm256_mul_pd(fn_prev, fn_prev);
            if constexpr (ExactSq) {
                f_sq = add_pd4_seq_reg(f_sq, fn_sq0);
            } else {
                fsq_acc = fn_sq0;
            }
        }

        int j = 4;
        if (wp_next == nullptr) {
            for (; j + 3 < n; j += 4) {
                __m256d const f0 = _mm256_loadu_pd(f_inout + j);
                __m256d const b0 = _mm256_loadu_pd(b_inout + j);
                __m256d const fn_cur = _mm256_add_pd(f0, _mm256_mul_pd(vk, b0));
                __m256d const bn_cur = _mm256_add_pd(b0, _mm256_mul_pd(vk, f0));
                _mm256_storeu_pd(f_inout + j, fn_cur);
                _mm256_storeu_pd(b_inout + j, bn_cur);
                __m256d const fn_sq_cur = _mm256_mul_pd(fn_cur, fn_cur);
                if constexpr (ExactSq) {
                    f_sq = add_pd4_seq_reg(f_sq, fn_sq_cur);
                } else {
                    fsq_acc = _mm256_add_pd(fsq_acc, fn_sq_cur);
                }

                __m256d const blend = _mm256_permute2f128_pd(fn_prev, fn_cur, 0x21);
                __m256d const fn_sh = _mm256_shuffle_pd(fn_prev, blend, 0x5);
                __m256d const fn_sq_sh = _mm256_mul_pd(fn_sh, fn_sh);
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(fn_sh, bn_prev));
                __m256d const sq = _mm256_add_pd(fn_sq_sh, _mm256_mul_pd(bn_prev, bn_prev));
                d_acc = _mm256_add_pd(d_acc, sq);

                fn_prev = fn_cur;
                bn_prev = bn_cur;
            }
        } else {
            for (; j + 3 < n; j += 4) {
                __m256d const f0 = _mm256_loadu_pd(f_inout + j);
                __m256d const b0 = _mm256_loadu_pd(b_inout + j);
                __m256d const fn_cur = _mm256_add_pd(f0, _mm256_mul_pd(vk, b0));
                __m256d const bn_cur = _mm256_add_pd(b0, _mm256_mul_pd(vk, f0));
                _mm256_storeu_pd(f_inout + j, fn_cur);
                _mm256_storeu_pd(b_inout + j, bn_cur);
                __m256d const fn_sq_cur = _mm256_mul_pd(fn_cur, fn_cur);
                if constexpr (ExactSq) {
                    f_sq = add_pd4_seq_reg(f_sq, fn_sq_cur);
                } else {
                    fsq_acc = _mm256_add_pd(fsq_acc, fn_sq_cur);
                }

                __m256d const w0 = _mm256_loadu_pd(wp_next + (j - 4));
                __m256d const blend = _mm256_permute2f128_pd(fn_prev, fn_cur, 0x21);
                __m256d const fn_sh = _mm256_shuffle_pd(fn_prev, blend, 0x5);
                __m256d const fn_sq_sh = _mm256_mul_pd(fn_sh, fn_sh);
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(_mm256_mul_pd(w0, fn_sh), bn_prev));
                __m256d const sq = _mm256_add_pd(fn_sq_sh, _mm256_mul_pd(bn_prev, bn_prev));
                d_acc = _mm256_add_pd(d_acc, _mm256_mul_pd(w0, sq));

                fn_prev = fn_cur;
                bn_prev = bn_cur;
            }
        }

        if constexpr (!ExactSq) {
            f_sq = hsum_pd_256_ordered(fsq_acc);
        }

        int const j_done = j;
        for (; j < n; ++j) {
            double const fi = f_inout[j];
            double const bi = b_inout[j];
            double const fn = fi + k * bi;
            f_inout[j] = fn;
            b_inout[j] = bi + k * fi;
            f_sq += fn * fn;
        }

        int dot_i = j_done - 4;
        if (j_done < n) {
            __m256d const fn_sh = _mm256_loadu_pd(f_inout + (j_done - 3));
            __m256d const fn_sq_sh = _mm256_mul_pd(fn_sh, fn_sh);
            if (wp_next == nullptr) {
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(fn_sh, bn_prev));
                __m256d const sq = _mm256_add_pd(fn_sq_sh, _mm256_mul_pd(bn_prev, bn_prev));
                d_acc = _mm256_add_pd(d_acc, sq);
            } else {
                __m256d const w0 = _mm256_loadu_pd(wp_next + (j_done - 4));
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(_mm256_mul_pd(w0, fn_sh), bn_prev));
                __m256d const sq = _mm256_add_pd(fn_sq_sh, _mm256_mul_pd(bn_prev, bn_prev));
                d_acc = _mm256_add_pd(d_acc, _mm256_mul_pd(w0, sq));
            }
            dot_i = j_done;
        }

        double num = hsum_pd_256_ordered(n_acc);
        double den = hsum_pd_256_ordered(d_acc);
        int const n_dot = n - 1;
        if (wp_next == nullptr) {
            for (int i = dot_i; i < n_dot; ++i) {
                double const fi = f_inout[i + 1], bi = b_inout[i];
                num += fi * bi;
                den += fi * fi + bi * bi;
            }
        } else {
            for (int i = dot_i; i < n_dot; ++i) {
                double const wi = wp_next[i], fi = f_inout[i + 1], bi = b_inout[i];
                num += wi * fi * bi;
                den += wi * (fi * fi + bi * bi);
            }
        }
        next_num_out = num;
        next_den_out = den;
        return f_sq;
    }

    // Fast in-place Burg update+dot for callers that only test f_sq against the near-zero guard.
    // Reuses fn_sq_sh for fsq_acc (halving square muls) and unrolls 2x while preserving the exact
    // 4-lane n_acc / d_acc summation order (0-ULP bit-identical f_inout, b_inout, num, den).
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    inline double burg_update_and_dot_inplace_fast_d_avx2(double *__restrict f_inout, double *__restrict b_inout,
                                                          const double *__restrict wp_next, int n, double k,
                                                          double &next_num_out, double &next_den_out) {
        if (n < 5) {
            double const f_sq = burg_update_inplace_d_avx2<false>(f_inout, b_inout, n, k);
            if (n > 1) {
                burg_dot_d_avx2(f_inout + 1, b_inout, wp_next, n - 1, next_num_out, next_den_out);
            } else {
                next_num_out = 0.0;
                next_den_out = 0.0;
            }
            return f_sq;
        }
        __m256d const vk = _mm256_set1_pd(k);
        __m256d fsq_acc0 = _mm256_setzero_pd();
        __m256d fsq_acc1 = _mm256_setzero_pd();
        __m256d n_acc = _mm256_setzero_pd();
        __m256d d_acc = _mm256_setzero_pd();

        __m256d fn_prev, bn_prev;
        double f_sq = 0.0;
        {
            __m256d const f0 = _mm256_loadu_pd(f_inout);
            __m256d const b0 = _mm256_loadu_pd(b_inout);
            fn_prev = _mm256_add_pd(f0, _mm256_mul_pd(vk, b0));
            bn_prev = _mm256_add_pd(b0, _mm256_mul_pd(vk, f0));
            _mm256_storeu_pd(f_inout, fn_prev);
            _mm256_storeu_pd(b_inout, bn_prev);
            double const fn0 = _mm_cvtsd_f64(_mm256_castpd256_pd128(fn_prev));
            f_sq = fn0 * fn0;
        }

        int j = 4;
        if (wp_next == nullptr) {
            for (; j + 7 < n; j += 8) {
                __m256d const f0 = _mm256_loadu_pd(f_inout + j);
                __m256d const b0 = _mm256_loadu_pd(b_inout + j);
                __m256d const f1 = _mm256_loadu_pd(f_inout + j + 4);
                __m256d const b1 = _mm256_loadu_pd(b_inout + j + 4);

                __m256d const fn_a = _mm256_add_pd(f0, _mm256_mul_pd(vk, b0));
                __m256d const bn_a = _mm256_add_pd(b0, _mm256_mul_pd(vk, f0));
                __m256d const fn_b = _mm256_add_pd(f1, _mm256_mul_pd(vk, b1));
                __m256d const bn_b = _mm256_add_pd(b1, _mm256_mul_pd(vk, f1));

                _mm256_storeu_pd(f_inout + j, fn_a);
                _mm256_storeu_pd(b_inout + j, bn_a);
                _mm256_storeu_pd(f_inout + j + 4, fn_b);
                _mm256_storeu_pd(b_inout + j + 4, bn_b);

                __m256d const blend_a = _mm256_permute2f128_pd(fn_prev, fn_a, 0x21);
                __m256d const fn_sh_a = _mm256_shuffle_pd(fn_prev, blend_a, 0x5);
                __m256d const fn_sq_a = _mm256_mul_pd(fn_sh_a, fn_sh_a);
                fsq_acc0 = _mm256_add_pd(fsq_acc0, fn_sq_a);
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(fn_sh_a, bn_prev));
                d_acc = _mm256_add_pd(d_acc, _mm256_add_pd(fn_sq_a, _mm256_mul_pd(bn_prev, bn_prev)));

                __m256d const blend_b = _mm256_permute2f128_pd(fn_a, fn_b, 0x21);
                __m256d const fn_sh_b = _mm256_shuffle_pd(fn_a, blend_b, 0x5);
                __m256d const fn_sq_b = _mm256_mul_pd(fn_sh_b, fn_sh_b);
                fsq_acc1 = _mm256_add_pd(fsq_acc1, fn_sq_b);
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(fn_sh_b, bn_a));
                d_acc = _mm256_add_pd(d_acc, _mm256_add_pd(fn_sq_b, _mm256_mul_pd(bn_a, bn_a)));

                fn_prev = fn_b;
                bn_prev = bn_b;
            }
            for (; j + 3 < n; j += 4) {
                __m256d const f0 = _mm256_loadu_pd(f_inout + j);
                __m256d const b0 = _mm256_loadu_pd(b_inout + j);
                __m256d const fn_cur = _mm256_add_pd(f0, _mm256_mul_pd(vk, b0));
                __m256d const bn_cur = _mm256_add_pd(b0, _mm256_mul_pd(vk, f0));
                _mm256_storeu_pd(f_inout + j, fn_cur);
                _mm256_storeu_pd(b_inout + j, bn_cur);

                __m256d const blend = _mm256_permute2f128_pd(fn_prev, fn_cur, 0x21);
                __m256d const fn_sh = _mm256_shuffle_pd(fn_prev, blend, 0x5);
                __m256d const fn_sq_sh = _mm256_mul_pd(fn_sh, fn_sh);
                fsq_acc0 = _mm256_add_pd(fsq_acc0, fn_sq_sh);
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(fn_sh, bn_prev));
                d_acc = _mm256_add_pd(d_acc, _mm256_add_pd(fn_sq_sh, _mm256_mul_pd(bn_prev, bn_prev)));

                fn_prev = fn_cur;
                bn_prev = bn_cur;
            }
        } else {
            for (; j + 7 < n; j += 8) {
                __m256d const f0 = _mm256_loadu_pd(f_inout + j);
                __m256d const b0 = _mm256_loadu_pd(b_inout + j);
                __m256d const f1 = _mm256_loadu_pd(f_inout + j + 4);
                __m256d const b1 = _mm256_loadu_pd(b_inout + j + 4);

                __m256d const fn_a = _mm256_add_pd(f0, _mm256_mul_pd(vk, b0));
                __m256d const bn_a = _mm256_add_pd(b0, _mm256_mul_pd(vk, f0));
                __m256d const fn_b = _mm256_add_pd(f1, _mm256_mul_pd(vk, b1));
                __m256d const bn_b = _mm256_add_pd(b1, _mm256_mul_pd(vk, f1));

                _mm256_storeu_pd(f_inout + j, fn_a);
                _mm256_storeu_pd(b_inout + j, bn_a);
                _mm256_storeu_pd(f_inout + j + 4, fn_b);
                _mm256_storeu_pd(b_inout + j + 4, bn_b);

                __m256d const w_a = _mm256_loadu_pd(wp_next + (j - 4));
                __m256d const blend_a = _mm256_permute2f128_pd(fn_prev, fn_a, 0x21);
                __m256d const fn_sh_a = _mm256_shuffle_pd(fn_prev, blend_a, 0x5);
                __m256d const fn_sq_a = _mm256_mul_pd(fn_sh_a, fn_sh_a);
                fsq_acc0 = _mm256_add_pd(fsq_acc0, fn_sq_a);
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(_mm256_mul_pd(w_a, fn_sh_a), bn_prev));
                d_acc =
                    _mm256_add_pd(d_acc, _mm256_mul_pd(w_a, _mm256_add_pd(fn_sq_a, _mm256_mul_pd(bn_prev, bn_prev))));

                __m256d const w_b = _mm256_loadu_pd(wp_next + j);
                __m256d const blend_b = _mm256_permute2f128_pd(fn_a, fn_b, 0x21);
                __m256d const fn_sh_b = _mm256_shuffle_pd(fn_a, blend_b, 0x5);
                __m256d const fn_sq_b = _mm256_mul_pd(fn_sh_b, fn_sh_b);
                fsq_acc1 = _mm256_add_pd(fsq_acc1, fn_sq_b);
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(_mm256_mul_pd(w_b, fn_sh_b), bn_a));
                d_acc = _mm256_add_pd(d_acc, _mm256_mul_pd(w_b, _mm256_add_pd(fn_sq_b, _mm256_mul_pd(bn_a, bn_a))));

                fn_prev = fn_b;
                bn_prev = bn_b;
            }
            for (; j + 3 < n; j += 4) {
                __m256d const f0 = _mm256_loadu_pd(f_inout + j);
                __m256d const b0 = _mm256_loadu_pd(b_inout + j);
                __m256d const fn_cur = _mm256_add_pd(f0, _mm256_mul_pd(vk, b0));
                __m256d const bn_cur = _mm256_add_pd(b0, _mm256_mul_pd(vk, f0));
                _mm256_storeu_pd(f_inout + j, fn_cur);
                _mm256_storeu_pd(b_inout + j, bn_cur);

                __m256d const w0 = _mm256_loadu_pd(wp_next + (j - 4));
                __m256d const blend = _mm256_permute2f128_pd(fn_prev, fn_cur, 0x21);
                __m256d const fn_sh = _mm256_shuffle_pd(fn_prev, blend, 0x5);
                __m256d const fn_sq_sh = _mm256_mul_pd(fn_sh, fn_sh);
                fsq_acc0 = _mm256_add_pd(fsq_acc0, fn_sq_sh);
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(_mm256_mul_pd(w0, fn_sh), bn_prev));
                d_acc =
                    _mm256_add_pd(d_acc, _mm256_mul_pd(w0, _mm256_add_pd(fn_sq_sh, _mm256_mul_pd(bn_prev, bn_prev))));

                fn_prev = fn_cur;
                bn_prev = bn_cur;
            }
        }

        // fsq_acc0+fsq_acc1 hold sum_{i=1}^{j_done - 4} f[i]^2, and f_sq holds f[0]^2.
        f_sq += hsum_pd_256_ordered(_mm256_add_pd(fsq_acc0, fsq_acc1));
        int const j_done = j;
        {
            double const fm3 = f_inout[j_done - 3];
            double const fm2 = f_inout[j_done - 2];
            double const fm1 = f_inout[j_done - 1];
            f_sq += (fm3 * fm3 + fm2 * fm2) + fm1 * fm1;
        }
        for (; j < n; ++j) {
            double const fi = f_inout[j];
            double const bi = b_inout[j];
            double const fn = fi + k * bi;
            f_inout[j] = fn;
            b_inout[j] = bi + k * fi;
            f_sq += fn * fn;
        }

        int dot_i = j_done - 4;
        if (j_done < n) {
            __m256d const fn_sh = _mm256_loadu_pd(f_inout + (j_done - 3));
            __m256d const fn_sq_sh = _mm256_mul_pd(fn_sh, fn_sh);
            if (wp_next == nullptr) {
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(fn_sh, bn_prev));
                d_acc = _mm256_add_pd(d_acc, _mm256_add_pd(fn_sq_sh, _mm256_mul_pd(bn_prev, bn_prev)));
            } else {
                __m256d const w0 = _mm256_loadu_pd(wp_next + (j_done - 4));
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(_mm256_mul_pd(w0, fn_sh), bn_prev));
                d_acc =
                    _mm256_add_pd(d_acc, _mm256_mul_pd(w0, _mm256_add_pd(fn_sq_sh, _mm256_mul_pd(bn_prev, bn_prev))));
            }
            dot_i = j_done;
        }

        double num = hsum_pd_256_ordered(n_acc);
        double den = hsum_pd_256_ordered(d_acc);
        int const n_dot = n - 1;
        if (wp_next == nullptr) {
            for (int i = dot_i; i < n_dot; ++i) {
                double const fi = f_inout[i + 1], bi = b_inout[i];
                num += fi * bi;
                den += fi * fi + bi * bi;
            }
        } else {
            for (int i = dot_i; i < n_dot; ++i) {
                double const wi = wp_next[i], fi = f_inout[i + 1], bi = b_inout[i];
                num += wi * fi * bi;
                den += wi * (fi * fi + bi * bi);
            }
        }
        next_num_out = num;
        next_den_out = den;
        return f_sq;
    }

    // Shift-left in-place fast Burg update+dot: stores shifted fn[1..n-1] into f_inout[0..n-2]
    // and bn[0..n-2] into b_inout[0..n-2] so both arrays stay 0-offset aligned across orders.
    // Returns f_sq = sum_{i=0}^{n-1} fn[i]^2, writes fn[0] to fn0_out, and preserves exact 4-lane
    // n_acc / d_acc summation order (0-ULP bit-identical f, b, num, den).
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    inline double burg_update_shift_and_dot_fast_d_avx2(double *__restrict f_inout, double *__restrict b_inout,
                                                        const double *__restrict wp_next, int n, double k,
                                                        double &fn0_out, double &next_num_out, double &next_den_out) {
        if (n < 5) {
            double const f0 = f_inout[0];
            double const b0 = b_inout[0];
            double const fn0 = f0 + k * b0;
            fn0_out = fn0;
            b_inout[0] = b0 + k * f0;
            double f_sq = fn0 * fn0;
            for (int j = 1; j < n; ++j) {
                double const fi = f_inout[j];
                double const bi = b_inout[j];
                double const fn = fi + k * bi;
                f_inout[j - 1] = fn;
                b_inout[j] = bi + k * fi;
                f_sq += fn * fn;
            }
            if (n > 1) {
                burg_dot_d_avx2(f_inout, b_inout, wp_next, n - 1, next_num_out, next_den_out);
            } else {
                next_num_out = 0.0;
                next_den_out = 0.0;
            }
            return f_sq;
        }
        __m256d const vk = _mm256_set1_pd(k);
        __m256d fsq_acc0 = _mm256_setzero_pd();
        __m256d fsq_acc1 = _mm256_setzero_pd();
        __m256d n_acc = _mm256_setzero_pd();
        __m256d d_acc = _mm256_setzero_pd();

        __m256d fn_prev, bn_prev;
        double f_sq = 0.0;
        {
            __m256d const f0 = _mm256_loadu_pd(f_inout);
            __m256d const b0 = _mm256_loadu_pd(b_inout);
            fn_prev = _mm256_add_pd(f0, _mm256_mul_pd(vk, b0));
            bn_prev = _mm256_add_pd(b0, _mm256_mul_pd(vk, f0));
            double const fn0 = _mm_cvtsd_f64(_mm256_castpd256_pd128(fn_prev));
            fn0_out = fn0;
            f_sq = fn0 * fn0;
        }

        int j = 4;
        if (wp_next == nullptr) {
            for (; j + 7 < n; j += 8) {
                __m256d const f0 = _mm256_loadu_pd(f_inout + j);
                __m256d const b0 = _mm256_loadu_pd(b_inout + j);
                __m256d const f1 = _mm256_loadu_pd(f_inout + j + 4);
                __m256d const b1 = _mm256_loadu_pd(b_inout + j + 4);

                __m256d const fn_a = _mm256_add_pd(f0, _mm256_mul_pd(vk, b0));
                __m256d const bn_a = _mm256_add_pd(b0, _mm256_mul_pd(vk, f0));
                __m256d const fn_b = _mm256_add_pd(f1, _mm256_mul_pd(vk, b1));
                __m256d const bn_b = _mm256_add_pd(b1, _mm256_mul_pd(vk, f1));

                __m256d const blend_a = _mm256_permute2f128_pd(fn_prev, fn_a, 0x21);
                __m256d const fn_sh_a = _mm256_shuffle_pd(fn_prev, blend_a, 0x5);
                _mm256_storeu_pd(f_inout + (j - 4), fn_sh_a);
                _mm256_storeu_pd(b_inout + (j - 4), bn_prev);
                __m256d const fn_sq_a = _mm256_mul_pd(fn_sh_a, fn_sh_a);
                fsq_acc0 = _mm256_add_pd(fsq_acc0, fn_sq_a);
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(fn_sh_a, bn_prev));
                d_acc = _mm256_add_pd(d_acc, _mm256_add_pd(fn_sq_a, _mm256_mul_pd(bn_prev, bn_prev)));

                __m256d const blend_b = _mm256_permute2f128_pd(fn_a, fn_b, 0x21);
                __m256d const fn_sh_b = _mm256_shuffle_pd(fn_a, blend_b, 0x5);
                _mm256_storeu_pd(f_inout + j, fn_sh_b);
                _mm256_storeu_pd(b_inout + j, bn_a);
                __m256d const fn_sq_b = _mm256_mul_pd(fn_sh_b, fn_sh_b);
                fsq_acc1 = _mm256_add_pd(fsq_acc1, fn_sq_b);
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(fn_sh_b, bn_a));
                d_acc = _mm256_add_pd(d_acc, _mm256_add_pd(fn_sq_b, _mm256_mul_pd(bn_a, bn_a)));

                fn_prev = fn_b;
                bn_prev = bn_b;
            }
            for (; j + 3 < n; j += 4) {
                __m256d const f0 = _mm256_loadu_pd(f_inout + j);
                __m256d const b0 = _mm256_loadu_pd(b_inout + j);
                __m256d const fn_cur = _mm256_add_pd(f0, _mm256_mul_pd(vk, b0));
                __m256d const bn_cur = _mm256_add_pd(b0, _mm256_mul_pd(vk, f0));

                __m256d const blend = _mm256_permute2f128_pd(fn_prev, fn_cur, 0x21);
                __m256d const fn_sh = _mm256_shuffle_pd(fn_prev, blend, 0x5);
                _mm256_storeu_pd(f_inout + (j - 4), fn_sh);
                _mm256_storeu_pd(b_inout + (j - 4), bn_prev);
                __m256d const fn_sq_sh = _mm256_mul_pd(fn_sh, fn_sh);
                fsq_acc0 = _mm256_add_pd(fsq_acc0, fn_sq_sh);
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(fn_sh, bn_prev));
                d_acc = _mm256_add_pd(d_acc, _mm256_add_pd(fn_sq_sh, _mm256_mul_pd(bn_prev, bn_prev)));

                fn_prev = fn_cur;
                bn_prev = bn_cur;
            }
        } else {
            for (; j + 7 < n; j += 8) {
                __m256d const f0 = _mm256_loadu_pd(f_inout + j);
                __m256d const b0 = _mm256_loadu_pd(b_inout + j);
                __m256d const f1 = _mm256_loadu_pd(f_inout + j + 4);
                __m256d const b1 = _mm256_loadu_pd(b_inout + j + 4);

                __m256d const fn_a = _mm256_add_pd(f0, _mm256_mul_pd(vk, b0));
                __m256d const bn_a = _mm256_add_pd(b0, _mm256_mul_pd(vk, f0));
                __m256d const fn_b = _mm256_add_pd(f1, _mm256_mul_pd(vk, b1));
                __m256d const bn_b = _mm256_add_pd(b1, _mm256_mul_pd(vk, f1));

                __m256d const w_a = _mm256_loadu_pd(wp_next + (j - 4));
                __m256d const blend_a = _mm256_permute2f128_pd(fn_prev, fn_a, 0x21);
                __m256d const fn_sh_a = _mm256_shuffle_pd(fn_prev, blend_a, 0x5);
                _mm256_storeu_pd(f_inout + (j - 4), fn_sh_a);
                _mm256_storeu_pd(b_inout + (j - 4), bn_prev);
                __m256d const fn_sq_a = _mm256_mul_pd(fn_sh_a, fn_sh_a);
                fsq_acc0 = _mm256_add_pd(fsq_acc0, fn_sq_a);
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(_mm256_mul_pd(w_a, fn_sh_a), bn_prev));
                d_acc =
                    _mm256_add_pd(d_acc, _mm256_mul_pd(w_a, _mm256_add_pd(fn_sq_a, _mm256_mul_pd(bn_prev, bn_prev))));

                __m256d const w_b = _mm256_loadu_pd(wp_next + j);
                __m256d const blend_b = _mm256_permute2f128_pd(fn_a, fn_b, 0x21);
                __m256d const fn_sh_b = _mm256_shuffle_pd(fn_a, blend_b, 0x5);
                _mm256_storeu_pd(f_inout + j, fn_sh_b);
                _mm256_storeu_pd(b_inout + j, bn_a);
                __m256d const fn_sq_b = _mm256_mul_pd(fn_sh_b, fn_sh_b);
                fsq_acc1 = _mm256_add_pd(fsq_acc1, fn_sq_b);
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(_mm256_mul_pd(w_b, fn_sh_b), bn_a));
                d_acc = _mm256_add_pd(d_acc, _mm256_mul_pd(w_b, _mm256_add_pd(fn_sq_b, _mm256_mul_pd(bn_a, bn_a))));

                fn_prev = fn_b;
                bn_prev = bn_b;
            }
            for (; j + 3 < n; j += 4) {
                __m256d const f0 = _mm256_loadu_pd(f_inout + j);
                __m256d const b0 = _mm256_loadu_pd(b_inout + j);
                __m256d const fn_cur = _mm256_add_pd(f0, _mm256_mul_pd(vk, b0));
                __m256d const bn_cur = _mm256_add_pd(b0, _mm256_mul_pd(vk, f0));

                __m256d const w0 = _mm256_loadu_pd(wp_next + (j - 4));
                __m256d const blend = _mm256_permute2f128_pd(fn_prev, fn_cur, 0x21);
                __m256d const fn_sh = _mm256_shuffle_pd(fn_prev, blend, 0x5);
                _mm256_storeu_pd(f_inout + (j - 4), fn_sh);
                _mm256_storeu_pd(b_inout + (j - 4), bn_prev);
                __m256d const fn_sq_sh = _mm256_mul_pd(fn_sh, fn_sh);
                fsq_acc0 = _mm256_add_pd(fsq_acc0, fn_sq_sh);
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(_mm256_mul_pd(w0, fn_sh), bn_prev));
                d_acc =
                    _mm256_add_pd(d_acc, _mm256_mul_pd(w0, _mm256_add_pd(fn_sq_sh, _mm256_mul_pd(bn_prev, bn_prev))));

                fn_prev = fn_cur;
                bn_prev = bn_cur;
            }
        }

        // Flush pending fn_prev[1..3] and bn_prev[0..3] before scalar tail overwrites f[j_done - 1..].
        f_sq += hsum_pd_256_ordered(_mm256_add_pd(fsq_acc0, fsq_acc1));
        int const j_done = j;
        {
            alignas(32) double f_prev_arr[4];
            _mm256_store_pd(f_prev_arr, fn_prev);
            double const fm3 = f_prev_arr[1];
            double const fm2 = f_prev_arr[2];
            double const fm1 = f_prev_arr[3];
            f_sq += (fm3 * fm3 + fm2 * fm2) + fm1 * fm1;
            f_inout[j_done - 4] = fm3;
            f_inout[j_done - 3] = fm2;
            f_inout[j_done - 2] = fm1;
            _mm256_storeu_pd(b_inout + (j_done - 4), bn_prev);
        }
        for (; j < n; ++j) {
            double const fi = f_inout[j];
            double const bi = b_inout[j];
            double const fn = fi + k * bi;
            f_inout[j - 1] = fn;
            b_inout[j] = bi + k * fi;
            f_sq += fn * fn;
        }

        int dot_i = j_done - 4;
        if (j_done < n) {
            __m256d const fn_sh = _mm256_loadu_pd(f_inout + (j_done - 4));
            __m256d const fn_sq_sh = _mm256_mul_pd(fn_sh, fn_sh);
            if (wp_next == nullptr) {
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(fn_sh, bn_prev));
                d_acc = _mm256_add_pd(d_acc, _mm256_add_pd(fn_sq_sh, _mm256_mul_pd(bn_prev, bn_prev)));
            } else {
                __m256d const w0 = _mm256_loadu_pd(wp_next + (j_done - 4));
                n_acc = _mm256_add_pd(n_acc, _mm256_mul_pd(_mm256_mul_pd(w0, fn_sh), bn_prev));
                d_acc =
                    _mm256_add_pd(d_acc, _mm256_mul_pd(w0, _mm256_add_pd(fn_sq_sh, _mm256_mul_pd(bn_prev, bn_prev))));
            }
            dot_i = j_done;
        }

        double num = hsum_pd_256_ordered(n_acc);
        double den = hsum_pd_256_ordered(d_acc);
        int const n_dot = n - 1;
        if (wp_next == nullptr) {
            for (int i = dot_i; i < n_dot; ++i) {
                double const fi = f_inout[i], bi = b_inout[i];
                num += fi * bi;
                den += fi * fi + bi * bi;
            }
        } else {
            for (int i = dot_i; i < n_dot; ++i) {
                double const wi = wp_next[i], fi = f_inout[i], bi = b_inout[i];
                num += wi * fi * bi;
                den += wi * (fi * fi + bi * bi);
            }
        }
        next_num_out = num;
        next_den_out = den;
        return f_sq;
    }
#endif // TAK_X86_SIMD

#if TAK_ARM_NEON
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
                acc0 = vaddq_f64(acc0, vmulq_f64(vld1q_f64(a + i), vld1q_f64(b + i)));
                acc1 = vaddq_f64(acc1, vmulq_f64(vld1q_f64(a + i + 2), vld1q_f64(b + i + 2)));
            }
            double sum = vaddvq_f64(acc0) + vaddvq_f64(acc1);
            for (; i < n; ++i) sum += a[i] * b[i];
            r[k] = sum;
        }
    }

    inline void burg_dot_d_neon(const double *__restrict fp, const double *__restrict bp, const double *__restrict wp,
                                int n, double &num_out, double &den_out) {
        float64x2_t n0 = vdupq_n_f64(0.0);
        float64x2_t n1 = vdupq_n_f64(0.0);
        float64x2_t d0 = vdupq_n_f64(0.0);
        float64x2_t d1 = vdupq_n_f64(0.0);
        int i = 0;
        if (wp == nullptr) {
            for (; i + 3 < n; i += 4) {
                float64x2_t const f0 = vld1q_f64(fp + i);
                float64x2_t const b0 = vld1q_f64(bp + i);
                n0 = vaddq_f64(n0, vmulq_f64(f0, b0));
                d0 = vaddq_f64(d0, vaddq_f64(vmulq_f64(f0, f0), vmulq_f64(b0, b0)));

                float64x2_t const f1 = vld1q_f64(fp + i + 2);
                float64x2_t const b1 = vld1q_f64(bp + i + 2);
                n1 = vaddq_f64(n1, vmulq_f64(f1, b1));
                d1 = vaddq_f64(d1, vaddq_f64(vmulq_f64(f1, f1), vmulq_f64(b1, b1)));
            }
            double num = vaddvq_f64(n0) + vaddvq_f64(n1);
            double den = vaddvq_f64(d0) + vaddvq_f64(d1);
            for (; i < n; ++i) {
                double const fi = fp[i], bi = bp[i];
                num += fi * bi;
                den += fi * fi + bi * bi;
            }
            num_out = num;
            den_out = den;
        } else {
            for (; i + 3 < n; i += 4) {
                float64x2_t const w0 = vld1q_f64(wp + i);
                float64x2_t const f0 = vld1q_f64(fp + i);
                float64x2_t const b0 = vld1q_f64(bp + i);
                n0 = vaddq_f64(n0, vmulq_f64(vmulq_f64(w0, f0), b0));
                d0 = vaddq_f64(d0, vmulq_f64(w0, vaddq_f64(vmulq_f64(f0, f0), vmulq_f64(b0, b0))));

                float64x2_t const w1 = vld1q_f64(wp + i + 2);
                float64x2_t const f1 = vld1q_f64(fp + i + 2);
                float64x2_t const b1 = vld1q_f64(bp + i + 2);
                n1 = vaddq_f64(n1, vmulq_f64(vmulq_f64(w1, f1), b1));
                d1 = vaddq_f64(d1, vmulq_f64(w1, vaddq_f64(vmulq_f64(f1, f1), vmulq_f64(b1, b1))));
            }
            double num = vaddvq_f64(n0) + vaddvq_f64(n1);
            double den = vaddvq_f64(d0) + vaddvq_f64(d1);
            for (; i < n; ++i) {
                double const wi = wp[i], fi = fp[i], bi = bp[i];
                num += wi * fi * bi;
                den += wi * (fi * fi + bi * bi);
            }
            num_out = num;
            den_out = den;
        }
    }

    inline double add_pd2_seq_neon(double acc, float64x2_t v) noexcept {
        acc += vgetq_lane_f64(v, 0);
        acc += vgetq_lane_f64(v, 1);
        return acc;
    }

    inline double burg_update_d_neon(double *__restrict f_out, const double *__restrict bp, double *__restrict b_out,
                                     int n, double k) {
        float64x2_t const vk = vdupq_n_f64(k);
        double f_sq = 0.0;
        int j = 0;
        for (; j + 3 < n; j += 4) {
            float64x2_t const f0 = vld1q_f64(f_out + j);
            float64x2_t const b0 = vld1q_f64(bp + j);
            float64x2_t const fn0 = vaddq_f64(f0, vmulq_f64(vk, b0));
            float64x2_t const bn0 = vaddq_f64(b0, vmulq_f64(vk, f0));
            vst1q_f64(f_out + j, fn0);
            vst1q_f64(b_out + j, bn0);
            f_sq = add_pd2_seq_neon(f_sq, vmulq_f64(fn0, fn0));

            float64x2_t const f1 = vld1q_f64(f_out + j + 2);
            float64x2_t const b1 = vld1q_f64(bp + j + 2);
            float64x2_t const fn1 = vaddq_f64(f1, vmulq_f64(vk, b1));
            float64x2_t const bn1 = vaddq_f64(b1, vmulq_f64(vk, f1));
            vst1q_f64(f_out + j + 2, fn1);
            vst1q_f64(b_out + j + 2, bn1);
            f_sq = add_pd2_seq_neon(f_sq, vmulq_f64(fn1, fn1));
        }
        for (; j < n; ++j) {
            double const fi = f_out[j], bi = bp[j];
            double const fn = fi + k * bi;
            f_out[j] = fn;
            b_out[j] = bi + k * fi;
            f_sq += fn * fn;
        }
        return f_sq;
    }

    inline double burg_update_and_dot_d_neon(double *__restrict f_out, const double *__restrict bp,
                                             double *__restrict b_out, const double *__restrict wp_next, int n,
                                             double k, double &next_num_out, double &next_den_out) {
        if (n < 5) {
            double const f_sq = burg_update_d_neon(f_out, bp, b_out, n, k);
            if (n > 1) {
                burg_dot_d_neon(f_out + 1, b_out, wp_next, n - 1, next_num_out, next_den_out);
            } else {
                next_num_out = 0.0;
                next_den_out = 0.0;
            }
            return f_sq;
        }
        float64x2_t const vk = vdupq_n_f64(k);
        double f_sq = 0.0;
        float64x2_t n0 = vdupq_n_f64(0.0);
        float64x2_t n1 = vdupq_n_f64(0.0);
        float64x2_t d0 = vdupq_n_f64(0.0);
        float64x2_t d1 = vdupq_n_f64(0.0);

        float64x2_t fn_p0, bn_p0, fn_p1, bn_p1, sq_p0, sq_p1;
        {
            float64x2_t const f0 = vld1q_f64(f_out);
            float64x2_t const b0 = vld1q_f64(bp);
            fn_p0 = vaddq_f64(f0, vmulq_f64(vk, b0));
            bn_p0 = vaddq_f64(b0, vmulq_f64(vk, f0));
            vst1q_f64(f_out, fn_p0);
            vst1q_f64(b_out, bn_p0);
            sq_p0 = vmulq_f64(fn_p0, fn_p0);
            f_sq = add_pd2_seq_neon(f_sq, sq_p0);

            float64x2_t const f1 = vld1q_f64(f_out + 2);
            float64x2_t const b1 = vld1q_f64(bp + 2);
            fn_p1 = vaddq_f64(f1, vmulq_f64(vk, b1));
            bn_p1 = vaddq_f64(b1, vmulq_f64(vk, f1));
            vst1q_f64(f_out + 2, fn_p1);
            vst1q_f64(b_out + 2, bn_p1);
            sq_p1 = vmulq_f64(fn_p1, fn_p1);
            f_sq = add_pd2_seq_neon(f_sq, sq_p1);
        }

        int j = 4;
        if (wp_next == nullptr) {
            for (; j + 3 < n; j += 4) {
                float64x2_t const f0 = vld1q_f64(f_out + j);
                float64x2_t const b0 = vld1q_f64(bp + j);
                float64x2_t const fn_c0 = vaddq_f64(f0, vmulq_f64(vk, b0));
                float64x2_t const bn_c0 = vaddq_f64(b0, vmulq_f64(vk, f0));
                vst1q_f64(f_out + j, fn_c0);
                vst1q_f64(b_out + j, bn_c0);
                float64x2_t const sq_c0 = vmulq_f64(fn_c0, fn_c0);
                f_sq = add_pd2_seq_neon(f_sq, sq_c0);

                float64x2_t const f1 = vld1q_f64(f_out + j + 2);
                float64x2_t const b1 = vld1q_f64(bp + j + 2);
                float64x2_t const fn_c1 = vaddq_f64(f1, vmulq_f64(vk, b1));
                float64x2_t const bn_c1 = vaddq_f64(b1, vmulq_f64(vk, f1));
                vst1q_f64(f_out + j + 2, fn_c1);
                vst1q_f64(b_out + j + 2, bn_c1);
                float64x2_t const sq_c1 = vmulq_f64(fn_c1, fn_c1);
                f_sq = add_pd2_seq_neon(f_sq, sq_c1);

                float64x2_t const fs0 = vextq_f64(fn_p0, fn_p1, 1);
                float64x2_t const fs1 = vextq_f64(fn_p1, fn_c0, 1);
                float64x2_t const fsq0 = vextq_f64(sq_p0, sq_p1, 1);
                float64x2_t const fsq1 = vextq_f64(sq_p1, sq_c0, 1);
                n0 = vaddq_f64(n0, vmulq_f64(fs0, bn_p0));
                d0 = vaddq_f64(d0, vaddq_f64(fsq0, vmulq_f64(bn_p0, bn_p0)));
                n1 = vaddq_f64(n1, vmulq_f64(fs1, bn_p1));
                d1 = vaddq_f64(d1, vaddq_f64(fsq1, vmulq_f64(bn_p1, bn_p1)));

                fn_p0 = fn_c0;
                bn_p0 = bn_c0;
                fn_p1 = fn_c1;
                bn_p1 = bn_c1;
                sq_p0 = sq_c0;
                sq_p1 = sq_c1;
            }
        } else {
            for (; j + 3 < n; j += 4) {
                float64x2_t const f0 = vld1q_f64(f_out + j);
                float64x2_t const b0 = vld1q_f64(bp + j);
                float64x2_t const fn_c0 = vaddq_f64(f0, vmulq_f64(vk, b0));
                float64x2_t const bn_c0 = vaddq_f64(b0, vmulq_f64(vk, f0));
                vst1q_f64(f_out + j, fn_c0);
                vst1q_f64(b_out + j, bn_c0);
                float64x2_t const sq_c0 = vmulq_f64(fn_c0, fn_c0);
                f_sq = add_pd2_seq_neon(f_sq, sq_c0);

                float64x2_t const f1 = vld1q_f64(f_out + j + 2);
                float64x2_t const b1 = vld1q_f64(bp + j + 2);
                float64x2_t const fn_c1 = vaddq_f64(f1, vmulq_f64(vk, b1));
                float64x2_t const bn_c1 = vaddq_f64(b1, vmulq_f64(vk, f1));
                vst1q_f64(f_out + j + 2, fn_c1);
                vst1q_f64(b_out + j + 2, bn_c1);
                float64x2_t const sq_c1 = vmulq_f64(fn_c1, fn_c1);
                f_sq = add_pd2_seq_neon(f_sq, sq_c1);

                float64x2_t const w0 = vld1q_f64(wp_next + (j - 4));
                float64x2_t const w1 = vld1q_f64(wp_next + (j - 2));
                float64x2_t const fs0 = vextq_f64(fn_p0, fn_p1, 1);
                float64x2_t const fs1 = vextq_f64(fn_p1, fn_c0, 1);
                float64x2_t const fsq0 = vextq_f64(sq_p0, sq_p1, 1);
                float64x2_t const fsq1 = vextq_f64(sq_p1, sq_c0, 1);
                n0 = vaddq_f64(n0, vmulq_f64(vmulq_f64(w0, fs0), bn_p0));
                d0 = vaddq_f64(d0, vmulq_f64(w0, vaddq_f64(fsq0, vmulq_f64(bn_p0, bn_p0))));
                n1 = vaddq_f64(n1, vmulq_f64(vmulq_f64(w1, fs1), bn_p1));
                d1 = vaddq_f64(d1, vmulq_f64(w1, vaddq_f64(fsq1, vmulq_f64(bn_p1, bn_p1))));

                fn_p0 = fn_c0;
                bn_p0 = bn_c0;
                fn_p1 = fn_c1;
                bn_p1 = bn_c1;
                sq_p0 = sq_c0;
                sq_p1 = sq_c1;
            }
        }

        int const j_done = j;
        for (; j < n; ++j) {
            double const fi = f_out[j], bi = bp[j];
            double const fn = fi + k * bi;
            f_out[j] = fn;
            b_out[j] = bi + k * fi;
            f_sq += fn * fn;
        }

        int dot_i = j_done - 4;
        if (j_done < n) {
            float64x2_t const fs0 = vld1q_f64(f_out + (j_done - 3));
            float64x2_t const fs1 = vld1q_f64(f_out + (j_done - 1));
            if (wp_next == nullptr) {
                n0 = vaddq_f64(n0, vmulq_f64(fs0, bn_p0));
                d0 = vaddq_f64(d0, vaddq_f64(vmulq_f64(fs0, fs0), vmulq_f64(bn_p0, bn_p0)));
                n1 = vaddq_f64(n1, vmulq_f64(fs1, bn_p1));
                d1 = vaddq_f64(d1, vaddq_f64(vmulq_f64(fs1, fs1), vmulq_f64(bn_p1, bn_p1)));
            } else {
                float64x2_t const w0 = vld1q_f64(wp_next + (j_done - 4));
                float64x2_t const w1 = vld1q_f64(wp_next + (j_done - 2));
                n0 = vaddq_f64(n0, vmulq_f64(vmulq_f64(w0, fs0), bn_p0));
                d0 = vaddq_f64(d0, vmulq_f64(w0, vaddq_f64(vmulq_f64(fs0, fs0), vmulq_f64(bn_p0, bn_p0))));
                n1 = vaddq_f64(n1, vmulq_f64(vmulq_f64(w1, fs1), bn_p1));
                d1 = vaddq_f64(d1, vmulq_f64(w1, vaddq_f64(vmulq_f64(fs1, fs1), vmulq_f64(bn_p1, bn_p1))));
            }
            dot_i = j_done;
        }

        double num = vaddvq_f64(n0) + vaddvq_f64(n1);
        double den = vaddvq_f64(d0) + vaddvq_f64(d1);
        int const n_dot = n - 1;
        if (wp_next == nullptr) {
            for (int i = dot_i; i < n_dot; ++i) {
                double const fi = f_out[i + 1], bi = b_out[i];
                num += fi * bi;
                den += fi * fi + bi * bi;
            }
        } else {
            for (int i = dot_i; i < n_dot; ++i) {
                double const wi = wp_next[i], fi = f_out[i + 1], bi = b_out[i];
                num += wi * fi * bi;
                den += wi * (fi * fi + bi * bi);
            }
        }
        next_num_out = num;
        next_den_out = den;
        return f_sq;
    }

    template <bool ExactSq>
    inline double burg_update_inplace_d_neon(double *__restrict f_inout, double *__restrict b_inout, int n, double k) {
        float64x2_t const vk = vdupq_n_f64(k);
        double f_sq = 0.0;
        float64x2_t s0 = vdupq_n_f64(0.0);
        float64x2_t s1 = vdupq_n_f64(0.0);
        int j = 0;
        for (; j + 3 < n; j += 4) {
            float64x2_t const f0 = vld1q_f64(f_inout + j);
            float64x2_t const b0 = vld1q_f64(b_inout + j);
            float64x2_t const fn0 = vaddq_f64(f0, vmulq_f64(vk, b0));
            float64x2_t const bn0 = vaddq_f64(b0, vmulq_f64(vk, f0));
            vst1q_f64(f_inout + j, fn0);
            vst1q_f64(b_inout + j, bn0);
            float64x2_t const sq0 = vmulq_f64(fn0, fn0);
            if constexpr (ExactSq) {
                f_sq = add_pd2_seq_neon(f_sq, sq0);
            } else {
                s0 = vaddq_f64(s0, sq0);
            }

            float64x2_t const f1 = vld1q_f64(f_inout + j + 2);
            float64x2_t const b1 = vld1q_f64(b_inout + j + 2);
            float64x2_t const fn1 = vaddq_f64(f1, vmulq_f64(vk, b1));
            float64x2_t const bn1 = vaddq_f64(b1, vmulq_f64(vk, f1));
            vst1q_f64(f_inout + j + 2, fn1);
            vst1q_f64(b_inout + j + 2, bn1);
            float64x2_t const sq1 = vmulq_f64(fn1, fn1);
            if constexpr (ExactSq) {
                f_sq = add_pd2_seq_neon(f_sq, sq1);
            } else {
                s1 = vaddq_f64(s1, sq1);
            }
        }
        if constexpr (!ExactSq) {
            f_sq = (vgetq_lane_f64(s0, 0) + vgetq_lane_f64(s0, 1)) + (vgetq_lane_f64(s1, 0) + vgetq_lane_f64(s1, 1));
        }
        for (; j < n; ++j) {
            double const fi = f_inout[j], bi = b_inout[j];
            double const fn = fi + k * bi;
            f_inout[j] = fn;
            b_inout[j] = bi + k * fi;
            f_sq += fn * fn;
        }
        return f_sq;
    }

    template <bool ExactSq>
    inline double burg_update_and_dot_inplace_d_neon(double *__restrict f_inout, double *__restrict b_inout,
                                                     const double *__restrict wp_next, int n, double k,
                                                     double &next_num_out, double &next_den_out) {
        if (n < 5) {
            double const f_sq = burg_update_inplace_d_neon<ExactSq>(f_inout, b_inout, n, k);
            if (n > 1) {
                burg_dot_d_neon(f_inout + 1, b_inout, wp_next, n - 1, next_num_out, next_den_out);
            } else {
                next_num_out = 0.0;
                next_den_out = 0.0;
            }
            return f_sq;
        }
        float64x2_t const vk = vdupq_n_f64(k);
        double f_sq = 0.0;
        float64x2_t s0 = vdupq_n_f64(0.0);
        float64x2_t s1 = vdupq_n_f64(0.0);
        float64x2_t n0 = vdupq_n_f64(0.0);
        float64x2_t n1 = vdupq_n_f64(0.0);
        float64x2_t d0 = vdupq_n_f64(0.0);
        float64x2_t d1 = vdupq_n_f64(0.0);

        float64x2_t fn_p0, bn_p0, fn_p1, bn_p1, sq_p0, sq_p1;
        {
            float64x2_t const f0 = vld1q_f64(f_inout);
            float64x2_t const b0 = vld1q_f64(b_inout);
            fn_p0 = vaddq_f64(f0, vmulq_f64(vk, b0));
            bn_p0 = vaddq_f64(b0, vmulq_f64(vk, f0));
            vst1q_f64(f_inout, fn_p0);
            vst1q_f64(b_inout, bn_p0);
            sq_p0 = vmulq_f64(fn_p0, fn_p0);
            if constexpr (ExactSq) {
                f_sq = add_pd2_seq_neon(f_sq, sq_p0);
            } else {
                s0 = sq_p0;
            }

            float64x2_t const f1 = vld1q_f64(f_inout + 2);
            float64x2_t const b1 = vld1q_f64(b_inout + 2);
            fn_p1 = vaddq_f64(f1, vmulq_f64(vk, b1));
            bn_p1 = vaddq_f64(b1, vmulq_f64(vk, f1));
            vst1q_f64(f_inout + 2, fn_p1);
            vst1q_f64(b_inout + 2, bn_p1);
            sq_p1 = vmulq_f64(fn_p1, fn_p1);
            if constexpr (ExactSq) {
                f_sq = add_pd2_seq_neon(f_sq, sq_p1);
            } else {
                s1 = sq_p1;
            }
        }

        int j = 4;
        if (wp_next == nullptr) {
            for (; j + 3 < n; j += 4) {
                float64x2_t const f0 = vld1q_f64(f_inout + j);
                float64x2_t const b0 = vld1q_f64(b_inout + j);
                float64x2_t const fn_c0 = vaddq_f64(f0, vmulq_f64(vk, b0));
                float64x2_t const bn_c0 = vaddq_f64(b0, vmulq_f64(vk, f0));
                vst1q_f64(f_inout + j, fn_c0);
                vst1q_f64(b_inout + j, bn_c0);
                float64x2_t const sq_c0 = vmulq_f64(fn_c0, fn_c0);
                if constexpr (ExactSq) {
                    f_sq = add_pd2_seq_neon(f_sq, sq_c0);
                } else {
                    s0 = vaddq_f64(s0, sq_c0);
                }

                float64x2_t const f1 = vld1q_f64(f_inout + j + 2);
                float64x2_t const b1 = vld1q_f64(b_inout + j + 2);
                float64x2_t const fn_c1 = vaddq_f64(f1, vmulq_f64(vk, b1));
                float64x2_t const bn_c1 = vaddq_f64(b1, vmulq_f64(vk, f1));
                vst1q_f64(f_inout + j + 2, fn_c1);
                vst1q_f64(b_inout + j + 2, bn_c1);
                float64x2_t const sq_c1 = vmulq_f64(fn_c1, fn_c1);
                if constexpr (ExactSq) {
                    f_sq = add_pd2_seq_neon(f_sq, sq_c1);
                } else {
                    s1 = vaddq_f64(s1, sq_c1);
                }

                float64x2_t const fs0 = vextq_f64(fn_p0, fn_p1, 1);
                float64x2_t const fs1 = vextq_f64(fn_p1, fn_c0, 1);
                float64x2_t const fsq0 = vextq_f64(sq_p0, sq_p1, 1);
                float64x2_t const fsq1 = vextq_f64(sq_p1, sq_c0, 1);
                n0 = vaddq_f64(n0, vmulq_f64(fs0, bn_p0));
                d0 = vaddq_f64(d0, vaddq_f64(fsq0, vmulq_f64(bn_p0, bn_p0)));
                n1 = vaddq_f64(n1, vmulq_f64(fs1, bn_p1));
                d1 = vaddq_f64(d1, vaddq_f64(fsq1, vmulq_f64(bn_p1, bn_p1)));

                fn_p0 = fn_c0;
                bn_p0 = bn_c0;
                fn_p1 = fn_c1;
                bn_p1 = bn_c1;
                sq_p0 = sq_c0;
                sq_p1 = sq_c1;
            }
        } else {
            for (; j + 3 < n; j += 4) {
                float64x2_t const f0 = vld1q_f64(f_inout + j);
                float64x2_t const b0 = vld1q_f64(b_inout + j);
                float64x2_t const fn_c0 = vaddq_f64(f0, vmulq_f64(vk, b0));
                float64x2_t const bn_c0 = vaddq_f64(b0, vmulq_f64(vk, f0));
                vst1q_f64(f_inout + j, fn_c0);
                vst1q_f64(b_inout + j, bn_c0);
                float64x2_t const sq_c0 = vmulq_f64(fn_c0, fn_c0);
                if constexpr (ExactSq) {
                    f_sq = add_pd2_seq_neon(f_sq, sq_c0);
                } else {
                    s0 = vaddq_f64(s0, sq_c0);
                }

                float64x2_t const f1 = vld1q_f64(f_inout + j + 2);
                float64x2_t const b1 = vld1q_f64(b_inout + j + 2);
                float64x2_t const fn_c1 = vaddq_f64(f1, vmulq_f64(vk, b1));
                float64x2_t const bn_c1 = vaddq_f64(b1, vmulq_f64(vk, f1));
                vst1q_f64(f_inout + j + 2, fn_c1);
                vst1q_f64(b_inout + j + 2, bn_c1);
                float64x2_t const sq_c1 = vmulq_f64(fn_c1, fn_c1);
                if constexpr (ExactSq) {
                    f_sq = add_pd2_seq_neon(f_sq, sq_c1);
                } else {
                    s1 = vaddq_f64(s1, sq_c1);
                }

                float64x2_t const w0 = vld1q_f64(wp_next + (j - 4));
                float64x2_t const w1 = vld1q_f64(wp_next + (j - 2));
                float64x2_t const fs0 = vextq_f64(fn_p0, fn_p1, 1);
                float64x2_t const fs1 = vextq_f64(fn_p1, fn_c0, 1);
                float64x2_t const fsq0 = vextq_f64(sq_p0, sq_p1, 1);
                float64x2_t const fsq1 = vextq_f64(sq_p1, sq_c0, 1);
                n0 = vaddq_f64(n0, vmulq_f64(vmulq_f64(w0, fs0), bn_p0));
                d0 = vaddq_f64(d0, vmulq_f64(w0, vaddq_f64(fsq0, vmulq_f64(bn_p0, bn_p0))));
                n1 = vaddq_f64(n1, vmulq_f64(vmulq_f64(w1, fs1), bn_p1));
                d1 = vaddq_f64(d1, vmulq_f64(w1, vaddq_f64(fsq1, vmulq_f64(bn_p1, bn_p1))));

                fn_p0 = fn_c0;
                bn_p0 = bn_c0;
                fn_p1 = fn_c1;
                bn_p1 = bn_c1;
                sq_p0 = sq_c0;
                sq_p1 = sq_c1;
            }
        }

        if constexpr (!ExactSq) {
            f_sq = (vgetq_lane_f64(s0, 0) + vgetq_lane_f64(s0, 1)) + (vgetq_lane_f64(s1, 0) + vgetq_lane_f64(s1, 1));
        }

        int const j_done = j;
        for (; j < n; ++j) {
            double const fi = f_inout[j], bi = b_inout[j];
            double const fn = fi + k * bi;
            f_inout[j] = fn;
            b_inout[j] = bi + k * fi;
            f_sq += fn * fn;
        }

        int dot_i = j_done - 4;
        if (j_done < n) {
            float64x2_t const fs0 = vld1q_f64(f_inout + (j_done - 3));
            float64x2_t const fs1 = vld1q_f64(f_inout + (j_done - 1));
            if (wp_next == nullptr) {
                n0 = vaddq_f64(n0, vmulq_f64(fs0, bn_p0));
                d0 = vaddq_f64(d0, vaddq_f64(vmulq_f64(fs0, fs0), vmulq_f64(bn_p0, bn_p0)));
                n1 = vaddq_f64(n1, vmulq_f64(fs1, bn_p1));
                d1 = vaddq_f64(d1, vaddq_f64(vmulq_f64(fs1, fs1), vmulq_f64(bn_p1, bn_p1)));
            } else {
                float64x2_t const w0 = vld1q_f64(wp_next + (j_done - 4));
                float64x2_t const w1 = vld1q_f64(wp_next + (j_done - 2));
                n0 = vaddq_f64(n0, vmulq_f64(vmulq_f64(w0, fs0), bn_p0));
                d0 = vaddq_f64(d0, vmulq_f64(w0, vaddq_f64(vmulq_f64(fs0, fs0), vmulq_f64(bn_p0, bn_p0))));
                n1 = vaddq_f64(n1, vmulq_f64(vmulq_f64(w1, fs1), bn_p1));
                d1 = vaddq_f64(d1, vmulq_f64(w1, vaddq_f64(vmulq_f64(fs1, fs1), vmulq_f64(bn_p1, bn_p1))));
            }
            dot_i = j_done;
        }

        double num = vaddvq_f64(n0) + vaddvq_f64(n1);
        double den = vaddvq_f64(d0) + vaddvq_f64(d1);
        int const n_dot = n - 1;
        if (wp_next == nullptr) {
            for (int i = dot_i; i < n_dot; ++i) {
                double const fi = f_inout[i + 1], bi = b_inout[i];
                num += fi * bi;
                den += fi * fi + bi * bi;
            }
        } else {
            for (int i = dot_i; i < n_dot; ++i) {
                double const wi = wp_next[i], fi = f_inout[i + 1], bi = b_inout[i];
                num += wi * fi * bi;
                den += wi * (fi * fi + bi * bi);
            }
        }
        next_num_out = num;
        next_den_out = den;
        return f_sq;
    }
#endif // TAK_ARM_NEON

    inline void autocorr_range_d_simd(const double *__restrict data, int len, double *__restrict r, int lag_lo,
                                      int lag_hi) {
#if TAK_X86_SIMD
        if (cpu_supports_avx2()) {
            autocorr_range_d_avx2(data, len, r, lag_lo, lag_hi);
            return;
        }
#elif TAK_ARM_NEON
        if (!simd_disabled()) {
            autocorr_range_d_neon(data, len, r, lag_lo, lag_hi);
            return;
        }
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
        if (cpu_supports_avx2()) {
            burg_dot_d_avx2(fp, bp, wp, n, num_out, den_out);
            return;
        }
#elif TAK_ARM_NEON
        if (!simd_disabled()) {
            burg_dot_d_neon(fp, bp, wp, n, num_out, den_out);
            return;
        }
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
        if (cpu_supports_avx2()) {
            return burg_update_d_avx2(f_out, bp, b_out, n, k);
        }
#elif TAK_ARM_NEON
        if (!simd_disabled()) {
            return burg_update_d_neon(f_out, bp, b_out, n, k);
        }
#endif
        double f_sq = 0.0;
        for (int j = 0; j < n; ++j) {
            double const fi = f_out[j];
            double const bi = bp[j];
            double const fn = fi + k * bi;
            f_out[j] = fn;
            b_out[j] = bi + k * fi;
            f_sq += fn * fn;
        }
        return f_sq;
    }

    inline double burg_update_and_dot_d_simd(double *__restrict f_out, const double *__restrict bp,
                                             double *__restrict b_out, const double *__restrict wp_next, int n,
                                             double k, double &next_num_out, double &next_den_out) {
#if TAK_X86_SIMD
        if (cpu_supports_avx2()) {
            return burg_update_and_dot_d_avx2(f_out, bp, b_out, wp_next, n, k, next_num_out, next_den_out);
        }
#elif TAK_ARM_NEON
        if (!simd_disabled()) {
            return burg_update_and_dot_d_neon(f_out, bp, b_out, wp_next, n, k, next_num_out, next_den_out);
        }
#endif
        double const f_sq = burg_update_d_simd(f_out, bp, b_out, n, k);
        if (n > 1) {
            burg_dot_d_simd(f_out + 1, b_out, wp_next, n - 1, next_num_out, next_den_out);
        } else {
            next_num_out = 0.0;
            next_den_out = 0.0;
        }
        return f_sq;
    }

    template <bool ExactSq>
    inline double burg_update_inplace_d_simd(double *__restrict f_inout, double *__restrict b_inout, int n, double k) {
#if TAK_X86_SIMD
        if (cpu_supports_avx2()) {
            return burg_update_inplace_d_avx2<ExactSq>(f_inout, b_inout, n, k);
        }
#elif TAK_ARM_NEON
        if (!simd_disabled()) {
            return burg_update_inplace_d_neon<ExactSq>(f_inout, b_inout, n, k);
        }
#endif
        if constexpr (ExactSq) {
            double f_sq = 0.0;
            for (int j = 0; j < n; ++j) {
                double const fi = f_inout[j];
                double const bi = b_inout[j];
                double const fn = fi + k * bi;
                f_inout[j] = fn;
                b_inout[j] = bi + k * fi;
                f_sq += fn * fn;
            }
            return f_sq;
        } else {
            double s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0;
            int j = 0;
            for (; j + 3 < n; j += 4) {
                double const f0 = f_inout[j], b0 = b_inout[j];
                double const f1 = f_inout[j + 1], b1 = b_inout[j + 1];
                double const f2 = f_inout[j + 2], b2 = b_inout[j + 2];
                double const f3 = f_inout[j + 3], b3 = b_inout[j + 3];
                double const fn0 = f0 + k * b0, fn1 = f1 + k * b1, fn2 = f2 + k * b2, fn3 = f3 + k * b3;
                f_inout[j] = fn0;
                b_inout[j] = b0 + k * f0;
                f_inout[j + 1] = fn1;
                b_inout[j + 1] = b1 + k * f1;
                f_inout[j + 2] = fn2;
                b_inout[j + 2] = b2 + k * f2;
                f_inout[j + 3] = fn3;
                b_inout[j + 3] = b3 + k * f3;
                s0 += fn0 * fn0;
                s1 += fn1 * fn1;
                s2 += fn2 * fn2;
                s3 += fn3 * fn3;
            }
            double f_sq = (s0 + s1) + (s2 + s3);
            for (; j < n; ++j) {
                double const fi = f_inout[j];
                double const bi = b_inout[j];
                double const fn = fi + k * bi;
                f_inout[j] = fn;
                b_inout[j] = bi + k * fi;
                f_sq += fn * fn;
            }
            return f_sq;
        }
    }

    template <bool ExactSq>
    inline double burg_update_and_dot_inplace_d_simd(double *__restrict f_inout, double *__restrict b_inout,
                                                     const double *__restrict wp_next, int n, double k,
                                                     double &next_num_out, double &next_den_out) {
#if TAK_X86_SIMD
        if (cpu_supports_avx2()) {
            return burg_update_and_dot_inplace_d_avx2<ExactSq>(f_inout, b_inout, wp_next, n, k, next_num_out,
                                                               next_den_out);
        }
#elif TAK_ARM_NEON
        if (!simd_disabled()) {
            return burg_update_and_dot_inplace_d_neon<ExactSq>(f_inout, b_inout, wp_next, n, k, next_num_out,
                                                               next_den_out);
        }
#endif
        double const f_sq = burg_update_inplace_d_simd<ExactSq>(f_inout, b_inout, n, k);
        if (n > 1) {
            burg_dot_d_simd(f_inout + 1, b_inout, wp_next, n - 1, next_num_out, next_den_out);
        } else {
            next_num_out = 0.0;
            next_den_out = 0.0;
        }
        return f_sq;
    }

    inline double burg_update_and_dot_inplace_fast_d_simd(double *__restrict f_inout, double *__restrict b_inout,
                                                          const double *__restrict wp_next, int n, double k,
                                                          double &next_num_out, double &next_den_out) {
#if TAK_X86_SIMD
        if (cpu_supports_avx2()) {
            return burg_update_and_dot_inplace_fast_d_avx2(f_inout, b_inout, wp_next, n, k, next_num_out, next_den_out);
        }
#endif
        return burg_update_and_dot_inplace_d_simd<false>(f_inout, b_inout, wp_next, n, k, next_num_out, next_den_out);
    }

    inline double burg_update_shift_and_dot_fast_d_simd(double *__restrict f_inout, double *__restrict b_inout,
                                                        const double *__restrict wp_next, int n, double k,
                                                        double &fn0_out, double &next_num_out, double &next_den_out) {
#if TAK_X86_SIMD
        if (cpu_supports_avx2()) {
            return burg_update_shift_and_dot_fast_d_avx2(f_inout, b_inout, wp_next, n, k, fn0_out, next_num_out,
                                                         next_den_out);
        }
#endif
        fn0_out = f_inout[0] + k * b_inout[0];
        double const f_sq =
            burg_update_and_dot_inplace_d_simd<false>(f_inout, b_inout, wp_next, n, k, next_num_out, next_den_out);
        if (n > 1) {
            std::memmove(f_inout, f_inout + 1, static_cast<size_t>(n - 1) * sizeof(double));
        }
        return f_sq;
    }

} // namespace takx::simd

#endif // TAKX_SIMD_PRIMITIVES_HPP
