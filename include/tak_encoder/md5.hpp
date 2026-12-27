// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/include/tak_encoder/md5.hpp
#ifndef TAK_ENCODER_MD5_HPP
#define TAK_ENCODER_MD5_HPP

#include <array>
#include <cstdint>
#include <string>

namespace takenc {
    class MD5 {
      public:
        MD5();

        void update(const uint8_t *data, size_t length);

        void finalize();

        [[nodiscard]] std::string to_string() const;

        [[nodiscard]] std::array<uint8_t, 16> digest() const;

        static void transform_single_blocks(uint32_t state[4], const uint8_t *blocks, size_t n_blocks) noexcept;
        static void transform_pair_blocks(uint32_t s0[4], const uint8_t *b0, uint32_t s1[4], const uint8_t *b1,
                                          size_t n_blocks) noexcept;

      private:
        void transform(const uint8_t block[64]);

        uint32_t state[4];
        uint32_t count[2];
        uint8_t buffer[64];
        std::array<uint8_t, 16> digest_;
        bool finalized;
    };
} // namespace takenc

#endif // TAK_ENCODER_MD5_HPP
