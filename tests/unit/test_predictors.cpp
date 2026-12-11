// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx_predictor_internal.hpp"
#include "test_harness.hpp"

#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace {

    std::vector<int64_t> make_harmonic_signal(int len, double f0, double sr, double amp) {
        constexpr double kTwoPi = 6.28318530717958647692;
        std::vector<int64_t> x(static_cast<size_t>(len));
        for (int i = 0; i < len; ++i) {
            double const t = kTwoPi * static_cast<double>(i) / sr;
            double const s =
                0.55 * std::sin(f0 * t) + 0.28 * std::sin(2.0 * f0 * t + 0.3) + 0.12 * std::sin(3.0 * f0 * t + 0.9);
            x[static_cast<size_t>(i)] = static_cast<int64_t>(std::llround(amp * s));
        }
        return x;
    }

} // namespace

TEST_CASE("crc32_ieee_standard_check_vector") {
    const uint8_t vec[9] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    CHECK_EQ(takx::detail::crc32_ieee(vec, sizeof(vec)), 0xCBF43926u);
    CHECK_EQ(takx::detail::crc32_ieee(nullptr, 0u), 0x00000000u);
}

TEST_CASE("parcor_and_direct_lpc_pack_unpack_roundtrip") {
    using namespace takx::detail;

    for (uint8_t gm = 0; gm <= 3u; ++gm) {
        for (int order : {0, 1, 4, 16, 64, 252}) {
            std::vector<int32_t> q(static_cast<size_t>(order), 0);
            for (int m = 0; m < order; ++m) {
                int32_t const lim = parcor_code_limit(m, gm);
                int32_t const val = ((m % 2 == 0) ? 1 : -1) * std::min<int32_t>(lim, (m * 7 + 3) % (lim + 1));
                q[static_cast<size_t>(m)] = val;
            }
            // Ensure last tap non-zero when order > 0 so trailing-zero trimming preserves order
            if (order > 0 && q.back() == 0) q.back() = 1;

            std::vector<uint8_t> packed;
            pack_parcor_codes(q, gm, packed);
            std::vector<int32_t> unpacked;
            size_t const end_off = unpack_parcor_codes(packed, 0u, gm, unpacked);
            CHECK_EQ(end_off, packed.size());
            CHECK(unpacked == q);
        }
    }

    // Direct Q15 LPC pack/unpack roundtrip
    std::vector<int32_t> direct_taps = {42000, -19500, 8192, -4096, 1234, -567, 89, -12, 5, -3, 2, -1};
    std::vector<uint8_t> packed_d;
    pack_direct_lpc_q15(direct_taps, packed_d);
    std::vector<int32_t> unpacked_d;
    size_t const end_d = unpack_direct_lpc_q15(packed_d, 0u, unpacked_d);
    CHECK_EQ(end_d, packed_d.size());
    CHECK(unpacked_d == direct_taps);
}

TEST_CASE("lpc_parcor_forward_and_inverse_exact_reconstruction") {
    using namespace takx::detail;

    auto sig = make_harmonic_signal(1024, 330.0, 44100.0, 28000.0);
    std::vector<int32_t> q;
    std::vector<double> e_ord;
    compute_closed_loop_burg(sig.data(), static_cast<int>(sig.size()), 32, 1u, nullptr, q, e_ord);

    for (int qbits : {13, 15}) {
        for (int dshift : {0, 2, 4}) {
            for (bool use_clamp : {false, true}) {
                ExpandedLpc lpc;
                expand_parcor_levinson(q, 1u, true, lpc, qbits);
                RangeClamp clamp;
                clamp.active = use_clamp;
                clamp.lo = -32768LL;
                clamp.hi = 32767LL;

                std::vector<int64_t> res(sig.size(), 0);
                CHECK(apply_expanded_lpc_fwd_at(sig.data(), 0, static_cast<int>(sig.size()), lpc, dshift, clamp,
                                                res.data()));

                // Inverse reconstruct via subframe decoder path
                DecodedSubframeParams p;
                p.grid_mode = 1u;
                p.dshift = dshift;
                p.lpc = lpc;
                std::vector<int64_t> rec = res;
                invert_subframe_predictor(rec.data(), 0, static_cast<int>(rec.size()), p, clamp);
                CHECK(rec == sig);
            }
        }
    }
}

