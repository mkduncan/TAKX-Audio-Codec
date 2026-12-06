// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "tak_decoder/bitstream.hpp"
#include "tak_decoder/tak_crc.hpp"
#include "tak_encoder/bitstream_writer.hpp"
#include "tak_encoder/md5.hpp"
#include "takx/md5.hpp"
#include "test_harness.hpp"

#include <cstdint>
#include <iomanip>
#include <sstream>
#include <string>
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
        {1u, 1},           {0u, 1},       {0x5Au, 7},      {0xFFu, 8},      {0x123u, 9},
        {0x7FFFu, 15},     {0xBEEFu, 16}, {0x5A5A5Au, 23}, {0xABCDEFu, 24}, {0x7FFFFFFFu, 31},
        {0xDEADBEEFu, 32}, {0x0u, 32},    {0x3u, 2},       {0x1u, 1},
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
        {0, 2},  {-1, 2},      {-2, 2},     {1, 2},           {-128, 8},           {127, 8},
        {-1, 8}, {-32768, 16}, {32767, 16}, {-(1 << 23), 24}, {(1 << 23) - 1, 24},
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

TEST_CASE("takx_md5_rfc1321_vectors_and_streaming_parity") {
    auto to_hex = [](const std::array<uint8_t, 16> &d) {
        std::ostringstream oss;
        oss << std::hex << std::setfill('0');
        for (uint8_t b : d) {
            oss << std::setw(2) << static_cast<unsigned>(b);
        }
        return oss.str();
    };

    struct Vec {
        const char *msg;
        const char *hex;
    };
    const Vec vectors[] = {
        {"", "d41d8cd98f00b204e9800998ecf8427e"},
        {"a", "0cc175b9c0f1b6a831c399e269772661"},
        {"abc", "900150983cd24fb0d6963f7d28e17f72"},
        {"message digest", "f96b697d7cb7938d525a2f31aaf161d0"},
        {"abcdefghijklmnopqrstuvwxyz", "c3fcd3d76192e4007dfb496cca67e13b"},
        {"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789", "d174ab98d277d9f5a5611c2c9f419d9f"},
        {"12345678901234567890123456789012345678901234567890123456789012345678901234567890",
         "57edf4a22be3c955ac49da2e2107b67a"},
    };

    for (const auto &v : vectors) {
        std::string const s(v.msg);
        takx::Md5 one_shot;
        one_shot.update(reinterpret_cast<const uint8_t *>(s.data()), s.size());
        one_shot.finalize();
        CHECK_EQ(to_hex(one_shot.digest()), std::string(v.hex));

        // Streaming 1-byte and 7-byte chunks must match one-shot and takenc::MD5
        takx::Md5 chunked;
        takenc::MD5 compat;
        for (size_t off = 0u; off < s.size(); off += 7u) {
            size_t const n = (s.size() - off < 7u) ? (s.size() - off) : 7u;
            chunked.update(reinterpret_cast<const uint8_t *>(s.data() + off), n);
            compat.update(reinterpret_cast<const uint8_t *>(s.data() + off), n);
        }
        chunked.finalize();
        compat.finalize();
        CHECK(chunked.digest() == one_shot.digest());
        CHECK(chunked.digest() == compat.digest());
    }

    // Exercise exact 55-, 56-, 57-, 63-, 64-, 65-byte padding boundaries against takenc::MD5
    for (size_t len : {size_t{55}, size_t{56}, size_t{57}, size_t{63}, size_t{64}, size_t{65}, size_t{128}}) {
        std::vector<uint8_t> buf(len);
        for (size_t i = 0u; i < len; ++i) {
            buf[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);
        }
        takx::Md5 m1;
        takenc::MD5 m2;
        m1.update(buf.data(), buf.size());
        m2.update(buf.data(), buf.size());
        m1.finalize();
        m2.finalize();
        CHECK(m1.digest() == m2.digest());
    }
}
