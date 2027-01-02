// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/det_math.hpp"
#include "takx/simd_primitives.hpp"
#include "takx_codec_internal.hpp"
#include "takx_predictor_internal.hpp"
#include "test_harness.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

    struct ScopedScalar {
        bool const before = takx::simd::simd_disabled();
        ScopedScalar() noexcept { takx::simd::set_simd_disabled(true); }
        ~ScopedScalar() noexcept { takx::simd::set_simd_disabled(before); }
        ScopedScalar(const ScopedScalar &) = delete;
        ScopedScalar &operator=(const ScopedScalar &) = delete;
    };

    struct Noise {
        uint64_t state = 0x9E3779B97F4A7C15ULL;
        double operator()() noexcept { // -1 to 1
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            return static_cast<double>(state >> 12) / 2251799813685248.0 - 1.0;
        }
    };

    using Stereo = std::vector<std::vector<int64_t>>;

    Stereo make(int n, int bits, const std::function<void(int, double &, double &)> &fn) {
        Stereo s(2, std::vector<int64_t>(static_cast<size_t>(n)));
        double const full = std::ldexp(1.0, bits - 1);
        for (int i = 0; i < n; ++i) {
            double l = 0.0, r = 0.0;
            fn(i, l, r);
            s[0][static_cast<size_t>(i)] =
                std::clamp<int64_t>(std::llround(l * full), -std::llround(full), std::llround(full) - 1);
            s[1][static_cast<size_t>(i)] =
                std::clamp<int64_t>(std::llround(r * full), -std::llround(full), std::llround(full) - 1);
        }
        return s;
    }

    std::vector<uint8_t> pack(const Stereo &s, int bytes) {
        std::vector<uint8_t> out;
        for (size_t i = 0; i < s[0].size(); ++i) {
            for (const auto &ch : s) {
                uint64_t const v = static_cast<uint64_t>(ch[i]);
                for (int b = 0; b < bytes; ++b) out.push_back(static_cast<uint8_t>(v >> (8 * b)));
            }
        }
        return out;
    }

    // Encodes with and without vector instructions, compares, and decodes. Returns the frame, which may be empty.
    std::vector<uint8_t> check_frame(const Stereo &s, int bytes, const std::string &what) {
        int const n = static_cast<int>(s[0].size());
        std::vector<uint8_t> const pcm = pack(s, bytes);
        takx::FrameStats a{}, b{};
        std::vector<uint8_t> const frame = takx::detail::encode_fast_stereo_frame(pcm.data(), n, bytes, &a);
        std::vector<uint8_t> scalar;
        {
            ScopedScalar const off;
            scalar = takx::detail::encode_fast_stereo_frame(pcm.data(), n, bytes, &b);
        }
        if (frame != scalar) throw std::runtime_error(what + ": other bytes without vector instructions");
        if (!(a.enc_work == b.enc_work)) throw std::runtime_error(what + ": other work without vector instructions");
        if (frame.empty()) return frame;
        Stereo back;
        takx::detail::decode_int_frame(frame, 2, n, back);
        if (back != s) throw std::runtime_error(what + ": the decoded samples differ");
        return frame;
    }

    double tone(int i, double hz) {
        return takx::det::det_sin(2.0 * takx::det::kPi * std::fmod(static_cast<double>(i) * hz / 44100.0, 1.0));
    }

} // namespace

TEST_CASE("FastPreset_Roundtrip_SimdEqualsScalar") {
    Noise noise;
    for (int const bytes : {2, 3}) {
        int const bits = 8 * bytes;
        for (int const n : {1024, 1025, 1151, 4099, 8191, 8192, 12288, 65536}) {
            std::string const at = std::to_string(bits) + " bits, " + std::to_string(n) + " samples: ";
            auto music = [&](int i, double &l, double &r) {
                double const body = 0.3 * tone(i, 220.0) + 0.1 * tone(i, 1871.0);
                l = body + 0.01 * noise();
                r = 0.8 * body + 0.02 * tone(i, 557.0) + 0.01 * noise();
            };
            CHECK(!check_frame(make(n, bits, music), bytes, at + "music").empty());
            auto loud = [&](int, double &l, double &r) {
                l = noise() * 1.2;
                r = noise() * 1.2;
            };
            CHECK(!check_frame(make(n, bits, loud), bytes, at + "clipped noise").empty());
            auto square = [&](int i, double &l, double &r) {
                l = ((i / 37) & 1) != 0 ? 1.0 : -1.0;
                r = -l;
            };
            (void)check_frame(make(n, bits, square), bytes, at + "opposite squares at full scale");
            auto flips = [&](int i, double &l, double &r) {
                l = (i & 1) != 0 ? 1.0 : -1.0;
                r = (i & 1) != 0 ? -1.0 : 1.0;
            };
            (void)check_frame(make(n, bits, flips), bytes, at + "changes of sign at full scale");
            auto pure = [&](int i, double &l, double &r) {
                l = tone(i, 441.0);
                r = tone(i, 441.0);
            };
            CHECK(!check_frame(make(n, bits, pure), bytes, at + "a tone").empty());
            auto impulse = [&](int i, double &l, double &r) {
                l = i == n / 2 ? 1.0 : 0.0;
                r = i == n - 1 ? -1.0 : 0.0;
            };
            (void)check_frame(make(n, bits, impulse), bytes, at + "two impulses");
        }
    }
}

