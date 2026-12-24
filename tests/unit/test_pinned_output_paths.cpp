// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/det_math.hpp"
#include "takx/md5.hpp"
#include "takx/simd_primitives.hpp"
#include "takx/takx.h"
#include "takx_predictor_internal.hpp"
#include "test_harness.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

namespace {

    struct ScopedTakxSimd {
        bool prev;
        explicit ScopedTakxSimd(bool disable) noexcept : prev(takx::simd::simd_disabled()) {
            takx::simd::set_simd_disabled(disable);
        }
        ~ScopedTakxSimd() noexcept { takx::simd::set_simd_disabled(prev); }
    };

    struct VecWriteState {
        std::vector<uint8_t> buf;
        size_t pos = 0u;
    };

    int64_t vec_write_cb(void *ud, const void *src, size_t n) {
        auto *st = static_cast<VecWriteState *>(ud);
        if (st->pos + n > st->buf.size()) st->buf.resize(st->pos + n);
        std::memcpy(st->buf.data() + st->pos, src, n);
        st->pos += n;
        return static_cast<int64_t>(n);
    }

    int64_t vec_write_seek_cb(void *ud, int64_t off, takx_seek_whence whence) {
        auto *st = static_cast<VecWriteState *>(ud);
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

    struct VecReadState {
        const uint8_t *data = nullptr;
        size_t size = 0u;
        size_t pos = 0u;
    };

    int64_t vec_read_cb(void *ud, void *dst, size_t n) {
        auto *st = static_cast<VecReadState *>(ud);
        if (st->pos >= st->size) return 0;
        size_t const take = std::min(n, st->size - st->pos);
        std::memcpy(dst, st->data + st->pos, take);
        st->pos += take;
        return static_cast<int64_t>(take);
    }

    int64_t vec_read_seek_cb(void *ud, int64_t off, takx_seek_whence whence) {
        auto *st = static_cast<VecReadState *>(ud);
        int64_t base = 0;
        if (whence == TAKX_SEEK_CUR)
            base = static_cast<int64_t>(st->pos);
        else if (whence == TAKX_SEEK_END)
            base = static_cast<int64_t>(st->size);
        else if (whence != TAKX_SEEK_SET)
            return -1;
        int64_t const target = base + off;
        if (target < 0 || static_cast<size_t>(target) > st->size) return -1;
        st->pos = static_cast<size_t>(target);
        return target;
    }

    uint64_t double_bits(double v) noexcept {
        uint64_t u = 0u;
        std::memcpy(&u, &v, sizeof(u));
        return u;
    }

    std::string hex_u64(uint64_t v) {
        std::ostringstream oss;
        oss << "0x" << std::hex << std::setfill('0') << std::setw(16) << v << "ULL";
        return oss.str();
    }

    std::string md5_hex(const std::vector<uint8_t> &bytes) {
        takx::Md5 h;
        h.update(bytes.data(), bytes.size());
        h.finalize();
        auto const d = h.digest();
        std::ostringstream oss;
        oss << std::hex << std::setfill('0');
        for (uint8_t b : d) oss << std::setw(2) << static_cast<unsigned>(b);
        return oss.str();
    }

    std::vector<uint8_t> build_neg_esc_pcm24_stereo() {
        constexpr int kN = 4096;
        constexpr double kSr = 48000.0;
        std::vector<uint8_t> pcm(static_cast<size_t>(kN) * 6u, 0u);
        uint32_t st = 0x62B3C4D5u;
        for (int i = 0; i < kN; ++i) {
            st = (st * 1103515245u + 12345u) & 0x7FFFFFFFu;
            int const n1 = static_cast<int>((st >> 16u) & 31u) - 16;
            st = (st * 1103515245u + 12345u) & 0x7FFFFFFFu;
            int const n2 = static_cast<int>((st >> 16u) & 31u) - 16;
            double const t = (2.0 * takx::det::kPi * static_cast<double>(i)) / kSr;
            double const base =
                2000000.0 * takx::det::det_sin(330.0 * t) + 750000.0 * takx::det::det_sin(990.0 * t + 0.3);
            int lv = static_cast<int>(base) + n1;
            int rv = static_cast<int>(0.95 * base) + n2;
            if ((i % 256) == 96) lv += 1800;
            if ((i % 128) == 73)
                rv += 1100;
            else if ((i % 128) == 17)
                rv -= 550;
            lv = std::clamp(lv, -8388608, 8388607);
            rv = std::clamp(rv, -8388608, 8388607);
            uint32_t const lu = static_cast<uint32_t>(lv);
            uint32_t const ru = static_cast<uint32_t>(rv);
            size_t const off = static_cast<size_t>(i) * 6u;
            pcm[off + 0u] = static_cast<uint8_t>(lu & 0xFFu);
            pcm[off + 1u] = static_cast<uint8_t>((lu >> 8u) & 0xFFu);
            pcm[off + 2u] = static_cast<uint8_t>((lu >> 16u) & 0xFFu);
            pcm[off + 3u] = static_cast<uint8_t>(ru & 0xFFu);
            pcm[off + 4u] = static_cast<uint8_t>((ru >> 8u) & 0xFFu);
            pcm[off + 5u] = static_cast<uint8_t>((ru >> 16u) & 0xFFu);
        }
        return pcm;
    }

    std::vector<uint8_t> encode_c_api_pcm24(const std::vector<uint8_t> &pcm, int max_comp) {
        VecWriteState ws{};
        takx_encoder_callbacks cb{};
        cb.write = &vec_write_cb;
        cb.seek = &vec_write_seek_cb;
        cb.user_data = &ws;
        takx_encoder_config cfg{};
        takx_encoder_config_init(&cfg);
        cfg.sample_format = TAKX_SAMPLE_INT24;
        cfg.channels = 2u;
        cfg.sample_rate = 48000u;
        cfg.channel_mask = 3u;
        cfg.total_samples = pcm.size() / 6u;
        cfg.preset = 4;
        cfg.max_compression = max_comp;
        cfg.threads = 1;
        takx_encoder *enc = nullptr;
        CHECK_EQ(takx_encoder_create(&cb, &cfg, &enc), TAKX_OK);
        CHECK_EQ(takx_encoder_write_frames(enc, pcm.data(), pcm.size() / 6u), TAKX_OK);
        CHECK_EQ(takx_encoder_finish(enc), TAKX_OK);
        takx_encoder_destroy(enc);
        return ws.buf;
    }

    std::vector<uint8_t> decode_c_api_all(const std::vector<uint8_t> &stream, size_t expected_bytes) {
        VecReadState rs{stream.data(), stream.size(), 0u};
        takx_decoder_callbacks cb{};
        cb.read = &vec_read_cb;
        cb.seek = &vec_read_seek_cb;
        cb.user_data = &rs;
        takx_decoder_options opt{};
        takx_decoder_options_init(&opt);
        opt.verify_md5 = 1;
        takx_decoder *dec = nullptr;
        CHECK_EQ(takx_decoder_open(&cb, &opt, &dec), TAKX_OK);
        std::vector<uint8_t> out(expected_bytes, 0u);
        size_t got = 0u;
        CHECK_EQ(takx_decoder_read_frames(dec, out.data(), expected_bytes / 6u, &got), TAKX_OK);
        CHECK_EQ(got, expected_bytes / 6u);
        takx_decoder_close(dec);
        return out;
    }

} // namespace

// Pins exact byte output of cross-channel stereo rANS mode-2 negative escapes
// (int16_t esc_tab in takx_rans_encode.hpp), missed by stream_hashes.json on cd86ec2.
TEST_CASE("pinned_rans_mod2_negative_escapes") {
    std::vector<uint8_t> const pcm = build_neg_esc_pcm24_stereo();
    static constexpr std::array<size_t, 2> kExpBytes = {7688u, 7415u};
    static constexpr std::array<const char *, 2> kExpMd5 = {"2b5f256832626db0862baf27ebe1734b",
                                                            "818b38437906b3a36ffdefc317e124b4"};
    for (int idx = 0; idx < 2; ++idx) {
        std::vector<uint8_t> simd_stream;
        std::vector<uint8_t> scal_stream;
        {
            ScopedTakxSimd const g(false);
            simd_stream = encode_c_api_pcm24(pcm, idx);
        }
        {
            ScopedTakxSimd const g(true);
            scal_stream = encode_c_api_pcm24(pcm, idx);
        }
        CHECK_EQ(simd_stream.size(), scal_stream.size());
        CHECK(simd_stream == scal_stream);
        std::vector<uint8_t> const decoded = decode_c_api_all(simd_stream, pcm.size());
        CHECK(decoded == pcm);
        std::string const got_md5 = md5_hex(simd_stream);
        CHECK_EQ(simd_stream.size(), kExpBytes[static_cast<size_t>(idx)]);
        CHECK_EQ(got_md5, std::string(kExpMd5[static_cast<size_t>(idx)]));
    }
}

// Pins exact sequential IEEE-754 Burg f_sq summation order (simd_primitives.hpp &
// compute_closed_loop_burg), missed by stream_hashes.json on cd86ec2.
TEST_CASE("pinned_burg_fsq_summation_order") {
    // 1. Exact IEEE-754 raw uint64_t bit-pattern pins for Burg f_sq summation order (n = 259).
    // A large transient at index 0 followed by small alternating values makes sequential
    // accumulation diverge from 4-lane (s0+s1)+(s2+s3) accumulation across all targets.
    {
        constexpr int kN = 259;
        constexpr double kRefl = -0.375;
        std::vector<double> f0(static_cast<size_t>(kN), 0.0);
        std::vector<double> b0(static_cast<size_t>(kN), 0.0);
        std::vector<double> w0(static_cast<size_t>(kN), 0.0);
        uint32_t rng = 0x51A2B3C4u;
        for (int i = 0; i < kN; ++i) {
            rng = rng * 1664525u + 1013904223u;
            double const small = 0.75 + static_cast<double>(rng & 0xFFu) * (1.0 / 256.0);
            f0[static_cast<size_t>(i)] = (i == 0) ? 1.0e6 : ((i & 1) ? small : -small);
            rng = rng * 1664525u + 1013904223u;
            b0[static_cast<size_t>(i)] = (i == 0) ? 1.0e5 : static_cast<double>((i % 7) - 3) * 0.125;
            w0[static_cast<size_t>(i)] = 0.25 + static_cast<double>((i % 11) + 1) * 0.0625;
        }
        const double *wp_next = w0.data() + 1;

        static constexpr uint64_t kExpUpdate = 0x426af643b1f766e4ULL;
        static constexpr uint64_t kExpUpdateDotUnw = 0x426af643b1f766e4ULL;
        static constexpr uint64_t kExpUpdateDotW = 0x426af643b1f766e4ULL;
        static constexpr uint64_t kExpInplace = 0x426af643b1f766e4ULL;
        static constexpr uint64_t kExpInplaceDotUnw = 0x426af643b1f766e4ULL;
        static constexpr uint64_t kExpInplaceDotW = 0x426af643b1f766e4ULL;

        for (bool const disable_simd : {false, true}) {
            ScopedTakxSimd const g(disable_simd);
            double n_out = 0.0;
            double d_out = 0.0;

            std::vector<double> f = f0;
            std::vector<double> b(static_cast<size_t>(kN), 0.0);
            uint64_t const got_upd =
                double_bits(takx::simd::burg_update_d_simd(f.data(), b0.data(), b.data(), kN, kRefl));
            CHECK_EQ(hex_u64(got_upd), hex_u64(kExpUpdate));

            f = f0;
            b.assign(static_cast<size_t>(kN), 0.0);
            uint64_t const got_ud_u = double_bits(takx::simd::burg_update_and_dot_d_simd(
                f.data(), b0.data(), b.data(), nullptr, kN, kRefl, n_out, d_out));
            CHECK_EQ(hex_u64(got_ud_u), hex_u64(kExpUpdateDotUnw));

            f = f0;
            b.assign(static_cast<size_t>(kN), 0.0);
            uint64_t const got_ud_w = double_bits(takx::simd::burg_update_and_dot_d_simd(
                f.data(), b0.data(), b.data(), wp_next, kN, kRefl, n_out, d_out));
            CHECK_EQ(hex_u64(got_ud_w), hex_u64(kExpUpdateDotW));

            f = f0;
            b = b0;
            uint64_t const got_ip =
                double_bits(takx::simd::burg_update_inplace_d_simd<true>(f.data(), b.data(), kN, kRefl));
            CHECK_EQ(hex_u64(got_ip), hex_u64(kExpInplace));

            f = f0;
            b = b0;
            uint64_t const got_ipd_u = double_bits(takx::simd::burg_update_and_dot_inplace_d_simd<true>(
                f.data(), b.data(), nullptr, kN, kRefl, n_out, d_out));
            CHECK_EQ(hex_u64(got_ipd_u), hex_u64(kExpInplaceDotUnw));

            f = f0;
            b = b0;
            uint64_t const got_ipd_w = double_bits(takx::simd::burg_update_and_dot_inplace_d_simd<true>(
                f.data(), b.data(), wp_next, kN, kRefl, n_out, d_out));
            CHECK_EQ(hex_u64(got_ipd_w), hex_u64(kExpInplaceDotW));

            for (const double *wp : {static_cast<const double *>(nullptr), wp_next}) {
                std::vector<double> f_ref = f0, b_ref = b0, f_fast = f0, b_fast = b0;
                double n_ref = 0.0, d_ref = 0.0, n_fast = 0.0, d_fast = 0.0;
                double const sq_ref = takx::simd::burg_update_and_dot_inplace_d_simd<false>(
                    f_ref.data(), b_ref.data(), wp, kN, kRefl, n_ref, d_ref);
                double const sq_fast = takx::simd::burg_update_and_dot_inplace_fast_d_simd(
                    f_fast.data(), b_fast.data(), wp, kN, kRefl, n_fast, d_fast);
                CHECK(std::abs(sq_fast - sq_ref) <= 1e-12 * std::max(1.0, std::abs(sq_ref)));
                CHECK_EQ(hex_u64(double_bits(n_fast)), hex_u64(double_bits(n_ref)));
                CHECK_EQ(hex_u64(double_bits(d_fast)), hex_u64(double_bits(d_ref)));
                for (size_t i = 0; i < static_cast<size_t>(kN); ++i) {
                    CHECK_EQ(hex_u64(double_bits(f_fast[i])), hex_u64(double_bits(f_ref[i])));
                    CHECK_EQ(hex_u64(double_bits(b_fast[i])), hex_u64(double_bits(b_ref[i])));
                }
            }
        }
    }

    // 2. Exact IEEE-754 raw uint64_t pins for compute_closed_loop_burg E_by_order[1..16] and q[0..15].
    {
        constexpr int kLen = 512;
        constexpr int kOrd = 16;
        std::vector<int64_t> sig(static_cast<size_t>(kLen), 0);
        uint32_t rng = 0x7F123456u;
        for (int i = 0; i < kLen; ++i) {
            rng = rng * 1664525u + 1013904223u;
            int64_t const tail = static_cast<int64_t>(static_cast<int>((rng >> 24u) & 7u) - 3) + ((i & 1) ? 2LL : -2LL);
            sig[static_cast<size_t>(i)] = (i == 16) ? 6000000LL : ((i == 17) ? -3000000LL : tail);
        }
        static constexpr std::array<int32_t, kOrd> kExpQ = {273, 130, 24, 12, 6, 3, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0};
        static constexpr std::array<uint64_t, kOrd> kExpE = {
            0x4231391d4935bd21ULL, 0x4230a179d27df340ULL, 0x4230840de025c792ULL, 0x4230830ced141a65ULL,
            0x4230890f7ae5a4a0ULL, 0x423090d7f6daea39ULL, 0x4230991c933ff14cULL, 0x4230a1828638eeaeULL,
            0x4230a9f95e484fdaULL, 0x4230b278d859c52dULL, 0x4230bb0101a92146ULL, 0x4230c391e78d4517ULL,
            0x4230cc2b9778841fULL, 0x4230d4ce1ef8b1fdULL, 0x4230dd798bb7c4f5ULL, 0x4230e62deb7bbc60ULL};

        for (bool const disable_simd : {false, true}) {
            ScopedTakxSimd const g(disable_simd);
            std::vector<int32_t> q;
            std::vector<double> e_ord;
            takx::detail::compute_closed_loop_burg(sig.data(), kLen, kOrd, 1u, nullptr, q, e_ord);
            CHECK_EQ(q.size(), static_cast<size_t>(kOrd));
            CHECK_EQ(e_ord.size(), static_cast<size_t>(kOrd) + 1u);
            for (int m = 0; m < kOrd; ++m) {
                CHECK_EQ(q[static_cast<size_t>(m)], kExpQ[static_cast<size_t>(m)]);
                CHECK_EQ(hex_u64(double_bits(e_ord[static_cast<size_t>(m) + 1u])),
                         hex_u64(kExpE[static_cast<size_t>(m)]));
            }
        }
    }
}
