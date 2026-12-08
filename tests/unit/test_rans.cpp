// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/takx_rans.hpp"
#include "test_harness.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <random>
#include <span>
#include <vector>

namespace {

    std::vector<int64_t> make_laplacian_residuals(int len, double scale, uint32_t seed) {
        std::mt19937 rng(seed);
        std::uniform_real_distribution<double> u(1e-9, 1.0 - 1e-9);
        std::vector<int64_t> out(static_cast<size_t>(len));
        for (int i = 0; i < len; ++i) {
            double const p = u(rng) - 0.5;
            double const sgn = (p < 0.0) ? -1.0 : 1.0;
            double const mag = -scale * std::log(1.0 - 2.0 * std::abs(p));
            out[static_cast<size_t>(i)] = static_cast<int64_t>(std::llround(sgn * mag));
        }
        return out;
    }

} // namespace

TEST_CASE("rans_table_invariants_fast_ggd_and_param_ggd") {
    using namespace takx::rans;

    // Verify all 8 x 24 precomputed Mode 5 (FastRans16) frequency tables sum to 2048
    // and that every LUT slot maps back to the matching [cdf[s], cdf[s+1]) interval.
    const auto &fast_bank = get_fast_ggd_bank();
    for (int sh = 0; sh < 8; ++sh) {
        const auto &dec_slots = get_fast_ggd_dec_slots(sh);
        for (int li = 0; li < 24; ++li) {
            uint32_t sum = 0;
            for (int s = 0; s < kFastSyms; ++s) {
                uint16_t const f = kFastGgdFreqs[sh][li][s];
                CHECK(f >= 1u);
                CHECK_EQ(fast_bank[static_cast<size_t>(sh)][static_cast<size_t>(li)].freqs[static_cast<size_t>(s)], f);
                CHECK_EQ(fast_bank[static_cast<size_t>(sh)][static_cast<size_t>(li)].cdfs[static_cast<size_t>(s)],
                         static_cast<uint16_t>(sum));
                sum += f;
            }
            CHECK_EQ(sum, kFastProbScale);
            for (uint32_t slot = 0; slot < kFastProbScale; ++slot) {
                uint32_t const packed = dec_slots[static_cast<size_t>(li)][slot];
                uint32_t const sym = packed & 31u;
                uint32_t const freq = ((packed >> 5) & 2047u) + 1u;
                uint32_t const bias = packed >> 16;
                CHECK(sym < static_cast<uint32_t>(kFastSyms));
                CHECK_EQ(freq, static_cast<uint32_t>(kFastGgdFreqs[sh][li][sym]));
                CHECK_EQ(fast_bank[static_cast<size_t>(sh)][static_cast<size_t>(li)].cdfs[sym] + bias, slot);
            }
        }
    }

    // Verify all 4 x 16 Mode 4 (ParametricGgdRans) models match their frozen table sums.
    // Note: row (shape=3, scale=15) in the frozen TAK-X v2 table sums to 4076 (20 trailing
    // zero slots); all other 63 rows sum to kParamProbScale (4096). Documented in TAKX_FORMAT.md.
    const auto &param_bank = get_param_ggd_bank();
    for (int sh = 0; sh < 4; ++sh) {
        const auto &dec_slots = get_param_ggd_dec_slots(sh);
        for (int li = 0; li < 16; ++li) {
            uint32_t sum = 0;
            for (int s = 0; s < kParamSyms; ++s) {
                uint16_t const f =
                    param_bank[static_cast<size_t>(sh)][static_cast<size_t>(li)].freqs[static_cast<size_t>(s)];
                CHECK(f >= 1u);
                CHECK_EQ(param_bank[static_cast<size_t>(sh)][static_cast<size_t>(li)].cdfs[static_cast<size_t>(s)],
                         static_cast<uint16_t>(sum));
                sum += f;
            }
            uint32_t const expected_sum = (sh == 3 && li == 15) ? 4076u : kParamProbScale;
            CHECK_EQ(sum, expected_sum);
            for (uint32_t slot = 0; slot < sum; ++slot) {
                uint32_t const packed = dec_slots[static_cast<size_t>(li)][slot];
                uint32_t const sym = packed & 0xFFu;
                uint32_t const freq = ((packed >> 8) & 0xFFFu) + 1u;
                uint32_t const bias = packed >> 20;
                CHECK(sym < static_cast<uint32_t>(kParamSyms));
                CHECK_EQ(freq, static_cast<uint32_t>(
                                   param_bank[static_cast<size_t>(sh)][static_cast<size_t>(li)].freqs[sym]));
                CHECK_EQ(param_bank[static_cast<size_t>(sh)][static_cast<size_t>(li)].cdfs[sym] + bias, slot);
            }
            for (uint32_t slot = sum; slot < kParamProbScale; ++slot) {
                CHECK_EQ(dec_slots[static_cast<size_t>(li)][slot], 0u);
            }
        }
    }
}

