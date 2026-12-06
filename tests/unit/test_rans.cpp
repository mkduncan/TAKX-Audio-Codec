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

            // Also verify int32_t fast decoder overload matches identically
            std::vector<int32_t> dec32(static_cast<size_t>(len), 0);
            std::vector<int32_t> par32(static_cast<size_t>(len));
            for (int i = 0; i < len; ++i)
                par32[static_cast<size_t>(i)] = static_cast<int32_t>(parent[static_cast<size_t>(i)]);
            decode_residuals_i32(f5, dec32.data(), len, (mm == 2u) ? par32.data() : nullptr);
            for (int i = 0; i < len; ++i) {
                CHECK_EQ(static_cast<int64_t>(dec32[static_cast<size_t>(i)]), sig[static_cast<size_t>(i)]);
            }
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
