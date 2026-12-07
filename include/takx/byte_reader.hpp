// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#ifndef TAKX_BYTE_READER_HPP
#define TAKX_BYTE_READER_HPP

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>

namespace takx {

    // Overflow-free signed magnitude check that never calls std::abs(INT64_MIN).
    // Valid for any 0 <= limit <= INT64_MAX.
    [[nodiscard]] inline constexpr bool exceeds_safety_limit(int64_t v, int64_t limit = (1LL << 42)) noexcept {
        return (v > limit) || (v < -limit);
    }

    // Portable exact 128-bit signed integer for UB-free Levinson expansion and LPC dot products.
    // Provides identical arithmetic across 64-bit GCC/Clang, 32-bit x86 (-m32), and MSVC x86/x64.
    class Int128 {
      public:
        constexpr Int128() noexcept = default;

        explicit constexpr Int128(int64_t v) noexcept
            : lo_(static_cast<uint64_t>(v)), hi_(v < 0 ? ~uint64_t{0} : uint64_t{0}) {}

        constexpr Int128(uint64_t lo, uint64_t hi) noexcept : lo_(lo), hi_(hi) {}

        [[nodiscard]] static constexpr Int128 mul(int64_t a, int64_t b) noexcept {
#if defined(__SIZEOF_INT128__)
            __extension__ using i128_t = __int128;
            __extension__ using u128_t = unsigned __int128;
            i128_t const p = static_cast<i128_t>(a) * static_cast<i128_t>(b);
            return Int128(static_cast<uint64_t>(p), static_cast<uint64_t>(static_cast<u128_t>(p) >> 64));
#else
            return mul_portable(a, b);
#endif
        }

        // Exposed explicitly so unit tests can cross-check the portable implementation against __int128.
        [[nodiscard]] static constexpr Int128 mul_portable(int64_t a, int64_t b) noexcept {
            uint64_t const ua = static_cast<uint64_t>(a);
            uint64_t const ub = static_cast<uint64_t>(b);
            uint64_t const a0 = ua & 0xFFFFFFFFULL;
            uint64_t const a1 = ua >> 32;
            uint64_t const b0 = ub & 0xFFFFFFFFULL;
            uint64_t const b1 = ub >> 32;

            uint64_t const p00 = a0 * b0;
            uint64_t const p01 = a0 * b1;
            uint64_t const p10 = a1 * b0;
            uint64_t const p11 = a1 * b1;

            uint64_t const mid = (p00 >> 32) + (p01 & 0xFFFFFFFFULL) + (p10 & 0xFFFFFFFFULL);
            uint64_t const lo = (p00 & 0xFFFFFFFFULL) | (mid << 32);
            uint64_t hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
            if (a < 0) hi -= ub;
            if (b < 0) hi -= ua;
            return Int128(lo, hi);
        }

        constexpr Int128 &operator+=(const Int128 &rhs) noexcept {
            uint64_t const nlo = lo_ + rhs.lo_;
            uint64_t const carry = (nlo < lo_) ? 1ULL : 0ULL;
            hi_ = hi_ + rhs.hi_ + carry;
            lo_ = nlo;
            return *this;
        }

        [[nodiscard]] constexpr Int128 operator+(const Int128 &rhs) const noexcept {
            Int128 r = *this;
            r += rhs;
            return r;
        }

        constexpr void add_mul(int64_t a, int64_t b) noexcept { *this += mul(a, b); }

        // Exact arithmetic right shift for 0 <= shift < 64.
        [[nodiscard]] constexpr Int128 shr(int shift) const noexcept {
            if (shift <= 0) return *this;
            uint64_t const nlo = (lo_ >> shift) | (hi_ << (64 - shift));
            int64_t const shi = static_cast<int64_t>(hi_) >> shift;
            return Int128(nlo, static_cast<uint64_t>(shi));
        }

        [[nodiscard]] constexpr bool operator==(const Int128 &rhs) const noexcept {
            return lo_ == rhs.lo_ && hi_ == rhs.hi_;
        }

