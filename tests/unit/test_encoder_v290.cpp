// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/det_math.hpp"
#include "takx/takx.h"
#include "takx/takx_codec.hpp"
#include "takx_codec_internal.hpp"
#include "takx_predictor_internal.hpp"
#include "test_harness.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

namespace {

    std::string make_f32_wav(uint32_t sample_rate, const std::vector<float> &samples) {
        takx::TakxStreamInfo info{};
        info.format = takx::SampleFormat::Float32;
        info.bits_per_sample = 32u;
        info.sample_rate = sample_rate;
        info.channels = 1u;
        info.channel_mask = 0u;
        info.total_samples = samples.size();
        std::vector<uint8_t> const hdr = takx::codec_detail::build_wav_header(info, samples.size(), false);
        std::string out;
        out.resize(hdr.size() + samples.size() * sizeof(float));
        std::memcpy(out.data(), hdr.data(), hdr.size());
        if (!samples.empty()) {
            std::memcpy(out.data() + hdr.size(), samples.data(), samples.size() * sizeof(float));
        }
        return out;
    }

    struct VecSeekState {
        std::vector<uint8_t> buf;
        size_t pos = 0;
    };

    int64_t vec_seek_write_cb(void *ud, const void *src, size_t n) {
        auto *st = static_cast<VecSeekState *>(ud);
        if (st->pos + n > st->buf.size()) st->buf.resize(st->pos + n);
        std::memcpy(st->buf.data() + st->pos, src, n);
        st->pos += n;
        return static_cast<int64_t>(n);
    }

    int64_t vec_seek_cb(void *ud, int64_t off, takx_seek_whence whence) {
        auto *st = static_cast<VecSeekState *>(ud);
        int64_t base = 0;
        if (whence == TAKX_SEEK_CUR)
            base = static_cast<int64_t>(st->pos);
        else if (whence == TAKX_SEEK_END)
            base = static_cast<int64_t>(st->buf.size());
        else if (whence != TAKX_SEEK_SET)
            return -1;
        int64_t const target = base + off;
        if (target < 0 || static_cast<size_t>(target) > st->buf.size()) return -1;
        st->pos = static_cast<size_t>(target);
        return target;
    }

} // namespace

// Guards exact positive-definite Toeplitz autocorrelation in dp_choose_subframe_candidates:
// Without subtracting left-border cross-terms border_r[a][lag], prefix-difference autocorr
// matrices are not guaranteed positive-definite, so Levinson-Durbin aborts early on steep-
// spectrum signals and shatters a stationary AR(4) stream into max_sf=16 tiny fragments.
TEST_CASE("encoder_v290_toeplitz_dp_no_spurious_split") {
    constexpr int kN = 16384;
    // 1. Stationary steep low-pass AR(4) process (saturated max_sf=16 before the Toeplitz fix).
    {
        std::vector<int64_t> x(static_cast<size_t>(kN), 0);
        double y1 = 0.0, y2 = 0.0, y3 = 0.0, y4 = 0.0;
        uint32_t rng = 99991u;
        for (int i = 0; i < kN; ++i) {
            rng = rng * 1664525u + 1013904223u;
            double const e = (static_cast<double>(static_cast<int>(rng >> 16) - 32768) / 32768.0) * 100.0;
            double const y = 3.5 * y1 - 4.65 * y2 + 2.79 * y3 - 0.64 * y4 + e;
            y4 = y3;
            y3 = y2;
            y2 = y1;
            y1 = y;
            x[static_cast<size_t>(i)] = static_cast<int64_t>(std::llround(y * 10.0));
        }
        auto const cands = takx::detail::dp_choose_subframe_candidates(x.data(), kN, 16, false);
        CHECK(!cands.empty());
        size_t max_parts = 0;
        for (const auto &seg : cands) {
            int sum = 0;
            for (int len : seg) {
                CHECK(len > 0);
                sum += len;
            }
            CHECK_EQ(sum, kN);
            if (seg.size() > max_parts) max_parts = seg.size();
        }
        CHECK(max_parts <= 4u);
    }

    // 2. Two-regime 1000:1 amplitude jump at sample 4096: exact boundary must be preserved.
    {
        std::vector<int64_t> x(static_cast<size_t>(kN), 0);
        for (int i = 0; i < 4096; ++i) {
            x[static_cast<size_t>(i)] = static_cast<int64_t>(std::llround(400000.0 * takx::det::det_sin(0.03 * i)));
        }
        for (int i = 4096; i < kN; ++i) {
            x[static_cast<size_t>(i)] = static_cast<int64_t>(std::llround(400.0 * takx::det::det_sin(0.11 * i)));
        }
        auto const cands = takx::detail::dp_choose_subframe_candidates(x.data(), kN, 16, false);
        CHECK(!cands.empty());
        CHECK(!cands[0].empty());
        CHECK_EQ(cands[0][0], 4096);
        CHECK(cands[0].size() <= 4u);
    }
}

