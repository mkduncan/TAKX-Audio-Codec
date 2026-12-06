// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/include/tak_decoder/bitstream.hpp
#ifndef TAK_DECODER_BITSTREAM_HPP
#define TAK_DECODER_BITSTREAM_HPP

#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>

namespace takdecomp {
    // Portable unaligned little-endian 64-bit load (zero-cost single load on
    // little-endian hosts; explicit byte swap on big-endian architectures).
    inline uint64_t load_le64(const uint8_t *p) noexcept {
        uint64_t raw = 0;
        std::memcpy(&raw, p, 8);
        if constexpr (std::endian::native == std::endian::big) {
#if defined(__GNUC__) || defined(__clang__)
            raw = __builtin_bswap64(raw);
#else
            raw = ((raw & 0x00000000000000FFULL) << 56) |
                  ((raw & 0x000000000000FF00ULL) << 40) |
                  ((raw & 0x0000000000FF0000ULL) << 24) |
                  ((raw & 0x00000000FF000000ULL) << 8)  |
                  ((raw & 0x000000FF00000000ULL) >> 8)  |
                  ((raw & 0x0000FF0000000000ULL) >> 24) |
                  ((raw & 0x00FF000000000000ULL) >> 40) |
                  ((raw & 0xFF00000000000000ULL) >> 56);
#endif
        }
        return raw;
    }

    class BitStreamReader {
    public:
        explicit BitStreamReader(const std::span<const uint8_t> data)
            : data_(data) {
        }

        uint32_t get_bits(const int n) {
            if (n <= 0) {
                return 0;
            }
            if (n > 32) {
                throw std::invalid_argument("get_bits supports up to 32 bits");
            }

            // Fast single-load 64-bit little-endian path when at least 8 bytes remain.
            if (byte_idx_ + 8 <= data_.size()) {
                uint64_t const raw = load_le64(data_.data() + byte_idx_);
                uint32_t const mask = (n == 32) ? 0xFFFFFFFFu : ((1u << n) - 1u);
                uint32_t const result = static_cast<uint32_t>(raw >> bit_idx_) & mask;
                int const next_bit = bit_idx_ + n;
                byte_idx_ += static_cast<size_t>(next_bit >> 3);
                bit_idx_ = next_bit & 7;
                return result;
            }

            if (get_bits_left() < static_cast<size_t>(n)) {
                overrun_ = true;
                uint32_t result = 0;
                for (int i = 0; i < n; ++i) {
                    result |= (static_cast<uint32_t>(get_bits1()) << i);
                }
                return result;
            }

            // Byte-level fallback for the final < 8 bytes of the buffer.
            uint32_t result = 0;
            int got = 0;
            int rem = n;
            while (rem > 0) {
                int const avail = 8 - bit_idx_;
                int const take = (rem < avail) ? rem : avail;
                uint32_t const mask = (1u << take) - 1u;
                uint32_t const chunk = (static_cast<uint32_t>(data_[byte_idx_]) >> bit_idx_) & mask;
                result |= (chunk << got);
                got += take;
                rem -= take;
                bit_idx_ += take;
                if (bit_idx_ == 8) {
                    bit_idx_ = 0;
                    byte_idx_++;
                }
            }
            return result;
        }

        uint64_t get_bits64(const int n) {
            if (n <= 0) {
                return 0;
            }
            if (n > 64) {
                throw std::invalid_argument("get_bits64 supports up to 64 bits");
            }
            if (n <= 32) {
                return get_bits(n);
            }
            uint64_t const lo = get_bits(32);
            uint64_t const hi = get_bits(n - 32);
            return lo | (hi << 32);
        }

        int32_t get_sbits(const int n) {
            if (n <= 0) {
                return 0;
            }
            if (n > 32) {
                throw std::invalid_argument("get_sbits supports up to 32 bits");
            }
            uint32_t val = get_bits(n);
            // 1 << 31 and 1 << 32 are not defined on signed int; sign-extend
            // through the unsigned value instead.
            if (n < 32 && (val & (1u << (n - 1))) != 0u) {
                val |= (~0u << n);
            }
            return static_cast<int32_t>(val);
        }

        uint8_t get_bits1() {
            if (byte_idx_ >= data_.size()) {
                overrun_ = true;
                return 0;
            }
            // TAK uses Little Endian bitstream (LSB first)
            uint8_t const bit = static_cast<uint8_t>((data_[byte_idx_] >> bit_idx_) & 1u);

            bit_idx_++;
            if (bit_idx_ == 8) {
                bit_idx_ = 0;
                byte_idx_++;
            }
            return bit;
        }

        void skip_bits(const int n) {
            if (n <= 0) {
                return;
            }
            if (get_bits_left() < static_cast<size_t>(n)) {
                overrun_ = true;
                throw std::out_of_range("Not enough bits left to skip");
            }

            size_t const total_bits = static_cast<size_t>(bit_idx_) + static_cast<size_t>(n);
            byte_idx_ += total_bits / 8;
            bit_idx_ = static_cast<int>(total_bits % 8);
        }

        void align_get_bits() {
            if (bit_idx_ != 0) {
                bit_idx_ = 0;
                byte_idx_++;
            }
        }

        [[nodiscard]] size_t get_bits_left() const {
            if (byte_idx_ >= data_.size()) {
                return 0;
            }
            return ((data_.size() - byte_idx_) * 8) - static_cast<size_t>(bit_idx_);
        }

        [[nodiscard]] bool has_overrun() const { return overrun_; }

        [[nodiscard]] std::span<const uint8_t> get_data() const { return data_; }

        [[nodiscard]] size_t get_position_bytes() const { return byte_idx_; }
        [[nodiscard]] int get_bit_idx() const { return bit_idx_; }
        [[nodiscard]] size_t get_bit_offset() const { return (byte_idx_ << 3) + static_cast<size_t>(bit_idx_); }

        void set_bit_offset(size_t bit_offset) {
            byte_idx_ = bit_offset >> 3;
            bit_idx_ = static_cast<int>(bit_offset & 7u);
        }

    private:
        std::span<const uint8_t> data_;
        size_t byte_idx_{0};
        int bit_idx_{0};
        bool overrun_{false};
    };
} // namespace takdecomp
#endif // TAK_DECODER_BITSTREAM_HPP
