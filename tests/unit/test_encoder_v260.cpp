// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/det_math.hpp"
#include "takx/simd_primitives.hpp"
#include "takx/takx_codec.hpp"
#include "takx/takx_rans.hpp"
#include "takx_codec_internal.hpp"
#include "takx_predictor_internal.hpp"
#include "test_harness.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

namespace {

    std::string make_wav_blob(takx::SampleFormat fmt, uint16_t channels, uint32_t sample_rate, uint32_t channel_mask,
                              const std::vector<uint8_t> &pcm) {
        uint32_t const bps = static_cast<uint32_t>(takx::format_bits_per_sample(fmt));
        uint32_t const block_align = static_cast<uint32_t>(channels) * (bps / 8u);
        uint64_t const n_frames = (block_align > 0u) ? (pcm.size() / block_align) : 0ULL;
        takx::TakxStreamInfo info{};
        info.format = fmt;
        info.bits_per_sample = static_cast<uint8_t>(bps);
        info.sample_rate = sample_rate;
        info.channels = channels;
        info.channel_mask = channel_mask;
        info.total_samples = n_frames;
        std::vector<uint8_t> const hdr = takx::codec_detail::build_wav_header(info, n_frames, false);
        std::string out;
        out.reserve(hdr.size() + pcm.size());
        out.append(reinterpret_cast<const char *>(hdr.data()), hdr.size());
        if (!pcm.empty()) {
            out.append(reinterpret_cast<const char *>(pcm.data()), pcm.size());
        }
        return out;
    }

    std::string encode_wav_bytes(const std::string &wav, const takx::TakxConfig &cfg,
                                 takx::TakxEncodeResult *res_out = nullptr) {
        std::istringstream iss(wav);
        std::ostringstream oss;
        takx::TakxEncodeResult const res = takx::TakxCodec::encode_stream(iss, oss, cfg, wav.size());
        if (res_out != nullptr) *res_out = res;
        return oss.str();
    }

    std::string decode_takx_bytes(const std::string &takx_blob) {
        std::istringstream iss(takx_blob);
        std::ostringstream oss;
        takx::TakxDecodeOptions opts{};
        opts.verify_md5 = true;
        opts.restore_wave_meta = true;
        opts.threads = 1;
        (void)takx::TakxCodec::decode_stream(iss, &oss, opts);
        return oss.str();
    }

    takx::TakxStreamInfo inspect_takx_bytes(const std::string &takx_blob) {
        std::istringstream iss(takx_blob);
        return takx::TakxCodec::inspect_stream(iss);
    }

} // namespace