        [[nodiscard]] constexpr bool operator<(const Int128 &rhs) const noexcept {
            int64_t const sh_l = static_cast<int64_t>(hi_);
            int64_t const sh_r = static_cast<int64_t>(rhs.hi_);
            return (sh_l != sh_r) ? (sh_l < sh_r) : (lo_ < rhs.lo_);
        }

        [[nodiscard]] constexpr bool operator>(const Int128 &rhs) const noexcept { return rhs < *this; }
        [[nodiscard]] constexpr bool operator<=(const Int128 &rhs) const noexcept { return !(rhs < *this); }
        [[nodiscard]] constexpr bool operator>=(const Int128 &rhs) const noexcept { return !(*this < rhs); }

        [[nodiscard]] constexpr bool fits_i64() const noexcept {
            int64_t const v = static_cast<int64_t>(lo_);
            uint64_t const expected_hi = (v < 0) ? ~uint64_t{0} : uint64_t{0};
            return hi_ == expected_hi;
        }

        [[nodiscard]] constexpr int64_t to_i64() const noexcept { return static_cast<int64_t>(lo_); }

        [[nodiscard]] constexpr bool exceeds_abs_limit(int64_t limit) const noexcept {
            return (*this > Int128(limit)) || (*this < Int128(-limit));
        }

        [[nodiscard]] constexpr int64_t clamp_to_i64(int64_t lo_lim, int64_t hi_lim) const noexcept {
            if (*this < Int128(lo_lim)) return lo_lim;
            if (*this > Int128(hi_lim)) return hi_lim;
            return static_cast<int64_t>(lo_);
        }

        [[nodiscard]] constexpr uint64_t lo() const noexcept { return lo_; }
        [[nodiscard]] constexpr uint64_t hi() const noexcept { return hi_; }

      private:
        uint64_t lo_ = 0;
        uint64_t hi_ = 0;
    };

    // Subtraction-checked binary reader over an in-memory byte span.
    // Every bounds check uses `n <= size_ - pos_` so 32-bit and 64-bit length additions cannot wrap.
    class ByteReader {
      public:
        constexpr ByteReader(const uint8_t *data, size_t size) noexcept : data_(data), size_(size) {}
        explicit constexpr ByteReader(std::span<const uint8_t> s) noexcept : data_(s.data()), size_(s.size()) {}

        [[nodiscard]] constexpr size_t pos() const noexcept { return pos_; }
        [[nodiscard]] constexpr size_t size() const noexcept { return size_; }
        [[nodiscard]] constexpr size_t remaining() const noexcept { return size_ - pos_; }
        [[nodiscard]] constexpr bool eof() const noexcept { return pos_ == size_; }
        [[nodiscard]] constexpr bool has(size_t n) const noexcept { return n <= size_ - pos_; }
        [[nodiscard]] constexpr bool has_u64(uint64_t n) const noexcept {
            return n <= static_cast<uint64_t>(size_ - pos_);
        }
        [[nodiscard]] constexpr const uint8_t *data() const noexcept { return data_; }
        [[nodiscard]] constexpr const uint8_t *cur() const noexcept { return data_ + pos_; }

        void seek(size_t new_pos, const char *err) {
            if (new_pos > size_) throw std::runtime_error(err);
            pos_ = new_pos;
        }

        void skip(size_t n, const char *err) {
            if (n > size_ - pos_) throw std::runtime_error(err);
            pos_ += n;
        }

        void skip_u64(uint64_t n, const char *err) {
            if (n > static_cast<uint64_t>(size_ - pos_)) throw std::runtime_error(err);
            pos_ += static_cast<size_t>(n);
        }

        [[nodiscard]] std::span<const uint8_t> read_span(size_t n, const char *err) {
            if (n > size_ - pos_) throw std::runtime_error(err);
            const uint8_t *p = data_ + pos_;
            pos_ += n;
            return std::span<const uint8_t>(p, n);
        }