TEST_CASE("rans_normalize_freqs_edge_cases") {
    using namespace takx::rans;

    // Single active symbol gets full scale (2048)
    std::array<uint32_t, kNumSyms> counts{};
    std::array<uint16_t, kNumSyms> freqs{};
    std::array<uint16_t, kNumSyms> cdf{};
    counts[7] = 100000u;
    normalize_freqs(counts, freqs, cdf);
    CHECK_EQ(freqs[7], static_cast<uint16_t>(kProbScale));
    CHECK_EQ(cdf[7], static_cast<uint16_t>(0u));

    // Extreme skew: one huge count plus every other symbol = 1
    counts.fill(1u);
    counts[0] = 5000000u;
    normalize_freqs(counts, freqs, cdf);
    uint32_t sum = 0;
    for (int s = 0; s < kNumSyms; ++s) {
        CHECK(freqs[static_cast<size_t>(s)] >= 1u);
        CHECK_EQ(cdf[static_cast<size_t>(s)], static_cast<uint16_t>(sum));
        sum += freqs[static_cast<size_t>(s)];
    }
    CHECK_EQ(sum, kProbScale);
}

TEST_CASE("rans_roundtrip_all_modes_and_edge_lengths") {
    using namespace takx::rans;

    // Lengths spanning sub-lane, lane-boundary, and multi-segment sizes
    const int lengths[] = {1, 2, 3, 4, 5, 15, 16, 17, 63, 64, 65, 255, 256, 1024, 4096};
    for (int len : lengths) {
        // 1. All-zero (Mode 0)
        std::vector<int64_t> zeros(static_cast<size_t>(len), 0);
        auto enc0 = encode_residuals(zeros.data(), len, 2);
        CHECK_EQ(enc0[0], static_cast<uint8_t>(ResidualMode::AllZero));
        std::vector<int64_t> dec(static_cast<size_t>(len), 123);
        decode_residuals(enc0, dec.data(), len);
        CHECK(dec == zeros);

        // 2. Constant non-zero (Mode 1)
        std::vector<int64_t> constv(static_cast<size_t>(len), -42019);
        auto enc1 = encode_residuals(constv.data(), len, 2);
        CHECK_EQ(enc1[0], static_cast<uint8_t>(ResidualMode::Constant));
        decode_residuals(enc1, dec.data(), len);
        CHECK(dec == constv);

        // 3. Synthetic Laplacian via general encoder + explicit Mode 2/3/4/5
        auto sig = make_laplacian_residuals(len, 18.5, static_cast<uint32_t>(len * 97 + 13));
        auto parent = make_laplacian_residuals(len, 22.0, static_cast<uint32_t>(len * 53 + 7));
        std::vector<uint64_t> abs_r(static_cast<size_t>(len));
        std::vector<uint64_t> us(static_cast<size_t>(len));
        for (int i = 0; i < len; ++i) {
            abs_r[static_cast<size_t>(i)] = abs_i64_u64(sig[static_cast<size_t>(i)]);
            us[static_cast<size_t>(i)] = zigzag_encode(sig[static_cast<size_t>(i)]);
        }

        // Mode 2: Golomb-Rice
        auto rice = encode_rice(sig.data(), len);
        if (!rice.empty()) {
            decode_residuals(rice, dec.data(), len);
            CHECK(dec == sig);
        }

        // Mode 3: Rans1Ctx
        auto r1 = encode_rans_1ctx(sig.data(), len);
        CHECK_EQ(r1[0], static_cast<uint8_t>(ResidualMode::Rans1Ctx));
        decode_residuals(r1, dec.data(), len);
        CHECK(dec == sig);

        // Mode 4: ParametricGgdRans (mod 0, 1, 2)
        for (uint8_t mm = 0; mm <= 2u; ++mm) {
            auto p4 = encode_param_ggd_rans(sig.data(), len, 1, 2, mm, us, (mm == 2u) ? parent.data() : nullptr);
            CHECK_EQ(p4[0], static_cast<uint8_t>(ResidualMode::ParametricGgdRans));
            decode_residuals(p4, dec.data(), len, (mm == 2u) ? parent.data() : nullptr);
            CHECK(dec == sig);
        }

        // Mode 5: FastRans16 (mod 0, 1, 2 across shapes and segment lengths)
        for (uint8_t mm = 0; mm <= 2u; ++mm) {
            int const sidx = (len >= 256) ? 2 : 0;
            auto f5 = encode_fast_rans16(sig.data(), len, sidx, (len + mm) & 7, mm, abs_r.data(),
                                         (mm == 2u) ? parent.data() : nullptr);
            CHECK_EQ(f5[0], static_cast<uint8_t>(ResidualMode::FastRans16));
            decode_residuals(f5, dec.data(), len, (mm == 2u) ? parent.data() : nullptr);
            CHECK(dec == sig);
        }
    }
}