// Guards 2.6.0 Item 7 (-p2 recovery via FastRans16 cost-table planning at preset >= 2):
// wide_dp (-6..+4), full 8-shape GGD scan, mod=1/mod=2 neighbor shapes & -1-bias, and trials == 1.
TEST_CASE("encoder_v260_p2_rans_planning_recovery") {
    using namespace takx::rans;

    // 1. Direct plan_fast_rans16 wide_dp check: craft a mostly-small residual punctuated by sparse large
    // spikes so center_m (estimated from mean |r|) sits >= 5 above the true optimal mode of each segment,
    // which only wide_dp (-6..+4) can reach (standard -4..+4 stops short).
    {
        constexpr int kLen = 4096;
        std::vector<int64_t> res(kLen, 0);
        std::vector<uint64_t> abs_r(kLen, 0);
        uint32_t rng = 0x260F0001u;
        uint64_t nz_cnt = 0;
        for (int i = 0; i < kLen; ++i) {
            rng = rng * 1664525u + 1013904223u;
            int64_t v = 0;
            if ((i & 63) == 17) {
                v = ((rng & 1u) != 0u) ? 40000LL : -40000LL;
            } else {
                v = static_cast<int64_t>((rng >> 29) & 3u) * (((rng & 2u) != 0u) ? 1LL : -1LL);
            }
            res[static_cast<size_t>(i)] = v;
            uint64_t const av = static_cast<uint64_t>(v < 0 ? -v : v);
            abs_r[static_cast<size_t>(i)] = av;
            if (av != 0ULL) ++nz_cnt;
        }
        FastRans16Plan const narrow =
            plan_fast_rans16(res.data(), kLen, 2, 0, 0u, abs_r.data(), nz_cnt, nullptr, nullptr, false);
        FastRans16Plan const wide =
            plan_fast_rans16(res.data(), kLen, 2, 0, 0u, abs_r.data(), nz_cnt, nullptr, nullptr, true);
        CHECK(wide.est_q6 < narrow.est_q6);
    }

    // 2. Full 8-shape GGD scan at preset >= 2 on a uniform-like residual (high beta, shape 7) plus
    // correlated parent-envelope residual (mod=2 Viterbi DP + neighbor shapes): preset 2 must keep
    // trials == 1, round-trip bit-identically, and beat preset 1 and the narrow/pre-2.6.0 plan.
    {
        constexpr int kLen = 8192;
        std::vector<int64_t> parent(kLen, 0);
        std::vector<int64_t> child(kLen, 0);
        std::vector<int64_t> spiky(kLen, 0);
        uint32_t rng = 0x260F0002u;
        for (int i = 0; i < kLen; ++i) {
            rng = rng * 1664525u + 1013904223u;
            bool const loud = ((i / 16) % 4) == 1;
            int64_t const p_amp = loud ? 1800LL : 12LL;
            int64_t const pv = static_cast<int64_t>(rng >> 17) % (2 * p_amp + 1) - p_amp;
            parent[static_cast<size_t>(i)] = pv;
            rng = rng * 1664525u + 1013904223u;
            int64_t const c_amp = std::max<int64_t>(2LL, (pv < 0 ? -pv : pv) / 3LL);
            child[static_cast<size_t>(i)] = static_cast<int64_t>(rng >> 17) % (2 * c_amp + 1) - c_amp;

            // Uniform-like plus occasional huge outlier (exercises 8-shape scan + wide_dp).
            rng = rng * 1664525u + 1013904223u;
            if ((i & 63) == 7) {
                spiky[static_cast<size_t>(i)] = ((rng & 1u) != 0u) ? 50000LL : -50000LL;
            } else {
                spiky[static_cast<size_t>(i)] = static_cast<int64_t>((rng >> 20) & 31u) - 16LL;
            }
        }

        uint64_t t_p1 = 0, s_p1 = 0, t_p2 = 0, s_p2 = 0;
        std::vector<uint8_t> const c_p1 = encode_residuals(child.data(), kLen, 1, parent.data(), &t_p1, &s_p1);
        std::vector<uint8_t> const c_p2 = encode_residuals(child.data(), kLen, 2, parent.data(), &t_p2, &s_p2);
        CHECK_EQ(t_p2, uint64_t{1});
        CHECK_EQ(s_p2, static_cast<uint64_t>(kLen));
        CHECK(c_p2.size() < c_p1.size());
        std::vector<int64_t> dec_c(kLen, 0);
        decode_residuals(c_p2, dec_c.data(), kLen, parent.data());
        CHECK(dec_c == child);

        uint64_t ts_p2 = 0, ss_p2 = 0;
        std::vector<uint8_t> const sp_p1 = encode_residuals(spiky.data(), kLen, 1, nullptr, nullptr, nullptr);
        std::vector<uint8_t> const sp_p2 = encode_residuals(spiky.data(), kLen, 2, nullptr, &ts_p2, &ss_p2);
        CHECK_EQ(ts_p2, uint64_t{1});
        CHECK(sp_p2.size() < sp_p1.size());
        // With wide_dp + 8-shape scan active, mode-5 header must decode bit-exact and select a shape > 1 or
        // smaller mode than a narrow plan.
        std::vector<uint64_t> abs_sp(kLen, 0);
        uint64_t nz_sp = 0;
        for (int i = 0; i < kLen; ++i) {
            uint64_t const av = static_cast<uint64_t>(
                spiky[static_cast<size_t>(i)] < 0 ? -spiky[static_cast<size_t>(i)] : spiky[static_cast<size_t>(i)]);
            abs_sp[static_cast<size_t>(i)] = av;
            if (av != 0ULL) ++nz_sp;
        }
        int sh0 = 0, sh1 = 0;
        rank_fast_ggd_shapes(abs_sp.data(), kLen, sh0, sh1);
        // Compare against best of pre-2.6.0 narrow 2-shape seg64 plans across mod 0/1.
        size_t best_narrow_est_bytes = SIZE_MAX;
        for (int sh : {sh0, sh1}) {
            FastRans16Plan const np =
                plan_fast_rans16(spiky.data(), kLen, 2, sh, 0u, abs_sp.data(), nz_sp, nullptr, nullptr, false);
            size_t const est_b = static_cast<size_t>((np.est_q6 + 511ULL) / 512ULL);
            best_narrow_est_bytes = std::min(best_narrow_est_bytes, est_b);
        }
        CHECK(sp_p2.size() + 32u < best_narrow_est_bytes);

        std::vector<int64_t> dec_sp(kLen, 0);
        decode_residuals(sp_p2, dec_sp.data(), kLen, nullptr);
        CHECK(dec_sp == spiky);
    }

    // 3. Direct mod=2 exact Viterbi DP check: child amplitude follows parent envelope rapidly inside each
    // 64-sample segment while segment means are steady; mod=2 with full DP must beat reusing mod=0 seg_m.
    {
        constexpr int kLen = 4096;
        std::vector<int64_t> parent(kLen, 0);
        std::vector<int64_t> child(kLen, 0);
        std::vector<uint64_t> abs_c(kLen, 0);
        uint64_t nz_c = 0;
        uint32_t rng = 0x260F0003u;
        for (int i = 0; i < kLen; ++i) {
            rng = rng * 1664525u + 1013904223u;
            bool const first_half = (i < kLen / 2);
            bool const burst = ((i % 64) < 32);
            int64_t const p_amp = first_half ? (burst ? 1600LL : 400LL) : 4000LL;
            parent[static_cast<size_t>(i)] = static_cast<int64_t>(rng >> 17) % (2 * p_amp + 1) - p_amp;
            rng = rng * 1664525u + 1013904223u;
            int64_t const c_amp = first_half ? (burst ? 800LL : 200LL) : 120LL;
            int64_t const cv = static_cast<int64_t>(rng >> 17) % (2 * c_amp + 1) - c_amp;
            child[static_cast<size_t>(i)] = cv;
            uint64_t const av = static_cast<uint64_t>(cv < 0 ? -cv : cv);
            abs_c[static_cast<size_t>(i)] = av;
            if (av != 0ULL) ++nz_c;
        }
        FastRans16Plan const m0 =
            plan_fast_rans16(child.data(), kLen, 2, 2, 0u, abs_c.data(), nz_c, nullptr, nullptr, true);
        FastRans16Plan const m2_reused =
            plan_fast_rans16(child.data(), kLen, 2, 2, 2u, abs_c.data(), nz_c, parent.data(), &m0.seg_m, true);
        FastRans16Plan const m2_dp =
            plan_fast_rans16(child.data(), kLen, 2, 2, 2u, abs_c.data(), nz_c, parent.data(), nullptr, true);
        CHECK(m2_dp.est_q6 < m2_reused.est_q6);
    }
}