TEST_CASE("FastPreset_LeavesShortAndSilentFrames") {
    std::vector<uint8_t> const silence(size_t{4096} * 4u, 0u);
    CHECK(takx::detail::encode_fast_stereo_frame(silence.data(), 4096, 2, nullptr).empty());
    std::vector<uint8_t> const some(size_t{65537} * 4u, 1u);
    CHECK(takx::detail::encode_fast_stereo_frame(some.data(), 1023, 2, nullptr).empty());
    CHECK(takx::detail::encode_fast_stereo_frame(some.data(), 65537, 2, nullptr).empty());
    CHECK(!takx::detail::encode_fast_stereo_frame(some.data(), 65536, 2, nullptr).empty());
}

// Each rule for rare signals, with a signal that needs it.
TEST_CASE("FastPreset_RulesForRareSignals") {
    constexpr int kN = 8192;
    Noise noise;

    // Unused low bits: 16-bit audio in 24-bit samples.
    Stereo padded = make(kN, 16, [&](int i, double &l, double &r) {
        l = 0.2 * tone(i, 330.0) + 0.01 * noise();
        r = 0.1 * tone(i, 440.0) + 0.01 * noise();
    });
    std::vector<uint8_t> const plain = check_frame(padded, 2, "16 bits");
    for (auto &ch : padded)
        for (int64_t &v : ch) v *= 256;
    std::vector<uint8_t> const wide = check_frame(padded, 3, "16 bits in 24");
    CHECK(!wide.empty() && (wide[0] & 0x1Fu) == 8u);
    CHECK_EQ(wide.size(), plain.size());

    // One silent channel, and low bits that only one of them uses.
    Stereo one_side = make(kN, 16, [&](int, double &l, double &r) {
        l = 0.1 * noise();
        r = 0.0;
    });
    std::vector<uint8_t> const single = check_frame(one_side, 2, "a silent channel");
    for (int64_t &v : one_side[0]) v = v * 2 + 1;
    for (size_t i = 0; i < one_side[1].size(); ++i) one_side[1][i] = 64 * std::llround(40.0 * noise());
    std::vector<uint8_t> const coarse = check_frame(one_side, 2, "a channel without low bits");
    for (int64_t &v : one_side[1]) v += std::llround(31.0 * noise());
    std::vector<uint8_t> const fine = check_frame(one_side, 2, "a channel with low bits");
    CHECK(!single.empty() && !coarse.empty() && !fine.empty());
    CHECK(coarse.size() + static_cast<size_t>(kN) * 5u / 8u < fine.size());

    // A spectrum that falls steeply: the first difference of the samples is coded.
    std::vector<uint8_t> const steep = check_frame(make(kN, 16,
                                                        [&](int i, double &l, double &r) {
                                                            l = 0.8 * tone(i, 19.0) + 0.00003 * noise();
                                                            r = 0.7 * tone(i, 23.0) + 0.00003 * noise();
                                                        }),
                                                   2, "deep tones");
    CHECK(!steep.empty() && (steep[0] >> 5) == 1u);

    // Large coefficients that cancel each other: the sum of their amounts says nothing about the prediction.
    CHECK(!check_frame(make(kN, 24,
                            [&](int i, double &l, double &r) {
                                l = 0.3 * (tone(i, 90.0) + tone(i, 410.0) + tone(i, 950.0)) + 0.00001 * noise();
                                r = 0.3 * (tone(i, 130.0) + tone(i, 570.0) + tone(i, 1210.0)) + 0.00001 * noise();
                            }),
                       3, "low tones with 24 bits")
               .empty());

    // Almost always zero, with rare values: the residual has an unusual distribution, and the planner of the other
    // presets codes it.
    Stereo const rare = make(kN, 16, [&](int, double &l, double &r) {
        double const a = noise(), b = noise();
        l = a > 0.98 ? 0.5 * b : 0.0;
        r = a < -0.98 ? 0.5 * b : 1.0 / 32768.0;
    });
    std::vector<uint8_t> const sparse = check_frame(rare, 2, "rare values");
    takx::TakxConfig cfg;
    cfg.preset = 0;
    size_t const planned = takx::detail::encode_int_frame(rare, kN, cfg).size();
    if (sparse.empty() || sparse.size() > planned + planned / 100u) {
        throw std::runtime_error("rare values: " + std::to_string(sparse.size()) + " bytes, and " +
                                 std::to_string(planned) + " with the planner of the other presets");
    }

    // Loud clicks over quiet noise: the long predictor that fits the clicks spoils the noise. The shortest one is
    // taken, and none when neighbouring samples have nothing in common.
    constexpr std::array<double, 4> kClick{0.9, -0.7, 0.1, 0.8};
    std::vector<uint8_t> const clicks = check_frame(make(kN, 16,
                                                         [&](int i, double &l, double &r) {
                                                             size_t const a = static_cast<size_t>(i % 97);
                                                             size_t const b = static_cast<size_t>((i + 50) % 97);
                                                             l = (a < 4u ? kClick[a] : 0.0) + 0.01 * noise();
                                                             r = (b < 4u ? kClick[b] : 0.0) + 0.01 * noise();
                                                         }),
                                                    2, "clicks");
    std::vector<uint8_t> const gaps =
        check_frame(make(kN, 16,
                         [&](int i, double &l, double &r) {
                             size_t const a = static_cast<size_t>(i % 150);
                             size_t const b = static_cast<size_t>((i + 75) % 150);
                             l = (a < 8u && a % 2u == 0u ? kClick[a / 2u] : 0.0) + 0.01 * noise();
                             r = (b < 8u && b % 2u == 0u ? kClick[b / 2u] : 0.0) + 0.01 * noise();
                         }),
                    2, "clicks with gaps");
    CHECK(clicks.size() > 6u && gaps.size() > 6u);
    CHECK_EQ(static_cast<int>(clicks[6]), 1); // the order of the first predictor
    CHECK_EQ(static_cast<int>(gaps[6]), 0);

    // Every stereo mode decodes, and the one with the silent side is taken for two equal channels.
    std::vector<uint8_t> const equal = check_frame(make(kN, 16,
                                                        [&](int, double &l, double &r) {
                                                            l = 0.3 * noise();
                                                            r = l;
                                                        }),
                                                   2, "two equal channels");
    CHECK(!equal.empty() && equal[1] != 0u);
    std::vector<uint8_t> const independent = check_frame(make(kN, 16,
                                                              [&](int, double &l, double &r) {
                                                                  l = 0.3 * noise();
                                                                  r = 0.3 * noise();
                                                              }),
                                                         2, "two independent channels");
    CHECK(!independent.empty() && independent[1] == 0u);
    std::vector<uint8_t> const near_left = check_frame(make(kN, 16,
                                                            [&](int, double &l, double &r) {
                                                                l = 0.03 * noise();
                                                                r = l + 0.0005 * noise();
                                                            }),
                                                       2, "the right channel near the left one");
    CHECK(!near_left.empty() && near_left[1] != 0u);
}