TEST_CASE("rans_extreme_escape_magnitudes") {
    using namespace takx::rans;

    // Exercise 64-bit escape paths in Mode 3, Mode 4, and Mode 5
    std::vector<int64_t> extreme = {0,
                                    1,
                                    -1,
                                    15,
                                    -15,
                                    16,
                                    -16,
                                    255,
                                    -255,
                                    256,
                                    -256,
                                    32767,
                                    -32768,
                                    8388607,
                                    -8388608,
                                    (1LL << 28),
                                    -(1LL << 28),
                                    (1LL << 31) - 1,
                                    -(1LL << 31),
                                    (1LL << 35),
                                    -(1LL << 35),
                                    0,
                                    0,
                                    7,
                                    -9,
                                    1000000000LL,
                                    -1000000000LL,
                                    42,
                                    -42,
                                    0,
                                    1,
                                    -1};
    int const len = static_cast<int>(extreme.size());
    std::vector<uint64_t> abs_r(static_cast<size_t>(len));
    std::vector<uint64_t> us(static_cast<size_t>(len));
    for (int i = 0; i < len; ++i) {
        abs_r[static_cast<size_t>(i)] = abs_i64_u64(extreme[static_cast<size_t>(i)]);
        us[static_cast<size_t>(i)] = zigzag_encode(extreme[static_cast<size_t>(i)]);
    }

    std::vector<int64_t> dec(static_cast<size_t>(len), 0);
    for (auto enc : {
             encode_rans_1ctx(extreme.data(), len),
             encode_param_ggd_rans(extreme.data(), len, 0, 0, 0u, us, nullptr),
             encode_fast_rans16(extreme.data(), len, 0, 0, 0u, abs_r.data(), nullptr),
             encode_residuals(extreme.data(), len, 4, nullptr),
         }) {
        decode_residuals(enc, dec.data(), len);
        CHECK(dec == extreme);
    }
}

