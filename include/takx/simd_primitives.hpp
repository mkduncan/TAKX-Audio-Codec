// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#ifndef TAKX_SIMD_PRIMITIVES_HPP
#define TAKX_SIMD_PRIMITIVES_HPP

#include <atomic>
#include <cstdint>
#include <cstdlib>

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
        if (simd_disabled()) return false;
#if TAK_X86_SIMD
        static const bool supported = []() -> bool {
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
        }();
        return supported;
#else
        return false;
#endif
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

    inline void autocorr_range_d_simd(const double *__restrict data, int len, double *__restrict r, int lag_lo,
                                      int lag_hi) {
#if TAK_X86_SIMD
        if (cpu_supports_avx2_fma()) {
            autocorr_range_d_avx2_fma(data, len, r, lag_lo, lag_hi);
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
        if (cpu_supports_avx2_fma()) {
            burg_dot_d_avx2_fma(fp, bp, wp, n, num_out, den_out);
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
        if (cpu_supports_avx2_fma()) {
            return burg_update_d_avx2_fma(f_out, bp, b_out, n, k);
        }
#elif TAK_ARM_NEON
        if (!simd_disabled()) {
            return burg_update_d_neon(f_out, bp, b_out, n, k);
        }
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

} // namespace takx::simd

#endif // TAKX_SIMD_PRIMITIVES_HPP