TEST_CASE("ltp_pitch_and_sparse_lpc_subframe_inversion") {
    using namespace takx::detail;

    // Periodic harmonic signal with lag 100 samples + sparse echo at lag 210
    constexpr int kLen = 2048;
    std::vector<int64_t> sig(kLen, 0);
    for (int i = 0; i < kLen; ++i) {
        double const t = 6.28318530717958647692 * static_cast<double>(i) / 100.0;
        sig[static_cast<size_t>(i)] =
            static_cast<int64_t>(std::llround(12000.0 * std::sin(t) + 4000.0 * std::cos(3.0 * t)));
        if (i >= 210) sig[static_cast<size_t>(i)] += sig[static_cast<size_t>(i - 210)] / 4;
    }

    PitchParams pp;
    std::vector<int64_t> e2;
    bool const got_ltp = fit_ltp_pitch(sig, 3, pp, e2);
    CHECK(got_ltp);
    CHECK(pp.active);
    CHECK(pp.lag >= kMinPitchLag && pp.lag <= kMaxPitchLag);

    SparseParams sp;
    std::vector<int64_t> e3;
    bool const got_sp = fit_sparse_lpc(e2, 4, 6, pp, sp, e3);
    CHECK(got_sp || !e3.empty());

    // Reconstruct via DecodedSubframeParams
    DecodedSubframeParams dsp;
    dsp.has_ltp = pp.active;
    dsp.pitch_lag = pp.lag;
    for (size_t k = 0; k < 3u; ++k) dsp.pitch_taps[k] = pp.taps[k];
    dsp.has_sparse = got_sp && !sp.lags.empty();
    dsp.k_sparse = dsp.has_sparse ? static_cast<int>(sp.lags.size()) : 0;
    for (int k = 0; k < dsp.k_sparse; ++k) {
        dsp.sp_lags[static_cast<size_t>(k)] = sp.lags[static_cast<size_t>(k)];
        dsp.sp_taps[static_cast<size_t>(k)] = sp.taps[static_cast<size_t>(k)];
    }

    std::vector<int64_t> rec = dsp.has_sparse ? e3 : e2;
    RangeClamp no_clamp{};
    invert_subframe_predictor(rec.data(), 0, kLen, dsp, no_clamp);
    CHECK(rec == sig);
}

