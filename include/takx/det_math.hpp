// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
// Deterministic, platform-independent IEEE-754 double-precision math routines.
// Zero calls into libm transcendentals, ensuring byte-identical TAK-X encoding
// across Linux glibc, macOS Darwin libSystem, and Windows UCRT.
#ifndef TAKX_DET_MATH_HPP
#define TAKX_DET_MATH_HPP

#include <bit>
#include <cstdint>
#include <limits>

namespace takx::det {

    inline constexpr double kLn2 = 0.693147180559945309417232121458176568;
    inline constexpr double kLn2Hi = 6.93147180369123816490e-01; // top 33 bits of ln(2)
    inline constexpr double kLn2Lo = 1.90821492927058770002e-10; // trailing bits of ln(2)
    inline constexpr double kLog2E = 1.442695040888963407359924681001892137;
    inline constexpr double kLog10E = 0.434294481903251827651128918916605082;
    inline constexpr double kLn10 = 2.302585092994045684017991454684364208;
    inline constexpr double kPi = 3.141592653589793238462643383279502884;
    inline constexpr double kHalfPi = 1.570796326794896619231321691639751442;
    inline constexpr double kHalfPiHi = 1.57079632673412561417e+00; // top 33 bits of pi/2
    inline constexpr double kHalfPiLo = 6.07710050650619224932e-11; // trailing bits of pi/2
    inline constexpr double kInvHalfPi = 0.636619772367581343075535053490057448;
    inline constexpr double kPiOver6 = 0.523598775598298873077107230546583814;
    inline constexpr double kSqrt2 = 1.414213562373095048801688724209698079;
    inline constexpr double kSqrt3 = 1.732050807568877293527446341505872367;
    inline constexpr double kTwoMinusSqrt3 = 0.267949192431122706472553658494127633;

    inline constexpr double pow2_double(int exp) noexcept {
        if (exp > 1023) return std::numeric_limits<double>::infinity();
        if (exp >= -1022) {
            uint64_t const bits = static_cast<uint64_t>(exp + 1023) << 52u;
            return std::bit_cast<double>(bits);
        }
        if (exp < -1074) return 0.0;
        int const shift = 52 + (exp + 1022);
        uint64_t const bits = uint64_t{1} << static_cast<unsigned>(shift);
        return std::bit_cast<double>(bits);
    }

    inline bool is_nan_double(double x) noexcept {
        uint64_t const u = std::bit_cast<uint64_t>(x) & 0x7FFFFFFFFFFFFFFFULL;
        return u > 0x7FF0000000000000ULL;
    }

    inline bool is_inf_double(double x) noexcept {
        uint64_t const u = std::bit_cast<uint64_t>(x) & 0x7FFFFFFFFFFFFFFFULL;
        return u == 0x7FF0000000000000ULL;
    }

    // Split positive finite x into m in [1.0, 2.0) and exponent e such that x = m * 2^e.
    inline void split_double_pos(double x, double &m_out, int &e_out) noexcept {
        uint64_t bits = std::bit_cast<uint64_t>(x);
        int exp = static_cast<int>((bits >> 52u) & 0x7FFULL);
        int e_adj = 0;
        if (exp == 0) {
            x *= 18014398509481984.0; // 2^54 to normalize subnormals
            bits = std::bit_cast<uint64_t>(x);
            exp = static_cast<int>((bits >> 52u) & 0x7FFULL);
            e_adj = -54;
        }
        e_out = (exp - 1023) + e_adj;
        uint64_t const mant = (bits & 0x000FFFFFFFFFFFFFULL) | 0x3FF0000000000000ULL;
        m_out = std::bit_cast<double>(mant);
    }

    // Exact floor(log2(x)) for positive finite x (using IEEE-754 representation bits).
    inline int floor_log2_pos(double x) noexcept {
        if (!(x > 0.0) || is_inf_double(x)) return 0;
        double m = 1.0;
        int e = 0;
        split_double_pos(x, m, e);
        return e;
    }

    // Exact ceil(log2(x)) for positive finite x (using IEEE-754 representation bits).
    inline int ceil_log2_pos(double x) noexcept {
        if (!(x > 0.0) || is_inf_double(x)) return 0;
        double m = 1.0;
        int e = 0;
        split_double_pos(x, m, e);
        return (m > 1.0) ? (e + 1) : e;
    }

    inline int64_t round_bounded_i64(double x) noexcept {
        return static_cast<int64_t>(x + (x >= 0.0 ? 0.5 : -0.5));
    }