// Guards Float32/Float64 8,192-sample base frame cap at preset >= 4 (keeping 24,576 at -p3),
// exp_shift widening on a spike+quiet Float32 frame, and C11 API parity with TakxCodec.
TEST_CASE("encoder_v290_float_frame_cap_exp_shift_and_c_api_parity") {
    CHECK_EQ(takx::codec_detail::compute_base_frame_samples(3, false, 48000u, takx::SampleFormat::Float32), 24576);
    CHECK_EQ(takx::codec_detail::compute_base_frame_samples(4, false, 48000u, takx::SampleFormat::Float32), 8192);
    CHECK_EQ(takx::codec_detail::compute_base_frame_samples(4, true, 48000u, takx::SampleFormat::Float32), 8192);
    CHECK_EQ(takx::codec_detail::compute_base_frame_samples(3, false, 48000u, takx::SampleFormat::Float64), 24576);
    CHECK_EQ(takx::codec_detail::compute_base_frame_samples(4, false, 48000u, takx::SampleFormat::Float64), 8192);

    constexpr int kN = 24576;
    std::vector<float> pcm(static_cast<size_t>(kN), 0.0f);
    for (int i = 0; i < kN; ++i) {
        double const s = 1.0e-3 * takx::det::det_sin(0.08 * i) + 4.0e-4 * takx::det::det_cos(0.19 * i);
        pcm[static_cast<size_t>(i)] = static_cast<float>(s);
    }
    pcm[17] = 0.95f; // Single loud spike lowering peak_shift on the full 24,576-sample frame.

    std::string const wav = make_f32_wav(48000u, pcm);
    auto encode_p = [&](int preset) {
        takx::TakxConfig cfg{};
        cfg.preset = preset;
        cfg.threads = 1;
        cfg.enable_adaptive_frames = false;
        cfg.enable_nlms = false;
        cfg.enable_pitch = false;
        cfg.enable_sparse = false;
        std::istringstream iss(wav);
        std::ostringstream oss;
        (void)takx::TakxCodec::encode_stream(iss, oss, cfg, wav.size());
        return oss.str();
    };

    std::string const enc3 = encode_p(3);
    std::string const enc4 = encode_p(4);

    auto inspect = [](const std::string &blob) {
        std::istringstream iss(blob);
        return takx::TakxCodec::inspect_stream(iss);
    };
    takx::TakxStreamInfo const i3 = inspect(enc3);
    takx::TakxStreamInfo const i4 = inspect(enc4);
    CHECK_EQ(i3.total_frames, uint64_t{1});
    CHECK_EQ(i3.seek_table[0].n_samples, uint32_t{24576});
    CHECK_EQ(i4.total_frames, uint64_t{3});
    CHECK_EQ(i4.seek_table[0].n_samples, uint32_t{8192});
    CHECK_EQ(i4.seek_table[1].n_samples, uint32_t{8192});
    CHECK_EQ(i4.seek_table[2].n_samples, uint32_t{8192});
    CHECK(enc4.size() < enc3.size());

    // Bit-exact roundtrip of -p4 output.
    {
        std::istringstream iss(enc4);
        std::ostringstream oss;
        takx::TakxDecodeOptions opts{};
        opts.verify_md5 = true;
        opts.restore_wave_meta = true;
        opts.threads = 1;
        (void)takx::TakxCodec::decode_stream(iss, &oss, opts);
        CHECK_EQ(oss.str(), wav);
    }

    // C11 encoder shares compute_base_frame_samples and emits 3 frames of 8,192 samples at -p4.
    {
        VecSeekState st{};
        takx_encoder_callbacks cb{};
        cb.write = &vec_seek_write_cb;
        cb.seek = &vec_seek_cb;
        cb.user_data = &st;
        takx_encoder_config ecfg{};
        takx_encoder_config_init(&ecfg);
        ecfg.sample_format = TAKX_SAMPLE_FLOAT32;
        ecfg.channels = 1u;
        ecfg.sample_rate = 48000u;
        ecfg.total_samples = static_cast<uint64_t>(kN);
        ecfg.preset = 4;
        ecfg.threads = 1;
        ecfg.enable_adaptive_frames = 0;
        takx_encoder *enc = nullptr;
        CHECK_EQ(takx_encoder_create(&cb, &ecfg, &enc), TAKX_OK);
        CHECK_EQ(takx_encoder_write_frames(enc, pcm.data(), static_cast<size_t>(kN)), TAKX_OK);
        CHECK_EQ(takx_encoder_finish(enc), TAKX_OK);
        takx_encoder_destroy(enc);

        std::string const c_blob(reinterpret_cast<const char *>(st.buf.data()), st.buf.size());
        takx::TakxStreamInfo const ic = inspect(c_blob);
        CHECK_EQ(ic.total_frames, uint64_t{3});
        CHECK_EQ(ic.seek_table[0].n_samples, uint32_t{8192});
    }
}

