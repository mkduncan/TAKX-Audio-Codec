// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#ifndef TAKX_MD5_HPP
#define TAKX_MD5_HPP

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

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
                transform(buf_.data());
                buf_len_ = 0u;
                offset = need;
            }

            while (len - offset >= 64u) {
                transform(data + offset);
                offset += 64u;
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
                transform(buf_.data());
                buf_len_ = 0u;
            }
            std::memset(buf_.data() + buf_len_, 0, 56u - buf_len_);

            for (size_t i = 0u; i < 8u; ++i) {
                buf_[56u + i] = static_cast<uint8_t>((total_bits >> (i * 8u)) & 0xFFu);
            }
            transform(buf_.data());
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

      private:
        static uint32_t load_le32(const uint8_t *p) noexcept {
            return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8u) |
                   (static_cast<uint32_t>(p[2]) << 16u) | (static_cast<uint32_t>(p[3]) << 24u);
        }

        void transform(const uint8_t *block) noexcept {
            static constexpr std::array<uint32_t, 64> kTable = {
                0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
                0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu, 0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
                0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
                0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
                0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu, 0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
                0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
                0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
                0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u, 0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u};
            static constexpr std::array<int, 64> kShifts = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                                                            5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                                                            4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                                                            6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};

            std::array<uint32_t, 16> m{};
            for (size_t i = 0u; i < 16u; ++i) {
                m[i] = load_le32(block + i * 4u);
            }

            uint32_t a = state_[0];
            uint32_t b = state_[1];
            uint32_t c = state_[2];
            uint32_t d = state_[3];

            for (size_t i = 0u; i < 64u; ++i) {
                uint32_t f = 0u;
                size_t g = 0u;
                if (i < 16u) {
                    f = (b & c) | ((~b) & d);
                    g = i;
                } else if (i < 32u) {
                    f = (d & b) | ((~d) & c);
                    g = (5u * i + 1u) & 15u;
                } else if (i < 48u) {
                    f = b ^ c ^ d;
                    g = (3u * i + 5u) & 15u;
                } else {
                    f = c ^ (b | (~d));
                    g = (7u * i) & 15u;
                }
                uint32_t const tmp = d;
                d = c;
                c = b;
                b = b + std::rotl(a + f + kTable[i] + m[g], kShifts[i]);
                a = tmp;
            }

            state_[0] += a;
            state_[1] += b;
            state_[2] += c;
            state_[3] += d;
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