TEST_CASE("nlms_legacy_and_v21_huber_nlms_exact_invertibility") {
    using namespace takx::detail;

    constexpr int kLen = 1024;
    auto sig = make_harmonic_signal(kLen, 440.0, 44100.0, 18000.0);
    auto par = make_harmonic_signal(kLen, 440.0, 44100.0, 16000.0);
    // Add deterministic high-frequency perturbation so NLMS updates actively
    for (int i = 0; i < kLen; ++i) {
        uint32_t const u = static_cast<uint32_t>(i);
        sig[static_cast<size_t>(i)] += static_cast<int64_t>((u * 1103515245u + 12345u) & 511u) - 256;
        par[static_cast<size_t>(i)] += static_cast<int64_t>((u * 1664525u + 1013904223u) & 511u) - 256;
    }

    // Test-only forward legacy 64-tap NLMS (takx_core compiles only the decode direction, App1-D2).
    auto run_nlms_encode_test_only = [](const int64_t *in_sig, int64_t *out_sig, int len, uint8_t mode, int nlms_shift,
                                        const int64_t *parent_e) {
        std::array<int16_t, 64> w{};
        std::array<int16_t, 64> x_reg{};
        int64_t const mu = (mode == 1u) ? 640LL : ((mode == 2u) ? 1664LL : 1152LL);
        bool const use_cross = (mode == 3u && parent_e != nullptr);
        int const temp_taps = use_cross ? 48 : 64;
        auto clamp16 = [](int64_t v, int sh) -> int16_t {
            return static_cast<int16_t>(std::clamp<int64_t>(v >> sh, -16383LL, 16383LL));
        };
        std::vector<int16_t> par16;
        if (use_cross) {
            par16.resize(static_cast<size_t>(len));
            for (int i = 0; i < len; ++i) par16[static_cast<size_t>(i)] = clamp16(parent_e[i], nlms_shift);
        }
        std::vector<int16_t> hist(static_cast<size_t>(temp_taps + len), 0);
        for (int i = 0; i < len; ++i) {
            std::memcpy(x_reg.data(), hist.data() + i, static_cast<size_t>(temp_taps) * sizeof(int16_t));
            if (use_cross) {
                for (int k = 0; k < 16; ++k) {
                    x_reg[size_t{48} + static_cast<size_t>(k)] =
                        par16[static_cast<size_t>(std::clamp(i - 8 + k, 0, len - 1))];
                }
            }
            int32_t sum32 = 2048;
            for (int j = 0; j < 64; ++j) sum32 += static_cast<int32_t>(w[j]) * static_cast<int32_t>(x_reg[j]);
            int64_t const pred =
                static_cast<int64_t>(static_cast<uint64_t>(static_cast<int64_t>(sum32 >> 12)) << nlms_shift);
            int64_t const e_val = in_sig[i];
            int64_t const r_val = e_val - pred;
            out_sig[i] = r_val;
            if (r_val != 0) {
                uint64_t E = 0;
                for (int j = 0; j < 64; ++j) {
                    int32_t const xv = x_reg[j];
                    E += static_cast<uint64_t>(static_cast<uint32_t>(xv * xv));
                }
                int64_t const r_sh = std::clamp<int64_t>(r_val >> nlms_shift, -(1LL << 30), (1LL << 30));
                int16_t const g = static_cast<int16_t>(
                    std::clamp<int64_t>((r_sh * mu) / static_cast<int64_t>((E >> 8) + 256ULL), -16384LL, 16384LL));
                if (g != 0) {
                    for (int j = 0; j < 64; ++j) {
                        int16_t const dw = static_cast<int16_t>(
                            (static_cast<int32_t>(x_reg[j]) * static_cast<int32_t>(g) + 16384) >> 15);
                        w[j] = static_cast<int16_t>(
                            std::clamp<int32_t>(static_cast<int32_t>(w[j]) + static_cast<int32_t>(dw), -1900, 1900));
                    }
                }
            }
            hist[static_cast<size_t>(temp_taps) + static_cast<size_t>(i)] = clamp16(e_val, nlms_shift);
        }
    };

    // Legacy 64-tap NLMS (modes 1..3; mode 3 uses parent cross-channel taps)
    for (uint8_t mode = 1u; mode <= 3u; ++mode) {
        const int64_t *p_ptr = (mode == 3u) ? par.data() : nullptr;
        std::vector<int64_t> enc(kLen, 0);
        std::vector<int64_t> dec(kLen, 0);
        run_nlms_encode_test_only(sig.data(), enc.data(), kLen, mode, 1, p_ptr);
        run_nlms_decode(enc.data(), dec.data(), kLen, mode, 1, p_ptr);
        CHECK(dec == sig);
    }

    // v2.1 Cascaded Huber-NLMS across tap codes 0..7 (16..512 temporal + 32/64 cross-ch),
    // batch codes 0..1 (B=4/8 and B=1 for 16-tap), positive & negative shift_s, leak, Huber
    const int8_t shifts[] = {-2, 0, 3, 16};
    for (uint8_t tc = 0; tc < 8u; ++tc) {
        bool const is_cross = kHuberIsCross[tc];
        for (uint8_t bc = 0; bc <= 1u; ++bc) {
            for (int8_t sh : shifts) {
                HuberNlmsStage st;
                st.tap_code = tc;
                st.mu_code = 4u;
                st.batch_code = bc;
                st.leak = ((tc & 1u) != 0u);
                st.shift_s = sh;
                st.huber_code = (bc == 0u) ? 0u : 5u;
                st.init_reg_code = 4u;

                // Verify stage header serialization round-trip
                std::vector<uint8_t> ser;
                serialize_huber_stage(st, ser);
                CHECK_EQ(ser.size(), size_t{3});
                HuberNlmsStage parsed = parse_huber_stage(ser.data());
                CHECK_EQ(parsed.tap_code, st.tap_code);
                CHECK_EQ(parsed.mu_code, st.mu_code);
                CHECK_EQ(parsed.batch_code, st.batch_code);
                CHECK_EQ(parsed.leak, st.leak);
                CHECK_EQ(parsed.shift_s, st.shift_s);
                CHECK_EQ(parsed.huber_code, st.huber_code);
                CHECK_EQ(parsed.init_reg_code, st.init_reg_code);

                std::vector<int64_t> enc(kLen, 0);
                std::vector<int64_t> dec(kLen, 0);
                run_huber_nlms(true, sig.data(), enc.data(), kLen, st, is_cross ? par.data() : nullptr);
                run_huber_nlms(false, enc.data(), dec.data(), kLen, st, is_cross ? par.data() : nullptr);
                CHECK(dec == sig);
            }
        }
    }

    // Long-to-short 3-stage Huber-NLMS cascade (512t -> 128t -> 16t) exact invertibility.
    {
        std::array<HuberNlmsStage, 3> const lts_stages{{
            {5u, 2u, 1u, false, 1, 4u, 5u},
            {3u, 3u, 1u, false, 1, 4u, 4u},
            {0u, 4u, 0u, false, 1, 4u, 3u},
        }};
        std::vector<int64_t> cur = sig;
        std::vector<int64_t> nxt(kLen, 0);
        for (const auto &st : lts_stages) {
            run_huber_nlms(true, cur.data(), nxt.data(), kLen, st, nullptr);
            cur.swap(nxt);
        }
        for (auto it = lts_stages.rbegin(); it != lts_stages.rend(); ++it) {
            run_huber_nlms(false, cur.data(), nxt.data(), kLen, *it, nullptr);
            cur.swap(nxt);
        }
        CHECK(cur == sig);
    }
}