// Guards post-winner -p4m Huber-NLMS coordinate polish (polish_winner_huber_p4m):
// Exercises a 24-bit stereo harmonic + transient signal (length 16,384 > 10,240 probe threshold),
// asserting polish strictly reduces frame bytes, preserves bit-exact decode, and stays deterministic
// across thread counts.
TEST_CASE("p4m_huber_polish_roundtrip_and_determinism") {
    constexpr int kN = 16384;
    takx::TakxStreamInfo info{};
    info.format = takx::SampleFormat::Int24;
    info.bits_per_sample = 24u;
    info.sample_rate = 44100u;
    info.channels = 2u;
    info.channel_mask = 3u;
    info.total_samples = static_cast<uint64_t>(kN);

    std::vector<uint8_t> const hdr = takx::codec_detail::build_wav_header(info, static_cast<size_t>(kN), false);
    std::string wav;
    wav.reserve(hdr.size() + static_cast<size_t>(kN) * 6u);
    wav.append(reinterpret_cast<const char *>(hdr.data()), hdr.size());

    std::vector<std::vector<int64_t>> planar(2, std::vector<int64_t>(static_cast<size_t>(kN), 0));
    uint32_t rng = 0x13579BDFu;
    for (int i = 0; i < kN; ++i) {
        rng = rng * 1664525u + 1013904223u;
        int32_t const n0 = static_cast<int32_t>((rng >> 22) & 0x3FFu) - 512;
        rng = rng * 1664525u + 1013904223u;
        int32_t const n1 = static_cast<int32_t>((rng >> 22) & 0x3FFu) - 512;
        double const t = static_cast<double>(i);
        double const h = 180000.0 * takx::det::det_sin(0.031 * t) + 75000.0 * takx::det::det_sin(0.062 * t + 0.4) +
                         35000.0 * takx::det::det_cos(0.155 * t + 0.9);
        int32_t s0 = static_cast<int32_t>(std::llround(h)) + n0 * 4;
        int32_t s1 = static_cast<int32_t>(std::llround(0.87 * h + 18000.0 * takx::det::det_sin(0.097 * t))) + n1 * 4;
        // Inject sharp transient spikes so choose_huber_shift_s is pushed too high initially.
        if (i == 1200 || i == 5400 || i == 11000) {
            s0 = 7200000;
            s1 = -6800000;
        }
        s0 = std::clamp(s0, -8388607, 8388607);
        s1 = std::clamp(s1, -8388607, 8388607);
        planar[0][static_cast<size_t>(i)] = s0;
        planar[1][static_cast<size_t>(i)] = s1;
        for (int32_t s : {s0, s1}) {
            uint32_t const u = static_cast<uint32_t>(s);
            wav.push_back(static_cast<char>(u & 0xFFu));
            wav.push_back(static_cast<char>((u >> 8) & 0xFFu));
            wav.push_back(static_cast<char>((u >> 16) & 0xFFu));
        }
    }

    // 1. Direct post-winner polish check: strict byte reduction and bit-exact frame decode.
    {
        takx::TakxConfig cfg{};
        cfg.preset = 4;
        cfg.extra_search = true;
        cfg.max_compression = true;
        cfg.enable_nlms = true;
        cfg.threads = 1;
        takx::FrameStats st{};
        takx::detail::WinnerFrameState winner{};
        std::vector<uint8_t> const unpolished = takx::detail::encode_candidate_topology(
            0u, 0u, 0u, {}, planar, kN, cfg, 0.0, false, st, nullptr, nullptr, &winner);
        std::vector<uint8_t> polished = unpolished;
        bool const improved = takx::detail::polish_winner_huber_p4m(winner, cfg, polished, st, nullptr);
        CHECK(improved);
        CHECK(polished.size() < unpolished.size());

        std::vector<std::vector<int64_t>> dec;
        takx::detail::decode_int_frame(polished, 2, kN, dec);
        CHECK(dec == planar);
    }

    // 2. End-to-end stream check: thread-count determinism and bit-exact roundtrip decode.
    auto encode_cfg = [&](int preset, bool max_comp, int threads) {
        takx::TakxConfig cfg{};
        cfg.preset = preset;
        cfg.extra_search = max_comp;
        cfg.max_compression = max_comp;
        cfg.enable_nlms = true;
        cfg.threads = threads;
        std::istringstream iss(wav);
        std::ostringstream oss;
        (void)takx::TakxCodec::encode_stream(iss, oss, cfg, wav.size());
        return oss.str();
    };

    std::string const enc_p4m_t1 = encode_cfg(4, true, 1);
    std::string const enc_p4m_t4 = encode_cfg(4, true, 4);

    CHECK_EQ(enc_p4m_t1, enc_p4m_t4);

    std::istringstream iss(enc_p4m_t1);
    std::ostringstream oss;
    takx::TakxDecodeOptions opts{};
    opts.verify_md5 = true;
    opts.restore_wave_meta = true;
    opts.threads = 1;
    (void)takx::TakxCodec::decode_stream(iss, &oss, opts);
    CHECK_EQ(oss.str(), wav);
}
