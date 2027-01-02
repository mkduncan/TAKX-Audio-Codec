// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#ifndef TAKX_MD5_HPP
#define TAKX_MD5_HPP

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace takx {

    // Standalone RFC 1321 MD5 message-digest implementation (MIT).
    class Md5 {
      public:
        Md5() noexcept = default;

        void update(const uint8_t *data, size_t len) noexcept {
            if (len == 0u || data == nullptr || finalized_) {
                return;
            }
            total_bytes_ += static_cast<uint64_t>(len);

            size_t offset = 0u;
            if (buf_len_ > 0u) {
                size_t const need = 64u - buf_len_;
                if (len < need) {
                    std::memcpy(buf_.data() + buf_len_, data, len);
                    buf_len_ += len;
                    return;
                }
                std::memcpy(buf_.data() + buf_len_, data, need);
                transform_blocks(buf_.data(), 1u);
                buf_len_ = 0u;
                offset = need;
            }

            size_t const full_blocks = (len - offset) / 64u;
            if (full_blocks > 0u) {
                transform_blocks(data + offset, full_blocks);
                offset += full_blocks * 64u;
            }

            if (offset < len) {
                buf_len_ = len - offset;
                std::memcpy(buf_.data(), data + offset, buf_len_);
            }
        }

        void finalize() noexcept {
            if (finalized_) {
                return;
            }
            uint64_t const total_bits = total_bytes_ * 8ULL;

            buf_[buf_len_++] = 0x80u;
            if (buf_len_ > 56u) {
                std::memset(buf_.data() + buf_len_, 0, 64u - buf_len_);
                transform_blocks(buf_.data(), 1u);
                buf_len_ = 0u;
            }
            std::memset(buf_.data() + buf_len_, 0, 56u - buf_len_);

            for (size_t i = 0u; i < 8u; ++i) {
                buf_[56u + i] = static_cast<uint8_t>((total_bits >> (i * 8u)) & 0xFFu);
            }
            transform_blocks(buf_.data(), 1u);
            buf_len_ = 0u;

            for (size_t i = 0u; i < 4u; ++i) {
                digest_[i * 4u + 0u] = static_cast<uint8_t>(state_[i] & 0xFFu);
                digest_[i * 4u + 1u] = static_cast<uint8_t>((state_[i] >> 8u) & 0xFFu);
                digest_[i * 4u + 2u] = static_cast<uint8_t>((state_[i] >> 16u) & 0xFFu);
                digest_[i * 4u + 3u] = static_cast<uint8_t>((state_[i] >> 24u) & 0xFFu);
            }
            finalized_ = true;
        }

        [[nodiscard]] std::array<uint8_t, 16> digest() const noexcept { return digest_; }

        [[nodiscard]] std::string to_hex() const {
            static constexpr char kHex[] = "0123456789abcdef";
            std::string out(32u, '0');
            for (size_t i = 0u; i < 16u; ++i) {
                out[2u * i] = kHex[digest_[i] >> 4u];
                out[2u * i + 1u] = kHex[digest_[i] & 0x0Fu];
            }
            return out;
        }

      private:
        static uint32_t load_le32(const uint8_t *p) noexcept {
            if constexpr (std::endian::native == std::endian::little) {
                uint32_t v = 0u;
                std::memcpy(&v, p, sizeof(v));
                return v;
            } else {
                return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8u) |
                       (static_cast<uint32_t>(p[2]) << 16u) | (static_cast<uint32_t>(p[3]) << 24u);
            }
        }

        static inline void step_f(uint32_t &a, uint32_t b, uint32_t c, uint32_t d, uint32_t x, int s,
                                  uint32_t ac) noexcept {
            uint32_t const t = a + x + ac;
            a = std::rotl(t + (d ^ (b & (c ^ d))), s) + b;
        }

        static inline void step_g(uint32_t &a, uint32_t b, uint32_t c, uint32_t d, uint32_t x, int s,
                                  uint32_t ac) noexcept {
            uint32_t const t = a + x + ac;
            a = std::rotl((t + (c & ~d)) + (b & d), s) + b; // `b` arrives last
        }

        static inline void step_h(uint32_t &a, uint32_t b, uint32_t c, uint32_t d, uint32_t x, int s,
                                  uint32_t ac) noexcept {
            uint32_t const t = a + x + ac;
            a = std::rotl(t + (b ^ (c ^ d)), s) + b;
        }

        static inline void step_i(uint32_t &a, uint32_t b, uint32_t c, uint32_t d, uint32_t x, int s,
                                  uint32_t ac) noexcept {
            uint32_t const t = a + x + ac;
            a = std::rotl(t + (c ^ (b | ~d)), s) + b;
        }

        void transform_blocks(const uint8_t *blocks, size_t n_blocks) noexcept {
            uint32_t s0 = state_[0];
            uint32_t s1 = state_[1];
            uint32_t s2 = state_[2];
            uint32_t s3 = state_[3];

            for (size_t blk = 0u; blk < n_blocks; ++blk) {
                const uint8_t *p = blocks + blk * 64u;
                uint32_t const m0 = load_le32(p + 0u);
                uint32_t const m1 = load_le32(p + 4u);
                uint32_t const m2 = load_le32(p + 8u);
                uint32_t const m3 = load_le32(p + 12u);
                uint32_t const m4 = load_le32(p + 16u);
                uint32_t const m5 = load_le32(p + 20u);
                uint32_t const m6 = load_le32(p + 24u);
                uint32_t const m7 = load_le32(p + 28u);
                uint32_t const m8 = load_le32(p + 32u);
                uint32_t const m9 = load_le32(p + 36u);
                uint32_t const m10 = load_le32(p + 40u);
                uint32_t const m11 = load_le32(p + 44u);
                uint32_t const m12 = load_le32(p + 48u);
                uint32_t const m13 = load_le32(p + 52u);
                uint32_t const m14 = load_le32(p + 56u);
                uint32_t const m15 = load_le32(p + 60u);

                uint32_t a = s0;
                uint32_t b = s1;
                uint32_t c = s2;
                uint32_t d = s3;

                step_f(a, b, c, d, m0, 7, 0xd76aa478u);
                step_f(d, a, b, c, m1, 12, 0xe8c7b756u);
                step_f(c, d, a, b, m2, 17, 0x242070dbu);
                step_f(b, c, d, a, m3, 22, 0xc1bdceeeu);
                step_f(a, b, c, d, m4, 7, 0xf57c0fafu);
                step_f(d, a, b, c, m5, 12, 0x4787c62au);
                step_f(c, d, a, b, m6, 17, 0xa8304613u);
                step_f(b, c, d, a, m7, 22, 0xfd469501u);
                step_f(a, b, c, d, m8, 7, 0x698098d8u);
                step_f(d, a, b, c, m9, 12, 0x8b44f7afu);
                step_f(c, d, a, b, m10, 17, 0xffff5bb1u);
                step_f(b, c, d, a, m11, 22, 0x895cd7beu);
                step_f(a, b, c, d, m12, 7, 0x6b901122u);
                step_f(d, a, b, c, m13, 12, 0xfd987193u);
                step_f(c, d, a, b, m14, 17, 0xa679438eu);
                step_f(b, c, d, a, m15, 22, 0x49b40821u);

                step_g(a, b, c, d, m1, 5, 0xf61e2562u);
                step_g(d, a, b, c, m6, 9, 0xc040b340u);
                step_g(c, d, a, b, m11, 14, 0x265e5a51u);
                step_g(b, c, d, a, m0, 20, 0xe9b6c7aau);
                step_g(a, b, c, d, m5, 5, 0xd62f105du);
                step_g(d, a, b, c, m10, 9, 0x02441453u);
                step_g(c, d, a, b, m15, 14, 0xd8a1e681u);
                step_g(b, c, d, a, m4, 20, 0xe7d3fbc8u);
                step_g(a, b, c, d, m9, 5, 0x21e1cde6u);
                step_g(d, a, b, c, m14, 9, 0xc33707d6u);
                step_g(c, d, a, b, m3, 14, 0xf4d50d87u);
                step_g(b, c, d, a, m8, 20, 0x455a14edu);
                step_g(a, b, c, d, m13, 5, 0xa9e3e905u);
                step_g(d, a, b, c, m2, 9, 0xfcefa3f8u);
                step_g(c, d, a, b, m7, 14, 0x676f02d9u);
                step_g(b, c, d, a, m12, 20, 0x8d2a4c8au);

                step_h(a, b, c, d, m5, 4, 0xfffa3942u);
                step_h(d, a, b, c, m8, 11, 0x8771f681u);
                step_h(c, d, a, b, m11, 16, 0x6d9d6122u);
                step_h(b, c, d, a, m14, 23, 0xfde5380cu);
                step_h(a, b, c, d, m1, 4, 0xa4beea44u);
                step_h(d, a, b, c, m4, 11, 0x4bdecfa9u);
                step_h(c, d, a, b, m7, 16, 0xf6bb4b60u);
                step_h(b, c, d, a, m10, 23, 0xbebfbc70u);
                step_h(a, b, c, d, m13, 4, 0x289b7ec6u);
                step_h(d, a, b, c, m0, 11, 0xeaa127fau);
                step_h(c, d, a, b, m3, 16, 0xd4ef3085u);
                step_h(b, c, d, a, m6, 23, 0x04881d05u);
                step_h(a, b, c, d, m9, 4, 0xd9d4d039u);
                step_h(d, a, b, c, m12, 11, 0xe6db99e5u);
                step_h(c, d, a, b, m15, 16, 0x1fa27cf8u);
                step_h(b, c, d, a, m2, 23, 0xc4ac5665u);

                step_i(a, b, c, d, m0, 6, 0xf4292244u);
                step_i(d, a, b, c, m7, 10, 0x432aff97u);
                step_i(c, d, a, b, m14, 15, 0xab9423a7u);
                step_i(b, c, d, a, m5, 21, 0xfc93a039u);
                step_i(a, b, c, d, m12, 6, 0x655b59c3u);
                step_i(d, a, b, c, m3, 10, 0x8f0ccc92u);
                step_i(c, d, a, b, m10, 15, 0xffeff47du);
                step_i(b, c, d, a, m1, 21, 0x85845dd1u);
                step_i(a, b, c, d, m8, 6, 0x6fa87e4fu);
                step_i(d, a, b, c, m15, 10, 0xfe2ce6e0u);
                step_i(c, d, a, b, m6, 15, 0xa3014314u);
                step_i(b, c, d, a, m13, 21, 0x4e0811a1u);
                step_i(a, b, c, d, m4, 6, 0xf7537e82u);
                step_i(d, a, b, c, m11, 10, 0xbd3af235u);
                step_i(c, d, a, b, m2, 15, 0x2ad7d2bbu);
                step_i(b, c, d, a, m9, 21, 0xeb86d391u);

                s0 += a;
                s1 += b;
                s2 += c;
                s3 += d;
            }

            state_[0] = s0;
            state_[1] = s1;
            state_[2] = s2;
            state_[3] = s3;
        }

        std::array<uint32_t, 4> state_{0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
        std::array<uint8_t, 64> buf_{};
        std::array<uint8_t, 16> digest_{};
        uint64_t total_bytes_{0u};
        size_t buf_len_{0u};
        bool finalized_{false};
    };

} // namespace takx

#endif // TAKX_MD5_HPP