TEST_CASE("decorrelation_edge_fir_sub_add_invertibility") {
    using namespace takx::detail;

    auto parent = make_harmonic_signal(512, 261.63, 44100.0, 22000.0);
    auto child = make_harmonic_signal(512, 329.63, 44100.0, 19000.0);
    for (uint8_t nt : {uint8_t{0}, uint8_t{1}, uint8_t{5}, uint8_t{15}, uint8_t{31}}) {
        for (int8_t delay : {int8_t{-4}, int8_t{0}, int8_t{6}}) {
            DecorrEdge e;
            e.parent = 0;
            e.child = 1;
            e.delay = delay;
            e.n_taps = nt;
            for (uint8_t t = 0; t < nt; ++t) {
                e.taps[t] = static_cast<int16_t>(((t % 2 == 0) ? 1 : -1) * (1500 / (1 + t)));
            }
            std::vector<int64_t> work = child;
            apply_edge_sub(parent, work, e);
            apply_edge_add(parent, work, e);
            CHECK(work == child);
        }
    }
}

TEST_CASE("frame_codec_int_and_ieee_float_special_bits_exact") {
    using namespace takx;
    using namespace takx::detail;

    // 1. Integer stereo frame across presets 0..2
    std::vector<std::vector<int64_t>> planar(2);
    planar[0] = make_harmonic_signal(1024, 220.0, 44100.0, 26000.0);
    planar[1] = make_harmonic_signal(1024, 220.0, 44100.0, 24000.0);
    for (size_t i = 0; i < 1024u; ++i) planar[1][i] += static_cast<int64_t>((i & 15u) - 8);

    for (int preset : {0, 1, 2}) {
        TakxConfig cfg;
        cfg.preset = preset;
        auto payload = encode_int_frame(planar, 1024, cfg);
        std::vector<std::vector<int64_t>> dec;
        decode_int_frame(payload, 2, 1024, dec);
        CHECK(dec == planar);
    }

    // 2. Float32 bit-exact special values (-0.0, subnormals, +Inf, -Inf, custom NaN payloads, >0 dBFS)
    std::vector<std::vector<uint32_t>> f32(2, std::vector<uint32_t>(256, 0u));
    for (size_t i = 0; i < 256u; ++i) {
        float const v0 = static_cast<float>(0.8 * std::sin(0.07 * static_cast<double>(i)));
        float const v1 = static_cast<float>(1.45 * std::cos(0.07 * static_cast<double>(i)));
        f32[0][i] = std::bit_cast<uint32_t>(v0);
        f32[1][i] = std::bit_cast<uint32_t>(v1);
    }
    f32[0][0] = 0x80000000u; // -0.0f
    f32[0][1] = 0x00000001u; // smallest +subnormal
    f32[0][2] = 0x80000001u; // smallest -subnormal
    f32[0][3] = 0x7F800000u; // +Inf
    f32[0][4] = 0xFF800000u; // -Inf
    f32[0][5] = 0x7FC12345u; // custom qNaN payload
    f32[1][6] = 0x7F800007u; // custom sNaN payload

    TakxConfig fcfg;
    fcfg.preset = 1;
    auto enc32 = encode_float32_frame(f32, 256, fcfg);
    std::vector<std::vector<uint32_t>> dec32;
    decode_float32_frame(enc32, 2, 256, dec32);
    CHECK(dec32 == f32);

    // 3. Float64 bit-exact special values
    std::vector<std::vector<uint64_t>> f64(2, std::vector<uint64_t>(256, 0ULL));
    for (size_t i = 0; i < 256u; ++i) {
        f64[0][i] = std::bit_cast<uint64_t>(0.9 * std::sin(0.05 * static_cast<double>(i)));
        f64[1][i] = std::bit_cast<uint64_t>(1.7 * std::cos(0.05 * static_cast<double>(i)));
    }
    f64[0][0] = 0x8000000000000000ULL; // -0.0
    f64[0][1] = 0x0000000000000001ULL; // +subnormal
    f64[0][2] = 0x7FF0000000000000ULL; // +Inf
    f64[0][3] = 0xFFF0000000000000ULL; // -Inf
    f64[0][4] = 0x7FF8123456789ABCULL; // custom NaN payload

    auto enc64 = encode_float64_frame(f64, 256, fcfg);
    std::vector<std::vector<uint64_t>> dec64;
    decode_float64_frame(enc64, 2, 256, dec64);
    CHECK(dec64 == f64);
}
