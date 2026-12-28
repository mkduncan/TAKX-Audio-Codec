// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/tak_encoder_md5.cpp
#include "tak_encoder/md5.hpp"
#include <cstring>
#include <iomanip>
#include <sstream>
#include <stdexcept>

namespace takenc {
    namespace {
        inline uint32_t md5_f(uint32_t x, uint32_t y, uint32_t z) noexcept {
            return z ^ (x & (y ^ z));
        }
        inline uint32_t md5_g(uint32_t x, uint32_t y, uint32_t z) noexcept {
            return (x & z) | (y & ~z);
        }
        inline uint32_t md5_h(uint32_t x, uint32_t y, uint32_t z) noexcept {
            return x ^ (y ^ z);
        }
        inline uint32_t md5_i(uint32_t x, uint32_t y, uint32_t z) noexcept {
            return y ^ (x | ~z);
        }
        inline uint32_t rotl32(uint32_t x, uint32_t n) noexcept {
            return (x << n) | (x >> (32u - n));
        }

        // Pre-add (a + x + ac) off the serial dependency chain on b.
        inline void step_ff(uint32_t &a, uint32_t b, uint32_t c, uint32_t d, uint32_t x, uint32_t s,
                            uint32_t ac) noexcept {
            uint32_t const t = a + x + ac;
            a = rotl32(t + md5_f(b, c, d), s) + b;
        }
        inline void step_gg(uint32_t &a, uint32_t b, uint32_t c, uint32_t d, uint32_t x, uint32_t s,
                            uint32_t ac) noexcept {
            uint32_t const t = a + x + ac;
            a = rotl32(t + md5_g(b, c, d), s) + b;
        }
        inline void step_hh(uint32_t &a, uint32_t b, uint32_t c, uint32_t d, uint32_t x, uint32_t s,
                            uint32_t ac) noexcept {
            uint32_t const t = a + x + ac;
            a = rotl32(t + md5_h(b, c, d), s) + b;
        }
        inline void step_ii(uint32_t &a, uint32_t b, uint32_t c, uint32_t d, uint32_t x, uint32_t s,
                            uint32_t ac) noexcept {
            uint32_t const t = a + x + ac;
            a = rotl32(t + md5_i(b, c, d), s) + b;
        }

        inline void decode(uint32_t output[16], const uint8_t input[64]) {
#if (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__) || defined(_WIN32) ||                       \
    defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86) || defined(__aarch64__) ||         \
    defined(_M_ARM64)
            std::memcpy(output, input, 64);
#else
            for (uint32_t i = 0, j = 0; j < 64; i++, j += 4) {
                output[i] = static_cast<uint32_t>(input[j]) | (static_cast<uint32_t>(input[j + 1]) << 8) |
                            (static_cast<uint32_t>(input[j + 2]) << 16) | (static_cast<uint32_t>(input[j + 3]) << 24);
            }
#endif
        }