// Guards 2.6.0 Item 9 candidate carry-over and preset nesting:
// - compute_cov_irls_lpc pass-1 carry-over matches irls_iters=1 bit-for-bit;
// - choose_adaptive_frame_len split_long_nonstationary guard splits at pause valley and leaves stationary intact;
// - > 96 kHz and Float32 base_frame_samples are capped at 24,576 on preset >= 3 (including -p4m).
TEST_CASE("encoder_v260_preset_carryover_and_nesting") {
    // 1. compute_cov_irls_lpc pass-1 carry-over into irls_iters=2.
    {
        constexpr int kLen = 1024;
        constexpr int kP = 12;
        std::vector<int64_t> sig(kLen, 0);
        uint32_t rng = 0x260C0001u;
        for (int i = 0; i < kLen; ++i) {
            double const t = static_cast<double>(i) / 44100.0;
            double const s = 14000.0 * takx::det::det_sin(6.28318530717958647692 * 440.0 * t) +
                             5000.0 * takx::det::det_cos(6.28318530717958647692 * 1320.0 * t);
            rng = rng * 1664525u + 1013904223u;
            int64_t const n = static_cast<int64_t>(static_cast<int16_t>(rng >> 16)) / 32;
            sig[static_cast<size_t>(i)] = static_cast<int64_t>(std::llround(s)) + n;
        }
        std::vector<double> c_only1, c_pass2, c_carry1;
        CHECK(takx::detail::compute_cov_irls_lpc(sig.data(), kLen, kP, 1, c_only1, nullptr));
        CHECK(takx::detail::compute_cov_irls_lpc(sig.data(), kLen, kP, 2, c_pass2, &c_carry1));
        CHECK_EQ(c_carry1.size(), static_cast<size_t>(kP));
        CHECK(c_carry1 == c_only1);
    }

    // 2. choose_adaptive_frame_len split_long_nonstationary pause-valley guard (49,152-sample buffer).
    {
        constexpr int kLen = 49152;
        std::vector<uint8_t> pcm(static_cast<size_t>(kLen) * 2u, 0u);
        for (int i = 0; i < kLen; ++i) {
            int const b = i / 512;
            // Quiet valley around blocks 46..50 (between 24 and 72), loud elsewhere.
            double const amp = (b >= 46 && b <= 50) ? 10.0 : 20000.0;
            // Smooth ramp across boundaries so the outer digital-silence/blast check does not trigger early.
            double env = amp;
            if (b == 44 || b == 52) env = 4000.0;
            if (b == 45 || b == 51) env = 800.0;
            double const s = env * takx::det::det_sin(0.09 * static_cast<double>(i));
            int16_t const v = static_cast<int16_t>(std::clamp<int>(static_cast<int>(std::llround(s)), -32768, 32767));
            pcm[static_cast<size_t>(i) * 2u] = static_cast<uint8_t>(static_cast<uint16_t>(v) & 0xFFu);
            pcm[static_cast<size_t>(i) * 2u + 1u] = static_cast<uint8_t>((static_cast<uint16_t>(v) >> 8) & 0xFFu);
        }
        int const no_split = takx::codec_detail::choose_adaptive_frame_len(pcm.data(), kLen, kLen,
                                                                           takx::SampleFormat::Int16, 1, 2u, false);
        int const with_split = takx::codec_detail::choose_adaptive_frame_len(pcm.data(), kLen, kLen,
                                                                             takx::SampleFormat::Int16, 1, 2u, true);
        CHECK_EQ(no_split, kLen);
        CHECK(with_split < kLen);
        CHECK(with_split >= 24 * 512 && with_split <= 72 * 512);
    }

    // 3. > 96 kHz (192 kHz) and Float32 frame-size nesting cap at 24,576 on preset >= 3 (incl. -p4m).
    {
        constexpr int kFrames = 30000;
        std::vector<uint8_t> pcm16(static_cast<size_t>(kFrames) * 2u, 0u);
        std::vector<uint8_t> pcmf32(static_cast<size_t>(kFrames) * 4u, 0u);
        for (int i = 0; i < kFrames; ++i) {
            int16_t const v = static_cast<int16_t>(std::llround(1000.0 * takx::det::det_sin(0.05 * i)));
            pcm16[static_cast<size_t>(i) * 2u] = static_cast<uint8_t>(static_cast<uint16_t>(v) & 0xFFu);
            pcm16[static_cast<size_t>(i) * 2u + 1u] = static_cast<uint8_t>((static_cast<uint16_t>(v) >> 8) & 0xFFu);
            float const f = static_cast<float>(v) / 32768.0f;
            std::memcpy(pcmf32.data() + static_cast<size_t>(i) * 4u, &f, 4u);
        }
        std::string const wav_192k = make_wav_blob(takx::SampleFormat::Int16, 1u, 192000u, 0u, pcm16);
        std::string const wav_f32 = make_wav_blob(takx::SampleFormat::Float32, 1u, 48000u, 0u, pcmf32);

        takx::TakxConfig cfg{};
        cfg.preset = 3;
        cfg.threads = 1;
        cfg.enable_adaptive_frames = false;
        cfg.enable_nlms = false;
        cfg.enable_pitch = false;
        cfg.enable_sparse = false;

        std::string const enc_192k = encode_wav_bytes(wav_192k, cfg);
        takx::TakxStreamInfo const info_192k = inspect_takx_bytes(enc_192k);
        CHECK_EQ(info_192k.total_frames, uint64_t{2});
        CHECK_EQ(info_192k.seek_table[0].n_samples, uint32_t{24576});
        CHECK_EQ(decode_takx_bytes(enc_192k), wav_192k);

        std::string const enc_f32 = encode_wav_bytes(wav_f32, cfg);
        takx::TakxStreamInfo const info_f32 = inspect_takx_bytes(enc_f32);
        CHECK_EQ(info_f32.total_frames, uint64_t{2});
        CHECK_EQ(info_f32.seek_table[0].n_samples, uint32_t{24576});
        CHECK_EQ(decode_takx_bytes(enc_f32), wav_f32);
    }
}

