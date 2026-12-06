// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "test_harness.hpp"
#include "tak_decoder/bitstream.hpp"
#include "tak_decoder/tak_crc.hpp"
#include "tak_encoder/bitstream_writer.hpp"

#include <cstdint>
#include <vector>

TEST_CASE("bitstream_writer_reader_exact_widths_and_boundaries") {
    std::vector<uint8_t> buf;
    takenc::BitStreamWriter bw;
    bw.init(buf);

    // Mix of bit widths exercising 1-bit, sub-byte, unaligned multi-byte, and 32-bit writes
    struct Item {
        uint32_t val;
        int bits;
    };
    const std::vector<Item> items = {
        {1u, 1},
        {0u, 1},
        {0x5Au, 7},
        {0xFFu, 8},
        {0x123u, 9},
        {0x7FFFu, 15},
        {0xBEEFu, 16},
        {0x5A5A5Au, 23},
        {0xABCDEFu, 24},
        {0x7FFFFFFFu, 31},
        {0xDEADBEEFu, 32},
        {0x0u, 32},
        {0x3u, 2},
        {0x1u, 1},
    };

    for (const auto &it : items) {
        if (it.bits == 1) {
            bw.write_bit(it.val);
        } else {
            bw.write_bits(it.val, it.bits);
        }
    }
    bw.align_write_bits();
    bw.write_bits(0x13579BDFu, 32);
    // Tail shorter than 8 bytes to exercise the non-load_le64 slow path in BitStreamReader
    bw.write_bits(0x2Du, 6);
    bw.write_bits(0x5u, 3);
    bw.flush();

    takdecomp::BitStreamReader br(bw.get_data());
    for (const auto &it : items) {
        uint32_t const got = (it.bits == 1) ? static_cast<uint32_t>(br.get_bits1()) : br.get_bits(it.bits);
        CHECK_EQ(got, it.val);
        CHECK(!br.has_overrun());
    }
    br.align_get_bits();
    CHECK_EQ(br.get_bits(32), 0x13579BDFu);
    CHECK_EQ(br.get_bits(6), 0x2Du);
    CHECK_EQ(br.get_bits(3), 0x5u);
    CHECK(!br.has_overrun());
}

TEST_CASE("bitstream_signed_sbits_and_64bit_writes") {
    std::vector<uint8_t> buf;
    takenc::BitStreamWriter bw;
    bw.init(buf);

    const std::pair<int32_t, int> signed_cases[] = {
        {0, 2}, {-1, 2}, {-2, 2}, {1, 2},
        {-128, 8}, {127, 8}, {-1, 8},
        {-32768, 16}, {32767, 16},
        {-(1 << 23), 24}, {(1 << 23) - 1, 24},
    };
    for (auto [val, bits] : signed_cases) {
        uint32_t const mask = (bits == 32) ? 0xFFFFFFFFu : ((1u << bits) - 1u);
        bw.write_bits(static_cast<uint32_t>(val) & mask, bits);
    }
    bw.write_bits64(0x123456789Au, 40);
    bw.flush();

    takdecomp::BitStreamReader br(bw.get_data());
    for (auto [val, bits] : signed_cases) {
        CHECK_EQ(br.get_sbits(bits), val);
    }
    uint64_t const lo = br.get_bits(32);
    uint64_t const hi = br.get_bits(8);
    CHECK_EQ(lo | (hi << 32), 0x123456789AULL);
    CHECK(!br.has_overrun());
}

TEST_CASE("bitstream_reader_tail_and_overrun_detection") {
    // 3-byte buffer exercises byte-by-byte tail path (< 8 bytes remaining)
    std::vector<uint8_t> small = {0xA5u, 0x5Au, 0xC3u};
    takdecomp::BitStreamReader br(small);
    CHECK_EQ(br.get_bits_left(), size_t{24});
    CHECK_EQ(br.get_bits(0), 0u);
    CHECK_EQ(br.get_bits(8), 0xA5u);
    CHECK_EQ(br.get_bits(16), 0xC35Au);
    CHECK_EQ(br.get_bits_left(), size_t{0});
    CHECK(!br.has_overrun());

    // Reading past EOF must flag overrun
    (void)br.get_bits(1);
    CHECK(br.has_overrun());

    // Invalid >32-bit request must throw
    takdecomp::BitStreamReader br2(small);
    CHECK_THROWS(br2.get_bits(33));
    CHECK_THROWS(br2.skip_bits(25));
}

TEST_CASE("tak_crc24_determinism_and_bit_flip_sensitivity") {
    std::vector<uint8_t> msg = {'t', 'B', 'a', 'K', 0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF};
    uint32_t const c1 = takdecomp::compute_crc24(msg.data(), msg.size());
    uint32_t const c2 = takdecomp::compute_crc24(msg.data(), msg.size());
    CHECK_EQ(c1, c2);
    CHECK((c1 & 0xFF000000u) == 0u);

    // Every single bit flip in the payload must change the CRC-24
    for (size_t i = 0; i < msg.size(); ++i) {
        for (int b = 0; b < 8; ++b) {
            msg[i] ^= static_cast<uint8_t>(1u << b);
            uint32_t const cf = takdecomp::compute_crc24(msg.data(), msg.size());
            CHECK(cf != c1);
            msg[i] ^= static_cast<uint8_t>(1u << b);
        }
    }
}