        [[nodiscard]] std::span<const uint8_t> read_span_u64(uint64_t n, const char *err) {
            if (n > static_cast<uint64_t>(size_ - pos_)) throw std::runtime_error(err);
            size_t const ns = static_cast<size_t>(n);
            const uint8_t *p = data_ + pos_;
            pos_ += ns;
            return std::span<const uint8_t>(p, ns);
        }

        [[nodiscard]] uint8_t read_u8(const char *err) {
            if (1u > size_ - pos_) throw std::runtime_error(err);
            return data_[pos_++];
        }

        [[nodiscard]] int8_t read_i8(const char *err) { return static_cast<int8_t>(read_u8(err)); }

        [[nodiscard]] uint16_t read_u16_le(const char *err) {
            auto s = read_span(2u, err);
            return static_cast<uint16_t>(s[0]) | static_cast<uint16_t>(static_cast<uint16_t>(s[1]) << 8);
        }

        [[nodiscard]] int16_t read_i16_le(const char *err) { return static_cast<int16_t>(read_u16_le(err)); }

        [[nodiscard]] uint16_t read_u16_be(const char *err) {
            auto s = read_span(2u, err);
            return static_cast<uint16_t>(static_cast<uint16_t>(s[0]) << 8) | static_cast<uint16_t>(s[1]);
        }

        [[nodiscard]] uint32_t read_u24_le(const char *err) {
            auto s = read_span(3u, err);
            return static_cast<uint32_t>(s[0]) | (static_cast<uint32_t>(s[1]) << 8) |
                   (static_cast<uint32_t>(s[2]) << 16);
        }

        [[nodiscard]] uint32_t read_u24_be(const char *err) {
            auto s = read_span(3u, err);
            return (static_cast<uint32_t>(s[0]) << 16) | (static_cast<uint32_t>(s[1]) << 8) |
                   static_cast<uint32_t>(s[2]);
        }

        [[nodiscard]] uint32_t read_u32_le(const char *err) {
            auto s = read_span(4u, err);
            return static_cast<uint32_t>(s[0]) | (static_cast<uint32_t>(s[1]) << 8) |
                   (static_cast<uint32_t>(s[2]) << 16) | (static_cast<uint32_t>(s[3]) << 24);
        }

        [[nodiscard]] int32_t read_i32_le(const char *err) { return static_cast<int32_t>(read_u32_le(err)); }

        [[nodiscard]] uint32_t read_u32_be(const char *err) {
            auto s = read_span(4u, err);
            return (static_cast<uint32_t>(s[0]) << 24) | (static_cast<uint32_t>(s[1]) << 16) |
                   (static_cast<uint32_t>(s[2]) << 8) | static_cast<uint32_t>(s[3]);
        }

        [[nodiscard]] uint64_t read_u64_le(const char *err) {
            auto s = read_span(8u, err);
            uint64_t v = 0;
            for (int i = 0; i < 8; ++i) {
                v |= static_cast<uint64_t>(s[static_cast<size_t>(i)]) << (8 * i);
            }
            return v;
        }

        [[nodiscard]] int64_t read_i64_le(const char *err) { return static_cast<int64_t>(read_u64_le(err)); }

        [[nodiscard]] uint64_t read_u64_be(const char *err) {
            auto s = read_span(8u, err);
            uint64_t v = 0;
            for (int i = 0; i < 8; ++i) {
                v = (v << 8) | static_cast<uint64_t>(s[static_cast<size_t>(i)]);
            }
            return v;
        }

        [[nodiscard]] int64_t read_i64_be(const char *err) { return static_cast<int64_t>(read_u64_be(err)); }

        [[nodiscard]] std::string read_string(size_t n, const char *err) {
            auto s = read_span(n, err);
            return std::string(reinterpret_cast<const char *>(s.data()), s.size());
        }

        [[nodiscard]] bool match_bytes(const void *expected, size_t n) const noexcept {
            return has(n) && std::memcmp(data_ + pos_, expected, n) == 0;
        }

      private:
        const uint8_t *data_ = nullptr;
        size_t size_ = 0;
        size_t pos_ = 0;
    };

} // namespace takx

#endif // TAKX_BYTE_READER_HPP