// Guards 2.6.0 8-bit low-sample-rate path (preset >= 3 && sample_rate <= 16000 -> base_frame_samples = 8192),
// non-capped 22.05 kHz behavior, Int8 decode_ch0 in choose_adaptive_frame_len, and bit-exact roundtrip.
TEST_CASE("encoder_v260_8bit_low_sr_frame_cap_and_roundtrip") {
    constexpr int kFrames = 27562; // ~2.5 s at 11.025 kHz
    std::vector<uint8_t> pcm8(static_cast<size_t>(kFrames), 128u);
    uint32_t rng = 0x2608B001u;
    for (int i = 0; i < kFrames; ++i) {
        rng = rng * 1664525u + 1013904223u;
        int const seg = (i / 2048) % 3;
        int val = 128;
        if (seg == 0) {
            val = 128 + static_cast<int>(
                            std::llround(60.0 * takx::det::det_sin(0.18 * i) + 20.0 * takx::det::det_cos(0.51 * i)));
        } else if (seg == 1) {
            val = 128 + static_cast<int>(static_cast<int8_t>(rng >> 24)) / 3;
        } else {
            val = 128 + static_cast<int>(static_cast<int8_t>(rng >> 24)) / 16;
        }
        pcm8[static_cast<size_t>(i)] = static_cast<uint8_t>(std::clamp(val, 0, 255));
    }
    // Include exact 8-bit extremes.
    pcm8[0] = 0u;
    pcm8[1] = 255u;

    for (uint32_t sr : {11025u, 16000u}) {
        std::string const wav = make_wav_blob(takx::SampleFormat::Int8, 1u, sr, 0u, pcm8);
        for (int preset : {3, 4}) {
            takx::TakxConfig cfg{};
            cfg.preset = preset;
            cfg.max_compression = (preset == 4);
            cfg.threads = 1;
            cfg.enable_adaptive_frames = false;
            cfg.enable_nlms = false;
            cfg.enable_pitch = false;
            cfg.enable_sparse = false;
            std::string const enc = encode_wav_bytes(wav, cfg);
            takx::TakxStreamInfo const info = inspect_takx_bytes(enc);
            CHECK_EQ(info.total_frames, uint64_t{4});
            CHECK_EQ(info.seek_table.size(), size_t{4});
            CHECK_EQ(info.seek_table[0].n_samples, uint32_t{8192});
            CHECK_EQ(info.seek_table[1].n_samples, uint32_t{8192});
            CHECK_EQ(info.seek_table[2].n_samples, uint32_t{8192});
            CHECK_EQ(info.seek_table[3].n_samples, uint32_t{2986});
            CHECK_EQ(decode_takx_bytes(enc), wav);
        }
    }

    // Above 16 kHz (22.05 kHz), preset 3 uses the 32,768-sample base frame (single frame for 27,562 samples).
    {
        std::string const wav22 = make_wav_blob(takx::SampleFormat::Int8, 1u, 22050u, 0u, pcm8);
        takx::TakxConfig cfg{};
        cfg.preset = 3;
        cfg.threads = 1;
        cfg.enable_adaptive_frames = false;
        cfg.enable_nlms = false;
        cfg.enable_pitch = false;
        cfg.enable_sparse = false;
        std::string const enc22 = encode_wav_bytes(wav22, cfg);
        takx::TakxStreamInfo const info22 = inspect_takx_bytes(enc22);
        CHECK_EQ(info22.total_frames, uint64_t{1});
        CHECK_EQ(info22.seek_table[0].n_samples, static_cast<uint32_t>(kFrames));
        CHECK_EQ(decode_takx_bytes(enc22), wav22);
    }

    // Adaptive framing with Int8 pause valley (exercises decode_ch0 Int8 path).
    {
        constexpr int kLen = 49152;
        std::vector<uint8_t> pcm_v(static_cast<size_t>(kLen), 128u);
        for (int i = 0; i < kLen; ++i) {
            int const b = i / 512;
            double env = 90.0;
            if (b >= 46 && b <= 50)
                env = 1.0;
            else if (b == 44 || b == 52)
                env = 24.0;
            else if (b == 45 || b == 51)
                env = 6.0;
            int const v = 128 + static_cast<int>(std::llround(env * takx::det::det_sin(0.09 * i)));
            pcm_v[static_cast<size_t>(i)] = static_cast<uint8_t>(std::clamp(v, 0, 255));
        }
        int const split_n = takx::codec_detail::choose_adaptive_frame_len(pcm_v.data(), kLen, kLen,
                                                                          takx::SampleFormat::Int8, 1, 1u, true);
        CHECK(split_n < kLen);
        CHECK(split_n >= 24 * 512 && split_n <= 72 * 512);
    }
}