TEST_CASE("rans_malformed_and_truncated_rejection") {
    using namespace takx::rans;

    std::vector<int64_t> out(64, 0);
    // Empty input
    CHECK_THROWS(decode_residuals(std::span<const uint8_t>{}, out.data(), 64));

    // Unknown mode byte
    std::vector<uint8_t> bad_mode = {99u, 0u, 0u, 0u};
    CHECK_THROWS(decode_residuals(bad_mode, out.data(), 64));

    // Truncated Constant mode
    std::vector<uint8_t> trunc_const = {static_cast<uint8_t>(ResidualMode::Constant), 1u, 2u};
    CHECK_THROWS(decode_residuals(trunc_const, out.data(), 64));

    // Invalid Rice parameter k > 31
    std::vector<uint8_t> bad_rice = {static_cast<uint8_t>(ResidualMode::GolombRice), 40u, 0u};
    CHECK_THROWS(decode_residuals(bad_rice, out.data(), 64));

    // Cross-channel mode without parent pointer
    auto sig = make_laplacian_residuals(128, 12.0, 999);
    auto par = make_laplacian_residuals(128, 12.0, 1001);
    std::vector<uint64_t> abs_r(128);
    for (int i = 0; i < 128; ++i) abs_r[static_cast<size_t>(i)] = abs_i64_u64(sig[static_cast<size_t>(i)]);
    auto f5_cross = encode_fast_rans16(sig.data(), 128, 1, 2, 2u, abs_r.data(), par.data());
    std::vector<int64_t> out128(128, 0);
    CHECK_THROWS(decode_residuals(f5_cross, out128.data(), 128, nullptr));

    // Truncated FastRans16 at header and mid-payload
    for (size_t cut : {size_t{1}, size_t{2}, size_t{5}, size_t{16}, f5_cross.size() / 2u}) {
        if (cut < f5_cross.size()) {
            CHECK_THROWS(
                decode_residuals(std::span<const uint8_t>(f5_cross.data(), cut), out128.data(), 128, par.data()));
        }
    }
}