        void encode(uint8_t output[], const uint32_t input[], uint32_t len) {
            for (uint32_t i = 0, j = 0; j < len; i++, j += 4) {
                output[j] = static_cast<uint8_t>(input[i] & 0xffu);
                output[j + 1] = static_cast<uint8_t>((input[i] >> 8) & 0xffu);
                output[j + 2] = static_cast<uint8_t>((input[i] >> 16) & 0xffu);
                output[j + 3] = static_cast<uint8_t>((input[i] >> 24) & 0xffu);
            }
        }
    } // namespace

    MD5::MD5() {
        state[0] = 0x67452301u;
        state[1] = 0xefcdab89u;
        state[2] = 0x98badcfeu;
        state[3] = 0x10325476u;
        count[0] = count[1] = 0;
        std::memset(buffer, 0, sizeof(buffer));
        digest_.fill(0); // digest() must not read uninitialised bytes
        finalized = false;
    }

    void MD5::transform_single_blocks(uint32_t st[4], const uint8_t *blocks, size_t n_blocks) noexcept {
        uint32_t s0 = st[0], s1 = st[1], s2 = st[2], s3 = st[3];
        for (size_t k = 0u; k < n_blocks; ++k) {
            uint32_t a = s0, b = s1, c = s2, d = s3;
            uint32_t x[16];
            decode(x, blocks + k * 64u);

            step_ff(a, b, c, d, x[0], 7, 0xd76aa478u);
            step_ff(d, a, b, c, x[1], 12, 0xe8c7b756u);
            step_ff(c, d, a, b, x[2], 17, 0x242070dbu);
            step_ff(b, c, d, a, x[3], 22, 0xc1bdceeeu);
            step_ff(a, b, c, d, x[4], 7, 0xf57c0fafu);
            step_ff(d, a, b, c, x[5], 12, 0x4787c62au);
            step_ff(c, d, a, b, x[6], 17, 0xa8304613u);
            step_ff(b, c, d, a, x[7], 22, 0xfd469501u);
            step_ff(a, b, c, d, x[8], 7, 0x698098d8u);
            step_ff(d, a, b, c, x[9], 12, 0x8b44f7afu);
            step_ff(c, d, a, b, x[10], 17, 0xffff5bb1u);
            step_ff(b, c, d, a, x[11], 22, 0x895cd7beu);
            step_ff(a, b, c, d, x[12], 7, 0x6b901122u);
            step_ff(d, a, b, c, x[13], 12, 0xfd987193u);
            step_ff(c, d, a, b, x[14], 17, 0xa679438eu);
            step_ff(b, c, d, a, x[15], 22, 0x49b40821u);

            step_gg(a, b, c, d, x[1], 5, 0xf61e2562u);
            step_gg(d, a, b, c, x[6], 9, 0xc040b340u);
            step_gg(c, d, a, b, x[11], 14, 0x265e5a51u);
            step_gg(b, c, d, a, x[0], 20, 0xe9b6c7aau);
            step_gg(a, b, c, d, x[5], 5, 0xd62f105du);
            step_gg(d, a, b, c, x[10], 9, 0x02441453u);
            step_gg(c, d, a, b, x[15], 14, 0xd8a1e681u);
            step_gg(b, c, d, a, x[4], 20, 0xe7d3fbc8u);
            step_gg(a, b, c, d, x[9], 5, 0x21e1cde6u);
            step_gg(d, a, b, c, x[14], 9, 0xc33707d6u);
            step_gg(c, d, a, b, x[3], 14, 0xf4d50d87u);
            step_gg(b, c, d, a, x[8], 20, 0x455a14edu);
            step_gg(a, b, c, d, x[13], 5, 0xa9e3e905u);
            step_gg(d, a, b, c, x[2], 9, 0xfcefa3f8u);
            step_gg(c, d, a, b, x[7], 14, 0x676f02d9u);
            step_gg(b, c, d, a, x[12], 20, 0x8d2a4c8au);

            step_hh(a, b, c, d, x[5], 4, 0xfffa3942u);
            step_hh(d, a, b, c, x[8], 11, 0x8771f681u);
            step_hh(c, d, a, b, x[11], 16, 0x6d9d6122u);
            step_hh(b, c, d, a, x[14], 23, 0xfde5380cu);
            step_hh(a, b, c, d, x[1], 4, 0xa4beea44u);
            step_hh(d, a, b, c, x[4], 11, 0x4bdecfa9u);
            step_hh(c, d, a, b, x[7], 16, 0xf6bb4b60u);
            step_hh(b, c, d, a, x[10], 23, 0xbebfbc70u);
            step_hh(a, b, c, d, x[13], 4, 0x289b7ec6u);
            step_hh(d, a, b, c, x[0], 11, 0xeaa127fau);
            step_hh(c, d, a, b, x[3], 16, 0xd4ef3085u);
            step_hh(b, c, d, a, x[6], 23, 0x04881d05u);
            step_hh(a, b, c, d, x[9], 4, 0xd9d4d039u);
            step_hh(d, a, b, c, x[12], 11, 0xe6db99e5u);
            step_hh(c, d, a, b, x[15], 16, 0x1fa27cf8u);
            step_hh(b, c, d, a, x[2], 23, 0xc4ac5665u);

            step_ii(a, b, c, d, x[0], 6, 0xf4292244u);
            step_ii(d, a, b, c, x[7], 10, 0x432aff97u);
            step_ii(c, d, a, b, x[14], 15, 0xab9423a7u);
            step_ii(b, c, d, a, x[5], 21, 0xfc93a039u);
            step_ii(a, b, c, d, x[12], 6, 0x655b59c3u);
            step_ii(d, a, b, c, x[3], 10, 0x8f0ccc92u);
            step_ii(c, d, a, b, x[10], 15, 0xffeff47du);
            step_ii(b, c, d, a, x[1], 21, 0x85845dd1u);
            step_ii(a, b, c, d, x[8], 6, 0x6fa87e4fu);
            step_ii(d, a, b, c, x[15], 10, 0xfe2ce6e0u);
            step_ii(c, d, a, b, x[6], 15, 0xa3014314u);
            step_ii(b, c, d, a, x[13], 21, 0x4e0811a1u);
            step_ii(a, b, c, d, x[4], 6, 0xf7537e82u);
            step_ii(d, a, b, c, x[11], 10, 0xbd3af235u);
            step_ii(c, d, a, b, x[2], 15, 0x2ad7d2bbu);
            step_ii(b, c, d, a, x[9], 21, 0xeb86d391u);

            s0 += a;
            s1 += b;
            s2 += c;
            s3 += d;
        }
        st[0] = s0;
        st[1] = s1;
        st[2] = s2;
        st[3] = s3;
    }

    void MD5::transform_pair_blocks(uint32_t st0[4], const uint8_t *b0, uint32_t st1[4], const uint8_t *b1,
                                    size_t n_blocks) noexcept {
        uint32_t p0 = st0[0], p1 = st0[1], p2 = st0[2], p3 = st0[3];
        uint32_t q0 = st1[0], q1 = st1[1], q2 = st1[2], q3 = st1[3];
        for (size_t k = 0u; k < n_blocks; ++k) {
            uint32_t a0 = p0, b0v = p1, c0 = p2, d0 = p3;
            uint32_t a1 = q0, b1v = q1, c1 = q2, d1 = q3;
            uint32_t x0[16], x1[16];
            decode(x0, b0 + k * 64u);
            decode(x1, b1 + k * 64u);

            auto pair_ff = [&](uint32_t &u0, uint32_t v0, uint32_t w0, uint32_t z0, uint32_t &u1, uint32_t v1,
                               uint32_t w1, uint32_t z1, size_t idx, uint32_t s, uint32_t ac) noexcept {
                step_ff(u0, v0, w0, z0, x0[idx], s, ac);
                step_ff(u1, v1, w1, z1, x1[idx], s, ac);
            };
            auto pair_gg = [&](uint32_t &u0, uint32_t v0, uint32_t w0, uint32_t z0, uint32_t &u1, uint32_t v1,
                               uint32_t w1, uint32_t z1, size_t idx, uint32_t s, uint32_t ac) noexcept {
                step_gg(u0, v0, w0, z0, x0[idx], s, ac);
                step_gg(u1, v1, w1, z1, x1[idx], s, ac);
            };
            auto pair_hh = [&](uint32_t &u0, uint32_t v0, uint32_t w0, uint32_t z0, uint32_t &u1, uint32_t v1,
                               uint32_t w1, uint32_t z1, size_t idx, uint32_t s, uint32_t ac) noexcept {
                step_hh(u0, v0, w0, z0, x0[idx], s, ac);
                step_hh(u1, v1, w1, z1, x1[idx], s, ac);
            };
            auto pair_ii = [&](uint32_t &u0, uint32_t v0, uint32_t w0, uint32_t z0, uint32_t &u1, uint32_t v1,
                               uint32_t w1, uint32_t z1, size_t idx, uint32_t s, uint32_t ac) noexcept {
                step_ii(u0, v0, w0, z0, x0[idx], s, ac);
                step_ii(u1, v1, w1, z1, x1[idx], s, ac);
            };

            pair_ff(a0, b0v, c0, d0, a1, b1v, c1, d1, 0, 7, 0xd76aa478u);
            pair_ff(d0, a0, b0v, c0, d1, a1, b1v, c1, 1, 12, 0xe8c7b756u);
            pair_ff(c0, d0, a0, b0v, c1, d1, a1, b1v, 2, 17, 0x242070dbu);
            pair_ff(b0v, c0, d0, a0, b1v, c1, d1, a1, 3, 22, 0xc1bdceeeu);
            pair_ff(a0, b0v, c0, d0, a1, b1v, c1, d1, 4, 7, 0xf57c0fafu);
            pair_ff(d0, a0, b0v, c0, d1, a1, b1v, c1, 5, 12, 0x4787c62au);
            pair_ff(c0, d0, a0, b0v, c1, d1, a1, b1v, 6, 17, 0xa8304613u);
            pair_ff(b0v, c0, d0, a0, b1v, c1, d1, a1, 7, 22, 0xfd469501u);
            pair_ff(a0, b0v, c0, d0, a1, b1v, c1, d1, 8, 7, 0x698098d8u);
            pair_ff(d0, a0, b0v, c0, d1, a1, b1v, c1, 9, 12, 0x8b44f7afu);
            pair_ff(c0, d0, a0, b0v, c1, d1, a1, b1v, 10, 17, 0xffff5bb1u);
            pair_ff(b0v, c0, d0, a0, b1v, c1, d1, a1, 11, 22, 0x895cd7beu);
            pair_ff(a0, b0v, c0, d0, a1, b1v, c1, d1, 12, 7, 0x6b901122u);
            pair_ff(d0, a0, b0v, c0, d1, a1, b1v, c1, 13, 12, 0xfd987193u);
            pair_ff(c0, d0, a0, b0v, c1, d1, a1, b1v, 14, 17, 0xa679438eu);
            pair_ff(b0v, c0, d0, a0, b1v, c1, d1, a1, 15, 22, 0x49b40821u);

            pair_gg(a0, b0v, c0, d0, a1, b1v, c1, d1, 1, 5, 0xf61e2562u);
            pair_gg(d0, a0, b0v, c0, d1, a1, b1v, c1, 6, 9, 0xc040b340u);
            pair_gg(c0, d0, a0, b0v, c1, d1, a1, b1v, 11, 14, 0x265e5a51u);
            pair_gg(b0v, c0, d0, a0, b1v, c1, d1, a1, 0, 20, 0xe9b6c7aau);
            pair_gg(a0, b0v, c0, d0, a1, b1v, c1, d1, 5, 5, 0xd62f105du);
            pair_gg(d0, a0, b0v, c0, d1, a1, b1v, c1, 10, 9, 0x02441453u);
            pair_gg(c0, d0, a0, b0v, c1, d1, a1, b1v, 15, 14, 0xd8a1e681u);
            pair_gg(b0v, c0, d0, a0, b1v, c1, d1, a1, 4, 20, 0xe7d3fbc8u);
            pair_gg(a0, b0v, c0, d0, a1, b1v, c1, d1, 9, 5, 0x21e1cde6u);
            pair_gg(d0, a0, b0v, c0, d1, a1, b1v, c1, 14, 9, 0xc33707d6u);
            pair_gg(c0, d0, a0, b0v, c1, d1, a1, b1v, 3, 14, 0xf4d50d87u);
            pair_gg(b0v, c0, d0, a0, b1v, c1, d1, a1, 8, 20, 0x455a14edu);
            pair_gg(a0, b0v, c0, d0, a1, b1v, c1, d1, 13, 5, 0xa9e3e905u);
            pair_gg(d0, a0, b0v, c0, d1, a1, b1v, c1, 2, 9, 0xfcefa3f8u);
            pair_gg(c0, d0, a0, b0v, c1, d1, a1, b1v, 7, 14, 0x676f02d9u);
            pair_gg(b0v, c0, d0, a0, b1v, c1, d1, a1, 12, 20, 0x8d2a4c8au);

            pair_hh(a0, b0v, c0, d0, a1, b1v, c1, d1, 5, 4, 0xfffa3942u);
            pair_hh(d0, a0, b0v, c0, d1, a1, b1v, c1, 8, 11, 0x8771f681u);
            pair_hh(c0, d0, a0, b0v, c1, d1, a1, b1v, 11, 16, 0x6d9d6122u);
            pair_hh(b0v, c0, d0, a0, b1v, c1, d1, a1, 14, 23, 0xfde5380cu);
            pair_hh(a0, b0v, c0, d0, a1, b1v, c1, d1, 1, 4, 0xa4beea44u);
            pair_hh(d0, a0, b0v, c0, d1, a1, b1v, c1, 4, 11, 0x4bdecfa9u);
            pair_hh(c0, d0, a0, b0v, c1, d1, a1, b1v, 7, 16, 0xf6bb4b60u);
            pair_hh(b0v, c0, d0, a0, b1v, c1, d1, a1, 10, 23, 0xbebfbc70u);
            pair_hh(a0, b0v, c0, d0, a1, b1v, c1, d1, 13, 4, 0x289b7ec6u);
            pair_hh(d0, a0, b0v, c0, d1, a1, b1v, c1, 0, 11, 0xeaa127fau);
            pair_hh(c0, d0, a0, b0v, c1, d1, a1, b1v, 3, 16, 0xd4ef3085u);
            pair_hh(b0v, c0, d0, a0, b1v, c1, d1, a1, 6, 23, 0x04881d05u);
            pair_hh(a0, b0v, c0, d0, a1, b1v, c1, d1, 9, 4, 0xd9d4d039u);
            pair_hh(d0, a0, b0v, c0, d1, a1, b1v, c1, 12, 11, 0xe6db99e5u);
            pair_hh(c0, d0, a0, b0v, c1, d1, a1, b1v, 15, 16, 0x1fa27cf8u);
            pair_hh(b0v, c0, d0, a0, b1v, c1, d1, a1, 2, 23, 0xc4ac5665u);

            pair_ii(a0, b0v, c0, d0, a1, b1v, c1, d1, 0, 6, 0xf4292244u);
            pair_ii(d0, a0, b0v, c0, d1, a1, b1v, c1, 7, 10, 0x432aff97u);
            pair_ii(c0, d0, a0, b0v, c1, d1, a1, b1v, 14, 15, 0xab9423a7u);
            pair_ii(b0v, c0, d0, a0, b1v, c1, d1, a1, 5, 21, 0xfc93a039u);
            pair_ii(a0, b0v, c0, d0, a1, b1v, c1, d1, 12, 6, 0x655b59c3u);
            pair_ii(d0, a0, b0v, c0, d1, a1, b1v, c1, 3, 10, 0x8f0ccc92u);
            pair_ii(c0, d0, a0, b0v, c1, d1, a1, b1v, 10, 15, 0xffeff47du);
            pair_ii(b0v, c0, d0, a0, b1v, c1, d1, a1, 1, 21, 0x85845dd1u);
            pair_ii(a0, b0v, c0, d0, a1, b1v, c1, d1, 8, 6, 0x6fa87e4fu);
            pair_ii(d0, a0, b0v, c0, d1, a1, b1v, c1, 15, 10, 0xfe2ce6e0u);
            pair_ii(c0, d0, a0, b0v, c1, d1, a1, b1v, 6, 15, 0xa3014314u);
            pair_ii(b0v, c0, d0, a0, b1v, c1, d1, a1, 13, 21, 0x4e0811a1u);
            pair_ii(a0, b0v, c0, d0, a1, b1v, c1, d1, 4, 6, 0xf7537e82u);
            pair_ii(d0, a0, b0v, c0, d1, a1, b1v, c1, 11, 10, 0xbd3af235u);
            pair_ii(c0, d0, a0, b0v, c1, d1, a1, b1v, 2, 15, 0x2ad7d2bbu);
            pair_ii(b0v, c0, d0, a0, b1v, c1, d1, a1, 9, 21, 0xeb86d391u);

            p0 += a0;
            p1 += b0v;
            p2 += c0;
            p3 += d0;
            q0 += a1;
            q1 += b1v;
            q2 += c1;
            q3 += d1;
        }
        st0[0] = p0;
        st0[1] = p1;
        st0[2] = p2;
        st0[3] = p3;
        st1[0] = q0;
        st1[1] = q1;
        st1[2] = q2;
        st1[3] = q3;
    }

    void MD5::transform(const uint8_t block[64]) {
        transform_single_blocks(state, block, 1u);
    }

    void MD5::update(const uint8_t *input, size_t length) {
        if (finalized) {
            throw std::logic_error("MD5::update called after finalize()");
        }
        if (length == 0) return; // also avoids a memcpy from a null pointer

        uint32_t index = (count[0] >> 3) & 0x3Fu;
        // The bit count is 64-bit: a single update of 512 MiB or more used to
        // truncate the byte count before it was folded into count[].
        uint64_t const bits = static_cast<uint64_t>(length) << 3;
        uint32_t const bits_lo = static_cast<uint32_t>(bits);
        count[0] += bits_lo;
        if (count[0] < bits_lo) count[1]++;
        count[1] += static_cast<uint32_t>(bits >> 32);

        uint32_t const partLen = 64u - index;
        size_t i = 0;
        if (length >= partLen) {
            std::memcpy(&buffer[index], input, partLen);
            transform_single_blocks(state, buffer, 1u);
            size_t const rem = length - partLen;
            size_t const full_blocks = rem / 64u;
            if (full_blocks > 0u) {
                transform_single_blocks(state, &input[partLen], full_blocks);
            }
            i = partLen + full_blocks * 64u;
            index = 0;
        }
        if (length > i) {
            std::memcpy(&buffer[index], &input[i], length - i);
        }
    }

    void MD5::finalize() {
        if (finalized) return;
        static constexpr uint8_t padding[64] = {0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                                0,    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                                0,    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        uint8_t bits[8];
        encode(bits, count, 8);
        uint32_t const index = (count[0] >> 3) & 0x3fu;
        uint32_t const padLen = (index < 56u) ? (56u - index) : (120u - index);
        update(padding, padLen);
        update(bits, 8);
        encode(digest_.data(), state, 16);
        std::memset(buffer, 0, sizeof(buffer));
        std::memset(state, 0, sizeof(state));
        std::memset(count, 0, sizeof(count));
        finalized = true;
    }

    std::array<uint8_t, 16> MD5::digest() const {
        return digest_;
    }

    std::string MD5::to_string() const {
        static constexpr char kHex[] = "0123456789abcdef";
        std::string out(32u, '0');
        for (size_t i = 0u; i < 16u; ++i) {
            out[2u * i] = kHex[digest_[i] >> 4];
            out[2u * i + 1u] = kHex[digest_[i] & 0x0Fu];
        }
        return out;
    }
} // namespace takenc