    // Reduced ln(m) where m is normalized to [1, 2), shifted into [sqrt(1/2), sqrt(2)].
    inline double log_reduced_pos(double m, int &e_io) noexcept {
        if (m > kSqrt2) {
            m *= 0.5;
            e_io += 1;
        }
        double const u = (m - 1.0) / (m + 1.0);
        double const u2 = u * u;
        double p = 1.0 / 19.0;
        p = (1.0 / 17.0) + u2 * p;
        p = (1.0 / 15.0) + u2 * p;
        p = (1.0 / 13.0) + u2 * p;
        p = (1.0 / 11.0) + u2 * p;
        p = (1.0 / 9.0) + u2 * p;
        p = (1.0 / 7.0) + u2 * p;
        p = (1.0 / 5.0) + u2 * p;
        p = (1.0 / 3.0) + u2 * p;
        p = 1.0 + u2 * p;
        return 2.0 * u * p;
    }

    inline double det_log(double x) noexcept {
        if (is_nan_double(x) || x < 0.0) return std::numeric_limits<double>::quiet_NaN();
        if (x == 0.0) return -std::numeric_limits<double>::infinity();
        if (is_inf_double(x)) return std::numeric_limits<double>::infinity();
        if (x == 1.0) return 0.0;
        double m = 1.0;
        int e = 0;
        split_double_pos(x, m, e);
        if (m == 1.0) {
            double const ed = static_cast<double>(e);
            return ed * kLn2Hi + ed * kLn2Lo;
        }
        double const lr = log_reduced_pos(m, e);
        double const ed = static_cast<double>(e);
        return (ed * kLn2Hi + lr) + ed * kLn2Lo;
    }

    inline double det_log2(double x) noexcept {
        if (is_nan_double(x) || x < 0.0) return std::numeric_limits<double>::quiet_NaN();
        if (x == 0.0) return -std::numeric_limits<double>::infinity();
        if (is_inf_double(x)) return std::numeric_limits<double>::infinity();
        double m = 1.0;
        int e = 0;
        split_double_pos(x, m, e);
        if (m == 1.0) return static_cast<double>(e);
        double const lr = log_reduced_pos(m, e);
        return static_cast<double>(e) + lr * kLog2E;
    }

    inline double det_log10(double x) noexcept {
        return det_log(x) * kLog10E;
    }

    inline double exp_poly_reduced(double r) noexcept {
        double y = 1.0 / 6227020800.0; // 1/13!
        y = (1.0 / 479001600.0) + r * y;
        y = (1.0 / 39916800.0) + r * y;
        y = (1.0 / 3628800.0) + r * y;
        y = (1.0 / 362880.0) + r * y;
        y = (1.0 / 40320.0) + r * y;
        y = (1.0 / 5040.0) + r * y;
        y = (1.0 / 720.0) + r * y;
        y = (1.0 / 120.0) + r * y;
        y = (1.0 / 24.0) + r * y;
        y = (1.0 / 6.0) + r * y;
        y = 0.5 + r * y;
        y = 1.0 + r * y;
        y = 1.0 + r * y;
        return y;
    }

    inline double scale_pow2(double val, int k) noexcept {
        if (k < -1022) {
            return (val * pow2_double(-1022)) * pow2_double(k + 1022);
        }
        if (k > 1023) {
            return (val * pow2_double(512)) * pow2_double(k - 512);
        }
        return val * pow2_double(k);
    }

    inline double det_exp(double x) noexcept {
        if (is_nan_double(x)) return std::numeric_limits<double>::quiet_NaN();
        if (x <= -745.1332191019412) return 0.0;
        if (x >= 709.7827128933840) return std::numeric_limits<double>::infinity();
        int const k = static_cast<int>(round_bounded_i64(x * kLog2E));
        double const kd = static_cast<double>(k);
        double const r = (x - kd * kLn2Hi) - kd * kLn2Lo;
        return scale_pow2(exp_poly_reduced(r), k);
    }

    inline double det_exp2(double x) noexcept {
        if (is_nan_double(x)) return std::numeric_limits<double>::quiet_NaN();
        if (x <= -1075.0) return 0.0;
        if (x >= 1024.0) return std::numeric_limits<double>::infinity();
        int const k = static_cast<int>(round_bounded_i64(x));
        double const frac = x - static_cast<double>(k);
        if (frac == 0.0) return scale_pow2(1.0, k);
        double const r = frac * kLn2Hi + frac * kLn2Lo;
        return scale_pow2(exp_poly_reduced(r), k);
    }

    inline double det_pow10(double x) noexcept {
        if (is_nan_double(x)) return std::numeric_limits<double>::quiet_NaN();
        if (x <= -324.0) return 0.0;
        if (x >= 308.2547155599167) return std::numeric_limits<double>::infinity();
        return det_exp(x * kLn10);
    }

    inline double det_pow(double base, double exponent) noexcept {
        if (exponent == 0.0) return 1.0;
        if (is_nan_double(base) || is_nan_double(exponent)) return std::numeric_limits<double>::quiet_NaN();
        if (base == 1.0) return 1.0;
        if (base == 0.0) {
            return (exponent > 0.0) ? 0.0 : std::numeric_limits<double>::infinity();
        }
        if (base < 0.0) return std::numeric_limits<double>::quiet_NaN();
        return det_exp(exponent * det_log(base));
    }