// The path of the other formats uses the same fit: it must not depend on vector instructions either.
TEST_CASE("FastPreset_OtherFormats_SimdEqualsScalar") {
    Noise noise;
    takx::TakxConfig cfg;
    cfg.preset = 0;
    for (int const channels : {1, 2, 3, 6}) {
        for (int const n : {5, 31, 33, 700, 8192}) {
            Stereo s(static_cast<size_t>(channels), std::vector<int64_t>(static_cast<size_t>(n)));
            for (size_t c = 0; c < s.size(); ++c)
                for (int i = 0; i < n; ++i)
                    s[c][static_cast<size_t>(i)] = std::llround(100.0 * tone(i, 300.0) + 9.0 * noise());
            takx::FrameStats a{}, b{};
            std::vector<uint8_t> const frame = takx::detail::encode_int_frame(s, n, cfg, &a);
            std::vector<uint8_t> scalar;
            {
                ScopedScalar const off;
                scalar = takx::detail::encode_int_frame(s, n, cfg, &b);
            }
            CHECK(frame == scalar);
            Stereo back;
            takx::detail::decode_int_frame(frame, channels, n, back);
            CHECK(back == s);
        }
    }
}

TEST_CASE("FastPreset_ArithmeticCoderReciprocals") {
    // quotient = state * ceil(2^43 / f) >> 43 for every frequency, at the states where a quotient changes.
    for (uint64_t f = 1; f < 2048u; ++f) {
        uint64_t const reciprocal = ((uint64_t{1} << 43) + f - 1u) / f;
        uint64_t const end = f << 21;
        CHECK((end - 1u) <= std::numeric_limits<uint64_t>::max() / reciprocal);
        for (uint64_t k :
             {uint64_t{1}, uint64_t{2}, uint64_t{32769}, uint64_t{1048577}, uint64_t{2097151}, uint64_t{2097152}}) {
            uint64_t const state = k * f;
            CHECK_EQ(((state - 1u) * reciprocal) >> 43, k - 1u);
            if (state < end) CHECK_EQ((state * reciprocal) >> 43, k);
        }
    }
}