TEST_CASE("rans_exhaustive_edge_and_rejection_cases") {
    using namespace takx::rans;

    std::vector<int64_t> out(64, 0);

    // 1. Mode 3: single-symbol valid table round-trip & single-symbol index 64 rejection
    {
        std::vector<int64_t> single(32, 3); // zigzag(3) == 6 -> single symbol
        auto enc = encode_rans_1ctx(single.data(), 32);
        CHECK_EQ(enc[0], static_cast<uint8_t>(ResidualMode::Rans1Ctx));
        CHECK((enc[1] & 0x80u) != 0u); // single-symbol branch
        std::vector<int64_t> dec(32, 0);
        decode_residuals(enc, dec.data(), 32);
        CHECK(dec == single);

        auto bad_single = enc;
        bad_single[1] = static_cast<uint8_t>(0x80u | 64u);
        CHECK_THROWS_CONTAINS(decode_residuals(bad_single, dec.data(), 32), "single-sym");
    }

    // 2. Mode 3: symbol 63 (64-bit escape) with magnitude >= 2^40
    {
        std::vector<int64_t> huge(16, 0);
        huge[0] = (1LL << 41) + 1234567LL;
        huge[5] = -(1LL << 41) - 7654321LL;
        auto enc = encode_rans_1ctx(huge.data(), 16);
        std::vector<int64_t> dec(16, 0);
        decode_residuals(enc, dec.data(), 16);
        CHECK(dec == huge);
    }

    // 3. Mode 3: max_s == 64 rejected, freq sum == 2047 and 2049 rejected
    {
        std::vector<uint8_t> bad_max_s = {static_cast<uint8_t>(ResidualMode::Rans1Ctx), 64u, 0u, 0u};
        CHECK_THROWS_CONTAINS(decode_residuals(bad_max_s, out.data(), 16), "max_s");

        auto make_m3_sum = [](uint16_t f0) {
            std::vector<uint8_t> b = {static_cast<uint8_t>(ResidualMode::Rans1Ctx), 0u, 0x01u};
            uint16_t const v = static_cast<uint16_t>(f0 - 1u);
            if (v < 128u) {
                b.push_back(static_cast<uint8_t>(v));
            } else {
                b.push_back(static_cast<uint8_t>(0x80u | (v & 0x7Fu)));
                b.push_back(static_cast<uint8_t>(v >> 7));
            }
            b.resize(b.size() + 32u, 0u);
            return b;
        };
        CHECK_THROWS_CONTAINS(decode_residuals(make_m3_sum(2047u), out.data(), 16), "sum");
        CHECK_THROWS_CONTAINS(decode_residuals(make_m3_sum(2049u), out.data(), 16), "sum");
    }

    // 4. Mode 3: initial state == 2^23 - 1 rejected; rANS underrun; extra bitstream 1 byte short
    {
        auto sig = make_laplacian_residuals(64, 50.0, 777);
        auto enc = encode_rans_1ctx(sig.data(), 64);
        // Locate stream header after freq table by inspecting enc; easiest via single-sym payload for init state
        std::vector<int64_t> s32(32, 3);
        auto enc_s = encode_rans_1ctx(s32.data(), 32); // [mode=3][hdr=0x86][rans_bytes:3][4x u32 state]
        auto bad_st = enc_s;
        uint32_t const low_st = kRansL - 1u;
        bad_st[5] = static_cast<uint8_t>(low_st & 0xFFu);
        bad_st[6] = static_cast<uint8_t>((low_st >> 8) & 0xFFu);
        bad_st[7] = static_cast<uint8_t>((low_st >> 16) & 0xFFu);
        bad_st[8] = static_cast<uint8_t>((low_st >> 24) & 0xFFu);
        CHECK_THROWS_CONTAINS(decode_residuals(bad_st, out.data(), 32), "initial state");

        // Truncate extra bits by 1 byte on sig (which has large magnitudes requiring extra bits)
        CHECK_THROWS_CONTAINS(decode_residuals(std::span<const uint8_t>(enc.data(), enc.size() - 1u), out.data(), 64),
                              "truncated");

        // Mode 3 rANS payload underrun (set rans_bytes=0 on multi-symbol stream)
        {
            auto m3_und = enc;
            size_t pos = 1u;
            uint8_t const hdr = m3_und[pos++];
            CHECK((hdr & 0x80u) == 0u);
            int const max_s = static_cast<int>(hdr & 0x3Fu);
            int const n_bm = (max_s + 8) / 8;
            size_t n_act = 0u;
            for (int i = 0; i < n_bm; ++i) {
                uint8_t b = m3_und[pos++];
                while (b != 0u) {
                    n_act += (b & 1u);
                    b >>= 1;
                }
            }
            for (size_t i = 0; i < n_act; ++i) {
                uint8_t const lo = m3_und[pos++];
                if ((lo & 0x80u) != 0u) ++pos;
            }
            m3_und[pos + 0u] = 0u;
            m3_und[pos + 1u] = 0u;
            m3_und[pos + 2u] = 0u;
            CHECK_THROWS_CONTAINS(decode_residuals(m3_und, out.data(), 64), "underrun");
        }
    }

    // 5. Mode 4: reserved flags, mod_mode=3, par_gain=0, init state 2^23-1, trajectory < 0 & > 115, short rANS & extra
    {
        auto sig = make_laplacian_residuals(128, 30.0, 31415);
        auto par = make_laplacian_residuals(128, 30.0, 27182);
        std::vector<uint64_t> us(128);
        for (int i = 0; i < 128; ++i) us[static_cast<size_t>(i)] = zigzag_encode(sig[static_cast<size_t>(i)]);
        auto enc4 = encode_param_ggd_rans(sig.data(), 128, 0, 1, 0u, us, nullptr);
        std::vector<int64_t> out128(128, 0);

        auto m_res = enc4;
        m_res[1] |= 0x40u;
        CHECK_THROWS_CONTAINS(decode_residuals(m_res, out128.data(), 128), "reserved flags");

        auto m_mm3 = enc4;
        m_mm3[1] = static_cast<uint8_t>((m_mm3[1] & 0x0Fu) | 0x30u);
        CHECK_THROWS_CONTAINS(decode_residuals(m_mm3, out128.data(), 128), "mod_mode");

        auto enc4_c = encode_param_ggd_rans(sig.data(), 128, 0, 1, 2u, us, par.data());
        auto m_pg0 = enc4_c;
        m_pg0[2] = 0u;
        CHECK_THROWS_CONTAINS(decode_residuals(m_pg0, out128.data(), 128, par.data()), "par_gain");

        // Initial state 2^23 - 1
        uint16_t const meta4 = static_cast<uint16_t>(enc4[2] | (static_cast<uint16_t>(enc4[3]) << 8));
        size_t const st4_off = 4u + meta4 + 3u;
        auto m_st4 = enc4;
        uint32_t const bad4 = kRansL - 1u;
        m_st4[st4_off + 0u] = static_cast<uint8_t>(bad4 & 0xFFu);
        m_st4[st4_off + 1u] = static_cast<uint8_t>((bad4 >> 8) & 0xFFu);
        m_st4[st4_off + 2u] = static_cast<uint8_t>((bad4 >> 16) & 0xFFu);
        m_st4[st4_off + 3u] = static_cast<uint8_t>((bad4 >> 24) & 0xFFu);
        CHECK_THROWS_CONTAINS(decode_residuals(m_st4, out128.data(), 128), "initial state");

        // Trajectory init > 115, stepping < 0, and stepping > 115
        auto make_m4_traj = [](uint8_t init_m, int step_dir) {
            std::vector<uint8_t> b = {static_cast<uint8_t>(ResidualMode::ParametricGgdRans), 0x00u}; // seg_len=32
            FastBitWriter bw;
            bw.write_bits(init_m, 7);
            if (step_dir != 0) {
                // 01 + 1 -> delta -1; 01 + 0 -> delta +1
                bw.write_bits(0u, 1);
                bw.write_bits(1u, 1);
                bw.write_bits(step_dir < 0 ? 1u : 0u, 1);
            }
            bw.flush();
            push_u16_le(b, static_cast<uint16_t>(bw.data().size()));
            b.insert(b.end(), bw.data().begin(), bw.data().end());
            b.resize(b.size() + 32u, 0u);
            return b;
        };
        CHECK_THROWS_CONTAINS(decode_residuals(make_m4_traj(116u, 0), out128.data(), 128), "init mode");
        CHECK_THROWS_CONTAINS(decode_residuals(make_m4_traj(0u, -1), out128.data(), 128), "mode transition");
        CHECK_THROWS_CONTAINS(decode_residuals(make_m4_traj(115u, +1), out128.data(), 128), "mode transition");

        // Short extra payload (1 byte truncated)
        CHECK_THROWS_CONTAINS(decode_residuals(std::span<const uint8_t>(enc4.data(), enc4.size() - 1u), out128.data(), 128),
                              "truncated");

        // Short rANS payload (set rans_bytes=1 so underrun occurs)
        uint32_t const rb4 = static_cast<uint32_t>(enc4[4u + meta4]) | (static_cast<uint32_t>(enc4[5u + meta4]) << 8) |
                             (static_cast<uint32_t>(enc4[6u + meta4]) << 16);
        CHECK(rb4 > 1u);
        auto m_und = enc4;
        uint32_t const short_rb = 1u;
        m_und[4u + meta4] = static_cast<uint8_t>(short_rb & 0xFFu);
        m_und[5u + meta4] = static_cast<uint8_t>((short_rb >> 8) & 0xFFu);
        m_und[6u + meta4] = static_cast<uint8_t>((short_rb >> 16) & 0xFFu);
        CHECK_THROWS_CONTAINS(decode_residuals(m_und, out128.data(), 128), "underrun");
    }

    // 6. Mode 5: reserved flag bit 7, mod_mode=3, par_gain=0, init state 65535, trajectory < 0 & > 255, short rANS &
    // extra
    {
        auto sig = make_laplacian_residuals(128, 30.0, 98765);
        auto par = make_laplacian_residuals(128, 30.0, 54321);
        std::vector<uint64_t> abs_r(128);
        for (int i = 0; i < 128; ++i) abs_r[static_cast<size_t>(i)] = abs_i64_u64(sig[static_cast<size_t>(i)]);
        auto enc5 = encode_fast_rans16(sig.data(), 128, 0, 2, 0u, abs_r.data(), nullptr);
        std::vector<int64_t> out128(128, 0);

        auto m_res = enc5;
        m_res[1] |= 0x80u;
        CHECK_THROWS_CONTAINS(decode_residuals(m_res, out128.data(), 128), "reserved flags");

        auto m_mm3 = enc5;
        m_mm3[1] = static_cast<uint8_t>((m_mm3[1] & 0x1Fu) | 0x60u);
        CHECK_THROWS_CONTAINS(decode_residuals(m_mm3, out128.data(), 128), "mod_mode");

        auto enc5_c = encode_fast_rans16(sig.data(), 128, 0, 2, 2u, abs_r.data(), par.data());
        auto m_pg0 = enc5_c;
        m_pg0[2] = 0u;
        CHECK_THROWS_CONTAINS(decode_residuals(m_pg0, out128.data(), 128, par.data()), "par_gain");

        // Initial state 65535
        uint16_t const meta5 = static_cast<uint16_t>(enc5[2] | (static_cast<uint16_t>(enc5[3]) << 8));
        size_t const st5_off = 4u + meta5 + 3u;
        auto m_st5 = enc5;
        uint32_t const bad5 = kRans16L - 1u;
        m_st5[st5_off + 0u] = static_cast<uint8_t>(bad5 & 0xFFu);
        m_st5[st5_off + 1u] = static_cast<uint8_t>((bad5 >> 8) & 0xFFu);
        m_st5[st5_off + 2u] = static_cast<uint8_t>((bad5 >> 16) & 0xFFu);
        m_st5[st5_off + 3u] = static_cast<uint8_t>((bad5 >> 24) & 0xFFu);
        CHECK_THROWS_CONTAINS(decode_residuals(m_st5, out128.data(), 128), "initial state");

        // Trajectory stepping < 0 and > 255
        auto make_m5_traj = [](uint8_t init_m, bool neg) {
            std::vector<uint8_t> b = {static_cast<uint8_t>(ResidualMode::FastRans16), 0x00u}; // seg_len=16
            FastBitWriter bw;
            bw.write_bits(init_m, 8);
            bw.write_bits(0u, 1);
            bw.write_bits(1u, 1);
            bw.write_bits(neg ? 1u : 0u, 1); // delta -1 or +1
            bw.flush();
            push_u16_le(b, static_cast<uint16_t>(bw.data().size()));
            b.insert(b.end(), bw.data().begin(), bw.data().end());
            b.resize(b.size() + 32u, 0u);
            return b;
        };
        CHECK_THROWS_CONTAINS(decode_residuals(make_m5_traj(0u, true), out128.data(), 128), "mode transition");
        CHECK_THROWS_CONTAINS(decode_residuals(make_m5_traj(255u, false), out128.data(), 128), "mode transition");

        // Short extra payload
        CHECK_THROWS_CONTAINS(decode_residuals(std::span<const uint8_t>(enc5.data(), enc5.size() - 1u), out128.data(), 128),
                              "truncated");

        // Short rANS words (set rans_words = 0 to force underrun)
        auto m_und5 = enc5;
        m_und5[4u + meta5] = 0u;
        m_und5[5u + meta5] = 0u;
        m_und5[6u + meta5] = 0u;
        CHECK_THROWS_CONTAINS(decode_residuals(m_und5, out128.data(), 128), "underrun");
    }

    // 7. Verify encode_rice with huge residuals near 2^42 round-trips or safely declines (never emits undecodable q >
    // 4096)
    {
        std::vector<int64_t> big_rice(16, 0);
        big_rice[0] = (1LL << 41);
        auto enc_r = encode_rice(big_rice.data(), 16);
        if (!enc_r.empty()) {
            std::vector<int64_t> dec(16, 0);
            decode_residuals(enc_r, dec.data(), 16);
            CHECK(dec == big_rice);
        }
    }
}