    inline double sin_poly_reduced(double r) noexcept {
        double const r2 = r * r;
        double y = 1.0 / 355687428096000.0;    // +1/17!
        y = (-1.0 / 1307674368000.0) + r2 * y; // -1/15!
        y = (1.0 / 6227020800.0) + r2 * y;     // +1/13!
        y = (-1.0 / 39916800.0) + r2 * y;      // -1/11!
        y = (1.0 / 362880.0) + r2 * y;         // +1/9!
        y = (-1.0 / 5040.0) + r2 * y;          // -1/7!
        y = (1.0 / 120.0) + r2 * y;            // +1/5!
        y = (-1.0 / 6.0) + r2 * y;             // -1/3!
        y = 1.0 + r2 * y;
        return r * y;
    }

    inline double cos_poly_reduced(double r) noexcept {
        double const r2 = r * r;
        double y = -1.0 / 20922789888000.0; // -1/16! (negated by outer 1 - r2*y => +1/16!)
        y = (1.0 / 87178291200.0) + r2 * y; // -1/14!
        y = (-1.0 / 479001600.0) + r2 * y;  // +1/12!
        y = (1.0 / 3628800.0) + r2 * y;     // -1/10!
        y = (-1.0 / 40320.0) + r2 * y;      // +1/8!
        y = (1.0 / 720.0) + r2 * y;         // -1/6!
        y = (-1.0 / 24.0) + r2 * y;         // +1/4!
        y = 0.5 + r2 * y;                   // -1/2!
        return 1.0 - r2 * y;
    }

    inline void reduce_half_pi(double x, double &r_out, int &quad_out) noexcept {
        // Clamp huge magnitudes safely inside int64_t range (all TAK-X inputs are |x| <= 2*pi).
        double ax = (x < 0.0) ? -x : x;
        if (ax > 1.0e9) {
            constexpr double kTwoPi = 2.0 * kPi;
            int64_t const cycles = static_cast<int64_t>(x / kTwoPi);
            x -= static_cast<double>(cycles) * kTwoPi;
        }
        int64_t const q = round_bounded_i64(x * kInvHalfPi);
        double const qd = static_cast<double>(q);
        r_out = (x - qd * kHalfPiHi) - qd * kHalfPiLo;
        quad_out = static_cast<int>(static_cast<uint64_t>(q) & 3ULL);
    }

    inline double det_sin(double x) noexcept {
        if (is_nan_double(x) || is_inf_double(x)) return std::numeric_limits<double>::quiet_NaN();
        if (x == 0.0) return x;
        double r = 0.0;
        int quad = 0;
        reduce_half_pi(x, r, quad);
        switch (quad) {
        case 0:
            return sin_poly_reduced(r);
        case 1:
            return cos_poly_reduced(r);
        case 2:
            return -sin_poly_reduced(r);
        default:
            return -cos_poly_reduced(r);
        }
    }

    inline double det_cos(double x) noexcept {
        if (is_nan_double(x) || is_inf_double(x)) return std::numeric_limits<double>::quiet_NaN();
        double r = 0.0;
        int quad = 0;
        reduce_half_pi(x, r, quad);
        switch (quad) {
        case 0:
            return cos_poly_reduced(r);
        case 1:
            return -sin_poly_reduced(r);
        case 2:
            return -cos_poly_reduced(r);
        default:
            return sin_poly_reduced(r);
        }
    }

    inline double det_atan(double x) noexcept {
        if (is_nan_double(x)) return std::numeric_limits<double>::quiet_NaN();
        if (x == 0.0) return x;
        bool const neg = (x < 0.0);
        double a = neg ? -x : x;
        if (is_inf_double(a)) return neg ? -kHalfPi : kHalfPi;
        bool const recip = (a > 1.0);
        if (recip) a = 1.0 / a;
        bool const shifted = (a > kTwoMinusSqrt3);
        double const t = shifted ? ((kSqrt3 * a - 1.0) / (kSqrt3 + a)) : a;
        double const t2 = t * t;
        double p = -1.0 / 23.0;
        p = (1.0 / 21.0) + t2 * p;
        p = (-1.0 / 19.0) + t2 * p;
        p = (1.0 / 17.0) + t2 * p;
        p = (-1.0 / 15.0) + t2 * p;
        p = (1.0 / 13.0) + t2 * p;
        p = (-1.0 / 11.0) + t2 * p;
        p = (1.0 / 9.0) + t2 * p;
        p = (-1.0 / 7.0) + t2 * p;
        p = (1.0 / 5.0) + t2 * p;
        p = (-1.0 / 3.0) + t2 * p;
        p = 1.0 + t2 * p;
        double res = t * p;
        if (shifted) res += kPiOver6;
        if (recip) res = kHalfPi - res;
        return neg ? -res : res;
    }

} // namespace takx::det

#endif // TAKX_DET_MATH_HPP
