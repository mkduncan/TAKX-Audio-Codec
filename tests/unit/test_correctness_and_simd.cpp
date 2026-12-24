// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "tak_decoder/simd_dot.hpp"
#include "tak_io/audio_transcoder.hpp"
#include "takx/det_math.hpp"
#include "takx/takx_codec.hpp"
#include "takx/takx_rans.hpp"
#include "takx_codec_internal.hpp"
#include "takx_predictor_internal.hpp"
#include "test_harness.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <sstream>
#include <streambuf>
#include <string>
#include <vector>

namespace {

    struct ScopedSimdToggle {
        bool prev;
        explicit ScopedSimdToggle(bool disable) noexcept : prev(takdecomp::simd::simd_disabled()) {
            takdecomp::simd::set_simd_disabled(disable);
        }
        ~ScopedSimdToggle() noexcept { takdecomp::simd::set_simd_disabled(prev); }
    };

    void put_le16(std::string &s, uint16_t v) {
        s.push_back(static_cast<char>(v & 0xFFu));
        s.push_back(static_cast<char>((v >> 8) & 0xFFu));
    }

    void put_le32(std::string &s, uint32_t v) {
        s.push_back(static_cast<char>(v & 0xFFu));
        s.push_back(static_cast<char>((v >> 8) & 0xFFu));
        s.push_back(static_cast<char>((v >> 16) & 0xFFu));
        s.push_back(static_cast<char>((v >> 24) & 0xFFu));
    }

    void put_le64(std::string &s, uint64_t v) {
        for (int i = 0; i < 8; ++i) s.push_back(static_cast<char>((v >> (8 * i)) & 0xFFu));
    }

    uint64_t get_le64(const std::string &s, size_t off) {
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i) {
            v |= static_cast<uint64_t>(static_cast<uint8_t>(s[off + static_cast<size_t>(i)])) << (8 * i);
        }
        return v;
    }

    void set_le32(std::string &s, size_t off, uint32_t v) {
        s[off + 0u] = static_cast<char>(v & 0xFFu);
        s[off + 1u] = static_cast<char>((v >> 8) & 0xFFu);
        s[off + 2u] = static_cast<char>((v >> 16) & 0xFFu);
        s[off + 3u] = static_cast<char>((v >> 24) & 0xFFu);
    }

    void set_le64(std::string &s, size_t off, uint64_t v) {
        for (int i = 0; i < 8; ++i) s[off + static_cast<size_t>(i)] = static_cast<char>((v >> (8 * i)) & 0xFFu);
    }

    std::string build_wav_s16_stereo(uint32_t sr, uint32_t n_frames, bool with_trailing_list = false) {
        uint32_t const data_bytes = n_frames * 4u;
        std::string tail;
        if (with_trailing_list) {
            tail.append("LIST", 4);
            put_le32(tail, 12u);
            tail.append("INFOICMT", 8);
            put_le32(tail, 0u);
        }
        uint32_t const riff_size = 36u + data_bytes + static_cast<uint32_t>(tail.size());
        std::string buf;
        buf.reserve(44u + data_bytes + tail.size());
        buf.append("RIFF", 4);
        put_le32(buf, riff_size);
        buf.append("WAVEfmt ", 8);
        put_le32(buf, 16u);
        put_le16(buf, 1u);
        put_le16(buf, 2u);
        put_le32(buf, sr);
        put_le32(buf, sr * 4u);
        put_le16(buf, 4u);
        put_le16(buf, 16u);
        buf.append("data", 4);
        put_le32(buf, data_bytes);
        for (uint32_t i = 0; i < n_frames; ++i) {
            double const t = 6.28318530717958647692 * 440.0 * static_cast<double>(i) / static_cast<double>(sr);
            double const t2 = 6.28318530717958647692 * 1130.0 * static_cast<double>(i) / static_cast<double>(sr);
            int16_t const l = static_cast<int16_t>(std::llround(16000.0 * std::sin(t) + 8000.0 * std::sin(t2)));
            int16_t const r = static_cast<int16_t>(std::llround(15000.0 * std::cos(t * 0.7) - 7000.0 * std::cos(t2)));
            put_le16(buf, static_cast<uint16_t>(l));
            put_le16(buf, static_cast<uint16_t>(r));
        }
        buf.append(tail);
        return buf;
    }

    struct FailingBuf final : std::streambuf {
        size_t limit = 64u;
        size_t written = 0u;
        int_type overflow(int_type ch) override {
            if (written >= limit) return traits_type::eof();
            ++written;
            return ch;
        }
        std::streamsize xsputn(const char *, std::streamsize n) override {
            if (written >= limit) return 0;
            size_t const allow = std::min<size_t>(static_cast<size_t>(n), limit - written);
            written += allow;
            return static_cast<std::streamsize>(allow);
        }
        int sync() override { return (written >= limit) ? -1 : 0; }
    };

} // namespace

TEST_CASE("simd_vs_scalar_differential_all_kernels") {
    using namespace takx::detail;

    // 1. Legacy 64-tap NLMS on saturated +-32767 square wave with nlms_shift=1 (>32 samples at +-16383).
    // Previously AVX2 wrapped E in 32 bits while scalar used 64 bits.
    {
        constexpr int kLen = 256;
        std::vector<int64_t> sig(kLen, 0);
        std::vector<int64_t> par(kLen, 0);
        for (int i = 0; i < kLen; ++i) {
            sig[static_cast<size_t>(i)] = ((i & 1) == 0) ? 32767LL : -32767LL;
            par[static_cast<size_t>(i)] = ((i & 2) == 0) ? 32766LL : -32766LL;
        }
        for (uint8_t mode = 1u; mode <= 3u; ++mode) {
            const int64_t *pp = (mode == 3u) ? par.data() : nullptr;
            std::vector<int64_t> dec_simd(kLen, 0), dec_scalar(kLen, 0);
            {
                ScopedSimdToggle const on(false);
                run_nlms_decode(sig.data(), dec_simd.data(), kLen, mode, 1, pp);
            }
            {
                ScopedSimdToggle const off(true);
                run_nlms_decode(sig.data(), dec_scalar.data(), kLen, mode, 1, pp);
            }
            CHECK(dec_simd == dec_scalar);
        }
    }

    // 2. Cascaded Huber-NLMS across tap codes 0..7, batch 0..1, leak/huber, tail lengths, and extreme inputs.
    {
        for (int const kLen : {192, 197}) {
            std::vector<int64_t> sig(static_cast<size_t>(kLen), 0), par(static_cast<size_t>(kLen), 0);
            uint32_t rng = 0x12345678u + static_cast<uint32_t>(kLen);
            for (int i = 0; i < kLen; ++i) {
                rng = rng * 1664525u + 1013904223u;
                sig[static_cast<size_t>(i)] = static_cast<int16_t>(rng >> 16);
                rng = rng * 1664525u + 1013904223u;
                par[static_cast<size_t>(i)] = static_cast<int16_t>(rng >> 16);
            }
            if (kLen == 197) {
                for (int i = 0; i < 32; ++i) {
                    sig[static_cast<size_t>(i)] = ((i & 1) == 0) ? 16383LL : -16383LL;
                    par[static_cast<size_t>(i)] = ((i & 2) == 0) ? 16383LL : -16383LL;
                }
            }
            for (uint8_t tc = 0; tc < 8u; ++tc) {
                for (uint8_t bc = 0; bc <= 1u; ++bc) {
                    for (int8_t sh : {int8_t{-5}, int8_t{-2}, int8_t{0}, int8_t{4}, int8_t{15}, int8_t{16}}) {
                        for (bool leak : {false, true}) {
                            HuberNlmsStage st{};
                            st.tap_code = tc;
                            st.mu_code = 5u;
                            st.batch_code = bc;
                            st.leak = leak;
                            st.shift_s = sh;
                            st.huber_code = (bc == 0u) ? 0u : 4u;
                            st.init_reg_code = 3u;
                            const int64_t *pp = kHuberIsCross[tc] ? par.data() : nullptr;

                            std::vector<int64_t> es(static_cast<size_t>(kLen)), ec(static_cast<size_t>(kLen)),
                                ds(static_cast<size_t>(kLen)), dc(static_cast<size_t>(kLen));
                            {
                                ScopedSimdToggle const on(false);
                                run_huber_nlms(true, sig.data(), es.data(), kLen, st, pp);
                                run_huber_nlms(false, es.data(), ds.data(), kLen, st, pp);
                            }
                            {
                                ScopedSimdToggle const off(true);
                                run_huber_nlms(true, sig.data(), ec.data(), kLen, st, pp);
                                run_huber_nlms(false, ec.data(), dc.data(), kLen, st, pp);
                            }
                            CHECK(es == ec);
                            CHECK(ds == dc);
                            CHECK(ds == sig);
                        }
                    }
                }
            }
        }
    }

    // 3. Edge FIR (add & sub) across every valid tap count with 16-bit, 32-bit, >32-bit, and extreme 31-tap parents.
    {
        constexpr int kLen = 131;
        const std::array<int64_t, 3> scales = {16000LL, 1000000000LL, (1LL << 34)};
        for (int64_t sc : scales) {
            std::vector<int64_t> par(kLen, 0), child0(kLen, 0);
            uint32_t rng = 0xCAFEBABEu;
            for (int i = 0; i < kLen; ++i) {
                rng = rng * 1664525u + 1013904223u;
                par[static_cast<size_t>(i)] = (static_cast<int64_t>(static_cast<int16_t>(rng >> 16)) * sc) / 32768LL;
                rng = rng * 1664525u + 1013904223u;
                child0[static_cast<size_t>(i)] = static_cast<int16_t>(rng >> 16);
            }
            for (uint8_t nt :
                 {uint8_t{0}, uint8_t{1}, uint8_t{3}, uint8_t{5}, uint8_t{9}, uint8_t{15}, uint8_t{23}, uint8_t{31}}) {
                DecorrEdge e{};
                e.parent = 0;
                e.child = 1;
                e.delay = (nt % 2 == 0) ? -3 : 4;
                e.n_taps = nt;
                for (int t = 0; t < static_cast<int>(nt); ++t) {
                    e.taps[static_cast<size_t>(t)] = static_cast<int16_t>(((t & 1) ? -1 : 1) * (1500 + t * 400));
                }
                {
                    std::vector<int64_t> c_simd = child0;
                    std::vector<int64_t> c_scalar = child0;
                    {
                        ScopedSimdToggle const on(false);
                        apply_edge_fir_range<true>(par.data(), c_simd.data(), kLen, 0, kLen, e);
                    }
                    {
                        ScopedSimdToggle const off(true);
                        apply_edge_fir_range<true>(par.data(), c_scalar.data(), kLen, 0, kLen, e);
                    }
                    CHECK(c_simd == c_scalar);
                }
                {
                    std::vector<int64_t> c_simd = child0;
                    std::vector<int64_t> c_scalar = child0;
                    {
                        ScopedSimdToggle const on(false);
                        apply_edge_fir_range<false>(par.data(), c_simd.data(), kLen, 0, kLen, e);
                    }
                    {
                        ScopedSimdToggle const off(true);
                        apply_edge_fir_range<false>(par.data(), c_scalar.data(), kLen, 0, kLen, e);
                    }
                    CHECK(c_simd == c_scalar);
                }
            }
        }
        // Extreme 31-tap +-32767 * -32768 parent check (no int32 overflow in i16 SIMD accumulators).
        {
            std::vector<int64_t> par(kLen, -32768LL), child0(kLen, 100LL);
            DecorrEdge e{};
            e.parent = 0;
            e.child = 1;
            e.delay = 0;
            e.n_taps = 31;
            e.taps.fill(32767);
            std::vector<int64_t> c_simd = child0, c_scalar = child0;
            {
                ScopedSimdToggle const on(false);
                apply_edge_fir_range<true>(par.data(), c_simd.data(), kLen, 0, kLen, e);
            }
            {
                ScopedSimdToggle const off(true);
                apply_edge_fir_range<true>(par.data(), c_scalar.data(), kLen, 0, kLen, e);
            }
            CHECK(c_simd == c_scalar);
        }
    }

    // 4. Dense LPC forward & inverse (i16, wide64 chunk, overflow-tap fixup, and i32 paths) vs scalar.
    {
        constexpr int kLen = 283;
        for (int P : {5, 8, 16, 24, 48, 192}) {
            for (int mode = 0; mode < 4; ++mode) {
                for (int dshift : {0, 2}) {
                    DecodedSubframeParams dsp{};
                    dsp.lpc.order = P;
                    dsp.lpc.qbits = 15;
                    std::vector<int32_t> c_lag(static_cast<size_t>(P), 0);
                    for (int j = 0; j < P; ++j) {
                        if (mode == 2 && j < 20) {
                            // App1-E5: >16 taps strictly above int16 range (+-32767) to stress i32 & ovf paths.
                            c_lag[static_cast<size_t>(j)] = (j & 1) ? -45000 : 45000;
                        } else if (mode == 1 && j == 0) {
                            c_lag[static_cast<size_t>(j)] = 40000; // triggers ovf fixup on fits_i16
                        } else if (mode == 3) {
                            c_lag[static_cast<size_t>(j)] =
                                ((j & 1) ? -1 : 1) * 12000; // wide64 chunk (sum_abs > 65500)
                        } else {
                            c_lag[static_cast<size_t>(j)] = ((j & 1) ? -1 : 1) * (2048 / (j + 1));
                        }
                    }
                    expand_direct_lpc_q15(c_lag, dsp.lpc);
                    dsp.dshift = dshift;

                    std::vector<int64_t> orig(kLen, 0);
                    int64_t const amp = (mode == 2) ? 50000000LL : ((mode == 3) ? 1000LL : 10000LL);
                    for (int i = 0; i < kLen; ++i) {
                        orig[static_cast<size_t>(i)] =
                            static_cast<int64_t>(std::llround(static_cast<double>(amp) * std::sin(0.11 * i)));
                    }
                    // App1-E5: exercise exact int16 and int32 boundary history samples.
                    if (mode == 0 && dshift == 0) {
                        orig[0] = -32768LL;
                        orig[1] = 32767LL;
                    } else if (mode == 2 && dshift == 0) {
                        orig[0] = -2147483648LL;
                        orig[1] = 2147483647LL;
                    }
                    RangeClamp clamp{};
                    clamp.active = (mode == 1);
                    clamp.lo = -32768LL;
                    clamp.hi = 32767LL;

                    std::vector<int64_t> res_simd(kLen, 0), res_scalar(kLen, 0);
                    {
                        ScopedSimdToggle const on(false);
                        CHECK(apply_expanded_lpc_fwd_at(orig.data(), 0, kLen, dsp.lpc, dshift, clamp, res_simd.data()));
                    }
                    {
                        ScopedSimdToggle const off(true);
                        CHECK(
                            apply_expanded_lpc_fwd_at(orig.data(), 0, kLen, dsp.lpc, dshift, clamp, res_scalar.data()));
                    }
                    CHECK(res_simd == res_scalar);

                    std::vector<int64_t> rec_simd = res_simd;
                    std::vector<int64_t> rec_scalar = res_scalar;
                    {
                        ScopedSimdToggle const on(false);
                        invert_subframe_predictor(rec_simd.data(), 0, kLen, dsp, clamp);
                    }
                    {
                        ScopedSimdToggle const off(true);
                        invert_subframe_predictor(rec_scalar.data(), 0, kLen, dsp, clamp);
                    }
                    CHECK(rec_simd == rec_scalar);
                    CHECK(rec_simd == orig);
                }
            }
        }
    }

    // 5. TAK 2.3.3 subframe reconstruction SIMD vs scalar.
    {
        for (int order : {4, 8, 16, 32, 64}) {
            constexpr int kLen = 192;
            constexpr int kResCap = 512;
            std::vector<int16_t> filt(static_cast<size_t>(order + 16), 0);
            for (int j = 0; j < order; ++j) {
                filt[static_cast<size_t>(j)] = static_cast<int16_t>(((j & 1) ? -1 : 1) * (128 / (j + 1)));
            }
            std::vector<int32_t> buf_simd(static_cast<size_t>(kLen), 0);
            std::vector<int16_t> res_simd(static_cast<size_t>(kResCap + 32), 0);
            uint32_t rng = 0x55AA1234u + static_cast<uint32_t>(order);
            for (int i = 0; i < order; ++i) {
                rng = rng * 1664525u + 1013904223u;
                res_simd[static_cast<size_t>(i)] = static_cast<int16_t>(static_cast<int16_t>(rng >> 16) / 16);
            }
            for (int i = 0; i < kLen; ++i) {
                rng = rng * 1664525u + 1013904223u;
                buf_simd[static_cast<size_t>(i)] = static_cast<int32_t>(static_cast<int16_t>(rng >> 16)) / 16;
            }
            std::vector<int32_t> buf_scalar = buf_simd;
            std::vector<int16_t> res_scalar = res_simd;
            {
                ScopedSimdToggle const on(false);
                takdecomp::simd::reconstruct_subframe(buf_simd.data(), res_simd.data(), kResCap, filt.data(), order, 10,
                                                      0, kLen);
            }
            {
                ScopedSimdToggle const off(true);
                takdecomp::simd::reconstruct_subframe(buf_scalar.data(), res_scalar.data(), kResCap, filt.data(), order,
                                                      10, 0, kLen);
            }
            CHECK(buf_simd == buf_scalar);
        }
    }

    // 6. TAK-X & TAK 2.3.3 PCM packing SIMD vs scalar parity (incl. unaligned tails and OOB throw parity).
    {
        for (int const count : {37, 131}) {
            constexpr int kStart = 5;
            int const total = kStart + count;
            uint32_t rng = 0x9E3779B9u + static_cast<uint32_t>(count);
            auto next_u32 = [&]() noexcept -> uint32_t {
                rng = rng * 1664525u + 1013904223u;
                return rng;
            };

            // Int16 mono & stereo (exact boundary values + random)
            std::vector<std::vector<int64_t>> p16_mono(1, std::vector<int64_t>(static_cast<size_t>(total), 0));
            std::vector<std::vector<int64_t>> p16_st(2, std::vector<int64_t>(static_cast<size_t>(total), 0));
            for (int i = 0; i < total; ++i) {
                p16_mono[0][static_cast<size_t>(i)] = static_cast<int16_t>(next_u32() >> 16);
                p16_st[0][static_cast<size_t>(i)] = static_cast<int16_t>(next_u32() >> 16);
                p16_st[1][static_cast<size_t>(i)] = static_cast<int16_t>(next_u32() >> 16);
            }
            p16_mono[0][static_cast<size_t>(kStart)] = -32768LL;
            p16_mono[0][static_cast<size_t>(kStart) + size_t{1}] = 32767LL;
            p16_st[0][static_cast<size_t>(kStart)] = -32768LL;
            p16_st[1][static_cast<size_t>(kStart) + size_t{1}] = 32767LL;

            std::vector<uint8_t> out_simd, out_scalar;
            {
                ScopedSimdToggle const on(false);
                takx::codec_detail::pack_pcm_int(p16_mono, takx::SampleFormat::Int16, 1, kStart, count, out_simd);
            }
            {
                ScopedSimdToggle const off(true);
                takx::codec_detail::pack_pcm_int(p16_mono, takx::SampleFormat::Int16, 1, kStart, count, out_scalar);
            }
            CHECK(out_simd == out_scalar);
            {
                ScopedSimdToggle const on(false);
                takx::codec_detail::pack_pcm_int(p16_st, takx::SampleFormat::Int16, 2, kStart, count, out_simd);
            }
            {
                ScopedSimdToggle const off(true);
                takx::codec_detail::pack_pcm_int(p16_st, takx::SampleFormat::Int16, 2, kStart, count, out_scalar);
            }
            CHECK(out_simd == out_scalar);

            // Int24 stereo
            std::vector<std::vector<int64_t>> p24_st(2, std::vector<int64_t>(static_cast<size_t>(total), 0));
            for (int i = 0; i < total; ++i) {
                p24_st[0][static_cast<size_t>(i)] = (static_cast<int32_t>(next_u32()) >> 8);
                p24_st[1][static_cast<size_t>(i)] = (static_cast<int32_t>(next_u32()) >> 8);
            }
            p24_st[0][static_cast<size_t>(kStart)] = -8388608LL;
            p24_st[1][static_cast<size_t>(kStart) + size_t{1}] = 8388607LL;
            {
                ScopedSimdToggle const on(false);
                takx::codec_detail::pack_pcm_int(p24_st, takx::SampleFormat::Int24, 2, kStart, count, out_simd);
            }
            {
                ScopedSimdToggle const off(true);
                takx::codec_detail::pack_pcm_int(p24_st, takx::SampleFormat::Int24, 2, kStart, count, out_scalar);
            }
            CHECK(out_simd == out_scalar);

            // Int32 stereo
            std::vector<std::vector<int64_t>> p32_st(2, std::vector<int64_t>(static_cast<size_t>(total), 0));
            for (int i = 0; i < total; ++i) {
                p32_st[0][static_cast<size_t>(i)] = static_cast<int32_t>(next_u32());
                p32_st[1][static_cast<size_t>(i)] = static_cast<int32_t>(next_u32());
            }
            p32_st[0][static_cast<size_t>(kStart)] = std::numeric_limits<int32_t>::min();
            p32_st[1][static_cast<size_t>(kStart) + size_t{1}] = std::numeric_limits<int32_t>::max();
            {
                ScopedSimdToggle const on(false);
                takx::codec_detail::pack_pcm_int(p32_st, takx::SampleFormat::Int32, 2, kStart, count, out_simd);
            }
            {
                ScopedSimdToggle const off(true);
                takx::codec_detail::pack_pcm_int(p32_st, takx::SampleFormat::Int32, 2, kStart, count, out_scalar);
            }
            CHECK(out_simd == out_scalar);

            // TAK 2.3.3 pack_mono_i16_fast / pack_stereo_i16_fast
            std::vector<int32_t> t_c0(static_cast<size_t>(count)), t_c1(static_cast<size_t>(count));
            for (int i = 0; i < count; ++i) {
                t_c0[static_cast<size_t>(i)] = static_cast<int16_t>(next_u32() >> 16);
                t_c1[static_cast<size_t>(i)] = static_cast<int16_t>(next_u32() >> 16);
            }
            std::vector<uint8_t> tm_simd(static_cast<size_t>(count) * 2u), tm_scalar(static_cast<size_t>(count) * 2u);
            std::vector<uint8_t> ts_simd(static_cast<size_t>(count) * 4u), ts_scalar(static_cast<size_t>(count) * 4u);
            {
                ScopedSimdToggle const on(false);
                takdecomp::simd::pack_mono_i16_fast(t_c0.data(), count, tm_simd.data());
                takdecomp::simd::pack_stereo_i16_fast(t_c0.data(), t_c1.data(), count, ts_simd.data());
            }
            {
                ScopedSimdToggle const off(true);
                takdecomp::simd::pack_mono_i16_fast(t_c0.data(), count, tm_scalar.data());
                takdecomp::simd::pack_stereo_i16_fast(t_c0.data(), t_c1.data(), count, ts_scalar.data());
            }
            CHECK(tm_simd == tm_scalar);
            CHECK(ts_simd == ts_scalar);
        }

        // OOB throw parity for SIMD packing paths
        {
            std::vector<std::vector<int64_t>> bad16_m(1, std::vector<int64_t>(16, 0));
            bad16_m[0][3] = 32768LL;
            std::vector<std::vector<int64_t>> bad16_s(2, std::vector<int64_t>(16, 0));
            bad16_s[1][4] = -32769LL;
            std::vector<std::vector<int64_t>> bad24_s(2, std::vector<int64_t>(16, 0));
            bad24_s[0][2] = 8388608LL;
            std::vector<std::vector<int64_t>> bad32_s(2, std::vector<int64_t>(16, 0));
            bad32_s[1][1] = static_cast<int64_t>(std::numeric_limits<int32_t>::max()) + 1LL;
            std::vector<uint8_t> tmp;
            for (bool dis : {false, true}) {
                ScopedSimdToggle const tog(dis);
                CHECK_THROWS_CONTAINS(
                    takx::codec_detail::pack_pcm_int(bad16_m, takx::SampleFormat::Int16, 1, 0, 16, tmp),
                    "out of range");
                CHECK_THROWS_CONTAINS(
                    takx::codec_detail::pack_pcm_int(bad16_s, takx::SampleFormat::Int16, 2, 0, 16, tmp),
                    "out of range");
                CHECK_THROWS_CONTAINS(
                    takx::codec_detail::pack_pcm_int(bad24_s, takx::SampleFormat::Int24, 2, 0, 16, tmp),
                    "out of range");
                CHECK_THROWS_CONTAINS(
                    takx::codec_detail::pack_pcm_int(bad32_s, takx::SampleFormat::Int32, 2, 0, 16, tmp),
                    "out of range");
            }
        }
    }
}

TEST_CASE("golomb_rice_q_4096_boundary") {
    using namespace takx::rans;

    // 1. Hand-built Mode 2 (GolombRice), k=0, 1 sample with q = 4096 zeros + terminating 1 bit.
    {
        std::vector<uint8_t> payload;
        payload.push_back(static_cast<uint8_t>(ResidualMode::GolombRice));
        payload.push_back(0u); // k = 0
        // 4096 zero bits = 512 zero bytes, followed by bit 0 set (0x01).
        payload.insert(payload.end(), 512u, 0x00u);
        payload.push_back(0x01u);

        int64_t out = 0;
        decode_residuals(payload, &out, 1);
        CHECK_EQ(out, zigzag_decode(4096ULL));
    }

    // 2. Hand-built Mode 2, k=0, 1 sample with q = 4097 zeros + terminating 1 bit -> must reject.
    {
        std::vector<uint8_t> payload;
        payload.push_back(static_cast<uint8_t>(ResidualMode::GolombRice));
        payload.push_back(0u); // k = 0
        payload.insert(payload.end(), 512u, 0x00u);
        payload.push_back(0x02u); // 1 more zero bit (total 4097), then 1 bit

        int64_t out = 0;
        CHECK_THROWS_CONTAINS(decode_residuals(payload, &out, 1), "Rice quotient");
    }

    // 3. Encoder encode_rice with q == 4096 round-trips cleanly through decoder.
    {
        // With k=31, u = 4096 << 31 -> zigzag_decode(u) = +(4096 << 30) = 2^42.
        std::vector<int64_t> big_res = {int64_t{4096LL << 30}, 0LL, -1LL, 1LL};
        auto enc = encode_rice(big_res.data(), static_cast<int>(big_res.size()));
        if (!enc.empty()) {
            std::vector<int64_t> dec(big_res.size(), 0);
            decode_residuals(enc, dec.data(), static_cast<int>(dec.size()));
            CHECK(dec == big_res);
        }
    }
}

TEST_CASE("encoder_and_metadata_caps_enforced") {
    using namespace takx;

    // 1. parse_seek_table_payload rejects count = kMaxSeekTableEntries + 1 (11,184,809).
    {
        std::vector<uint8_t> bad_st(12u, 0u);
        uint32_t const too_many = detail::kMaxSeekTableEntries + 1u;
        bad_st[0] = static_cast<uint8_t>(too_many & 0xFFu);
        bad_st[1] = static_cast<uint8_t>((too_many >> 8) & 0xFFu);
        bad_st[2] = static_cast<uint8_t>((too_many >> 16) & 0xFFu);
        bad_st[3] = static_cast<uint8_t>((too_many >> 24) & 0xFFu);
        std::vector<SeekEntry> parsed;
        CHECK_THROWS_CONTAINS(detail::parse_seek_table_payload_internal(bad_st, parsed), "malformed seek table size");
    }

    // 2. serialize_tags_payload rejects empty key, >1 MiB key, >16 MiB value, >65536 count, >64 MiB total.
    {
        std::map<std::string, std::string> empty_key{{"", "val"}};
        CHECK_THROWS_CONTAINS((void)detail::serialize_tags_payload_internal(empty_key), "invalid tag key length");

        std::map<std::string, std::string> big_key{{std::string((1u << 20) + 1u, 'k'), "v"}};
        CHECK_THROWS_CONTAINS((void)detail::serialize_tags_payload_internal(big_key), "invalid tag key length");

        std::map<std::string, std::string> big_val{{"k", std::string((16u << 20) + 1u, 'v')}};
        CHECK_THROWS_CONTAINS((void)detail::serialize_tags_payload_internal(big_val), "exceeds 16 MiB");

        // 5 values of 14 MiB each -> 70 MiB > 64 MiB payload cap.
        std::map<std::string, std::string> big_total;
        for (int i = 0; i < 5; ++i) big_total["k" + std::to_string(i)] = std::string(14u << 20, 'x');
        CHECK_THROWS_CONTAINS((void)detail::serialize_tags_payload_internal(big_total), "exceeds 64 MiB");

        // Rejects invalid tags in encode_stream before writing any bytes.
        std::string const wav = build_wav_s16_stereo(44100u, 256u);
        std::istringstream wi(wav);
        std::ostringstream to;
        TakxConfig cfg;
        cfg.preset = 0;
        cfg.threads = 1;
        cfg.tags = empty_key;
        CHECK_THROWS_CONTAINS(TakxCodec::encode_stream(wi, to, cfg, wav.size()), "invalid tag key length");
        CHECK_EQ(to.str().size(), size_t{0});
    }

    // 3. write_chunk rejects >64 MiB non-WaveMeta chunk before writing any bytes.
    {
        std::vector<uint8_t> oversize((64u << 20) + 1u, 0u);
        std::ostringstream os;
        uint64_t written = 0;
        CHECK_THROWS_CONTAINS(detail::write_chunk_internal(os, 0x03u, oversize, written), "exceeds format limit");
        CHECK_EQ(os.str().size(), size_t{0});
        CHECK_EQ(written, uint64_t{0});
    }

    // 4. App1-A3 / App1-A4: serialize_seek_table_payload rejects 11,184,809 entries (> kMaxSeekTableEntries).
    {
        std::vector<SeekEntry> too_many_entries(static_cast<size_t>(detail::kMaxSeekTableEntries) + 1u);
        CHECK_THROWS_CONTAINS((void)detail::serialize_seek_table_payload_internal(too_many_entries),
                              "exceeds 11,184,808");
    }
}

TEST_CASE("exact_file_flag_and_tkx1_rejection") {
    using namespace takx;

    // 1. TKX1 is rejected by magic helpers.
    CHECK(TakxCodec::is_takx_magic("TKX2"));
    CHECK(!TakxCodec::is_takx_magic("TKX1"));
    const uint8_t tkx1[4] = {'T', 'K', 'X', '1'};
    CHECK(takio::detect_format_from_magic(tkx1, 4u) == takio::AudioFormat::Unknown);

    // 2. WAV with trailing LIST chunk: input_file_size = 0 must NOT set ExactFile, and --strict-archival must throw.
    std::string const wav = build_wav_s16_stereo(44100u, 1024u, true);
    {
        std::istringstream wi(wav);
        std::ostringstream to;
        TakxConfig cfg;
        cfg.preset = 0;
        cfg.threads = 1;
        auto er = TakxCodec::encode_stream(wi, to, cfg, 0u);
        CHECK(!er.exact_file_reconstructible);
        std::istringstream ti(to.str());
        auto info = TakxCodec::inspect_stream(ti);
        CHECK(!info.exact_file_reconstructible);

        std::istringstream wi2(wav);
        std::ostringstream to2;
        cfg.require_exact_file = true;
        CHECK_THROWS_CONTAINS(TakxCodec::encode_stream(wi2, to2, cfg, 0u), "--strict-archival");
    }

    // 3. Same WAV with input_file_size = wav.size() sets ExactFile and round-trips byte-identically.
    {
        std::istringstream wi(wav);
        std::ostringstream to;
        TakxConfig cfg;
        cfg.preset = 0;
        cfg.threads = 1;
        cfg.require_exact_file = true;
        auto er = TakxCodec::encode_stream(wi, to, cfg, wav.size());
        CHECK(er.exact_file_reconstructible);

        std::istringstream ti(to.str());
        std::ostringstream wo;
        TakxDecodeOptions dopts;
        dopts.restore_wave_meta = true;
        (void)TakxCodec::decode_stream(ti, &wo, dopts);
        CHECK_EQ(wo.str(), wav);
    }
}

TEST_CASE("md5_rules_and_crc_before_header_checks") {
    using namespace takx;

    std::string const wav = build_wav_s16_stereo(44100u, 2048u);

    // 1. Hybrid encode with write_md5 = false -> main footer MD5 bytes [25..40] are zero,
    //    sidecar digests still verify on decode, and tampering a correction sample is caught!
    {
        std::istringstream wi(wav);
        std::ostringstream main_out, corr_out;
        TakxConfig cfg;
        cfg.preset = 0;
        cfg.threads = 1;
        cfg.lossy_quality = 3;
        cfg.write_correction = true;
        cfg.write_md5 = false;
        (void)TakxCodec::encode_stream(wi, main_out, cfg, wav.size(), &corr_out);

        std::string const main_s = main_out.str();
        std::string const corr_s = corr_out.str();
        CHECK(main_s.size() > 83u);
        size_t const foff = main_s.size() - 49u;
        for (size_t i = 0; i < 16u; ++i) {
            CHECK_EQ(static_cast<uint8_t>(main_s[foff + 25u + i]), uint8_t{0});
        }

        // Valid hybrid decode verifies via sidecar digests even though main HasMd5 == 0.
        {
            std::istringstream mi(main_s), ci(corr_s);
            std::ostringstream wo;
            TakxDecodeOptions dopts;
            dopts.verify_md5 = true;
            auto dr = TakxCodec::decode_stream(mi, &wo, dopts, &ci);
            CHECK(dr.md5_verified);
            CHECK_EQ(wo.str(), wav);
        }

        // Hybrid --seek also works when main HasMd5 == 0.
        {
            std::istringstream mi(main_s), ci(corr_s);
            std::ostringstream wo;
            TakxDecodeOptions dopts;
            dopts.has_range = true;
            dopts.start_sample = 100u;
            dopts.has_end_sample = true;
            dopts.end_sample = 500u;
            auto dr = TakxCodec::decode_stream(mi, &wo, dopts, &ci);
            CHECK_EQ(dr.decoded_samples, uint64_t{400});
        }

        // Tamper sidecar footer orig_md5 (and repair sidecar footer CRC) -> must fail MD5 verification!
        {
            std::string bad_corr = corr_s;
            size_t const cfoff = bad_corr.size() - 65u;
            bad_corr[cfoff + 41u] ^= static_cast<char>(0x01u); // flip 1 bit in orig_md5
            uint32_t const new_crc =
                detail::crc32_ieee(reinterpret_cast<const uint8_t *>(bad_corr.data() + cfoff), 57u);
            set_le32(bad_corr, cfoff + 57u, new_crc);

            std::istringstream mi(main_s), ci(bad_corr);
            TakxDecodeOptions dopts;
            dopts.verify_only = true;
            CHECK_THROWS_CONTAINS(TakxCodec::decode_stream(mi, nullptr, dopts, &ci),
                                  "hybrid lossless MD5 verification FAILED");
        }
    }

    // 2. Normal .takx with stale footer MD5 (CRC repaired) rejected by default decode_stream.
    {
        std::istringstream wi(wav);
        std::ostringstream to;
        TakxConfig cfg;
        cfg.preset = 0;
        cfg.threads = 1;
        cfg.write_md5 = true;
        (void)TakxCodec::encode_stream(wi, to, cfg, wav.size());

        std::string bad_md5 = to.str();
        size_t const foff = bad_md5.size() - 49u;
        bad_md5[foff + 25u] ^= static_cast<char>(0xFFu);
        uint32_t const new_crc = detail::crc32_ieee(reinterpret_cast<const uint8_t *>(bad_md5.data() + foff), 41u);
        set_le32(bad_md5, foff + 41u, new_crc);

        std::istringstream mi(bad_md5);
        std::ostringstream wo;
        TakxDecodeOptions dopts; // default verify_md5 == true
        CHECK_THROWS_CONTAINS(TakxCodec::decode_stream(mi, &wo, dopts), "MD5 verification FAILED");
    }

    // 3. Audio frame CRC is verified BEFORE frame header checks (start_sample/n_samples).
    {
        std::istringstream wi(wav);
        std::ostringstream to;
        TakxConfig cfg;
        cfg.preset = 0;
        cfg.threads = 1;
        cfg.wave_metadata_mode = 0;
        cfg.write_seek_table = false;
        (void)TakxCodec::encode_stream(wi, to, cfg, wav.size());

        std::string bad = to.str();
        // Frame 0 starts right at offset 34 (after header): [type=0x10][len:8][f_start:8][f_n:4]...
        CHECK_EQ(static_cast<uint8_t>(bad[34]), uint8_t{0x10});
        // Corrupt f_start WITHOUT repairing CRC -> must report CRC mismatch, not non-contiguous!
        bad[34 + 9] ^= static_cast<char>(0x01u);
        std::istringstream mi(bad);
        TakxDecodeOptions dopts;
        dopts.verify_only = true;
        CHECK_THROWS_CONTAINS(TakxCodec::decode_stream(mi, nullptr, dopts), "audio frame CRC-32 mismatch");
    }
}

TEST_CASE("range_decode_integrity_and_fallback_and_write_errors") {
    using namespace takx;

    // 24576 samples at preset 0 (8192 samples/frame) => 3 frames + SeekTable.
    std::string const wav = build_wav_s16_stereo(44100u, 24576u);
    std::istringstream wi(wav);
    std::ostringstream to;
    TakxConfig cfg;
    cfg.preset = 0;
    cfg.threads = 1;
    cfg.wave_metadata_mode = 0;
    cfg.write_seek_table = true;
    (void)TakxCodec::encode_stream(wi, to, cfg, wav.size());
    std::string const valid = to.str();

    std::istringstream insp_in(valid);
    TakxStreamInfo info = TakxCodec::inspect_stream(insp_in);
    CHECK_EQ(info.seek_table.size(), size_t{3});

    // Helper: expected PCM slice for [4000, 12000).
    std::string expected_slice;
    {
        std::istringstream mi(valid);
        std::ostringstream wo;
        TakxDecodeOptions dopts;
        dopts.has_range = true;
        dopts.start_sample = 4000u;
        dopts.has_end_sample = true;
        dopts.end_sample = 12000u;
        auto r = TakxCodec::decode_stream(mi, &wo, dopts);
        CHECK_EQ(r.decoded_samples, uint64_t{8000});
        expected_slice = wo.str();
    }

    // (a) Flip type byte of AudioFrame 1 inside range to unknown 0x77 -> must throw.
    {
        std::string m = valid;
        size_t const f1_off = static_cast<size_t>(info.seek_table[1].file_offset);
        m[f1_off] = static_cast<char>(0x77u);
        std::istringstream mi(m);
        std::ostringstream wo;
        TakxDecodeOptions dopts;
        dopts.has_range = true;
        dopts.start_sample = 4000u;
        dopts.has_end_sample = true;
        dopts.end_sample = 12000u;
        CHECK_THROWS_CONTAINS(TakxCodec::decode_stream(mi, &wo, dopts), "unknown container chunk type");
    }

    // (b) Rewrite SeekTable entry 0 to point at frame 1 (recomputing SeekTable CRC) -> must throw.
    {
        std::string m = valid;
        size_t const st_off = static_cast<size_t>(info.seek_table_offset);
        uint64_t const st_len = get_le64(m, st_off + 1u);
        // SeekTable payload: [count:4][base_off:8][delta0:4][ns0:2]...
        set_le64(m, st_off + 9u + 4u, info.seek_table[1].file_offset);
        uint32_t const new_crc =
            detail::crc32_chunk(0x02u, st_len, reinterpret_cast<const uint8_t *>(m.data() + st_off + 9u));
        set_le32(m, st_off + 9u + static_cast<size_t>(st_len), new_crc);

        std::istringstream mi(m);
        std::ostringstream wo;
        TakxDecodeOptions dopts;
        dopts.has_range = true;
        dopts.start_sample = 4000u;
        dopts.has_end_sample = true;
        dopts.end_sample = 12000u;
        CHECK_THROWS_CONTAINS(TakxCodec::decode_stream(mi, &wo, dopts), "seek range missed start sample");
    }

    // (c) Remove last frame and keep footer total_samples=24576 -> range reaching end must throw.
    {
        size_t const f2_off = static_cast<size_t>(info.seek_table[2].file_offset);
        std::string m = valid.substr(0u, f2_off);
        std::string footer = valid.substr(valid.size() - 49u);
        set_le64(footer, 17u, 0ULL); // clear seek_table_offset so linear scan runs
        uint32_t const fcrc = detail::crc32_ieee(reinterpret_cast<const uint8_t *>(footer.data()), 41u);
        set_le32(footer, 41u, fcrc);
        m.append(footer);

        std::istringstream mi(m);
        std::ostringstream wo;
        TakxDecodeOptions dopts;
        dopts.has_range = true;
        dopts.start_sample = 12000u;
        dopts.has_end_sample = true;
        dopts.end_sample = 24576u;
        CHECK_THROWS_CONTAINS(TakxCodec::decode_stream(mi, &wo, dopts), "truncated stream before end of seek range");
    }

    // (d) SeekTable PayloadLength exceeding file AND SeekTableOffset = UINT64_MAX both fall back cleanly to linear
    // scan.
    {
        // Truncate SeekTable length upward (still valid frames before it).
        std::string m1 = valid;
        size_t const st_off = static_cast<size_t>(info.seek_table_offset);
        set_le64(m1, st_off + 1u, 1000000ULL);
        std::istringstream mi1(m1);
        std::ostringstream wo1;
        TakxDecodeOptions dopts;
        dopts.has_range = true;
        dopts.start_sample = 4000u;
        dopts.has_end_sample = true;
        dopts.end_sample = 12000u;
        auto r1 = TakxCodec::decode_stream(mi1, &wo1, dopts);
        CHECK_EQ(r1.decoded_samples, uint64_t{8000});
        CHECK_EQ(wo1.str(), expected_slice);

        // Footer SeekTableOffset = UINT64_MAX (previously wrapped offset + 13 < fsize).
        std::string m2 = valid;
        size_t const foff = m2.size() - 49u;
        set_le64(m2, foff + 17u, std::numeric_limits<uint64_t>::max());
        uint32_t const fcrc = detail::crc32_ieee(reinterpret_cast<const uint8_t *>(m2.data() + foff), 41u);
        set_le32(m2, foff + 41u, fcrc);
        std::istringstream mi2(m2);
        std::ostringstream wo2;
        auto r2 = TakxCodec::decode_stream(mi2, &wo2, dopts);
        CHECK_EQ(r2.decoded_samples, uint64_t{8000});
        CHECK_EQ(wo2.str(), expected_slice);
    }

    // (e) inspect_stream rejects a 65 MiB TagMeta length field (App1-B6 / App2-B7).
    {
        std::string m = valid.substr(0u, 34u);
        m.push_back(static_cast<char>(0x03u)); // TagMeta
        put_le64(m, 65ULL * 1024ULL * 1024ULL);
        std::istringstream mi(m);
        CHECK_THROWS_CONTAINS(TakxCodec::inspect_stream(mi), "metadata chunk too large");
    }

    // (f) Output stream write error is not silently cleared on decode_stream exit (both sequential & --seek).
    {
        FailingBuf fb;
        fb.limit = 44u; // allows WAV header, fails on PCM / flush
        std::ostream bad_out(&fb);
        std::istringstream mi(valid);
        TakxDecodeOptions dopts;
        dopts.verify_only = false;
        CHECK_THROWS_CONTAINS(TakxCodec::decode_stream(mi, &bad_out, dopts), "write error");

        // A2-06: range (--seek) path write error check
        FailingBuf fb_seek;
        fb_seek.limit = 44u;
        std::ostream bad_seek_out(&fb_seek);
        std::istringstream mi_seek(valid);
        TakxDecodeOptions sopts;
        sopts.verify_only = false;
        sopts.has_range = true;
        sopts.start_sample = 4000u;
        sopts.has_end_sample = true;
        sopts.end_sample = 12000u;
        CHECK_THROWS_CONTAINS(TakxCodec::decode_stream(mi_seek, &bad_seek_out, sopts), "write error");
    }
}

TEST_CASE("det_math_accuracy_and_simd_double_bit_identity") {
    using namespace takx::det;

    // 1. Exact power-of-2 integer exponents and subnormal handling.
    CHECK_EQ(floor_log2_pos(1.0), 0);
    CHECK_EQ(ceil_log2_pos(1.0), 0);
    CHECK_EQ(floor_log2_pos(8.0), 3);
    CHECK_EQ(ceil_log2_pos(8.0), 3);
    CHECK_EQ(floor_log2_pos(8.5), 3);
    CHECK_EQ(ceil_log2_pos(8.5), 4);
    CHECK_EQ(floor_log2_pos(0.25), -2);
    CHECK_EQ(ceil_log2_pos(0.25), -2);
    CHECK_EQ(floor_log2_pos(0x1.0p-1050), -1050);
    CHECK_EQ(ceil_log2_pos(0x1.0p-1050), -1050);
    CHECK_EQ(det_log2(4096.0), 12.0);
    CHECK_EQ(det_log2(0.03125), -5.0);
    CHECK_EQ(det_exp2(10.0), 1024.0);
    CHECK_EQ(det_exp2(-12.0), 1.0 / 4096.0);

    // 2. Transcendental accuracy (< 1e-12 vs C++ runtime libm) over realistic codec ranges.
    const double pos_vals[] = {1.0e-9,     1.0e-4,      0.25, 0.5,       0.70710678, 1.0,
                               1.41421356, 2.718281828, 10.0, 1234.5678, 1.0e12};
    for (double x : pos_vals) {
        CHECK(std::abs(det_log(x) - std::log(x)) < 1e-12 * std::max(1.0, std::abs(std::log(x))));
        CHECK(std::abs(det_log2(x) - std::log2(x)) < 1e-12 * std::max(1.0, std::abs(std::log2(x))));
        CHECK(std::abs(det_log10(x) - std::log10(x)) < 1e-12 * std::max(1.0, std::abs(std::log10(x))));
    }
    const double exp_vals[] = {-20.0, -5.5, -0.69314718, -0.01, 0.0, 0.01, 0.69314718, 3.3, 15.0, 100.0};
    for (double x : exp_vals) {
        CHECK(std::abs(det_exp(x) - std::exp(x)) <= 1e-12 * std::exp(x));
        CHECK(std::abs(det_exp2(x) - std::exp2(x)) <= 1e-12 * std::exp2(x));
    }
    for (int pi = 0; pi <= 43; ++pi) {
        double const p = -8.0 + 0.37 * static_cast<double>(pi);
        CHECK(std::abs(det_pow10(p) - std::pow(10.0, p)) <= 1e-12 * std::pow(10.0, p));
    }
    CHECK(std::abs(det_pow(3.3, -0.8) - std::pow(3.3, -0.8)) < 1e-12);
    CHECK(std::abs(det_pow(0.02, -0.8) - std::pow(0.02, -0.8)) < 1e-12);

    const double trig_vals[] = {-6.28, -3.14159, -1.7, -0.5, 0.0, 0.12345, 0.785398, 1.570796, 2.5, 4.9, 6.28318};
    for (double x : trig_vals) {
        CHECK(std::abs(det_sin(x) - std::sin(x)) < 1e-12);
        CHECK(std::abs(det_cos(x) - std::cos(x)) < 1e-12);
    }
    const double atan_vals[] = {-100.0, -3.2, -1.0, -0.5, -0.1, 0.0, 0.1, 0.27, 0.5, 1.0, 3.2, 100.0};
    for (double x : atan_vals) {
        CHECK(std::abs(det_atan(x) - std::atan(x)) < 1e-12);
    }

    // 3. rANS startup cost_q6 tables match exact std::llround(64 * (scale_bits - log2(f) + extra)).
    {
        const auto &pbank = takx::rans::get_param_ggd_bank();
        for (size_t sh = 0; sh < 4u; ++sh) {
            for (size_t sc = 0; sc < 16u; ++sc) {
                for (size_t s = 0; s < static_cast<size_t>(takx::rans::kParamSyms); ++s) {
                    uint16_t const f = takx::rans::kParamGgdFreqs[sh][sc][s];
                    double const bits = 12.0 - std::log2(static_cast<double>(f)) +
                                        static_cast<double>(s < 44u ? takx::rans::kParamExtraBitsTable[s] : 20u);
                    CHECK_EQ(pbank[sh][sc].cost_q6[s], static_cast<uint16_t>(std::llround(bits * 64.0)));
                }
            }
        }
        const auto &fbank = takx::rans::get_fast_ggd_bank();
        for (size_t sh = 0; sh < 8u; ++sh) {
            for (size_t sc = 0; sc < 24u; ++sc) {
                for (size_t s = 0; s < static_cast<size_t>(takx::rans::kFastSyms); ++s) {
                    uint16_t const f = takx::rans::kFastGgdFreqs[sh][sc][s];
                    double const bits = 11.0 - std::log2(static_cast<double>(f)) +
                                        static_cast<double>(s < 24u ? takx::rans::kFastExtraBitsTable[s] : 18u);
                    CHECK_EQ(fbank[sh][sc].cost_q6[s], static_cast<uint16_t>(std::llround(bits * 64.0)));
                }
            }
        }
    }

    // 4. Default SIMD vs scalar 0-ULP bit-for-bit equality for all double-precision encoder kernels.
    const int lengths[] = {0, 1, 2, 3, 4, 5, 7, 15, 64, 137};
    for (int n : lengths) {
        std::vector<double> f(static_cast<size_t>(n));
        std::vector<double> b(static_cast<size_t>(n));
        std::vector<double> w(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i) {
            double const fi = static_cast<double>((i * 17) % 97) * 0.125 - 6.0;
            double const bi = static_cast<double>((i * 31) % 89) * 0.125 - 5.5;
            f[static_cast<size_t>(i)] = fi;
            b[static_cast<size_t>(i)] = bi;
            w[static_cast<size_t>(i)] = 0.25 + static_cast<double>(i % 11) * 0.075;
        }

        auto eq_double_vec = [&](const std::vector<double> &a_vec, const std::vector<double> &b_vec) {
            CHECK_EQ(a_vec.size(), b_vec.size());
            for (size_t i = 0; i < a_vec.size(); ++i) {
                CHECK_EQ(std::bit_cast<uint64_t>(a_vec[i]), std::bit_cast<uint64_t>(b_vec[i]));
            }
        };

        // autocorr_range_d_simd
        if (n >= 17) {
            std::vector<double> r_simd(17u, 0.0);
            std::vector<double> r_scal(17u, 0.0);
            {
                ScopedSimdToggle const t(false);
                takx::simd::autocorr_range_d_simd(f.data(), n, r_simd.data(), 0, 16);
            }
            {
                ScopedSimdToggle const t(true);
                takx::simd::autocorr_range_d_simd(f.data(), n, r_scal.data(), 0, 16);
            }
            eq_double_vec(r_simd, r_scal);
        }

        // burg_dot_d_simd (unweighted and weighted)
        double num_simd = 0.0, den_simd = 0.0, num_scal = 0.0, den_scal = 0.0;
        {
            ScopedSimdToggle const t(false);
            takx::simd::burg_dot_d_simd(f.data(), b.data(), nullptr, n, num_simd, den_simd);
        }
        {
            ScopedSimdToggle const t(true);
            takx::simd::burg_dot_d_simd(f.data(), b.data(), nullptr, n, num_scal, den_scal);
        }
        CHECK_EQ(std::bit_cast<uint64_t>(num_simd), std::bit_cast<uint64_t>(num_scal));
        CHECK_EQ(std::bit_cast<uint64_t>(den_simd), std::bit_cast<uint64_t>(den_scal));

        {
            ScopedSimdToggle const t(false);
            takx::simd::burg_dot_d_simd(f.data(), b.data(), w.data(), n, num_simd, den_simd);
        }
        {
            ScopedSimdToggle const t(true);
            takx::simd::burg_dot_d_simd(f.data(), b.data(), w.data(), n, num_scal, den_scal);
        }
        CHECK_EQ(std::bit_cast<uint64_t>(num_simd), std::bit_cast<uint64_t>(num_scal));
        CHECK_EQ(std::bit_cast<uint64_t>(den_simd), std::bit_cast<uint64_t>(den_scal));

        // burg_update_d_simd
        std::vector<double> f_simd = f;
        std::vector<double> b_simd = b;
        std::vector<double> f_scal = f;
        std::vector<double> b_scal = b;
        double sq_simd = 0.0;
        double sq_scal = 0.0;
        {
            ScopedSimdToggle const t(false);
            sq_simd = takx::simd::burg_update_d_simd(f_simd.data(), b.data(), b_simd.data(), n, -0.3125);
        }
        {
            ScopedSimdToggle const t(true);
            sq_scal = takx::simd::burg_update_d_simd(f_scal.data(), b.data(), b_scal.data(), n, -0.3125);
        }
        CHECK_EQ(std::bit_cast<uint64_t>(sq_simd), std::bit_cast<uint64_t>(sq_scal));
        if (n > 0) {
            eq_double_vec(f_simd, f_scal);
            eq_double_vec(b_simd, b_scal);
        }
    }
}

TEST_CASE("encoder_work_counter_deterministic_across_threads_and_simd") {
    using namespace takx;

    // 16384 stereo frames of correlated multi-tone + LCG noise to exercise LPC, polish, NLMS, and rANS.
    constexpr uint32_t kSr = 44100u;
    constexpr uint32_t kFrames = 16384u;
    constexpr uint32_t kDataBytes = kFrames * 4u;
    std::string wav;
    wav.reserve(44u + kDataBytes);
    wav.append("RIFF", 4);
    put_le32(wav, 36u + kDataBytes);
    wav.append("WAVEfmt ", 8);
    put_le32(wav, 16u);
    put_le16(wav, 1u);
    put_le16(wav, 2u);
    put_le32(wav, kSr);
    put_le32(wav, kSr * 4u);
    put_le16(wav, 4u);
    put_le16(wav, 16u);
    wav.append("data", 4);
    put_le32(wav, kDataBytes);

    uint32_t rng = 0x9E3779B9u;
    for (uint32_t i = 0; i < kFrames; ++i) {
        rng = rng * 1664525u + 1013904223u;
        int32_t const n0 = static_cast<int32_t>(static_cast<int16_t>(rng >> 16)) / 24;
        rng = rng * 1664525u + 1013904223u;
        int32_t const n1 = static_cast<int32_t>(static_cast<int16_t>(rng >> 16)) / 32;
        double const ph = 6.28318530717958647692 * 330.0 * static_cast<double>(i) / static_cast<double>(kSr);
        double const ph2 = 6.28318530717958647692 * 1470.0 * static_cast<double>(i) / static_cast<double>(kSr);
        int32_t const l = static_cast<int32_t>(std::llround(9000.0 * std::sin(ph) + 3500.0 * std::cos(ph2))) + n0;
        int32_t const r =
            static_cast<int32_t>(std::llround(8100.0 * std::sin(ph - 0.12) + 2900.0 * std::cos(ph2))) + n0 / 2 + n1;
        put_le16(wav, static_cast<uint16_t>(static_cast<int16_t>(std::clamp(l, -32768, 32767))));
        put_le16(wav, static_cast<uint16_t>(static_cast<int16_t>(std::clamp(r, -32768, 32767))));
    }

    auto run_enc = [&](int threads, bool disable_simd, std::string &out_bytes) -> TakxEncodeResult {
        struct ScopedTakxDisable {
            bool prev;
            explicit ScopedTakxDisable(bool d) noexcept : prev(takx::simd::simd_disabled()) {
                takx::simd::set_simd_disabled(d);
            }
            ~ScopedTakxDisable() noexcept { takx::simd::set_simd_disabled(prev); }
        } guard(disable_simd);
        ScopedSimdToggle const decomp_guard(disable_simd);

        std::istringstream wi(wav);
        std::ostringstream to;
        TakxConfig cfg;
        cfg.preset = 3;
        cfg.threads = threads;
        auto res = TakxCodec::encode_stream(wi, to, cfg, wav.size());
        out_bytes = to.str();
        return res;
    };

    std::string b1, b2, b3;
    TakxEncodeResult const r1 = run_enc(1, false, b1);
    TakxEncodeResult const r2 = run_enc(4, false, b2);
    TakxEncodeResult const r3 = run_enc(1, true, b3);

    CHECK(r1.enc_work.total_macs() > 0ULL);
    CHECK(r1.enc_work.lpc_search_macs > 0ULL);
    CHECK(r1.enc_work.parcor_polish_macs > 0ULL);
    CHECK(r1.enc_work.nlms_macs > 0ULL);
    CHECK(r1.enc_work.rans_candidates > 0ULL);
    CHECK(r1.enc_work.rans_eval_samples > 0ULL);
    CHECK(r1.enc_work.rans_plan_calls > 0ULL);
    CHECK(r1.enc_work.rans_plan_ops > 0ULL);
    CHECK(r1.enc_work.total_candidates() > 0ULL);

    CHECK(r1.enc_work == r2.enc_work);
    CHECK(r1.enc_work == r3.enc_work);
    CHECK_EQ(b1, b2);
    CHECK_EQ(b1, b3);
}

TEST_CASE("lpc_fwd_i32_and_irls_and_nlms_encode_range_simd_parity") {
    using namespace takx::detail;
    struct ScopedTakxSimd {
        bool prev;
        explicit ScopedTakxSimd(bool disable) noexcept : prev(takx::simd::simd_disabled()) {
            takx::simd::set_simd_disabled(disable);
        }
        ~ScopedTakxSimd() noexcept { takx::simd::set_simd_disabled(prev); }
    };

    // 1. Forward LPC i32 (24-bit & 30-bit inputs + large !fits_i16 coefficients + RangeClamp).
    for (int const P : {1, 4, 7, 16, 32, 63, 128}) {
        int const total = P + 100 + (P % 19);
        int const pos = P;
        int const sf_len = total - pos;
        std::vector<int64_t> x(static_cast<size_t>(total), 0);
        uint32_t rng = 0x27010000u + static_cast<uint32_t>(P) * 97u;
        for (int i = 0; i < total; ++i) {
            rng = rng * 1664525u + 1013904223u;
            int32_t const s = static_cast<int32_t>(rng) >> 8; // 24-bit signed
            x[static_cast<size_t>(i)] = static_cast<int64_t>(s);
        }
        for (bool const big_coeff : {false, true}) {
            ExpandedLpc lpc{};
            lpc.order = P;
            lpc.qbits = 15;
            lpc.fits_i16 = !big_coeff;
            lpc.c_rev32.fill(0);
            lpc.c_rev16.fill(0);
            int64_t sum_abs = 0;
            for (int j = 0; j < P; ++j) {
                rng = rng * 1664525u + 1013904223u;
                int32_t c = static_cast<int32_t>(static_cast<int16_t>(rng >> 16)) / 8;
                if (big_coeff && j == P - 1) c = 40000;
                lpc.c_rev32[static_cast<size_t>(j)] = c;
                lpc.c_rev16[static_cast<size_t>(j)] = static_cast<int16_t>(std::clamp(c, -32768, 32767));
                sum_abs += std::abs(static_cast<int64_t>(c));
            }
            lpc.sum_abs = sum_abs;
            for (bool const clamp_on : {false, true}) {
                RangeClamp const cl{clamp_on, -8388608LL, 8388607LL};
                std::vector<int64_t> out_simd(static_cast<size_t>(sf_len), 0);
                std::vector<int64_t> out_scal(static_cast<size_t>(sf_len), 0);
                bool ok_s = false, ok_c = false;
                {
                    ScopedTakxSimd const g(false);
                    ok_s = apply_expanded_lpc_fwd_at(x.data(), pos, sf_len, lpc, 0, cl, out_simd.data());
                }
                {
                    ScopedTakxSimd const g(true);
                    ok_c = apply_expanded_lpc_fwd_at(x.data(), pos, sf_len, lpc, 0, cl, out_scal.data());
                }
                CHECK_EQ(ok_s, ok_c);
                CHECK(out_simd == out_scal);
            }
        }
    }

    // 2. Covariance IRLS-L1 (step=1 and step=2 via direct helper + compute_cov_irls_lpc).
    for (int const P : {4, 12, 23, 31, 32}) {
        int const n_rows = 513;
        std::vector<double> x(static_cast<size_t>(n_rows + P), 0.0);
        std::vector<double> y(static_cast<size_t>(n_rows), 0.0);
        std::vector<double> a(static_cast<size_t>(P), 0.0);
        uint32_t rng = 0x27020000u + static_cast<uint32_t>(P) * 31u;
        for (double &v : x) {
            rng = rng * 1664525u + 1013904223u;
            v = static_cast<double>(static_cast<int32_t>(rng) >> 10);
        }
        for (double &v : y) {
            rng = rng * 1664525u + 1013904223u;
            v = static_cast<double>(static_cast<int32_t>(rng) >> 10);
        }
        for (int j = 0; j < P; ++j) {
            rng = rng * 1664525u + 1013904223u;
            a[static_cast<size_t>(j)] = static_cast<double>(static_cast<int16_t>(rng >> 16)) / 65536.0;
        }
        for (int const step : {1, 2}) {
            std::vector<double> es(static_cast<size_t>(n_rows), 0.0), ec(static_cast<size_t>(n_rows), 0.0);
            std::vector<double> Gs(static_cast<size_t>(P * P), 0.0), Gc(static_cast<size_t>(P * P), 0.0);
            std::vector<double> rs(static_cast<size_t>(P), 0.0), rc(static_cast<size_t>(P), 0.0);
            int cs = 0, cc = 0;
            double ss = 0.0, sc = 0.0;
            {
                ScopedTakxSimd const g(false);
                ss = irls_eval_err_f64(x.data(), y.data(), -1.0, n_rows, step, P, a.data(), es.data(), cs);
                irls_accum_gram_f64(x.data(), y.data(), -1.0, es.data(), n_rows, step, P, 1.5, Gs.data(), rs.data());
            }
            {
                ScopedTakxSimd const g(true);
                sc = irls_eval_err_f64(x.data(), y.data(), -1.0, n_rows, step, P, a.data(), ec.data(), cc);
                irls_accum_gram_f64(x.data(), y.data(), -1.0, ec.data(), n_rows, step, P, 1.5, Gc.data(), rc.data());
            }
            auto dbl_vec_bit_eq = [](const std::vector<double> &a, const std::vector<double> &b) {
                if (a.size() != b.size()) return false;
                for (size_t i = 0; i < a.size(); ++i) {
                    if (std::bit_cast<uint64_t>(a[i]) != std::bit_cast<uint64_t>(b[i])) return false;
                }
                return true;
            };
            CHECK_EQ(cs, cc);
            CHECK_EQ(std::bit_cast<uint64_t>(ss), std::bit_cast<uint64_t>(sc));
            CHECK(dbl_vec_bit_eq(es, ec));
            CHECK(dbl_vec_bit_eq(Gs, Gc));
            CHECK(dbl_vec_bit_eq(rs, rc));
        }
    }

    // 3. run_huber_nlms_encode_range SIMD vs scalar across tap_code 0..7, B=1/4/8, fast/slow shift, leak.
    for (uint8_t const tc :
         {uint8_t{0}, uint8_t{1}, uint8_t{2}, uint8_t{3}, uint8_t{4}, uint8_t{5}, uint8_t{6}, uint8_t{7}}) {
        int const T = kHuberTaps[tc];
        bool const is_cross = (tc >= 6u);
        int const len = 133;
        std::vector<int64_t> sig(static_cast<size_t>(len), 0), par(static_cast<size_t>(len), 0);
        uint32_t rng = 0x27030000u + static_cast<uint32_t>(tc) * 53u;
        for (int i = 0; i < len; ++i) {
            rng = rng * 1664525u + 1013904223u;
            sig[static_cast<size_t>(i)] = static_cast<int16_t>(rng >> 16);
            rng = rng * 1664525u + 1013904223u;
            par[static_cast<size_t>(i)] = static_cast<int16_t>(rng >> 16);
        }
        for (uint8_t const bc : {uint8_t{0}, uint8_t{1}}) {
            HuberNlmsStage st{};
            st.tap_code = tc;
            st.mu_code = 3u;
            st.init_reg_code = 2u;
            st.huber_code = 2u;
            st.shift_s = (bc == 0u) ? 4 : 15;
            st.leak = (bc == 1u);
            std::vector<int16_t> reg;
            uint64_t init_E = 0ULL;
            prepare_huber_nlms_reg(is_cross ? par.data() : sig.data(), len, T, is_cross, st.shift_s, reg, init_E);
            HuberNlmsState ss{}, sc{};
            ss.E = sc.E = init_E;
            ss.err_ema = sc.err_ema = 256ULL;
            std::vector<int64_t> os(static_cast<size_t>(len), 0), oc(static_cast<size_t>(len), 0);
            int const mid = 64;
            {
                ScopedTakxSimd const g(false);
                run_huber_nlms_encode_range(sig.data(), reg.data(), os.data(), 0, mid, len, st, ss);
                run_huber_nlms_encode_range(sig.data(), reg.data(), os.data(), mid, len, len, st, ss);
            }
            {
                ScopedTakxSimd const g(true);
                run_huber_nlms_encode_range(sig.data(), reg.data(), oc.data(), 0, mid, len, st, sc);
                run_huber_nlms_encode_range(sig.data(), reg.data(), oc.data(), mid, len, len, st, sc);
            }
            CHECK(os == oc);
            CHECK_EQ(ss.E, sc.E);
            CHECK_EQ(ss.err_ema, sc.err_ema);
            CHECK_EQ(std::memcmp(ss.w, sc.w, sizeof(ss.w)), 0);
        }
    }

    // 4. compute_autocorr_fft SIMD vs scalar 0-ULP bit-exact parity (both direct and FFT paths).
    for (int const len : {16, 65, 512, 2048, 8193}) {
        int const max_lag = std::min(252, len - 1);
        std::vector<double> x(static_cast<size_t>(len), 0.0);
        uint32_t rng = 0x27040000u + static_cast<uint32_t>(len) * 17u;
        for (double &v : x) {
            rng = rng * 1664525u + 1013904223u;
            v = static_cast<double>(static_cast<int32_t>(rng) >> 9);
        }
        std::vector<double> rs(static_cast<size_t>(max_lag) + 1u, 0.0);
        std::vector<double> rc(static_cast<size_t>(max_lag) + 1u, 0.0);
        {
            ScopedTakxSimd const g(false);
            compute_autocorr_fft(x.data(), len, max_lag, rs.data());
        }
        {
            ScopedTakxSimd const g(true);
            compute_autocorr_fft(x.data(), len, max_lag, rc.data());
        }
        for (size_t i = 0; i < rs.size(); ++i) {
            CHECK_EQ(std::bit_cast<uint64_t>(rs[i]), std::bit_cast<uint64_t>(rc[i]));
        }
    }

    // 5. try_expand_parcor_levinson fast int64 vs Int128 fallback (including alternating max-|K| growth & overflow).
    {
        std::vector<int32_t> q_zero(32, 0);
        q_zero[0] = 200;
        q_zero[15] = -50;
        ExpandedLpc e1{};
        CHECK(try_expand_parcor_levinson(q_zero, 1u, true, e1, 15));
        CHECK_EQ(e1.order, 16);

        // Alternating extreme reflection coefficients force |a[j]| past 2^45 into Int128 fallback and then 2^48 reject.
        std::vector<int32_t> q_ext(64, 0);
        for (int m = 0; m < 64; ++m) {
            int32_t const lim = parcor_code_limit(m, 2u);
            q_ext[static_cast<size_t>(m)] = ((m & 1) == 0) ? -lim : lim;
        }
        ExpandedLpc e2{};
        CHECK(!try_expand_parcor_levinson(q_ext, 2u, false, e2, 15));
        CHECK_EQ(e2.order, 0);
    }
}

TEST_CASE("huber_nlms_resumable_prefix_bit_identical") {
    using namespace takx::detail;

    for (int const kLen : {192, 197}) {
        int const prefix_len = std::max(64, (kLen / 8) & ~7);
        std::vector<int64_t> sig(static_cast<size_t>(kLen), 0), par(static_cast<size_t>(kLen), 0);
        uint32_t rng = 0x51A7F00Du + static_cast<uint32_t>(kLen);
        for (int i = 0; i < kLen; ++i) {
            rng = rng * 1664525u + 1013904223u;
            sig[static_cast<size_t>(i)] = static_cast<int16_t>(rng >> 16);
            rng = rng * 1664525u + 1013904223u;
            par[static_cast<size_t>(i)] = static_cast<int16_t>(rng >> 16);
        }
        for (uint8_t tc = 0; tc < 8u; ++tc) {
            int const T = kHuberTaps[tc];
            bool const is_cross = kHuberIsCross[tc];
            for (uint8_t bc = 0; bc <= 1u; ++bc) {
                for (bool leak : {false, true}) {
                    for (int8_t sh : {int8_t{-2}, int8_t{0}, int8_t{4}, int8_t{16}}) {
                        HuberNlmsStage st{};
                        st.tap_code = tc;
                        st.mu_code = 4u;
                        st.batch_code = bc;
                        st.leak = leak;
                        st.shift_s = sh;
                        st.huber_code = (bc == 0u) ? 0u : 4u;
                        st.init_reg_code = 3u;
                        const int64_t *pp = is_cross ? par.data() : nullptr;

                        for (bool disable_simd : {false, true}) {
                            struct ScopedTakxDisable {
                                bool prev;
                                explicit ScopedTakxDisable(bool d) noexcept : prev(takx::simd::simd_disabled()) {
                                    takx::simd::set_simd_disabled(d);
                                }
                                ~ScopedTakxDisable() noexcept { takx::simd::set_simd_disabled(prev); }
                            } guard(disable_simd);

                            std::vector<int64_t> ref_out(static_cast<size_t>(kLen));
                            run_huber_nlms(true, sig.data(), ref_out.data(), kLen, st, pp);

                            std::vector<int16_t> reg;
                            uint64_t init_E = 0ULL;
                            prepare_huber_nlms_reg(is_cross ? pp : sig.data(), kLen, T, is_cross, static_cast<int>(sh),
                                                   reg, init_E);

                            std::vector<int64_t> split_out(static_cast<size_t>(kLen));
                            HuberNlmsState state{};
                            state.E = init_E;
                            run_huber_nlms_encode_range(sig.data(), reg.data(), split_out.data(), 0, prefix_len, kLen,
                                                        st, state);
                            run_huber_nlms_encode_range(sig.data(), reg.data(), split_out.data(), prefix_len, kLen,
                                                        kLen, st, state);

                            CHECK(split_out == ref_out);
                        }
                    }
                }
            }
        }
    }
}

TEST_CASE("rans_cost_table_single_winner_roundtrip") {
    using namespace takx::rans;

    std::vector<int> const lengths{37, 128, 300, 1024, 2048};
    for (int len : lengths) {
        std::vector<int64_t> par(static_cast<size_t>(len), 0);
        std::vector<int64_t> res_lap(static_cast<size_t>(len), 0);
        std::vector<int64_t> res_sparse(static_cast<size_t>(len), 0);
        std::vector<int64_t> res_small(static_cast<size_t>(len), 0);
        uint32_t rng = 0xA11CE42u + static_cast<uint32_t>(len);
        for (int i = 0; i < len; ++i) {
            rng = rng * 1664525u + 1013904223u;
            int64_t const a = static_cast<int64_t>((rng >> 20) & 0x3FFu);
            par[static_cast<size_t>(i)] = ((rng & 1u) != 0u) ? a : -a;
            int64_t const b = static_cast<int64_t>((rng >> 18) & 0xFFu);
            res_lap[static_cast<size_t>(i)] = ((rng & 2u) != 0u) ? (b / 2) : -(b / 2);
            res_sparse[static_cast<size_t>(i)] = ((i % 7) == 0) ? ((rng & 4u) ? 512LL : -512LL) : 0LL;
            int64_t const c = static_cast<int64_t>((rng >> 28) & 3u);
            res_small[static_cast<size_t>(i)] = ((rng & 8u) != 0u) ? c : -c;
        }

        for (int preset : {0, 1, 2, 3, 4}) {
            for (const auto *arr : {&res_lap, &res_sparse, &res_small}) {
                const int64_t *pp = (preset >= 1) ? par.data() : nullptr;
                uint64_t trials = 0ULL;
                uint64_t samples = 0ULL;
                std::vector<uint8_t> const enc = encode_residuals(arr->data(), len, preset, pp, &trials, &samples);
                CHECK_EQ(trials, uint64_t{1});
                CHECK_EQ(samples, static_cast<uint64_t>(len));

                std::vector<int64_t> dec(static_cast<size_t>(len), 0);
                decode_residuals(enc, dec.data(), len, pp);
                CHECK(dec == *arr);
            }
        }
    }
}

TEST_CASE("fft_autocorr_matches_direct_all_sizes") {
    std::vector<int> const lengths{17, 64, 255, 1024, 4096, 8192};
    for (int len : lengths) {
        std::vector<int> lags{0, 4, std::min(64, len - 1), std::min(512, len - 1), std::min(2048, len - 1)};
        lags.erase(std::unique(lags.begin(), lags.end()), lags.end());

        std::vector<double> tone(static_cast<size_t>(len), 0.0);
        std::vector<double> impulse(static_cast<size_t>(len), 0.0);
        std::vector<double> rng24(static_cast<size_t>(len), 0.0);
        std::vector<double> zeros(static_cast<size_t>(len), 0.0);

        uint32_t rng = 0x5EED1234u + static_cast<uint32_t>(len);
        for (int i = 0; i < len; ++i) {
            tone[static_cast<size_t>(i)] = 12000.0 * takx::det::det_sin(0.11 * static_cast<double>(i)) +
                                           4500.0 * takx::det::det_cos(0.37 * static_cast<double>(i));
            rng = rng * 1664525u + 1013904223u;
            rng24[static_cast<size_t>(i)] = static_cast<double>(static_cast<int32_t>(rng) >> 8);
        }
        impulse[0] = 32767.0;
        if (len > 19) impulse[19] = -16384.0;
        if (len > 200) impulse[200] = 8192.0;

        for (int max_lag : lags) {
            for (const auto *sig : {&tone, &impulse, &rng24, &zeros}) {
                std::vector<double> ref(static_cast<size_t>(max_lag) + size_t{1}, 0.0);
                std::vector<double> got(static_cast<size_t>(max_lag) + size_t{1}, 0.0);
                takx::simd::autocorr_range_d_simd(sig->data(), len, ref.data(), 0, max_lag);
                takx::detail::compute_autocorr_fft(sig->data(), len, max_lag, got.data());

                double const r0 = ref[0];
                for (int k = 0; k <= max_lag; ++k) {
                    if (r0 <= 0.0) {
                        CHECK(got[static_cast<size_t>(k)] == 0.0);
                    } else {
                        double const diff = std::abs(got[static_cast<size_t>(k)] - ref[static_cast<size_t>(k)]);
                        CHECK(diff / r0 < 1e-9);
                        if (std::abs(ref[static_cast<size_t>(k)]) > 1e-6 * r0) {
                            CHECK(diff / std::abs(ref[static_cast<size_t>(k)]) < 1e-9);
                        }
                    }
                }
            }
        }
    }
}

TEST_CASE("channel_plan_cache_bit_identical_stereo") {
    using namespace takx::detail;
    int constexpr kN = 4096;
    std::vector<int64_t> ch0(kN), ch1_a(kN), ch1_b(kN);
    uint32_t rng = 0xCAFEBABEu;
    for (int i = 0; i < kN; ++i) {
        rng = rng * 1664525u + 1013904223u;
        int64_t const s = static_cast<int64_t>(takx::det::round_bounded_i64(
                              9000.0 * takx::det::det_sin(0.05 * static_cast<double>(i)))) +
                          static_cast<int64_t>(static_cast<int32_t>(rng) >> 22);
        ch0[static_cast<size_t>(i)] = s;
        ch1_a[static_cast<size_t>(i)] = (i > 0) ? (s / 8 - ch0[static_cast<size_t>(i - 1)] / 16) : 0;
        ch1_b[static_cast<size_t>(i)] = (s / 4) - 200;
    }

    DecorrEdge edge{};
    edge.parent = 0;
    edge.child = 1;
    edge.delay = 0;
    edge.n_taps = 1;
    edge.taps[0] = 4096;

    for (int preset : {2, 3, 4}) {
        takx::TakxConfig cfg{};
        cfg.preset = preset;
        cfg.decode_complexity_lambda = (preset == 2) ? 0.30 : ((preset == 3) ? 0.12 : 0.04);
        cfg.max_decode_taps = 256;

        std::vector<std::vector<int64_t>> work_a{ch0, ch1_a};
        std::vector<std::vector<int64_t>> work_b{ch0, ch1_b};

        takx::FrameStats st_a0{}, st_b0{}, st_a1{}, st_b1{};
        size_t scr_a0 = 0, scr_b0 = 0, scr_a1 = 0, scr_b1 = 0;

        std::vector<uint8_t> const s_a0 =
            encode_candidate_topology(0u, 0u, 1u, {}, work_a, kN, cfg, 0.0, false, st_a0, &scr_a0, nullptr);
        std::vector<uint8_t> const s_b0 =
            encode_candidate_topology(0u, 0u, 4u, {edge}, work_b, kN, cfg, 0.5, true, st_b0, &scr_b0, nullptr);
        std::vector<uint8_t> const f_a0 =
            encode_candidate_topology(0u, 0u, 1u, {}, work_a, kN, cfg, 0.0, false, st_a0, nullptr, nullptr);
        std::vector<uint8_t> const f_b0 =
            encode_candidate_topology(0u, 0u, 4u, {edge}, work_b, kN, cfg, 0.5, true, st_b0, nullptr, nullptr);

        ChannelPlanCache cache;
        std::vector<uint8_t> const s_a1 =
            encode_candidate_topology(0u, 0u, 1u, {}, work_a, kN, cfg, 0.0, false, st_a1, &scr_a1, &cache);
        std::vector<uint8_t> const s_b1 =
            encode_candidate_topology(0u, 0u, 4u, {edge}, work_b, kN, cfg, 0.5, true, st_b1, &scr_b1, &cache);
        std::vector<uint8_t> const f_a1 =
            encode_candidate_topology(0u, 0u, 1u, {}, work_a, kN, cfg, 0.0, false, st_a1, nullptr, &cache);
        std::vector<uint8_t> const f_b1 =
            encode_candidate_topology(0u, 0u, 4u, {edge}, work_b, kN, cfg, 0.5, true, st_b1, nullptr, &cache);

        (void)s_a0;
        (void)s_b0;
        (void)s_a1;
        (void)s_b1;
        CHECK_EQ(scr_a1, scr_a0);
        CHECK_EQ(scr_b1, scr_b0);
        CHECK(f_a1 == f_a0);
        CHECK(f_b1 == f_b0);
    }
}

TEST_CASE("dp_choose_subframe_candidates_simd_vs_scalar_exact") {
    using namespace takx::detail;

    auto check_signal = [&](const std::vector<int64_t> &sig, int max_sf, bool fast_mode) {
        std::vector<std::vector<int>> got_simd;
        std::vector<std::vector<int>> got_scal;
        {
            ScopedSimdToggle const t(false);
            got_simd = dp_choose_subframe_candidates(sig.data(), static_cast<int>(sig.size()), max_sf, fast_mode);
        }
        {
            ScopedSimdToggle const t(true);
            got_scal = dp_choose_subframe_candidates(sig.data(), static_cast<int>(sig.size()), max_sf, fast_mode);
        }
        CHECK_EQ(got_simd.size(), got_scal.size());
        CHECK(got_simd == got_scal);
    };

    // 1. 12,288-sample 16-bit mixed silence + steep transient + sinusoid (exercises mixed active/inactive lanes).
    {
        int constexpr kN = 12288;
        std::vector<int64_t> sig(kN, 0);
        uint32_t rng = 0x13572468u;
        for (int i = 1024; i < 4096; ++i) {
            sig[static_cast<size_t>(i)] =
                static_cast<int64_t>(takx::det::round_bounded_i64(18000.0 * takx::det::det_sin(0.09 * i)));
        }
        // Pure DC / near-singular segment to trigger early Levinson-Durbin termination alongside active lanes.
        for (int i = 4096; i < 6144; ++i) {
            sig[static_cast<size_t>(i)] = 10000;
        }
        for (int i = 6144; i < 8192; ++i) {
            rng = rng * 1664525u + 1013904223u;
            sig[static_cast<size_t>(i)] = static_cast<int64_t>(static_cast<int32_t>(rng) >> 17);
        }
        check_signal(sig, 4, false);
        check_signal(sig, 4, true);
        check_signal(sig, 16, false);
    }

    // 2. 24-bit steep alternating sawtooth/impulse (stress border_r + high-order PARCOR).
    {
        int constexpr kN = 16384;
        std::vector<int64_t> sig(kN, 0);
        for (int i = 0; i < kN; ++i) {
            if (i % 512 == 0) {
                sig[static_cast<size_t>(i)] = 4000000;
            } else {
                sig[static_cast<size_t>(i)] = static_cast<int64_t>(((i * 110351) % 800001) - 400000);
            }
        }
        check_signal(sig, 6, false);
        check_signal(sig, 16, false);
    }

    // 3. 49,152-sample -p4m frame (M=96 atoms).
    {
        int constexpr kN = 49152;
        std::vector<int64_t> sig(kN, 0);
        uint32_t rng = 0xDEADBEEFu;
        for (int i = 0; i < kN; ++i) {
            rng = rng * 1664525u + 1013904223u;
            double const w = (i < 24576) ? 0.04 : 0.17;
            sig[static_cast<size_t>(i)] =
                static_cast<int64_t>(takx::det::round_bounded_i64(12000.0 * takx::det::det_sin(w * i))) +
                static_cast<int64_t>(static_cast<int32_t>(rng) >> 21);
        }
        check_signal(sig, 16, false);
    }

    // 4. All-zero frame (all lanes hit r[0] <= 1e-6).
    {
        std::vector<int64_t> zeros(8192, 0);
        check_signal(zeros, 4, false);
        check_signal(zeros, 16, false);
    }
}

TEST_CASE("phase6b_simd_differential_parity") {
    using namespace takx::detail;
    struct ScopedTakxSimd {
        bool prev;
        explicit ScopedTakxSimd(bool disable) noexcept : prev(takx::simd::simd_disabled()) {
            takx::simd::set_simd_disabled(disable);
        }
        ~ScopedTakxSimd() noexcept { takx::simd::set_simd_disabled(prev); }
    };

    auto dbl_eq = [](double a, double b) noexcept { return std::bit_cast<uint64_t>(a) == std::bit_cast<uint64_t>(b); };
    auto dbl_vec_eq = [&](const std::vector<double> &a, const std::vector<double> &b) noexcept {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            if (!dbl_eq(a[i], b[i])) return false;
        }
        return true;
    };

    // 1. burg_update_and_dot_d_simd (unweighted & weighted) vs separate burg_update_d_simd + burg_dot_d_simd.
    for (int const n : {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 11, 12, 13, 15, 16, 17, 63, 64, 65, 257}) {
        std::vector<double> f0(static_cast<size_t>(std::max(1, n)), 0.0);
        std::vector<double> b0(static_cast<size_t>(std::max(1, n)), 0.0);
        std::vector<double> w0(static_cast<size_t>(std::max(1, n)), 0.0);
        uint32_t rng = 0x6B010000u + static_cast<uint32_t>(n) * 37u;
        for (int i = 0; i < n; ++i) {
            rng = rng * 1664525u + 1013904223u;
            f0[static_cast<size_t>(i)] = static_cast<double>(static_cast<int16_t>(rng >> 16)) * 0.25;
            rng = rng * 1664525u + 1013904223u;
            b0[static_cast<size_t>(i)] = static_cast<double>(static_cast<int16_t>(rng >> 16)) * 0.25;
            rng = rng * 1664525u + 1013904223u;
            w0[static_cast<size_t>(i)] = 0.05 + static_cast<double>(rng & 0xFFu) / 256.0;
        }
        for (bool const use_w : {false, true}) {
            std::vector<double> ff = f0, bf = b0, fs = f0, bs = b0, fr = f0;
            double num_f = 0.0, den_f = 0.0, num_s = 0.0, den_s = 0.0;
            double sq_f = 0.0, sq_s = 0.0, ref_sq = 0.0;
            for (int i = 0; i < n; ++i) {
                double const fn = fr[static_cast<size_t>(i)] + (-0.375) * b0[static_cast<size_t>(i)];
                ref_sq += fn * fn;
            }
            const double *wp_next = (use_w && n > 1) ? (w0.data() + 1) : nullptr;
            {
                ScopedTakxSimd const g(false);
                sq_f = takx::simd::burg_update_and_dot_d_simd(ff.data(), b0.data(), bf.data(), wp_next, n, -0.375,
                                                              num_f, den_f);
            }
            {
                ScopedTakxSimd const g(true);
                sq_s = takx::simd::burg_update_d_simd(fs.data(), b0.data(), bs.data(), n, -0.375);
                if (n > 1) takx::simd::burg_dot_d_simd(fs.data() + 1, bs.data(), wp_next, n - 1, num_s, den_s);
            }
            CHECK(dbl_eq(sq_f, ref_sq));
            CHECK(dbl_eq(sq_s, ref_sq));
            CHECK(dbl_eq(sq_f, sq_s));
            CHECK(dbl_eq(num_f, num_s));
            CHECK(dbl_eq(den_f, den_s));
            CHECK(dbl_vec_eq(ff, fs));
            CHECK(dbl_vec_eq(bf, bs));
        }
    }

    // 2. irls_accum_gram_f64 tiled across multiple kTBlock=512 blocks + sentinel lower triangle untouched.
    for (int const P : {1, 3, 4, 7, 8, 12, 15, 16, 23, 31, 32}) {
        int const n_rows = 1200;
        std::vector<double> x(static_cast<size_t>(n_rows + P), 0.0);
        std::vector<double> y(static_cast<size_t>(n_rows), 0.0);
        std::vector<double> err(static_cast<size_t>(n_rows), 0.0);
        uint32_t rng = 0x6B020000u + static_cast<uint32_t>(P) * 71u;
        for (double &v : x) {
            rng = rng * 1664525u + 1013904223u;
            v = static_cast<double>(static_cast<int32_t>(rng) >> 12);
        }
        for (double &v : y) {
            rng = rng * 1664525u + 1013904223u;
            v = static_cast<double>(static_cast<int32_t>(rng) >> 12);
        }
        for (double &v : err) {
            rng = rng * 1664525u + 1013904223u;
            v = 1.0 + static_cast<double>(rng & 0x3FFu);
        }
        for (int const step : {1, 2}) {
            std::vector<double> Gs(static_cast<size_t>(P * P), -12345.6789);
            std::vector<double> Gc = Gs;
            std::vector<double> rs(static_cast<size_t>(P), 0.5);
            std::vector<double> rc = rs;
            {
                ScopedTakxSimd const g(false);
                irls_accum_gram_f64(x.data(), y.data(), -1.0, err.data(), n_rows, step, P, 2.5, Gs.data(), rs.data());
            }
            {
                ScopedTakxSimd const g(true);
                irls_accum_gram_f64(x.data(), y.data(), -1.0, err.data(), n_rows, step, P, 2.5, Gc.data(), rc.data());
            }
            CHECK(dbl_vec_eq(Gs, Gc));
            CHECK(dbl_vec_eq(rs, rc));
        }
    }

    // 3. Split-15 24b/29b lpc_fwd_i32_split15 + precomputed chunks + ovf fixup + wide64 + >2^38 overflow parity.
    for (int const P : {8, 16, 24, 48, 128}) {
        int const total = P + 131;
        std::vector<int64_t> x(static_cast<size_t>(total), 0);
        uint32_t rng = 0x6B030000u + static_cast<uint32_t>(P) * 19u;
        for (int i = 0; i < total; ++i) {
            rng = rng * 1664525u + 1013904223u;
            int64_t v = static_cast<int64_t>(static_cast<int32_t>(rng) >> 8); // 24-bit
            if (i == P + 2) v = 1073676287LL;                                 // exact split15 upper edge
            if (i == P + 3) v = -1073676287LL;                                // exact split15 lower edge
            x[static_cast<size_t>(i)] = v;
        }
        PreparedLpcInput const prep = prepare_lpc_input(x.data(), 0, total, 0);
        CHECK(prep.has_split15);
        for (int const mode : {0, 1, 2}) {
            std::vector<int32_t> c_lag(static_cast<size_t>(P), 0);
            for (int j = 0; j < P; ++j) {
                if (mode == 1 && j == 1)
                    c_lag[static_cast<size_t>(j)] = 42000; // ovf fixup
                else if (mode == 2)
                    c_lag[static_cast<size_t>(j)] = ((j & 1) ? -1 : 1) * 10000; // wide64 chunks
                else
                    c_lag[static_cast<size_t>(j)] = ((j & 1) ? -1 : 1) * (12000 / (j + 1));
            }
            ExpandedLpc lpc{};
            expand_direct_lpc_q15(c_lag, lpc);
            CHECK(lpc.fits_i16);
            CHECK(lpc.n_chunks > 0);
            for (bool const cl_on : {false, true}) {
                RangeClamp const cl{cl_on, -16777216LL, 16777215LL};
                std::vector<int64_t> os(static_cast<size_t>(total - P), 0);
                std::vector<int64_t> oc(static_cast<size_t>(total - P), 0);
                bool ok_s = false, ok_c = false;
                {
                    ScopedTakxSimd const g(false);
                    ok_s = apply_expanded_lpc_fwd_at(x.data(), P, total - P, lpc, 0, cl, os.data(), &prep);
                }
                {
                    ScopedTakxSimd const g(true);
                    ok_c = apply_expanded_lpc_fwd_at(x.data(), P, total - P, lpc, 0, cl, oc.data(), &prep);
                }
                CHECK_EQ(ok_s, ok_c);
                CHECK(os == oc);
            }
        }
        // Trigger >2^38 residual overflow and confirm SIMD/scalar return false together.
        {
            std::vector<int64_t> x_ovf = x;
            x_ovf[static_cast<size_t>(P) + 17u] = (1LL << 39);
            PreparedLpcInput const prep_ovf = prepare_lpc_input(x_ovf.data(), 0, total, 0);
            std::vector<int32_t> c_lag(static_cast<size_t>(P), 500);
            ExpandedLpc lpc{};
            expand_direct_lpc_q15(c_lag, lpc);
            std::vector<int64_t> os(static_cast<size_t>(total - P), 0), oc(static_cast<size_t>(total - P), 0);
            RangeClamp const cl{};
            bool ok_s = true, ok_c = true;
            {
                ScopedTakxSimd const g(false);
                ok_s = apply_expanded_lpc_fwd_at(x_ovf.data(), P, total - P, lpc, 0, cl, os.data(), &prep_ovf);
            }
            {
                ScopedTakxSimd const g(true);
                ok_c = apply_expanded_lpc_fwd_at(x_ovf.data(), P, total - P, lpc, 0, cl, oc.data(), &prep_ovf);
            }
            CHECK(!ok_s);
            CHECK(!ok_c);
        }
    }

    // 4. rans::estimate_residual_bits SIMD vs scalar (normal, zero, >=2^46 fallback, INT64_MIN).
    for (int const len : {0, 1, 7, 127, 128, 129, 513}) {
        std::vector<int64_t> r(static_cast<size_t>(len), 0);
        double bs = 0.0, bc = 0.0;
        {
            ScopedTakxSimd const g(false);
            bs = takx::rans::estimate_residual_bits(r.data(), len);
        }
        {
            ScopedTakxSimd const g(true);
            bc = takx::rans::estimate_residual_bits(r.data(), len);
        }
        CHECK(dbl_eq(bs, bc));
        uint32_t rng = 0x6B040000u + static_cast<uint32_t>(len);
        for (int i = 0; i < len; ++i) {
            rng = rng * 1664525u + 1013904223u;
            r[static_cast<size_t>(i)] = static_cast<int64_t>(static_cast<int32_t>(rng));
        }
        {
            ScopedTakxSimd const g(false);
            bs = takx::rans::estimate_residual_bits(r.data(), len);
        }
        {
            ScopedTakxSimd const g(true);
            bc = takx::rans::estimate_residual_bits(r.data(), len);
        }
        CHECK(dbl_eq(bs, bc));
        if (len > 2) {
            r[0] = (1LL << 47);
            r[1] = std::numeric_limits<int64_t>::min();
            {
                ScopedTakxSimd const g(false);
                bs = takx::rans::estimate_residual_bits(r.data(), len);
            }
            {
                ScopedTakxSimd const g(true);
                bc = takx::rans::estimate_residual_bits(r.data(), len);
            }
            CHECK(dbl_eq(bs, bc));
        }
    }

    // 5. kFTokenSym256 exact match against encode_ftoken for all q in [0, 255].
    for (uint64_t q = 0; q < 256ULL; ++q) {
        uint8_t sym = 0, nb = 0;
        uint64_t ex = 0;
        takx::rans::encode_ftoken(q, sym, nb, ex);
        CHECK_EQ(static_cast<int>(takx::rans::kFTokenSym256[static_cast<size_t>(q)]), static_cast<int>(sym));
    }

    // 6. try_expand_parcor_levinson + polish_parcor_codes SIMD vs scalar exact parity.
    for (int const P : {1, 4, 7, 8, 15, 16, 32, 64, 192}) {
        std::vector<int32_t> q(static_cast<size_t>(P), 0);
        uint32_t rng = 0x6B060000u + static_cast<uint32_t>(P) * 13u;
        for (int m = 0; m < P; ++m) {
            rng = rng * 1664525u + 1013904223u;
            int32_t const lim = parcor_code_limit(m, 3u);
            q[static_cast<size_t>(m)] =
                static_cast<int32_t>((rng % static_cast<uint32_t>(lim / 4 + 1))) * ((m & 1) ? -1 : 1);
        }
        ExpandedLpc ls{}, lc{};
        bool ok_s = false, ok_c = false;
        {
            ScopedTakxSimd const g(false);
            ok_s = try_expand_parcor_levinson(q, 3u, false, ls, 15);
        }
        {
            ScopedTakxSimd const g(true);
            ok_c = try_expand_parcor_levinson(q, 3u, false, lc, 15);
        }
        CHECK_EQ(ok_s, ok_c);
        if (ok_s) {
            CHECK_EQ(ls.order, lc.order);
            CHECK(ls.c_rev32 == lc.c_rev32);
        }
    }
    {
        constexpr int kP = 28;
        constexpr int kPos = 32;
        constexpr int kLen = 384;
        std::vector<int64_t> x(static_cast<size_t>(kPos + kLen), 0);
        uint32_t rng = 0x6B06BEEFu;
        for (int i = 0; i < kPos + kLen; ++i) {
            rng = rng * 1664525u + 1013904223u;
            x[static_cast<size_t>(i)] = static_cast<int16_t>(rng >> 16);
        }
        std::vector<int32_t> q0(kP, 0);
        for (int m = 0; m < kP; ++m) q0[static_cast<size_t>(m)] = ((m & 1) ? -1 : 1) * std::max(1, 20 - m / 2);
        ExpandedLpc l0{};
        expand_parcor_levinson(q0, 0u, false, l0, 15);
        std::vector<int64_t> e0(kLen, 0);
        CHECK(apply_expanded_lpc_fwd_at(x.data(), kPos, kLen, l0, 0, RangeClamp{}, e0.data()));
        double const rd0 = takx::rans::estimate_residual_bits(e0.data(), kLen) +
                           static_cast<double>(estimate_parcor_pack_bits(q0, 0u)) + 1.5 * kP;
        std::vector<int32_t> qs = q0, qc = q0;
        std::vector<int64_t> es = e0, ec = e0;
        double rds = rd0, rdc = rd0;
        {
            ScopedTakxSimd const g(false);
            polish_parcor_codes(x.data(), kPos, kLen, qs, 0u, 15, 0, RangeClamp{}, 8, 2, false, es, rds, 1.5);
        }
        {
            ScopedTakxSimd const g(true);
            polish_parcor_codes(x.data(), kPos, kLen, qc, 0u, 15, 0, RangeClamp{}, 8, 2, false, ec, rdc, 1.5);
        }
        CHECK(qs == qc);
        CHECK(es == ec);
        CHECK(dbl_eq(rds, rdc));
    }

    // 7. Sparse Huber-NLMS g_blk update + negative shift_s SIMD vs scalar exact parity.
    for (int8_t const sh : {int8_t{-5}, int8_t{-2}, int8_t{4}, int8_t{15}}) {
        for (bool const leak : {false, true}) {
            for (uint8_t const bc : {uint8_t{0}, uint8_t{1}}) {
                constexpr int kLen = 192;
                std::vector<int64_t> sig(kLen, 0);
                uint32_t rng = 0x6B070000u + static_cast<uint32_t>(sh + 10) * 17u + (leak ? 1u : 0u);
                for (int i = 0; i < kLen; ++i) {
                    // Alternate quiet/zero runs with impulses to hit nz_cnt in {0, 1..7, 8}.
                    rng = rng * 1664525u + 1013904223u;
                    sig[static_cast<size_t>(i)] = (i % 7 == 0) ? static_cast<int16_t>(rng >> 16) : 0;
                }
                HuberNlmsStage st{};
                st.tap_code = 3u; // 128 taps (exercises deferred 64-bit hsum)
                st.mu_code = 2u;
                st.batch_code = bc;
                st.leak = leak;
                st.shift_s = sh;
                st.huber_code = 3u;
                st.init_reg_code = 4u;
                std::vector<int16_t> reg;
                uint64_t init_E = 0ULL;
                prepare_huber_nlms_reg(sig.data(), kLen, 128, false, st.shift_s, reg, init_E);
                HuberNlmsState ss{}, sc{};
                ss.E = sc.E = init_E;
                ss.err_ema = sc.err_ema = 256ULL;
                std::vector<int64_t> os(kLen, 0), oc(kLen, 0);
                {
                    ScopedTakxSimd const g(false);
                    run_huber_nlms_encode_range(sig.data(), reg.data(), os.data(), 0, kLen, kLen, st, ss);
                }
                {
                    ScopedTakxSimd const g(true);
                    run_huber_nlms_encode_range(sig.data(), reg.data(), oc.data(), 0, kLen, kLen, st, sc);
                }
                CHECK(os == oc);
                CHECK_EQ(ss.E, sc.E);
                CHECK_EQ(ss.err_ema, sc.err_ema);
                CHECK_EQ(std::memcmp(ss.w, sc.w, sizeof(ss.w)), 0);
            }
        }
    }

    // 8. compute_cov_irls_lpc & fit_cross_channel_fir Stage 1 SIMD vs scalar bit-exact parity.
    for (int const P : {3, 4, 9, 15, 16, 23, 31}) {
        int const len = 640;
        std::vector<int64_t> s0(static_cast<size_t>(len), 0), s1(static_cast<size_t>(len), 0);
        uint32_t rng = 0x6B080000u + static_cast<uint32_t>(P) * 41u;
        for (int i = 0; i < len; ++i) {
            rng = rng * 1664525u + 1013904223u;
            int64_t const a = static_cast<int16_t>(rng >> 16);
            rng = rng * 1664525u + 1013904223u;
            int64_t const b = static_cast<int16_t>(rng >> 16) / 4;
            s0[static_cast<size_t>(i)] = a;
            s1[static_cast<size_t>(i)] = (a * 3) / 4 + b;
        }
        std::vector<double> cs, cc;
        bool ok_s = false, ok_c = false;
        {
            ScopedTakxSimd const g(false);
            ok_s = compute_cov_irls_lpc(s0.data(), len, P, 1, cs);
        }
        {
            ScopedTakxSimd const g(true);
            ok_c = compute_cov_irls_lpc(s0.data(), len, P, 1, cc);
        }
        CHECK_EQ(ok_s, ok_c);
        CHECK(dbl_vec_eq(cs, cc));

        if (P <= kMaxDecorrTaps && (P & 1) == 1) {
            DecorrEdge es{}, ec{};
            std::vector<int64_t> rs, rc;
            bool fs = false, fc = false;
            {
                ScopedTakxSimd const g(false);
                fs = fit_cross_channel_fir(s0, s1, 4, P, es, rs, false, nullptr);
            }
            {
                ScopedTakxSimd const g(true);
                fc = fit_cross_channel_fir(s0, s1, 4, P, ec, rc, false, nullptr);
            }
            CHECK_EQ(fs, fc);
            if (fs) {
                CHECK_EQ(es.delay, ec.delay);
                CHECK_EQ(es.n_taps, ec.n_taps);
                CHECK(es.taps == ec.taps);
                CHECK(rs == rc);
            }
        }
    }

    // 9. Regression: plan_fast_rans16 mod_mode=2 fast path with negative escape offset (q in [256, 2047]).
    {
        using namespace takx::rans;
        constexpr int kLen = 128;
        constexpr int kSegIdx = 3; // seg_len = 128 (exercises n_kb <= 4 && slen <= 128 fast path)
        constexpr int kShape = 2;
        std::vector<int64_t> res(kLen, 1);
        std::vector<uint64_t> abs_r(kLen, 1ULL);
        std::vector<int64_t> par(kLen, 2);
        // Inject two sparse spikes (q = 400, 1100 -> bit_width 9 and 11 at kb=0,1) while keeping mean low.
        res[17] = 400;
        abs_r[17] = 400ULL;
        par[17] = 0;
        res[73] = -1100;
        abs_r[73] = 1100ULL;
        par[73] = 0;
        par[40] = 200;
        uint64_t nz_cnt = 0ULL;
        for (uint64_t v : abs_r) nz_cnt += (v != 0ULL) ? 1ULL : 0ULL;
        FastRans16Plan const plan = plan_fast_rans16(res.data(), kLen, kSegIdx, kShape, 2u, abs_r.data(), nz_cnt,
                                                     par.data(), nullptr, false, nullptr, 64u);

        // Reference Viterbi DP using the un-hoisted per-sample formula (zero esc_tab truncation).
        int const seg_shift = 4 + (kSegIdx & 3);
        int const seg_len = 1 << seg_shift;
        int const num_segs = (kLen + seg_len - 1) >> seg_shift;
        const auto &bank_sh = get_fast_ggd_bank()[static_cast<size_t>(kShape & 7)];
        auto trans_q6 = [](int pm, int cm) noexcept -> uint32_t {
            int const d = cm - pm;
            if (d == 0) return 64u;
            if (d == 1 || d == -1) return 3u * 64u;
            if (d == 2 || d == -2) return 4u * 64u;
            if (d >= -6 && d <= 6) return 7u * 64u;
            return 12u * 64u;
        };
        std::vector<uint64_t> scaled_pe(kLen, 0ULL);
        for (int i = 0; i < kLen; ++i) {
            scaled_pe[static_cast<size_t>(i)] =
                (fast_parent_env_q4_at(par.data(), kLen, i) * static_cast<uint64_t>(plan.par_gain) + 32ULL) >> 6;
        }
        constexpr size_t kMaxCand = 11u;
        std::vector<int> c_mode(static_cast<size_t>(num_segs) * kMaxCand, 0);
        std::vector<int> c_cnt(static_cast<size_t>(num_segs), 0);
        std::vector<uint64_t> dp(static_cast<size_t>(num_segs) * kMaxCand, 0ULL);
        std::vector<int> back(static_cast<size_t>(num_segs) * kMaxCand, -1);
        int neg_esc_hits = 0;
        for (int b = 0; b < num_segs; ++b) {
            int const s0 = b << seg_shift;
            int const s1 = std::min(kLen, s0 + seg_len);
            double sum_a = 0.0;
            for (int i = s0; i < s1; ++i) sum_a += static_cast<double>(abs_r[static_cast<size_t>(i)]);
            int const cm0 = fast_mu_to_center_m(sum_a / static_cast<double>(s1 - s0));
            int const lo = std::max(0, cm0 - 4);
            int const hi = std::min(255, cm0 + 4);
            int cnt = 0;
            size_t const base_off = static_cast<size_t>(b) * kMaxCand;
            for (int m = lo; m <= hi; ++m) {
                uint64_t cost = 0ULL;
                for (int i = s0; i < s1; ++i) {
                    int const em = modulate_fast_mode(m, 2u, 0u, scaled_pe[static_cast<size_t>(i)]);
                    int kb = 0, li = 0;
                    fast_mode_to_kb_lut(em, kb, li);
                    const auto &cq = bank_sh[static_cast<size_t>(li)].cost_q6;
                    uint64_t const q = abs_r[static_cast<size_t>(i)] >> kb;
                    cost += static_cast<uint64_t>(kb) * 64ULL;
                    if (q < 256ULL) {
                        cost += cq[kFTokenSym256[static_cast<size_t>(q)]];
                    } else {
                        int const bw = static_cast<int>(std::bit_width(q));
                        if (bw < 12) ++neg_esc_hits;
                        cost += static_cast<uint64_t>(cq[24]) + static_cast<uint64_t>(bw) * 64ULL - 12ULL * 64ULL;
                    }
                }
                c_mode[base_off + static_cast<size_t>(cnt)] = m;
                dp[base_off + static_cast<size_t>(cnt)] = cost;
                ++cnt;
            }
            c_cnt[static_cast<size_t>(b)] = cnt;
            if (b > 0) {
                size_t const prev_off = static_cast<size_t>(b - 1) * kMaxCand;
                int const pcnt = c_cnt[static_cast<size_t>(b - 1)];
                for (int j = 0; j < cnt; ++j) {
                    int const cm = c_mode[base_off + static_cast<size_t>(j)];
                    uint64_t best_v = UINT64_MAX;
                    int best_p = 0;
                    for (int p = 0; p < pcnt; ++p) {
                        uint64_t const v = dp[prev_off + static_cast<size_t>(p)] +
                                           trans_q6(c_mode[prev_off + static_cast<size_t>(p)], cm);
                        if (v < best_v) {
                            best_v = v;
                            best_p = p;
                        }
                    }
                    dp[base_off + static_cast<size_t>(j)] += best_v;
                    back[base_off + static_cast<size_t>(j)] = best_p;
                }
            }
        }
        CHECK(neg_esc_hits > 0);
        int best_j = 0;
        size_t const last_off = static_cast<size_t>(num_segs - 1) * kMaxCand;
        for (int j = 1; j < c_cnt[static_cast<size_t>(num_segs - 1)]; ++j) {
            if (dp[last_off + static_cast<size_t>(j)] < dp[last_off + static_cast<size_t>(best_j)]) best_j = j;
        }
        uint64_t const ref_dp_best = dp[last_off + static_cast<size_t>(best_j)];
        std::vector<uint8_t> ref_seg_m(static_cast<size_t>(num_segs), 0u);
        for (int b = num_segs - 1; b >= 0; --b) {
            size_t const idx = static_cast<size_t>(b) * kMaxCand + static_cast<size_t>(best_j);
            ref_seg_m[static_cast<size_t>(b)] = static_cast<uint8_t>(c_mode[idx]);
            best_j = back[idx];
        }
        uint64_t const mbw_bits = fast_rans16_seg_traj_bits(ref_seg_m);
        uint64_t const mbw_bytes = (mbw_bits + 7ULL) >> 3;
        uint64_t const hdr_q6 = (23ULL + mbw_bytes) * 512ULL;
        uint64_t const ref_est_q6 = hdr_q6 + (ref_dp_best - (mbw_bits - 8ULL) * 64ULL) + nz_cnt * 64ULL;
        CHECK(plan.seg_m == ref_seg_m);
        CHECK_EQ(plan.est_q6, ref_est_q6);
    }

    // 10. Round-2 SIMD differential parity: in-place Burg<true/false>, probe batching + lane_chunks>=2,
    //     irls_eval_err step=2 odd n_rows, Huber-NLMS T=128/256/512 crossing kSingleChunkMaxW,
    //     estimate_residual_bits >4096, build_fast_rans_hist24 mod_mode=2 all di in 0..6,
    //     cache-blocked FFT N=4096, and Levinson P=252.
    {
        // 10a. In-place Burg<true/false> unweighted & weighted.
        for (int const n : {0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 65, 259}) {
            std::vector<double> f0(static_cast<size_t>(std::max(1, n)), 0.0);
            std::vector<double> b0(static_cast<size_t>(std::max(1, n)), 0.0);
            std::vector<double> w0(static_cast<size_t>(std::max(1, n)), 0.0);
            uint32_t rng = 0x6B100000u + static_cast<uint32_t>(n) * 29u;
            for (int i = 0; i < n; ++i) {
                rng = rng * 1664525u + 1013904223u;
                f0[static_cast<size_t>(i)] = static_cast<double>(static_cast<int16_t>(rng >> 16)) * 0.25;
                rng = rng * 1664525u + 1013904223u;
                b0[static_cast<size_t>(i)] = static_cast<double>(static_cast<int16_t>(rng >> 16)) * 0.25;
                rng = rng * 1664525u + 1013904223u;
                w0[static_cast<size_t>(i)] = 0.05 + static_cast<double>(rng & 0xFFu) / 256.0;
            }
            for (bool const use_w : {false, true}) {
                const double *wp_next = (use_w && n > 1) ? (w0.data() + 1) : nullptr;
                std::vector<double> f_et = f0, b_et = b0, f_sc = f0, b_sc = b0;
                double num_t = 0.0, den_t = 0.0, num_s = 0.0, den_s = 0.0;
                double sq_t = 0.0, sq_s = 0.0;
                {
                    ScopedTakxSimd const g(false);
                    sq_t = takx::simd::burg_update_and_dot_inplace_d_simd<true>(f_et.data(), b_et.data(), wp_next, n,
                                                                                -0.4375, num_t, den_t);
                }
                {
                    ScopedTakxSimd const g(true);
                    sq_s = takx::simd::burg_update_and_dot_inplace_d_simd<true>(f_sc.data(), b_sc.data(), wp_next, n,
                                                                                -0.4375, num_s, den_s);
                }
                CHECK(dbl_eq(sq_t, sq_s));
                CHECK(dbl_eq(num_t, num_s));
                CHECK(dbl_eq(den_t, den_s));
                CHECK(dbl_vec_eq(f_et, f_sc));
                CHECK(dbl_vec_eq(b_et, b_sc));

                std::vector<double> f_ef = f0, b_ef = b0, f_sf = f0, b_sf = b0;
                double num_f = 0.0, den_f = 0.0, num_sf = 0.0, den_sf = 0.0;
                double sq_f = 0.0, sq_sf = 0.0;
                {
                    ScopedTakxSimd const g(false);
                    sq_f = takx::simd::burg_update_and_dot_inplace_d_simd<false>(f_ef.data(), b_ef.data(), wp_next, n,
                                                                                 -0.4375, num_f, den_f);
                }
                {
                    ScopedTakxSimd const g(true);
                    sq_sf = takx::simd::burg_update_and_dot_inplace_d_simd<false>(f_sf.data(), b_sf.data(), wp_next, n,
                                                                                  -0.4375, num_sf, den_sf);
                }
                CHECK(dbl_eq(sq_f, sq_sf));
                CHECK(dbl_eq(num_f, num_sf));
                CHECK(dbl_eq(den_f, den_sf));
                CHECK(dbl_vec_eq(f_ef, f_sf));
                CHECK(dbl_vec_eq(b_ef, b_sf));
            }
        }

        // 10b. Batched apply_expanded_lpc_fwd_probe + n_lane_chunks >= 2 + n_ovf > 0 + clamp + >2^38.
        {
            constexpr int kP = 48;
            constexpr int kSfLen = 4096;
            constexpr int kTotal = kP + kSfLen;
            LpcProbeLayout const lay = make_lpc_probe_layout(kSfLen, 8, false);
            CHECK(lay.n_blocks >= 4);
            std::vector<int64_t> x16(kTotal, 0), x24(kTotal, 0);
            uint32_t rng = 0x6B10BEEFu;
            for (int i = 0; i < kTotal; ++i) {
                rng = rng * 1664525u + 1013904223u;
                x16[static_cast<size_t>(i)] = static_cast<int16_t>(rng >> 16);
                x24[static_cast<size_t>(i)] = static_cast<int64_t>(static_cast<int32_t>(rng) >> 8);
            }
            PreparedLpcInput const p16 = prepare_lpc_input(x16.data(), 0, kTotal, 0);
            PreparedLpcInput const p24 = prepare_lpc_input(x24.data(), 0, kTotal, 0);
            CHECK(p16.has_i16);
#if TAK_X86_SIMD
            CHECK(p24.has_split12);
#else
            CHECK(p24.has_split15);
#endif
            std::vector<int32_t> c_multi(kP, 0);
            for (int j = 0; j < kP; ++j) c_multi[static_cast<size_t>(j)] = ((j & 1) ? -1 : 1) * 28000;
            c_multi[0] = 45000; // n_ovf > 0
            ExpandedLpc lpc{};
            expand_direct_lpc_q15(c_multi, lpc);
            CHECK(lpc.fits_i16);
            CHECK(lpc.n_lane_chunks >= 2);
            CHECK(lpc.n_ovf > 0);
            for (bool const cl_on : {false, true}) {
                RangeClamp const cl{cl_on, -32768LL, 32767LL};
                for (int const kind : {0, 1}) {
                    const auto &xv = (kind == 0) ? x16 : x24;
                    const auto &pr = (kind == 0) ? p16 : p24;
                    std::vector<int64_t> os(static_cast<size_t>(lay.total_samples), 0);
                    std::vector<int64_t> oc(static_cast<size_t>(lay.total_samples), 0);
                    bool ok_s = false, ok_c = false;
                    {
                        ScopedTakxSimd const g(false);
                        ok_s = apply_expanded_lpc_fwd_probe(xv.data(), kP, lay, lpc, 0, cl, os.data(), &pr);
                    }
                    {
                        ScopedTakxSimd const g(true);
                        ok_c = apply_expanded_lpc_fwd_probe(xv.data(), kP, lay, lpc, 0, cl, oc.data(), &pr);
                    }
                    CHECK_EQ(ok_s, ok_c);
                    CHECK(os == oc);
                }
            }
            // Exact +-2^38 boundary vs 2^38 + 1 overflow in lpc_fwd_i32_avx2_core (order 12 < 16 forces i32 path).
            std::vector<int32_t> c_small(12, 0);
            c_small[0] = 1;
            ExpandedLpc lpc_s{};
            expand_direct_lpc_q15(c_small, lpc_s);
            std::vector<int64_t> xb(12 + 64, 0);
            xb[12 + 33] = (1LL << 38);
            PreparedLpcInput const pb = prepare_lpc_input(xb.data(), 0, static_cast<int>(xb.size()), 0);
            std::vector<int64_t> ob_s(64, 0), ob_c(64, 0);
            bool ok_bs = false, ok_bc = false;
            {
                ScopedTakxSimd const g(false);
                ok_bs = apply_expanded_lpc_fwd_at(xb.data(), 12, 64, lpc_s, 0, RangeClamp{}, ob_s.data(), &pb);
            }
            {
                ScopedTakxSimd const g(true);
                ok_bc = apply_expanded_lpc_fwd_at(xb.data(), 12, 64, lpc_s, 0, RangeClamp{}, ob_c.data(), &pb);
            }
            CHECK_EQ(ok_bs, ok_bc);
            CHECK(ob_s == ob_c);
            xb[12 + 33] = (1LL << 38) + 1LL;
            std::vector<int64_t> x24_hi = x24;
            x24_hi[static_cast<size_t>(kP) + static_cast<size_t>(lay.offsets[2]) + 17u] = (1LL << 39);
            PreparedLpcInput const p24_hi = prepare_lpc_input(x24_hi.data(), 0, kTotal, 0);
            std::vector<int64_t> ov_s(static_cast<size_t>(lay.total_samples), 0),
                ov_c(static_cast<size_t>(lay.total_samples), 0);
            bool ov_oks = true, ov_okc = true;
            {
                ScopedTakxSimd const g(false);
                ov_oks =
                    apply_expanded_lpc_fwd_probe(x24_hi.data(), kP, lay, lpc, 0, RangeClamp{}, ov_s.data(), &p24_hi);
            }
            {
                ScopedTakxSimd const g(true);
                ov_okc =
                    apply_expanded_lpc_fwd_probe(x24_hi.data(), kP, lay, lpc, 0, RangeClamp{}, ov_c.data(), &p24_hi);
            }
            CHECK(!ov_oks);
            CHECK(!ov_okc);
        }

        // 10c. irls_eval_err_f64 odd n_rows at step=1,2,3 (ASan guards x0[u+7] bound!).
        for (int const n_rows : {1, 2, 7, 8, 9, 15, 16, 17, 513}) {
            constexpr int kP = 12;
            std::vector<double> x(static_cast<size_t>(n_rows + kP), 0.0);
            std::vector<double> y(static_cast<size_t>(n_rows), 0.0);
            std::vector<double> a(kP, 0.0);
            uint32_t rng = 0x6B10C000u + static_cast<uint32_t>(n_rows);
            for (double &v : x) {
                rng = rng * 1664525u + 1013904223u;
                v = static_cast<double>(static_cast<int16_t>(rng >> 16));
            }
            for (double &v : y) {
                rng = rng * 1664525u + 1013904223u;
                v = static_cast<double>(static_cast<int16_t>(rng >> 16));
            }
            for (int u = 0; u < kP; ++u) a[static_cast<size_t>(u)] = 0.05 * ((u & 1) ? -1.0 : 1.0);
            for (int const step : {1, 2, 3}) {
                std::vector<double> es(static_cast<size_t>(n_rows), -1.0), ec = es;
                int cs = 0, cc = 0;
                double ss = 0.0, sc = 0.0;
                {
                    ScopedTakxSimd const g(false);
                    ss = irls_eval_err_f64(x.data(), y.data(), -1.0, n_rows, step, kP, a.data(), es.data(), cs);
                }
                {
                    ScopedTakxSimd const g(true);
                    sc = irls_eval_err_f64(x.data(), y.data(), -1.0, n_rows, step, kP, a.data(), ec.data(), cc);
                }
                CHECK_EQ(cs, cc);
                CHECK(dbl_eq(ss, sc));
                CHECK(dbl_vec_eq(es, ec));
            }
        }

        // 10d. Huber-NLMS T=128/256/512 crossing kSingleChunkMaxW (B=4 and B=8, with rescan).
        for (uint8_t const tc : {uint8_t{3u}, uint8_t{4u}, uint8_t{5u}}) {
            int const T = kHuberTaps[tc];
            constexpr int kLen = 768;
            std::vector<int64_t> sig(kLen, 0);
            uint32_t rng = 0x6B10D000u + static_cast<uint32_t>(T);
            for (int i = 0; i < kLen; ++i) {
                rng = rng * 1664525u + 1013904223u;
                sig[static_cast<size_t>(i)] = static_cast<int16_t>(rng >> 16);
            }
            for (uint8_t const bc : {uint8_t{0u}, uint8_t{1u}}) {
                HuberNlmsStage st{};
                st.tap_code = tc;
                st.mu_code = 7u; // large mu to cross kSingleChunkMaxW quickly
                st.batch_code = bc;
                st.leak = (tc == 5u);
                st.shift_s = 1;
                st.huber_code = 0u;
                st.init_reg_code = 0u;
                std::vector<int16_t> reg;
                uint64_t init_E = 0ULL;
                prepare_huber_nlms_reg(sig.data(), kLen, T, false, st.shift_s, reg, init_E);
                HuberNlmsState ss{}, sc{};
                ss.E = sc.E = init_E;
                std::vector<int64_t> os(kLen, 0), oc(kLen, 0);
                {
                    ScopedTakxSimd const g(false);
                    run_huber_nlms_encode_range(sig.data(), reg.data(), os.data(), 0, kLen, kLen, st, ss);
                }
                {
                    ScopedTakxSimd const g(true);
                    run_huber_nlms_encode_range(sig.data(), reg.data(), oc.data(), 0, kLen, kLen, st, sc);
                }
                CHECK(os == oc);
                CHECK_EQ(ss.E, sc.E);
                CHECK_EQ(std::memcmp(ss.w, sc.w, sizeof(ss.w)), 0);
            }
        }

        // 10e. estimate_residual_bits > 4096 samples (multi-batch AVX2) + > 2^46 fallback.
        {
            constexpr int kBigLen = 5003;
            std::vector<int64_t> rb(kBigLen, 0);
            uint32_t rng = 0x6B10E000u;
            for (int i = 0; i < kBigLen; ++i) {
                rng = rng * 1664525u + 1013904223u;
                rb[static_cast<size_t>(i)] = static_cast<int64_t>(static_cast<int32_t>(rng) >> 6);
            }
            rb[4200] = (1LL << 48);
            double bs = 0.0, bc = 0.0;
            {
                ScopedTakxSimd const g(false);
                bs = takx::rans::estimate_residual_bits(rb.data(), kBigLen);
            }
            {
                ScopedTakxSimd const g(true);
                bc = takx::rans::estimate_residual_bits(rb.data(), kBigLen);
            }
            CHECK(dbl_eq(bs, bc));
        }

        // 10f. build_fast_rans_hist24 mod_mode=2 hitting all di in 0..6 vs un-hoisted reference.
        {
            using namespace takx::rans;
            constexpr int kLen = 128;
            constexpr int kSegIdx = 3; // seg_len = 128
            std::vector<int64_t> res(kLen, 0);
            std::vector<uint64_t> abs_r(kLen, 0ULL);
            std::vector<uint64_t> spe(kLen, 0ULL);
            std::vector<uint8_t> seg_m = {16u};
            uint64_t const ref_q4 = fast_mode_mu_q4(16);
            // Drive all 7 modulation bins (di = 0, 1, 2, 3, 4, 5, 6) + escape q >= 256.
            uint64_t const probes[7] = {ref_q4,
                                        ref_q4 + (ref_q4 >> 2) + 1ULL,
                                        ref_q4 + (ref_q4 >> 1) + 1ULL,
                                        (ref_q4 << 1) + 1ULL,
                                        (ref_q4 * 2ULL) / 3ULL - 1ULL,
                                        (ref_q4 >> 1) - 1ULL,
                                        (ref_q4 >> 2) - 1ULL};
            uint32_t rng = 0x6B10F000u;
            for (int i = 0; i < kLen; ++i) {
                rng = rng * 1664525u + 1013904223u;
                uint64_t const a = (i == 9) ? 1200ULL : static_cast<uint64_t>(rng & 0x3FFu);
                abs_r[static_cast<size_t>(i)] = a;
                res[static_cast<size_t>(i)] = static_cast<int64_t>(a);
                spe[static_cast<size_t>(i)] = probes[static_cast<size_t>(i % 7)];
            }
            FastRansHist24 h_opt{};
            build_fast_rans_hist24(kLen, kSegIdx, 2u, 64u, seg_m, abs_r.data(), nullptr, spe.data(), h_opt);

            FastRansHist24 h_ref{};
            for (int i = 0; i < kLen; ++i) {
                int const em = modulate_fast_mode(16, 2u, 0u, spe[static_cast<size_t>(i)]);
                int kb = 0, li = 0;
                fast_mode_to_kb_lut(em, kb, li);
                uint64_t const a = abs_r[static_cast<size_t>(i)];
                uint64_t const q = a >> kb;
                if (q < 256ULL) {
                    h_ref.h[static_cast<size_t>(li)][kFTokenSym256[static_cast<size_t>(q)]]++;
                } else {
                    h_ref.h[static_cast<size_t>(li)][24]++;
                    h_ref.esc_bw_sum += static_cast<uint64_t>(std::bit_width(q));
                    h_ref.esc_cnt++;
                }
                h_ref.fixed_q6 += (static_cast<uint64_t>(kb) + (a != 0ULL ? 1ULL : 0ULL)) * 64ULL;
            }
            CHECK_EQ(std::memcmp(h_opt.h, h_ref.h, sizeof(h_opt.h)), 0);
            CHECK_EQ(h_opt.fixed_q6, h_ref.fixed_q6);
            CHECK_EQ(h_opt.esc_bw_sum, h_ref.esc_bw_sum);
            CHECK_EQ(h_opt.esc_cnt, h_ref.esc_cnt);
        }

        // 10g. Cache-blocked FFT N=4096 (len=4096, max_lag=256) + Levinson P=252 SIMD vs scalar parity.
        {
            constexpr int kLen = 4096;
            constexpr int kLag = 256;
            std::vector<double> sig(kLen, 0.0);
            uint32_t rng = 0x6B10AA00u;
            for (int i = 0; i < kLen; ++i) {
                rng = rng * 1664525u + 1013904223u;
                sig[static_cast<size_t>(i)] = static_cast<double>(static_cast<int16_t>(rng >> 16));
            }
            std::vector<double> rs(kLag + 1, 0.0), rc(kLag + 1, 0.0);
            {
                ScopedTakxSimd const g(false);
                compute_autocorr_fft(sig.data(), kLen, kLag, rs.data());
            }
            {
                ScopedTakxSimd const g(true);
                compute_autocorr_fft(sig.data(), kLen, kLag, rc.data());
            }
            CHECK(dbl_vec_eq(rs, rc));

            constexpr int kP252 = 252;
            std::vector<int32_t> q252(kP252, 0);
            for (int m = 0; m < kP252; ++m) {
                rng = rng * 1664525u + 1013904223u;
                int32_t const lim = parcor_code_limit(m, 3u);
                q252[static_cast<size_t>(m)] =
                    static_cast<int32_t>(rng % static_cast<uint32_t>(lim / 4 + 1)) * ((m & 1) ? -1 : 1);
            }
            ExpandedLpc ls{}, lc{};
            bool ok_s = false, ok_c = false;
            {
                ScopedTakxSimd const g(false);
                ok_s = try_expand_parcor_levinson(q252, 3u, false, ls, 15);
            }
            {
                ScopedTakxSimd const g(true);
                ok_c = try_expand_parcor_levinson(q252, 3u, false, lc, 15);
            }
            CHECK_EQ(ok_s, ok_c);
            if (ok_s) {
                CHECK_EQ(ls.order, lc.order);
                CHECK(ls.c_rev32 == lc.c_rev32);
            }
        }
    }
}

TEST_CASE("item9_round1_simd_and_cache_bit_exact") {
    using namespace takx::detail;
    struct ScopedTakxSimd {
        bool prev;
        explicit ScopedTakxSimd(bool disable) noexcept : prev(takx::simd::simd_disabled()) {
            takx::simd::set_simd_disabled(disable);
        }
        ~ScopedTakxSimd() noexcept { takx::simd::set_simd_disabled(prev); }
    };

    // 1. lpc_fwd_i16 (sum_abs_c16 <= 65500 fast hadd & > 65500), split15 (24-bit, i+=8, hi_fits_i32, n_ovf>0),
    //    and lpc_fwd_i32 (j+=2, even/odd P, >16 overflow taps) with PreparedLpcInput SIMD vs scalar.
    for (int const P : {1, 7, 16, 31, 32, 63, 128, 193}) {
        int const pos = P + 16;
        int const sf_len = 259;
        int const tot = pos + sf_len;
        for (int const mode : {0, 1, 2, 3}) {
            // 0: 16-bit small sum_abs_c16, 1: 16-bit large sum_abs_c16 + n_ovf, 2: 24-bit split15 + n_ovf,
            // 3: 24-bit full i32 (>16 ovf taps)
            std::vector<int64_t> x(static_cast<size_t>(tot), 0);
            uint32_t rng = 0x19000000u ^ (static_cast<uint32_t>(P) * 97u) ^ (static_cast<uint32_t>(mode) * 1009u);
            for (int i = 0; i < tot; ++i) {
                rng = rng * 1664525u + 1013904223u;
                if (mode <= 1) {
                    x[static_cast<size_t>(i)] = static_cast<int16_t>(rng >> 16);
                } else {
                    x[static_cast<size_t>(i)] = static_cast<int64_t>(static_cast<int32_t>(rng) >> 8);
                }
            }
            ExpandedLpc lpc{};
            lpc.order = P;
            lpc.qbits = 15;
            lpc.c_rev32.fill(0);
            lpc.c_rev16.fill(0);
            int64_t sum_abs = 0;
            int64_t max_abs = 0;
            for (int j = 0; j < P; ++j) {
                rng = rng * 1664525u + 1013904223u;
                int32_t c = 0;
                if (mode == 0) {
                    c = static_cast<int32_t>(static_cast<int16_t>(rng >> 16)) / std::max(8, P);
                } else if (mode == 1) {
                    c = static_cast<int32_t>(static_cast<int16_t>(rng >> 16)) / 2;
                    if (j == P - 1) c = 52000;
                } else if (mode == 2) {
                    c = static_cast<int32_t>(static_cast<int16_t>(rng >> 16)) / 2;
                    if (j == P - 1 || (P > 4 && j == 2)) c = -60000;
                } else {
                    c = static_cast<int32_t>(static_cast<int16_t>(rng >> 16)) * 2;
                    if (P >= 64 && j < 34) {
                        c = (j & 1) ? 48000 : -48000;
                    } else if (P >= 20 && j < 20) {
                        c = (j & 1) ? 48000 : -48000;
                    }
                }
                lpc.c_rev32[static_cast<size_t>(j)] = c;
                int64_t const ac = std::abs(static_cast<int64_t>(c));
                sum_abs += ac;
                max_abs = std::max(max_abs, ac);
            }
            lpc.sum_abs = sum_abs;
            lpc.max_abs = max_abs;
            build_lpc_i16_split(lpc, false);

            PreparedLpcInput prep{};
            fill_prepared_lpc_input(x.data(), pos - P, tot, 0, prep);
            for (bool const clamp_on : {false, true}) {
                RangeClamp const cl{clamp_on, -8388608LL, 8388607LL};
                std::vector<int64_t> out_simd(static_cast<size_t>(sf_len), 0);
                std::vector<int64_t> out_scal(static_cast<size_t>(sf_len), 0);
                bool ok_s = false, ok_c = false;
                {
                    ScopedTakxSimd const g(false);
                    ok_s = apply_expanded_lpc_fwd_at(x.data(), pos, sf_len, lpc, 0, cl, out_simd.data(), &prep);
                }
                {
                    ScopedTakxSimd const g(true);
                    ok_c = apply_expanded_lpc_fwd_at(x.data(), pos, sf_len, lpc, 0, cl, out_scal.data(), &prep);
                }
                CHECK_EQ(ok_s, ok_c);
                CHECK(out_simd == out_scal);
            }
        }
    }

    // 2. Incremental LevinsonState prefix vs full expansion across orders 1..252 (with trailing zeros).
    {
        uint32_t rng = 0x19020000u;
        for (uint8_t const gm : {uint8_t{0}, uint8_t{1}, uint8_t{2}, uint8_t{3}}) {
            std::vector<int32_t> q(252, 0);
            for (int m = 0; m < 252; ++m) {
                rng = rng * 1664525u + 1013904223u;
                int32_t const lim = parcor_code_limit(m, gm);
                int32_t const span = std::max(1, lim / 6);
                q[static_cast<size_t>(m)] =
                    static_cast<int32_t>(rng % static_cast<uint32_t>(span)) * ((m & 1) ? -1 : 1);
            }
            LevinsonState st{};
            for (int const ord : {1, 4, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 252}) {
                std::vector<int32_t> qsub(q.begin(), q.begin() + ord);
                bool const adv_ok = advance_levinson_state(qsub.data(), std::min(ord, 24), gm, st);
                CHECK(adv_ok);
                ExpandedLpc e_pref{}, e_full{};
                bool const ok_p = try_expand_parcor_levinson_with_prefix(qsub, gm, false, e_pref, 15, &st);
                bool const ok_f = try_expand_parcor_levinson(qsub, gm, false, e_full, 15);
                CHECK_EQ(ok_p, ok_f);
                if (ok_p) {
                    CHECK_EQ(e_pref.order, e_full.order);
                    CHECK_EQ(e_pref.fits_i16, e_full.fits_i16);
                    CHECK_EQ(e_pref.n_ovf, e_full.n_ovf);
                    CHECK_EQ(e_pref.sum_abs_c16, e_full.sum_abs_c16);
                    CHECK(e_pref.c_rev32 == e_full.c_rev32);
                }
                if (ord >= 32) {
                    // Also verify trailing-zero truncation when reusing a shorter prefix.
                    std::vector<int32_t> qzero = qsub;
                    qzero[static_cast<size_t>(ord - 1)] = 0;
                    qzero[static_cast<size_t>(ord - 2)] = 0;
                    ExpandedLpc ez_p{}, ez_f{};
                    bool const oz_p = try_expand_parcor_levinson_with_prefix(qzero, gm, false, ez_p, 15, &st);
                    bool const oz_f = try_expand_parcor_levinson(qzero, gm, false, ez_f, 15);
                    CHECK_EQ(oz_p, oz_f);
                    if (oz_p) {
                        CHECK_EQ(ez_p.order, ez_f.order);
                        CHECK_EQ(ez_p.sum_abs_c16, ez_f.sum_abs_c16);
                        CHECK(ez_p.c_rev32 == ez_f.c_rev32);
                    }
                }
            }
        }
    }

    // 3. Fused run_huber_nlms_encode_range (T in {16..512}, B in {4, 8}, Leak, FastShift/slow, nz_cnt 0..8).
    for (uint8_t const tc :
         {uint8_t{0}, uint8_t{1}, uint8_t{2}, uint8_t{3}, uint8_t{4}, uint8_t{5}, uint8_t{6}, uint8_t{7}}) {
        int const T = kHuberTaps[tc];
        bool const is_cross = (tc >= 6u);
        int const len = 165;
        std::vector<int64_t> sig(static_cast<size_t>(len), 0), par(static_cast<size_t>(len), 0);
        uint32_t rng = 0x19030000u + static_cast<uint32_t>(tc) * 71u;
        for (int i = 0; i < len; ++i) {
            rng = rng * 1664525u + 1013904223u;
            sig[static_cast<size_t>(i)] = (i >= 40 && i < 56) ? 0LL : static_cast<int16_t>(rng >> 16);
            rng = rng * 1664525u + 1013904223u;
            par[static_cast<size_t>(i)] = static_cast<int16_t>(rng >> 16);
        }
        for (uint8_t const bc : {uint8_t{0}, uint8_t{1}}) {
            for (bool const leak : {false, true}) {
                for (int8_t const sh : {int8_t{2}, int8_t{15}}) {
                    HuberNlmsStage st{};
                    st.tap_code = tc;
                    st.mu_code = 5u;
                    st.batch_code = bc;
                    st.init_reg_code = 1u;
                    st.huber_code = 0u;
                    st.shift_s = sh;
                    st.leak = leak;
                    std::vector<int16_t> reg;
                    uint64_t init_E = 0ULL;
                    prepare_huber_nlms_reg(is_cross ? par.data() : sig.data(), len, T, is_cross, sh, reg, init_E);
                    HuberNlmsState ss{}, sc{};
                    ss.E = sc.E = init_E;
                    ss.err_ema = sc.err_ema = 128ULL;
                    std::vector<int64_t> os(static_cast<size_t>(len), 0), oc(static_cast<size_t>(len), 0);
                    {
                        ScopedTakxSimd const g(false);
                        run_huber_nlms_encode_range(sig.data(), reg.data(), os.data(), 0, len, len, st, ss);
                    }
                    {
                        ScopedTakxSimd const g(true);
                        run_huber_nlms_encode_range(sig.data(), reg.data(), oc.data(), 0, len, len, st, sc);
                    }
                    CHECK(os == oc);
                    CHECK_EQ(ss.E, sc.E);
                    CHECK_EQ(ss.err_ema, sc.err_ema);
                    CHECK_EQ(std::memcmp(ss.w, sc.w, sizeof(ss.w)), 0);
                }
            }
        }
    }

    // 4. FastRansMod0SegCache + AVX2 dot products + mod_mode=1 outer loop + mod_mode=2 2-branch split.
    {
        using namespace takx::rans;
        constexpr int kLen = 515;
        std::vector<int64_t> res(kLen, 0), par(kLen, 0);
        std::vector<uint64_t> abs_r(kLen, 0ULL);
        uint32_t rng = 0x19040000u;
        for (int i = 0; i < kLen; ++i) {
            rng = rng * 1664525u + 1013904223u;
            int64_t const v = (i == 17) ? 90000LL : static_cast<int64_t>(static_cast<int16_t>(rng >> 18));
            res[static_cast<size_t>(i)] = v;
            abs_r[static_cast<size_t>(i)] = abs_i64_u64(v);
            rng = rng * 1664525u + 1013904223u;
            par[static_cast<size_t>(i)] = static_cast<int64_t>(static_cast<int16_t>(rng >> 19));
        }
        uint64_t nz_cnt = 0ULL;
        for (uint64_t const a : abs_r) {
            if (a != 0ULL) ++nz_cnt;
        }
        for (int const sidx : {0, 1, 2, 3}) {
            FastRansMod0SegCache cache;
            cache.reset(kLen);
            FastRans16Plan p_pop, p_hit, p_ref;
            {
                ScopedTakxSimd const g(false);
                p_pop = plan_fast_rans16(res.data(), kLen, sidx, 3, 0u, abs_r.data(), nz_cnt, nullptr, nullptr, true,
                                         nullptr, 0u, &cache);
                p_hit = plan_fast_rans16(res.data(), kLen, sidx, 5, 0u, abs_r.data(), nz_cnt, nullptr, nullptr, false,
                                         nullptr, 0u, &cache);
            }
            {
                ScopedTakxSimd const g(true);
                p_ref = plan_fast_rans16(res.data(), kLen, sidx, 5, 0u, abs_r.data(), nz_cnt, nullptr, nullptr, false,
                                         nullptr, 0u, nullptr);
            }
            CHECK(cache.valid);
            CHECK_EQ(p_hit.est_q6, p_ref.est_q6);
            CHECK(p_hit.seg_m == p_ref.seg_m);

            // Cache-built FastRansHist24 matches direct build_fast_rans_hist24 score across all 8 shapes.
            FastRansHist24 hc{}, hd{};
            CHECK(build_fast_rans_hist24_from_mod0_cache(kLen, sidx, p_pop.seg_m, cache, hc));
            build_fast_rans_hist24(kLen, sidx, 0u, 64u, p_pop.seg_m, abs_r.data(), nullptr, nullptr, hd);
            for (int sh = 0; sh < 8; ++sh) {
                uint64_t sc_simd = 0ULL, sc_scal = 0ULL;
                {
                    ScopedTakxSimd const g(false);
                    sc_simd = score_fast_rans_hist24(hc, sh);
                }
                {
                    ScopedTakxSimd const g(true);
                    sc_scal = score_fast_rans_hist24(hd, sh);
                }
                CHECK_EQ(sc_simd, sc_scal);
            }

            // mod_mode == 1 outer-segment-loop parity vs direct sample-by-sample reference.
            FastRansHist24 h1_opt{}, h1_ref{};
            build_fast_rans_hist24(kLen, sidx, 1u, 64u, p_pop.seg_m, abs_r.data(), nullptr, nullptr, h1_opt);
            int const seg_shift = 4 + (sidx & 3);
            std::array<uint32_t, 4> ema{4u, 4u, 4u, 4u};
            for (int i = 0; i < kLen; ++i) {
                int const bm = static_cast<int>(p_pop.seg_m[static_cast<size_t>(i >> seg_shift)]);
                int const l = i & 3;
                int const m = modulate_fast_mode(bm, 1u, ema[static_cast<size_t>(l)], 0ULL);
                int kb = 0, li = 0;
                fast_mode_to_kb_lut(m, kb, li);
                uint64_t const a = abs_r[static_cast<size_t>(i)];
                uint64_t const q = a >> kb;
                if (q < 256ULL) {
                    h1_ref.h[static_cast<size_t>(li)][kFTokenSym256[static_cast<size_t>(q)]]++;
                } else {
                    h1_ref.h[static_cast<size_t>(li)][24]++;
                    h1_ref.esc_bw_sum += static_cast<uint64_t>(std::bit_width(q));
                    h1_ref.esc_cnt++;
                }
                h1_ref.fixed_q6 += (static_cast<uint64_t>(kb) + (a != 0ULL ? 1ULL : 0ULL)) * 64ULL;
                ema[static_cast<size_t>(l)] =
                    (ema[static_cast<size_t>(l)] + static_cast<uint32_t>(std::min<uint64_t>(q, 512ULL)) + 1u) >> 1;
            }
            CHECK_EQ(std::memcmp(h1_opt.h, h1_ref.h, sizeof(h1_opt.h)), 0);
            CHECK_EQ(h1_opt.fixed_q6, h1_ref.fixed_q6);
            CHECK_EQ(h1_opt.esc_bw_sum, h1_ref.esc_bw_sum);
            CHECK_EQ(h1_opt.esc_cnt, h1_ref.esc_cnt);
        }

        // Full encode_residuals SIMD vs scalar byte-identical check.
        std::vector<uint8_t> enc_s, enc_c;
        {
            ScopedTakxSimd const g(false);
            enc_s = encode_residuals(res.data(), kLen, 4, par.data());
        }
        {
            ScopedTakxSimd const g(true);
            enc_c = encode_residuals(res.data(), kLen, 4, par.data());
        }
        CHECK(enc_s == enc_c);
    }
}

TEST_CASE("item9_round2_simd_probe_nlms_burg_rans_bit_exact") {
    using namespace takx::detail;
    using namespace takx::rans;

    struct ScopedTakxSimd {
        bool prev = false;
        explicit ScopedTakxSimd(bool disable) noexcept : prev(takx::simd::simd_disabled()) {
            takx::simd::set_simd_disabled(disable);
        }
        ~ScopedTakxSimd() noexcept { takx::simd::set_simd_disabled(prev); }
    };

    // 1. burg_update_and_dot_inplace_fast_d_simd exact 0-ULP parity vs burg_update_and_dot_inplace_d_simd.
    {
        uint32_t rng = 0x20920001u;
        for (int const n : {3, 4, 7, 8, 9, 15, 16, 17, 31, 32, 33, 64, 127, 256, 513}) {
            std::vector<double> f0(static_cast<size_t>(n));
            std::vector<double> b0(static_cast<size_t>(n));
            std::vector<double> w(static_cast<size_t>(n));
            for (int i = 0; i < n; ++i) {
                rng = rng * 1664525u + 1013904223u;
                f0[static_cast<size_t>(i)] = static_cast<double>(static_cast<int32_t>(rng) >> 12) * 0.25;
                rng = rng * 1664525u + 1013904223u;
                b0[static_cast<size_t>(i)] = static_cast<double>(static_cast<int32_t>(rng) >> 12) * 0.25;
                rng = rng * 1664525u + 1013904223u;
                w[static_cast<size_t>(i)] = 0.25 + static_cast<double>(rng & 1023u) / 1024.0;
            }
            for (bool const use_w : {false, true}) {
                const double *wp = use_w ? (w.data() + 1) : nullptr;
                for (double const k_q : {-0.995, -0.37, 0.0, 0.72, 0.995}) {
                    std::vector<double> fa = f0, ba = b0, fb = f0, bb = b0;
                    double na = 0.0, da = 0.0, nb = 0.0, db = 0.0;
                    double ra =
                        takx::simd::burg_update_and_dot_inplace_d_simd<false>(fa.data(), ba.data(), wp, n, k_q, na, da);
                    double rb =
                        takx::simd::burg_update_and_dot_inplace_fast_d_simd(fb.data(), bb.data(), wp, n, k_q, nb, db);
                    CHECK(std::abs(ra - rb) <= 1e-12 * std::max(1.0, std::abs(ra)));
                    CHECK_EQ(std::bit_cast<uint64_t>(na), std::bit_cast<uint64_t>(nb));
                    CHECK_EQ(std::bit_cast<uint64_t>(da), std::bit_cast<uint64_t>(db));
                    CHECK_EQ(std::memcmp(fa.data(), fb.data(), static_cast<size_t>(n) * sizeof(double)), 0);
                    CHECK_EQ(std::memcmp(ba.data(), bb.data(), static_cast<size_t>(n) * sizeof(double)), 0);
                }
            }
        }
    }

    // 2. Register-resident Huber NLMS encode range (T=16,32,64,128,256,512; b=1 and b>1; high |reg|; high |w|).
    {
        uint32_t rng = 0x20920002u;
        constexpr int kLen = 384;
        std::vector<int64_t> src(kLen);
        std::vector<int64_t> ref_sig(kLen);
        for (int i = 0; i < kLen; ++i) {
            rng = rng * 1664525u + 1013904223u;
            src[static_cast<size_t>(i)] = static_cast<int64_t>(static_cast<int32_t>(rng) >> 12);
            rng = rng * 1664525u + 1013904223u;
            ref_sig[static_cast<size_t>(i)] = static_cast<int64_t>(static_cast<int32_t>(rng) >> 12);
        }
        // Inject spikes to hit Huber clipping and force large weights.
        src[100] = 500000;
        src[220] = -500000;
        for (uint8_t const tc : {uint8_t{0}, uint8_t{1}, uint8_t{2}, uint8_t{3}, uint8_t{4}, uint8_t{5}}) {
            int const T = kHuberTaps[tc];
            for (uint8_t const bc : {uint8_t{0}, uint8_t{1}}) {
                for (uint8_t const hc : {uint8_t{0}, uint8_t{2}}) {
                    for (bool const leak : {false, true}) {
                        HuberNlmsStage st{};
                        st.tap_code = tc;
                        st.shift_s = 4;
                        st.mu_code = 3;
                        st.huber_code = hc;
                        st.leak = leak;
                        st.batch_code = bc;

                        std::vector<int16_t> reg;
                        uint64_t init_E = 0;
                        prepare_huber_nlms_reg(ref_sig.data(), kLen, T, false, st.shift_s, reg, init_E);
                        // Also clamp-test edge values near 16383.
                        for (int j = 0; j < std::min<int>(static_cast<int>(reg.size()), 64); ++j) {
                            reg[static_cast<size_t>(j)] = (j & 1) ? int16_t{16383} : int16_t{-16383};
                        }

                        std::vector<int64_t> out_simd(kLen, 0), out_scal(kLen, 0);
                        HuberNlmsState sa{}, sb{};
                        sa.E = init_E;
                        sb.E = init_E;
                        sa.err_ema = 64u;
                        sb.err_ema = 64u;
                        // Seed large weights to cross kFastI32MaxW and kSingleChunkMaxW thresholds.
                        for (int j = 0; j < T; ++j) {
                            int16_t const w0 = static_cast<int16_t>((j & 1) ? 10000 : -10000);
                            sa.w[j] = w0;
                            sb.w[j] = w0;
                        }
                        {
                            ScopedTakxSimd const g(false);
                            run_huber_nlms_encode_range(src.data(), reg.data(), out_simd.data(), 0, kLen, kLen, st, sa);
                        }
                        {
                            ScopedTakxSimd const g(true);
                            run_huber_nlms_encode_range(src.data(), reg.data(), out_scal.data(), 0, kLen, kLen, st, sb);
                        }
                        CHECK(out_simd == out_scal);
                        CHECK_EQ(std::memcmp(sa.w, sb.w, static_cast<size_t>(T) * sizeof(int16_t)), 0);
                        CHECK_EQ(sa.E, sb.E);
                        CHECK_EQ(sa.err_ema, sb.err_ema);
                    }
                }
            }
        }
    }

    // 3. eval_expanded_lpc_fwd_probe_bits SIMD vs scalar across all modes, n_ovf=0/17/32/>32, blen=128/192/256,
    //    alternating signs for lo_fits_i32, pos < P, clamp on/off, and residual > 2^38.
    {
        uint32_t rng = 0x20920003u;
        for (int const sf_len : {4096, 6144, 16384, 24576}) {
            LpcProbeLayout const lay = make_lpc_probe_layout(sf_len, (sf_len == 24576) ? 16 : 8, false);
            CHECK(lay.n_blocks > 0);
            if (sf_len == 24576) CHECK_EQ(lay.total_samples, 4096);
            int const max_P = 64;
            int const pos = 128;
            std::vector<int64_t> x(static_cast<size_t>(pos + sf_len + 64), 0);
            for (size_t i = 0; i < x.size(); ++i) {
                rng = rng * 1664525u + 1013904223u;
                x[i] = static_cast<int64_t>(static_cast<int32_t>(rng) >> 8);
            }
            for (int const mode : {0, 1, 2, 3}) {
                int const P = (mode == 2 || mode == 3) ? max_P : 32;
                ExpandedLpc lpc{};
                lpc.order = P;
                lpc.qbits = 15;
                for (int j = 0; j < P; ++j) {
                    if (mode == 0) {
                        lpc.c_rev32[static_cast<size_t>(j)] = (j & 1) ? 1200 : -1100;
                    } else if (mode == 1) {
                        // Split-15 with alternating signs and n_ovf = 18 (fits in kMaxLpcOvf = 32).
                        lpc.c_rev32[static_cast<size_t>(j)] =
                            (j < 18) ? ((j & 1) ? 45000 : -45000) : ((j & 1) ? 1500 : -1500);
                    } else if (mode == 2) {
                        // n_ovf = 32 exact boundary.
                        lpc.c_rev32[static_cast<size_t>(j)] =
                            (j < 32) ? ((j & 1) ? 40000 : -40000) : ((j & 1) ? 1200 : -1200);
                    } else {
                        // n_ovf > 32 -> forces fits_i16 = false -> i32 path.
                        lpc.c_rev32[static_cast<size_t>(j)] =
                            (j < 36) ? ((j & 1) ? 48000 : -48000) : ((j & 1) ? 1000 : -1000);
                    }
                    int64_t const ac = std::abs(static_cast<int64_t>(lpc.c_rev32[static_cast<size_t>(j)]));
                    lpc.sum_abs += ac;
                    lpc.max_abs = std::max(lpc.max_abs, ac);
                }
                build_lpc_i16_split(lpc, false);
                if (mode == 1) CHECK_EQ(lpc.n_ovf, 18);
                if (mode == 2) CHECK_EQ(lpc.n_ovf, 32);
                if (mode == 3) CHECK(!lpc.fits_i16);

                PreparedLpcInput prep{};
                fill_prepared_lpc_input(x.data(), pos - P, pos + sf_len, 0, prep);
                for (bool const clamp_on : {false, true}) {
                    RangeClamp const cl{clamp_on, -8388608LL, 8388607LL};
                    double b_simd = 0.0, b_scal = 0.0;
                    bool ok_s = false, ok_c = false;
                    {
                        ScopedTakxSimd const g(false);
                        ok_s = eval_expanded_lpc_fwd_probe_bits(x.data(), pos, lay, lpc, 0, cl, &prep, b_simd);
                    }
                    {
                        ScopedTakxSimd const g(true);
                        ok_c = eval_expanded_lpc_fwd_probe_bits(x.data(), pos, lay, lpc, 0, cl, &prep, b_scal);
                    }
                    CHECK_EQ(ok_s, ok_c);
                    if (ok_s) CHECK_EQ(std::bit_cast<uint64_t>(b_simd), std::bit_cast<uint64_t>(b_scal));
                }
            }
            // Also check pos < P fallback and > 2^38 overflow rejection.
            {
                ExpandedLpc lpc{};
                lpc.order = 32;
                lpc.qbits = 15;
                lpc.c_rev32[0] = 32768;
                lpc.sum_abs = 32768;
                lpc.max_abs = 32768;
                build_lpc_i16_split(lpc, false);
                PreparedLpcInput prep{};
                fill_prepared_lpc_input(x.data(), 0, sf_len + 64, 0, prep);
                double bs = 0.0, bc = 0.0;
                bool oks = false, okc = false;
                {
                    ScopedTakxSimd const g(false);
                    oks = eval_expanded_lpc_fwd_probe_bits(x.data(), 8, lay, lpc, 0, {}, &prep, bs);
                }
                {
                    ScopedTakxSimd const g(true);
                    okc = eval_expanded_lpc_fwd_probe_bits(x.data(), 8, lay, lpc, 0, {}, &prep, bc);
                }
                CHECK_EQ(oks, okc);
                if (oks) CHECK_EQ(std::bit_cast<uint64_t>(bs), std::bit_cast<uint64_t>(bc));

                std::vector<int64_t> x_ovf = x;
                x_ovf[static_cast<size_t>(pos) + static_cast<size_t>(lay.offsets[0]) + size_t{4}] = (int64_t{1} << 40);
                fill_prepared_lpc_input(x_ovf.data(), pos - 32, pos + sf_len, 0, prep);
                {
                    ScopedTakxSimd const g(false);
                    oks = eval_expanded_lpc_fwd_probe_bits(x_ovf.data(), pos, lay, lpc, 0, {}, &prep, bs);
                }
                {
                    ScopedTakxSimd const g(true);
                    okc = eval_expanded_lpc_fwd_probe_bits(x_ovf.data(), pos, lay, lpc, 0, {}, &prep, bc);
                }
                CHECK(!oks);
                CHECK(!okc);
            }
        }
    }

    // 4. polish_parcor_codes SIMD vs scalar parity on 16-bit and 24-bit signals (sparse-delta probe path).
    {
        uint32_t rng = 0x20920004u;
        constexpr int kPos = 64;
        constexpr int kSfLen = 4096;
        for (int const shift_bits : {17, 9}) {
            std::vector<int64_t> full_x(kPos + kSfLen, 0);
            int64_t st = 0;
            for (size_t i = 0; i < full_x.size(); ++i) {
                rng = rng * 1664525u + 1013904223u;
                int64_t const n = static_cast<int64_t>(static_cast<int32_t>(rng) >> shift_bits);
                st = (st * 7) / 8 + n;
                full_x[i] = st;
            }
            std::vector<int32_t> q_init(24, 0);
            q_init[0] = 600;
            q_init[1] = -250;
            q_init[2] = 90;
            q_init[3] = -40;
            q_init[8] = 12;
            ExpandedLpc init_lpc{};
            expand_parcor_levinson(q_init, 1u, false, init_lpc, 13);
            std::vector<int64_t> e_init(kSfLen, 0);
            PreparedLpcInput prep = prepare_lpc_input(full_x.data(), 0, kPos + kSfLen, 0);
            CHECK(apply_expanded_lpc_fwd_at(full_x.data(), kPos, kSfLen, init_lpc, 0, {}, e_init.data(), &prep));
            double const rd_init = estimate_residual_bits(e_init.data(), kSfLen) +
                                   static_cast<double>(estimate_parcor_pack_bits(q_init, 1u));

            std::vector<int32_t> qa = q_init, qb = q_init;
            std::vector<int64_t> ea = e_init, eb = e_init;
            double rda = rd_init, rdb = rd_init;
            {
                ScopedTakxSimd const g(false);
                polish_parcor_codes(full_x.data(), kPos, kSfLen, qa, 1u, 13, 0, {}, 12, 2, false, ea, rda, 0.0, &prep);
            }
            {
                ScopedTakxSimd const g(true);
                polish_parcor_codes(full_x.data(), kPos, kSfLen, qb, 1u, 13, 0, {}, 12, 2, false, eb, rdb, 0.0, &prep);
            }
            CHECK(qa == qb);
            CHECK(ea == eb);
            CHECK_EQ(std::bit_cast<uint64_t>(rda), std::bit_cast<uint64_t>(rdb));
        }
    }

    // 5. quick_ggd_bytes SIMD vs scalar including values >= 2^47 and sparse residuals.
    {
        uint32_t rng = 0x20920005u;
        constexpr int kLen = 1024;
        std::vector<int64_t> res(kLen, 0);
        for (int i = 0; i < kLen; ++i) {
            rng = rng * 1664525u + 1013904223u;
            res[static_cast<size_t>(i)] = static_cast<int64_t>(static_cast<int32_t>(rng) >> 18);
        }
        res[33] = (int64_t{1} << 48) + 12345;
        res[517] = -(int64_t{1} << 49);
        size_t s_simd = 0, s_scal = 0;
        {
            ScopedTakxSimd const g(false);
            s_simd = quick_ggd_bytes(res.data(), kLen);
        }
        {
            ScopedTakxSimd const g(true);
            s_scal = quick_ggd_bytes(res.data(), kLen);
        }
        CHECK_EQ(s_simd, s_scal);
    }
}

TEST_CASE("item9_round3_split12_pair_nlms_fft_rans_bit_exact") {
    using namespace takx::detail;
    using namespace takx::rans;

    struct ScopedTakxSimd {
        bool prev = false;
        explicit ScopedTakxSimd(bool disable) noexcept : prev(takx::simd::simd_disabled()) {
            takx::simd::set_simd_disabled(disable);
        }
        ~ScopedTakxSimd() noexcept { takx::simd::set_simd_disabled(prev); }
    };

    // 1. split12 + c_hi_blk_mask (n_ovf = 0, 10, 40, 80) + pos == 0 + blen = 128/192/256 + total_samples == 4096.
    for (int const blen : {128, 192, 256}) {
        int const max_blocks = (blen == 128) ? 16 : ((blen == 192) ? 12 : 16); // blen=256, nb=16 -> total=4096!
        int const sf_len = std::max(blen * max_blocks, 4096);
        int const pos = 128;
        LpcProbeLayout lay{};
        lay.n_blocks = max_blocks;
        lay.block_len = blen;
        lay.total_samples = max_blocks * blen;
        int const step = (sf_len - blen) / std::max(1, max_blocks - 1);
        for (int b = 0; b < max_blocks; ++b) lay.offsets[static_cast<size_t>(b)] = b * step;

        std::vector<int64_t> x(static_cast<size_t>(pos + sf_len + 64), 0);
        uint32_t rng = 0x30930001u + static_cast<uint32_t>(blen);
        for (size_t i = 0; i < x.size(); ++i) {
            rng = rng * 1664525u + 1013904223u;
            // Range inside [-134209536, 134209536] -> triggers split12 on x86 AVX2.
            x[i] = static_cast<int64_t>(static_cast<int32_t>(rng) >> 5);
        }
        x[static_cast<size_t>(pos) + size_t{1}] = 134209536LL;
        x[static_cast<size_t>(pos) + size_t{2}] = -134209536LL;

        for (int const n_hi : {0, 10, 40, 80}) {
            int const P = (n_hi >= 40) ? 128 : 64;
            ExpandedLpc lpc{};
            lpc.order = P;
            lpc.qbits = 15;
            for (int j = 0; j < P; ++j) {
                int32_t const val = (j < n_hi) ? ((j & 1) ? 45000 : -45000) : ((j & 1) ? 1400 : -1300);
                lpc.c_rev32[static_cast<size_t>(j)] = val;
                int64_t const ac = std::abs(static_cast<int64_t>(val));
                lpc.sum_abs += ac;
                lpc.max_abs = std::max(lpc.max_abs, ac);
            }
            build_lpc_i16_split(lpc, false);
            CHECK(lpc.fits_c_split);
            if (n_hi > 0) CHECK(lpc.c_hi_blk_mask != 0u);
            if (n_hi > 32) CHECK(!lpc.fits_i16);

            PreparedLpcInput prep{};
            fill_prepared_lpc_input(x.data(), 0, static_cast<int>(x.size()), 0, prep);
#if TAK_X86_SIMD
            CHECK(prep.has_split12);
            CHECK_EQ(prep.split_shift, 12);
#endif
            for (int const p_start : {pos, 0}) {
                for (bool const cl_on : {false, true}) {
                    RangeClamp const cl{cl_on, -67108864LL, 67108863LL};
                    std::vector<int64_t> fs(static_cast<size_t>(sf_len), 0), fc(static_cast<size_t>(sf_len), 0);
                    bool ofs = false, ofc = false;
                    {
                        ScopedTakxSimd const g(false);
                        ofs = apply_expanded_lpc_fwd_at(x.data(), p_start, sf_len, lpc, 0, cl, fs.data(), &prep);
                    }
                    {
                        ScopedTakxSimd const g(true);
                        ofc = apply_expanded_lpc_fwd_at(x.data(), p_start, sf_len, lpc, 0, cl, fc.data(), &prep);
                    }
                    CHECK_EQ(ofs, ofc);
                    if (ofs) CHECK(fs == fc);

                    double bs = 0.0, bc = 0.0;
                    bool oks = false, okc = false;
                    {
                        ScopedTakxSimd const g(false);
                        oks = eval_expanded_lpc_fwd_probe_bits(x.data(), p_start, lay, lpc, 0, cl, &prep, bs);
                    }
                    {
                        ScopedTakxSimd const g(true);
                        okc = eval_expanded_lpc_fwd_probe_bits(x.data(), p_start, lay, lpc, 0, cl, &prep, bc);
                    }
                    CHECK_EQ(oks, okc);
                    if (oks) CHECK_EQ(std::bit_cast<uint64_t>(bs), std::bit_cast<uint64_t>(bc));
                }
            }
        }
    }

    // 2. eval_expanded_lpc_fwd_probe_bits_pair (i16 & split12, pos==0, and one candidate overflowing).
    for (int const shift_bits : {17, 6}) {
        int const P = 48;
        int const pos = 64;
        int const blen = 256;
        int const sf_len = 4096;
        LpcProbeLayout lay{};
        lay.n_blocks = 16;
        lay.block_len = blen;
        lay.total_samples = 4096;
        for (int b = 0; b < 16; ++b) lay.offsets[static_cast<size_t>(b)] = b * 256;

        std::vector<int64_t> x(static_cast<size_t>(pos + sf_len), 0);
        uint32_t rng = 0x30930002u + static_cast<uint32_t>(shift_bits);
        for (size_t i = 0; i < x.size(); ++i) {
            rng = rng * 1664525u + 1013904223u;
            x[i] = static_cast<int64_t>(static_cast<int32_t>(rng) >> shift_bits);
        }
        PreparedLpcInput prep{};
        fill_prepared_lpc_input(x.data(), 0, static_cast<int>(x.size()), 0, prep);

        ExpandedLpc la{}, lb{};
        la.order = lb.order = P;
        la.qbits = lb.qbits = 15;
        for (int j = 0; j < P; ++j) {
            la.c_rev32[static_cast<size_t>(j)] = (j < 4) ? ((j & 1) ? 42000 : -42000) : ((j & 1) ? 800 : -700);
            lb.c_rev32[static_cast<size_t>(j)] = (j < 20) ? ((j & 1) ? 38000 : -38000) : ((j & 1) ? 600 : -500);
            la.sum_abs += std::abs(static_cast<int64_t>(la.c_rev32[static_cast<size_t>(j)]));
            lb.sum_abs += std::abs(static_cast<int64_t>(lb.c_rev32[static_cast<size_t>(j)]));
            la.max_abs = std::max(la.max_abs, std::abs(static_cast<int64_t>(la.c_rev32[static_cast<size_t>(j)])));
            lb.max_abs = std::max(lb.max_abs, std::abs(static_cast<int64_t>(lb.c_rev32[static_cast<size_t>(j)])));
        }
        build_lpc_i16_split(la, false);
        build_lpc_i16_split(lb, false);

        for (int const p_start : {pos, 0}) {
            bool ok_a = false, ok_b = false, ref_oa = false, ref_ob = false;
            double ba = 0.0, bb = 0.0, ref_ba = 0.0, ref_bb = 0.0;
            {
                ScopedTakxSimd const g(true);
                ref_oa = eval_expanded_lpc_fwd_probe_bits(x.data(), p_start, lay, la, 0, {}, &prep, ref_ba);
                ref_ob = eval_expanded_lpc_fwd_probe_bits(x.data(), p_start, lay, lb, 0, {}, &prep, ref_bb);
            }
            {
                ScopedTakxSimd const g(false);
                eval_expanded_lpc_fwd_probe_bits_pair(x.data(), p_start, lay, la, lb, 0, {}, &prep, ok_a, ba, ok_b, bb);
            }
            CHECK_EQ(ok_a, ref_oa);
            CHECK_EQ(ok_b, ref_ob);
            if (ok_a) CHECK_EQ(std::bit_cast<uint64_t>(ba), std::bit_cast<uint64_t>(ref_ba));
            if (ok_b) CHECK_EQ(std::bit_cast<uint64_t>(bb), std::bit_cast<uint64_t>(ref_bb));
        }

        // One candidate overflows via giant c_rev32[0] on a large sample while the other succeeds.
        ExpandedLpc l_ok = la;
        ExpandedLpc l_bad = lb;
        l_bad.c_rev32.fill(0);
        l_bad.sum_abs = 0;
        l_bad.max_abs = 0;
        l_bad.c_rev32[0] = 1000000;
        l_bad.sum_abs = 1000000;
        l_bad.max_abs = 1000000;
        build_lpc_i16_split(l_bad, false);
        std::vector<int64_t> x_edge = x;
        x_edge[static_cast<size_t>(pos) + size_t{10}] = (int64_t{1} << 20);
        x_edge[static_cast<size_t>(pos) + size_t{11}] = 0;
        fill_prepared_lpc_input(x_edge.data(), 0, static_cast<int>(x_edge.size()), 0, prep);
        bool ok_a = true, ok_b = true, ref_oa = true, ref_ob = true;
        double ba = 0.0, bb = 0.0, ref_ba = 0.0, ref_bb = 0.0;
        {
            ScopedTakxSimd const g(true);
            ref_oa = eval_expanded_lpc_fwd_probe_bits(x_edge.data(), pos, lay, l_ok, 0, {}, &prep, ref_ba);
            ref_ob = eval_expanded_lpc_fwd_probe_bits(x_edge.data(), pos, lay, l_bad, 0, {}, &prep, ref_bb);
        }
        {
            ScopedTakxSimd const g(false);
            eval_expanded_lpc_fwd_probe_bits_pair(x_edge.data(), pos, lay, l_ok, l_bad, 0, {}, &prep, ok_a, ba, ok_b,
                                                  bb);
        }
        CHECK_EQ(ok_a, ref_oa);
        CHECK_EQ(ok_b, ref_ob);
        if (ok_a) CHECK_EQ(std::bit_cast<uint64_t>(ba), std::bit_cast<uint64_t>(ref_ba));
        if (ok_b) CHECK_EQ(std::bit_cast<uint64_t>(bb), std::bit_cast<uint64_t>(ref_bb));
    }

    // 3. run_huber_nlms_encode_range FastShift=true, B=8, T=16..512, small & large max_reg.
    for (uint8_t tc = 0; tc < 8; ++tc) {
        int const T = kHuberTaps[tc];
        bool const is_cross = kHuberIsCross[tc];
        int const len = 384;
        for (int const shift_r : {12, 1}) {
            std::vector<int64_t> sig(static_cast<size_t>(len), 0), par(static_cast<size_t>(len), 0);
            uint32_t rng = 0x30930003u + static_cast<uint32_t>(tc) * 37u + static_cast<uint32_t>(shift_r);
            for (int i = 0; i < len; ++i) {
                rng = rng * 1664525u + 1013904223u;
                sig[static_cast<size_t>(i)] = static_cast<int64_t>(static_cast<int32_t>(rng) >> shift_r);
                rng = rng * 1664525u + 1013904223u;
                par[static_cast<size_t>(i)] = static_cast<int64_t>(static_cast<int32_t>(rng) >> shift_r);
            }
            HuberNlmsStage st{};
            st.tap_code = tc;
            st.mu_code = 4u;
            st.batch_code = 1u; // B = 8
            st.init_reg_code = 2u;
            st.huber_code = 3u;
            st.shift_s = 4; // FastShift = true
            st.leak = ((tc & 1u) != 0u);
            std::vector<int16_t> reg;
            uint64_t init_E = 0ULL;
            prepare_huber_nlms_reg(is_cross ? par.data() : sig.data(), len, T, is_cross, st.shift_s, reg, init_E);
            HuberNlmsState ss{}, sc{};
            ss.E = sc.E = init_E;
            ss.err_ema = sc.err_ema = 512ULL;
            std::vector<int64_t> os(static_cast<size_t>(len), 0), oc(static_cast<size_t>(len), 0);
            {
                ScopedTakxSimd const g(false);
                run_huber_nlms_encode_range(sig.data(), reg.data(), os.data(), 0, len, len, st, ss);
            }
            {
                ScopedTakxSimd const g(true);
                run_huber_nlms_encode_range(sig.data(), reg.data(), oc.data(), 0, len, len, st, sc);
            }
            CHECK(os == oc);
            CHECK_EQ(ss.E, sc.E);
            CHECK_EQ(ss.err_ema, sc.err_ema);
        }
    }

    // 4. compute_autocorr_fft + cached/uncached compute_windowed_parcor_multi.
    {
        std::array<uint8_t, 2> const grids{1u, 3u};
        for (int const len : {256, 512, 1024, 2048, 4096}) {
            std::vector<int64_t> xi(static_cast<size_t>(len), 0);
            std::vector<double> xd(static_cast<size_t>(len), 0.0);
            uint32_t rng = 0x30930004u + static_cast<uint32_t>(len);
            for (int i = 0; i < len; ++i) {
                rng = rng * 1664525u + 1013904223u;
                xi[static_cast<size_t>(i)] = static_cast<int64_t>(static_cast<int32_t>(rng) >> 12);
                xd[static_cast<size_t>(i)] = static_cast<double>(xi[static_cast<size_t>(i)]);
            }
            int const max_lag = 64;
            std::vector<double> rs(static_cast<size_t>(max_lag + 1), 0.0);
            std::vector<double> rc(static_cast<size_t>(max_lag + 1), 0.0);
            {
                ScopedTakxSimd const g(false);
                compute_autocorr_fft(xd.data(), len, max_lag, rs.data());
            }
            {
                ScopedTakxSimd const g(true);
                compute_autocorr_fft(xd.data(), len, max_lag, rc.data());
            }
            for (int k = 0; k <= max_lag; ++k) {
                CHECK_EQ(std::bit_cast<uint64_t>(rs[static_cast<size_t>(k)]),
                         std::bit_cast<uint64_t>(rc[static_cast<size_t>(k)]));
            }
            for (int const wm : {0, 1, 2}) {
                std::vector<std::vector<int32_t>> qa, qb;
                compute_windowed_parcor_multi(xi.data(), len, 32, wm, grids, qa);
                // Second call hits the thread_local window cache.
                compute_windowed_parcor_multi(xi.data(), len, 32, wm, grids, qb);
                CHECK(qa == qb);
            }
        }
    }

    // 5. encode_residuals / decode_residuals round-trip (mod_mode 0, 1, 2 + n_kb==2 fused histogram + >= 2^46).
    {
        constexpr int kLen = 4096;
        std::vector<int64_t> par(kLen, 0), res_lap(kLen, 0), res_sparse(kLen, 0), res_big(kLen, 0);
        uint32_t rng = 0x30930005u;
        for (int i = 0; i < kLen; ++i) {
            rng = rng * 1664525u + 1013904223u;
            int64_t const a = static_cast<int64_t>((rng >> 20) & 0x3FFu);
            par[static_cast<size_t>(i)] = (rng & 1u) ? a : -a;
            int64_t const b = static_cast<int64_t>((rng >> 18) & 0xFFu);
            res_lap[static_cast<size_t>(i)] = (rng & 2u) ? (b / 2) : -(b / 2);
            res_sparse[static_cast<size_t>(i)] = ((i % 9) == 0) ? ((rng & 4u) ? 700LL : -700LL) : 0LL;
            res_big[static_cast<size_t>(i)] = (rng & 8u) ? (b * 100LL) : -(b * 100LL);
        }
        res_big[7] = (int64_t{1} << 47) + 99;
        res_big[513] = -(int64_t{1} << 47) - 55;
        for (int const preset : {0, 1, 2, 3, 4}) {
            for (const auto *arr : {&res_lap, &res_sparse, &res_big}) {
                const int64_t *pp = (preset >= 1) ? par.data() : nullptr;
                std::vector<uint8_t> const enc = encode_residuals(arr->data(), kLen, preset, pp);
                std::vector<int64_t> dec(kLen, 0);
                decode_residuals(enc, dec.data(), kLen, pp);
                CHECK(dec == *arr);
            }
        }
    }

    // 6. Round 4 Track 04 regression: split12 with hi_mask==0, large c_rev32 (±28000), n_clo_lane_chunks >= 2.
    {
        constexpr int P = 64;
        constexpr int pos = 128;
        constexpr int sf_len = 4096;
        LpcProbeLayout lay{};
        lay.n_blocks = 16;
        lay.block_len = 256;
        lay.total_samples = 4096;
        for (int b = 0; b < 16; ++b) lay.offsets[static_cast<size_t>(b)] = b * 256;

        std::vector<int64_t> x(pos + sf_len + 64, 0);
        uint32_t rng = 0x40940001u;
        for (size_t i = 0; i < x.size(); ++i) {
            rng = rng * 1664525u + 1013904223u;
            // Inside [-134209536, 134209536] with max_hi > 1200 so hi_fits_i32 is false.
            x[i] = static_cast<int64_t>(static_cast<int32_t>(rng) >> 5);
        }
        ExpandedLpc lpc{};
        lpc.order = P;
        lpc.qbits = 15;
        for (int j = 0; j < P; ++j) {
            int32_t const v = (j & 1) ? 28000 : -28000;
            lpc.c_rev32[static_cast<size_t>(j)] = v;
            lpc.sum_abs += 28000;
            lpc.max_abs = 28000;
        }
        build_lpc_i16_split(lpc, false);
        CHECK_EQ(lpc.c_hi_blk_mask, uint16_t{0u});
        CHECK(lpc.fits_i16);
        CHECK(lpc.fits_c_split);
        CHECK(lpc.n_clo_lane_chunks >= 2);
        CHECK_EQ(lpc.n_clo_lane_chunks, lpc.n_lane_chunks);
        CHECK(lpc.clo_lane_chunks[0].j1 > 0);

        PreparedLpcInput prep{};
        fill_prepared_lpc_input(x.data(), 0, static_cast<int>(x.size()), 0, prep);
#if TAK_X86_SIMD
        CHECK(prep.has_split12);
#endif
        CHECK(static_cast<int64_t>(prep.max_hi) * lpc.sum_abs_clo16 > 2140000000LL);

        std::vector<int64_t> fs(sf_len, 0), fc(sf_len, 0);
        bool ofs = false, ofc = false;
        {
            ScopedTakxSimd const g(false);
            ofs = apply_expanded_lpc_fwd_at(x.data(), pos, sf_len, lpc, 0, {}, fs.data(), &prep);
        }
        {
            ScopedTakxSimd const g(true);
            ofc = apply_expanded_lpc_fwd_at(x.data(), pos, sf_len, lpc, 0, {}, fc.data(), &prep);
        }
        CHECK_EQ(ofs, ofc);
        if (ofs) CHECK(fs == fc);

        double bs = 0.0, bc = 0.0;
        bool oks = false, okc = false;
        {
            ScopedTakxSimd const g(false);
            oks = eval_expanded_lpc_fwd_probe_bits(x.data(), pos, lay, lpc, 0, {}, &prep, bs);
        }
        {
            ScopedTakxSimd const g(true);
            okc = eval_expanded_lpc_fwd_probe_bits(x.data(), pos, lay, lpc, 0, {}, &prep, bc);
        }
        CHECK_EQ(oks, okc);
        if (oks) CHECK_EQ(std::bit_cast<uint64_t>(bs), std::bit_cast<uint64_t>(bc));
    }

    // 7. Round 4 lpc_fwd_probe_bits_i32_pair_avx2 (both dense hi_mask and max_ab > 134M + one overflow).
    for (bool const dense_split12 : {true, false}) {
        constexpr int P = 64;
        constexpr int pos = 64;
        constexpr int sf_len = 4096;
        LpcProbeLayout lay{};
        lay.n_blocks = 16;
        lay.block_len = 256;
        lay.total_samples = 4096;
        for (int b = 0; b < 16; ++b) lay.offsets[static_cast<size_t>(b)] = b * 256;

        std::vector<int64_t> x(pos + sf_len, 0);
        uint32_t rng = dense_split12 ? 0x40940002u : 0x40940003u;
        for (size_t i = 0; i < x.size(); ++i) {
            rng = rng * 1664525u + 1013904223u;
            x[i] = static_cast<int64_t>(static_cast<int32_t>(rng) >> (dense_split12 ? 6 : 3));
        }
        PreparedLpcInput prep{};
        fill_prepared_lpc_input(x.data(), 0, static_cast<int>(x.size()), 0, prep);
        if (!dense_split12) {
            x[pos + 5] = 200000000LL; // Force > 134209536LL -> split15/i32.
            fill_prepared_lpc_input(x.data(), 0, static_cast<int>(x.size()), 0, prep);
        }

        ExpandedLpc la{}, lb{};
        la.order = lb.order = P;
        la.qbits = lb.qbits = 15;
        for (int j = 0; j < P; ++j) {
            int32_t const va = (j & 1) ? 48000 : -47000;
            int32_t const vb = (j & 1) ? 42000 : -41000;
            la.c_rev32[static_cast<size_t>(j)] = va;
            lb.c_rev32[static_cast<size_t>(j)] = vb;
            la.sum_abs += std::abs(static_cast<int64_t>(va));
            lb.sum_abs += std::abs(static_cast<int64_t>(vb));
            la.max_abs = std::max(la.max_abs, std::abs(static_cast<int64_t>(va)));
            lb.max_abs = std::max(lb.max_abs, std::abs(static_cast<int64_t>(vb)));
        }
        build_lpc_i16_split(la, false);
        build_lpc_i16_split(lb, false);
        if (dense_split12) CHECK_EQ(std::popcount(la.c_hi_blk_mask), 4);

        bool oa = false, ob = false, ra = false, rb = false;
        double ba = 0.0, bb = 0.0, rba = 0.0, rbb = 0.0;
        {
            ScopedTakxSimd const g(true);
            ra = eval_expanded_lpc_fwd_probe_bits(x.data(), pos, lay, la, 0, {}, &prep, rba);
            rb = eval_expanded_lpc_fwd_probe_bits(x.data(), pos, lay, lb, 0, {}, &prep, rbb);
        }
        {
            ScopedTakxSimd const g(false);
            eval_expanded_lpc_fwd_probe_bits_pair(x.data(), pos, lay, la, lb, 0, {}, &prep, oa, ba, ob, bb);
        }
        CHECK_EQ(oa, ra);
        CHECK_EQ(ob, rb);
        if (oa) CHECK_EQ(std::bit_cast<uint64_t>(ba), std::bit_cast<uint64_t>(rba));
        if (ob) CHECK_EQ(std::bit_cast<uint64_t>(bb), std::bit_cast<uint64_t>(rbb));

        ExpandedLpc lbad = lb;
        lbad.c_rev32.fill(0);
        lbad.c_rev32[0] = 2000000;
        lbad.sum_abs = 2000000;
        lbad.max_abs = 2000000;
        build_lpc_i16_split(lbad, false);
        std::vector<int64_t> x_ovf = x;
        x_ovf[pos + 12] = (int64_t{1} << 20);
        x_ovf[pos + 13] = 0;
        fill_prepared_lpc_input(x_ovf.data(), 0, static_cast<int>(x_ovf.size()), 0, prep);
        {
            ScopedTakxSimd const g(true);
            ra = eval_expanded_lpc_fwd_probe_bits(x_ovf.data(), pos, lay, la, 0, {}, &prep, rba);
            rb = eval_expanded_lpc_fwd_probe_bits(x_ovf.data(), pos, lay, lbad, 0, {}, &prep, rbb);
        }
        {
            ScopedTakxSimd const g(false);
            eval_expanded_lpc_fwd_probe_bits_pair(x_ovf.data(), pos, lay, la, lbad, 0, {}, &prep, oa, ba, ob, bb);
        }
        CHECK_EQ(oa, ra);
        CHECK_EQ(ob, rb);
        if (oa) CHECK_EQ(std::bit_cast<uint64_t>(ba), std::bit_cast<uint64_t>(rba));
        if (ob) CHECK_EQ(std::bit_cast<uint64_t>(bb), std::bit_cast<uint64_t>(rbb));
    }

    // 8. Round 4 fit_sparse_lpc SIMD vs scalar exact 0-ULP parity (scan_step=1 and scan_step=2).
    for (int const len : {512, 4096, 8192}) {
        std::vector<int64_t> e2(static_cast<size_t>(len), 0);
        uint32_t rng = 0x40940004u + static_cast<uint32_t>(len);
        for (int i = 0; i < len; ++i) {
            rng = rng * 1664525u + 1013904223u;
            int64_t v = static_cast<int64_t>(static_cast<int32_t>(rng) >> 18);
            if (i >= 173) v += e2[static_cast<size_t>(i - 173)] / 2;
            if (i >= 311) v -= e2[static_cast<size_t>(i - 311)] / 3;
            e2[static_cast<size_t>(i)] = v;
        }
        PitchParams ltp{};
        SparseParams sa{}, sb{};
        std::vector<int64_t> ea, eb;
        bool oka = false, okb = false;
        {
            ScopedTakxSimd const g(false);
            oka = fit_sparse_lpc(e2, 16, 8, ltp, sa, ea, nullptr);
        }
        {
            ScopedTakxSimd const g(true);
            okb = fit_sparse_lpc(e2, 16, 8, ltp, sb, eb, nullptr);
        }
        CHECK_EQ(oka, okb);
        if (oka) {
            CHECK(sa.lags == sb.lags);
            CHECK(sa.taps == sb.taps);
            CHECK(ea == eb);
        }
    }

    // 9. Round 4 run_huber_nlms_encode_range B=4 FastShift=true (T = 32, 64, 128).
    for (uint8_t const tc : {uint8_t{1u}, uint8_t{2u}, uint8_t{3u}}) {
        int const T = kHuberTaps[tc];
        int const len = 384;
        std::vector<int64_t> sig(static_cast<size_t>(len), 0);
        uint32_t rng = 0x40940005u + static_cast<uint32_t>(tc);
        for (int i = 0; i < len; ++i) {
            rng = rng * 1664525u + 1013904223u;
            sig[static_cast<size_t>(i)] = static_cast<int64_t>(static_cast<int32_t>(rng) >> 12);
        }
        HuberNlmsStage st{};
        st.tap_code = tc;
        st.mu_code = 4u;
        st.batch_code = 0u; // B = 4
        st.init_reg_code = 2u;
        st.huber_code = 3u;
        st.shift_s = 4; // FastShift = true
        st.leak = (tc == 3u);
        std::vector<int16_t> reg;
        uint64_t init_E = 0ULL;
        prepare_huber_nlms_reg(sig.data(), len, T, false, st.shift_s, reg, init_E);
        HuberNlmsState ss{}, sc{};
        ss.E = sc.E = init_E;
        ss.err_ema = sc.err_ema = 256ULL;
        std::vector<int64_t> os(static_cast<size_t>(len), 0), oc(static_cast<size_t>(len), 0);
        {
            ScopedTakxSimd const g(false);
            run_huber_nlms_encode_range(sig.data(), reg.data(), os.data(), 0, len, len, st, ss);
        }
        {
            ScopedTakxSimd const g(true);
            run_huber_nlms_encode_range(sig.data(), reg.data(), oc.data(), 0, len, len, st, sc);
        }
        CHECK(os == oc);
        CHECK_EQ(ss.E, sc.E);
        CHECK_EQ(ss.err_ema, sc.err_ema);
    }
}

TEST_CASE("item9_round5_multiblock_pair_mismatch_polish_reg_bit_exact") {
    using namespace takx::detail;
#if TAK_X86_SIMD
    if (!takx::simd::cpu_supports_avx2()) return;
    struct ScopedTakxSimd {
        bool prev = false;
        explicit ScopedTakxSimd(bool disable) noexcept : prev(takx::simd::simd_disabled()) {
            takx::simd::set_simd_disabled(disable);
        }
        ~ScopedTakxSimd() noexcept { takx::simd::set_simd_disabled(prev); }
    };

    // 1. Mismatched-order eval_expanded_lpc_fwd_probe_bits_pair (i16, split12, i32) & pos == 0 vs pos > P_max.
    for (int const shift_bits : {17, 10, 4}) {
        for (int const blen : {128, 192, 256}) {
            int const nb = 6;
            int const sf_len = 4096;
            int const pos = 96;
            LpcProbeLayout lay{};
            lay.n_blocks = nb;
            lay.block_len = blen;
            lay.total_samples = nb * blen;
            for (int b = 0; b < nb; ++b) lay.offsets[static_cast<size_t>(b)] = b * ((sf_len - blen) / (nb - 1));
            // Keep offsets multiples of 16 only if desired; eval accepts arbitrary bpos.

            std::vector<int64_t> x(static_cast<size_t>(pos + sf_len), 0);
            uint32_t rng = 0x50950001u + static_cast<uint32_t>(shift_bits) * 131u + static_cast<uint32_t>(blen);
            for (size_t i = 0; i < x.size(); ++i) {
                rng = rng * 1664525u + 1013904223u;
                x[i] = static_cast<int64_t>(static_cast<int32_t>(rng) >> shift_bits);
            }
            PreparedLpcInput prep{};
            fill_prepared_lpc_input(x.data(), 0, static_cast<int>(x.size()), 0, prep);

            for (const auto &ord_pair : std::vector<std::pair<int, int>>{{32, 20}, {48, 64}, {16, 48}}) {
                ExpandedLpc la{}, lb{};
                la.order = ord_pair.first;
                lb.order = ord_pair.second;
                la.qbits = lb.qbits = 15;
                for (int j = 0; j < la.order; ++j) {
                    int32_t const v = (shift_bits == 4 && j < 4) ? ((j & 1) ? 45000 : -45000) : ((j & 1) ? 700 : -600);
                    la.c_rev32[static_cast<size_t>(j)] = v;
                    la.sum_abs += std::abs(static_cast<int64_t>(v));
                    la.max_abs = std::max(la.max_abs, std::abs(static_cast<int64_t>(v)));
                }
                for (int j = 0; j < lb.order; ++j) {
                    int32_t const v = (shift_bits == 4 && j < 8) ? ((j & 1) ? 41000 : -41000) : ((j & 1) ? 550 : -500);
                    lb.c_rev32[static_cast<size_t>(j)] = v;
                    lb.sum_abs += std::abs(static_cast<int64_t>(v));
                    lb.max_abs = std::max(lb.max_abs, std::abs(static_cast<int64_t>(v)));
                }
                build_lpc_i16_split(la, false);
                build_lpc_i16_split(lb, false);

                for (int const p_start : {pos, 0}) {
                    for (bool const cl_on : {false, true}) {
                        RangeClamp const cl{cl_on, -67108864LL, 67108863LL};
                        bool oka = false, okb = false, ref_oa = false, ref_ob = false;
                        double ba = 0.0, bb = 0.0, ref_ba = 0.0, ref_bb = 0.0;
                        {
                            ScopedTakxSimd const g(true);
                            ref_oa = eval_expanded_lpc_fwd_probe_bits(x.data(), p_start, lay, la, 0, cl, &prep, ref_ba);
                            ref_ob = eval_expanded_lpc_fwd_probe_bits(x.data(), p_start, lay, lb, 0, cl, &prep, ref_bb);
                        }
                        {
                            ScopedTakxSimd const g(false);
                            eval_expanded_lpc_fwd_probe_bits_pair(x.data(), p_start, lay, la, lb, 0, cl, &prep, oka, ba,
                                                                  okb, bb);
                        }
                        CHECK_EQ(oka, ref_oa);
                        CHECK_EQ(okb, ref_ob);
                        if (oka) CHECK_EQ(std::bit_cast<uint64_t>(ba), std::bit_cast<uint64_t>(ref_ba));
                        if (okb) CHECK_EQ(std::bit_cast<uint64_t>(bb), std::bit_cast<uint64_t>(ref_bb));
                    }
                }
            }
        }
    }

    // 2. Register-hoisted multi-block i16 and split12 single probes for P = 16, 32, 48, 64, 96 vs scalar.
    for (int const shift_bits : {17, 10}) {
        int const sf_len = 4096;
        int const pos = 128;
        LpcProbeLayout lay{};
        lay.n_blocks = 8;
        lay.block_len = 128;
        lay.total_samples = 1024;
        for (int b = 0; b < 8; ++b) lay.offsets[static_cast<size_t>(b)] = b * 512;
        std::vector<int64_t> x(static_cast<size_t>(pos + sf_len), 0);
        uint32_t rng = 0x50950002u + static_cast<uint32_t>(shift_bits);
        for (size_t i = 0; i < x.size(); ++i) {
            rng = rng * 1664525u + 1013904223u;
            x[i] = static_cast<int64_t>(static_cast<int32_t>(rng) >> shift_bits);
        }
        PreparedLpcInput prep{};
        fill_prepared_lpc_input(x.data(), 0, static_cast<int>(x.size()), 0, prep);
        for (int const P : {16, 32, 48, 64, 96}) {
            ExpandedLpc lpc{};
            lpc.order = P;
            lpc.qbits = 15;
            for (int j = 0; j < P; ++j) {
                int32_t const v = (j & 1) ? 900 : -850;
                lpc.c_rev32[static_cast<size_t>(j)] = v;
                lpc.sum_abs += std::abs(static_cast<int64_t>(v));
                lpc.max_abs = std::max(lpc.max_abs, std::abs(static_cast<int64_t>(v)));
            }
            build_lpc_i16_split(lpc, false);
            double bs = 0.0, bc = 0.0;
            bool oks = false, okc = false;
            {
                ScopedTakxSimd const g(false);
                oks = eval_expanded_lpc_fwd_probe_bits(x.data(), pos, lay, lpc, 0, {}, &prep, bs);
            }
            {
                ScopedTakxSimd const g(true);
                okc = eval_expanded_lpc_fwd_probe_bits(x.data(), pos, lay, lpc, 0, {}, &prep, bc);
            }
            CHECK_EQ(oks, okc);
            if (oks) CHECK_EQ(std::bit_cast<uint64_t>(bs), std::bit_cast<uint64_t>(bc));
        }
    }

    // 3. prepare_huber_nlms_reg AVX2 vs scalar across shift_s = 0,1,7,15,24, is_cross = false/true, edge inputs.
    for (int const len : {13, 255, 519}) {
        std::vector<int64_t> src(static_cast<size_t>(len), 0);
        uint32_t rng = 0x50950003u + static_cast<uint32_t>(len);
        for (int i = 0; i < len; ++i) {
            rng = rng * 1664525u + 1013904223u;
            src[static_cast<size_t>(i)] = static_cast<int64_t>(static_cast<int32_t>(rng));
        }
        src[0] = 0;
        if (len > 5) {
            src[1] = 1;
            src[2] = -1;
            src[3] = 32767;
            src[4] = -32768;
            src[5] = (int64_t{1} << 40);
            src[6] = -(int64_t{1} << 40);
        }
        for (bool const is_cross : {false, true}) {
            int const T = is_cross ? 32 : 64;
            for (int const sh : {0, 1, 7, 15, 24}) {
                std::vector<int16_t> reg_s(static_cast<size_t>(len + T + 32), int16_t{0x1234});
                std::vector<int16_t> reg_c(static_cast<size_t>(len + T + 32), int16_t{0x5678});
                uint64_t es = 0ULL, ec = 0ULL;
                {
                    ScopedTakxSimd const g(false);
                    prepare_huber_nlms_reg(src.data(), len, T, is_cross, sh, reg_s, es);
                }
                {
                    ScopedTakxSimd const g(true);
                    prepare_huber_nlms_reg(src.data(), len, T, is_cross, sh, reg_c, ec);
                }
                size_t const need = static_cast<size_t>(len) + static_cast<size_t>(T) + size_t{16};
                CHECK_EQ(es, ec);
                CHECK(std::memcmp(reg_s.data(), reg_c.data(), need * sizeof(int16_t)) == 0);
            }
        }
    }

    // 4. polish_parcor_codes (2 passes, max_polish_taps = 32, epoch dedup + paired 4-tap group squeeze) SIMD vs scalar.
    {
        constexpr int kPos = 64;
        constexpr int kSfLen = 4096;
        std::vector<int64_t> x(kPos + kSfLen, 0);
        uint32_t rng = 0x50950004u;
        for (size_t i = 0; i < x.size(); ++i) {
            rng = rng * 1664525u + 1013904223u;
            int64_t const prev = (i > 0) ? x[i - 1] : 0;
            x[i] = (prev * 7) / 8 + static_cast<int64_t>(static_cast<int32_t>(rng) >> 18);
        }
        PreparedLpcInput prep{};
        fill_prepared_lpc_input(x.data(), 0, static_cast<int>(x.size()), 0, prep);
        std::vector<int32_t> q0;
        compute_windowed_parcor(x.data() + kPos, kSfLen, 32, 0, 0u, q0);
        ExpandedLpc el{};
        CHECK(try_expand_parcor_levinson(q0, 0u, false, el, 15));
        std::vector<int64_t> e_s(kSfLen, 0), e_c(kSfLen, 0);
        CHECK(apply_expanded_lpc_fwd_at(x.data(), kPos, kSfLen, el, 0, {}, e_s.data(), &prep));
        e_c = e_s;
        double rd_s = takx::rans::estimate_residual_bits(e_s.data(), kSfLen) +
                      static_cast<double>(estimate_parcor_pack_bits(q0, 0u));
        double rd_c = rd_s;
        std::vector<int32_t> q_s = q0, q_c = q0;
        {
            ScopedTakxSimd const g(false);
            polish_parcor_codes(x.data(), kPos, kSfLen, q_s, 0u, 15, 0, {}, 32, 2, false, e_s, rd_s, 0.0, &prep);
        }
        {
            ScopedTakxSimd const g(true);
            polish_parcor_codes(x.data(), kPos, kSfLen, q_c, 0u, 15, 0, {}, 32, 2, false, e_c, rd_c, 0.0, &prep);
        }
        CHECK(q_s == q_c);
        CHECK(e_s == e_c);
        CHECK_EQ(std::bit_cast<uint64_t>(rd_s), std::bit_cast<uint64_t>(rd_c));
    }
#endif
}

TEST_CASE("item9_round6_full_bits_nlms_vlane_burg_shift_rans_dp_bit_exact") {
#if TAK_X86_SIMD
    using namespace takx::detail;
    struct ScopedTakxSimd {
        bool prev = false;
        explicit ScopedTakxSimd(bool disable) noexcept : prev(takx::simd::simd_disabled()) {
            takx::simd::set_simd_disabled(disable);
        }
        ~ScopedTakxSimd() noexcept { takx::simd::set_simd_disabled(prev); }
    };
    if (!takx::simd::cpu_supports_avx2()) return;

    // 1. eval_expanded_lpc_fwd_full_bits{_pair} vs apply_expanded_lpc_fwd_at + estimate_residual_bits.
    for (int const shift_bits : {17, 10, 4}) {
        for (int const sf_len : {129, 512, 1037}) {
            int const pos = 96;
            std::vector<int64_t> x(static_cast<size_t>(pos + sf_len), 0);
            uint32_t rng = 0x60960001u + static_cast<uint32_t>(shift_bits) * 97u + static_cast<uint32_t>(sf_len);
            for (size_t i = 0; i < x.size(); ++i) {
                rng = rng * 1664525u + 1013904223u;
                x[i] = static_cast<int64_t>(static_cast<int32_t>(rng) >> shift_bits);
            }
            PreparedLpcInput prep{};
            fill_prepared_lpc_input(x.data(), 0, static_cast<int>(x.size()), 0, prep);

            for (const auto &ord_pair : std::vector<std::pair<int, int>>{{16, 16}, {32, 20}, {48, 48}, {64, 96}}) {
                ExpandedLpc la{}, lb{};
                la.order = ord_pair.first;
                lb.order = ord_pair.second;
                la.qbits = lb.qbits = 15;
                for (int j = 0; j < la.order; ++j) {
                    int32_t const v = (shift_bits == 4 && j < 4) ? ((j & 1) ? 45000 : -45000) : ((j & 1) ? 700 : -600);
                    la.c_rev32[static_cast<size_t>(j)] = v;
                    la.sum_abs += std::abs(static_cast<int64_t>(v));
                    la.max_abs = std::max(la.max_abs, std::abs(static_cast<int64_t>(v)));
                }
                for (int j = 0; j < lb.order; ++j) {
                    int32_t const v = (shift_bits == 4 && j < 8) ? ((j & 1) ? 41000 : -41000) : ((j & 1) ? 550 : -500);
                    lb.c_rev32[static_cast<size_t>(j)] = v;
                    lb.sum_abs += std::abs(static_cast<int64_t>(v));
                    lb.max_abs = std::max(lb.max_abs, std::abs(static_cast<int64_t>(v)));
                }
                build_lpc_i16_split(la, false);
                build_lpc_i16_split(lb, false);

                for (int const p_start : {pos, 0}) {
                    for (bool const cl_on : {false, true}) {
                        RangeClamp const cl{cl_on, -67108864LL, 67108863LL};
                        std::vector<int64_t> tmp_a(static_cast<size_t>(sf_len), 0);
                        std::vector<int64_t> tmp_b(static_cast<size_t>(sf_len), 0);
                        bool ref_oa = false, ref_ob = false;
                        double ref_ba = 0.0, ref_bb = 0.0;
                        {
                            ScopedTakxSimd const g(true);
                            ref_oa =
                                apply_expanded_lpc_fwd_at(x.data(), p_start, sf_len, la, 0, cl, tmp_a.data(), &prep);
                            if (ref_oa) ref_ba = takx::rans::estimate_residual_bits(tmp_a.data(), sf_len);
                            ref_ob =
                                apply_expanded_lpc_fwd_at(x.data(), p_start, sf_len, lb, 0, cl, tmp_b.data(), &prep);
                            if (ref_ob) ref_bb = takx::rans::estimate_residual_bits(tmp_b.data(), sf_len);
                        }
                        bool simd_oa = false, simd_ob = false;
                        double simd_ba = 0.0, simd_bb = 0.0;
                        {
                            ScopedTakxSimd const g(false);
                            simd_oa =
                                eval_expanded_lpc_fwd_full_bits(x.data(), p_start, sf_len, la, 0, cl, &prep, simd_ba);
                            simd_ob =
                                eval_expanded_lpc_fwd_full_bits(x.data(), p_start, sf_len, lb, 0, cl, &prep, simd_bb);
                        }
                        CHECK_EQ(simd_oa, ref_oa);
                        CHECK_EQ(simd_ob, ref_ob);
                        if (simd_oa) CHECK_EQ(std::bit_cast<uint64_t>(simd_ba), std::bit_cast<uint64_t>(ref_ba));
                        if (simd_ob) CHECK_EQ(std::bit_cast<uint64_t>(simd_bb), std::bit_cast<uint64_t>(ref_bb));

                        bool pair_oa = false, pair_ob = false;
                        double pair_ba = 0.0, pair_bb = 0.0;
                        {
                            ScopedTakxSimd const g(false);
                            eval_expanded_lpc_fwd_full_bits_pair(x.data(), p_start, sf_len, la, lb, 0, cl, &prep,
                                                                 pair_oa, pair_ba, pair_ob, pair_bb);
                        }
                        CHECK_EQ(pair_oa, ref_oa);
                        CHECK_EQ(pair_ob, ref_ob);
                        if (pair_oa) CHECK_EQ(std::bit_cast<uint64_t>(pair_ba), std::bit_cast<uint64_t>(ref_ba));
                        if (pair_ob) CHECK_EQ(std::bit_cast<uint64_t>(pair_bb), std::bit_cast<uint64_t>(ref_bb));
                    }
                }
            }
        }
    }

    // 2. Huber-NLMS vlane_sum tracker + hoisted nz_cnt == 0 / 8 / 1..7 AVX2 vs scalar.
    for (uint8_t const tc : {uint8_t{2u}, uint8_t{3u}, uint8_t{4u}, uint8_t{5u}}) {
        int const T = kHuberTaps[tc];
        constexpr int kLen = 1024;
        std::vector<int64_t> sig(kLen, 0);
        uint32_t rng = 0x60960002u + static_cast<uint32_t>(T);
        for (int i = 0; i < kLen; ++i) {
            rng = rng * 1664525u + 1013904223u;
            // Include quiet segments (nz_cnt == 0) and loud segments (nz_cnt == 8 and sparse).
            int64_t const v = (i >= 128 && i < 256) ? 0 : static_cast<int16_t>(rng >> 16);
            sig[static_cast<size_t>(i)] = v;
        }
        for (uint8_t const bc : {uint8_t{0u}, uint8_t{1u}}) {
            for (bool const leak : {false, true}) {
                for (int const sh : {0, 1}) {
                    HuberNlmsStage st{};
                    st.tap_code = tc;
                    st.mu_code = (sh == 0) ? 7u : 5u;
                    st.batch_code = bc;
                    st.leak = leak;
                    st.shift_s = static_cast<int8_t>(sh);
                    st.huber_code = leak ? 2u : 0u;
                    st.init_reg_code = 0u;
                    std::vector<int16_t> reg;
                    uint64_t init_E = 0ULL;
                    prepare_huber_nlms_reg(sig.data(), kLen, T, false, st.shift_s, reg, init_E);
                    HuberNlmsState ss{}, sc{};
                    ss.E = sc.E = init_E;
                    std::vector<int64_t> os(kLen, 0), oc(kLen, 0);
                    {
                        ScopedTakxSimd const g(false);
                        run_huber_nlms_encode_range(sig.data(), reg.data(), os.data(), 0, kLen, kLen, st, ss);
                    }
                    {
                        ScopedTakxSimd const g(true);
                        run_huber_nlms_encode_range(sig.data(), reg.data(), oc.data(), 0, kLen, kLen, st, sc);
                    }
                    CHECK(os == oc);
                    CHECK_EQ(ss.E, sc.E);
                    CHECK_EQ(ss.err_ema, sc.err_ema);
                    CHECK_EQ(std::memcmp(ss.w, sc.w, sizeof(ss.w)), 0);
                }
            }
        }
    }

    // 3. burg_update_shift_and_dot_fast_d_simd vs inplace+memmove & compute_closed_loop_burg_multi parity.
    for (int const n : {3, 4, 5, 7, 8, 9, 12, 13, 17, 129}) {
        std::vector<double> f0(static_cast<size_t>(n)), b0(static_cast<size_t>(n)), w(static_cast<size_t>(n));
        uint32_t rng = 0x60960003u + static_cast<uint32_t>(n);
        for (int i = 0; i < n; ++i) {
            rng = rng * 1664525u + 1013904223u;
            f0[static_cast<size_t>(i)] = static_cast<double>(static_cast<int16_t>(rng >> 16)) * 0.25;
            rng = rng * 1664525u + 1013904223u;
            b0[static_cast<size_t>(i)] = static_cast<double>(static_cast<int16_t>(rng >> 16)) * 0.25;
            w[static_cast<size_t>(i)] = 0.5 + 0.01 * static_cast<double>(i);
        }
        double const k = -0.3125;
        for (bool const use_w : {false, true}) {
            std::vector<double> fs = f0, bs = b0, fr = f0, br = b0;
            double fn0_s = 0.0, num_s = 0.0, den_s = 0.0, fsq_s = 0.0;
            double num_r = 0.0, den_r = 0.0, fsq_r = 0.0;
            const double *wp = use_w ? w.data() : nullptr;
            {
                ScopedTakxSimd const g(false);
                fsq_s = takx::simd::burg_update_shift_and_dot_fast_d_simd(fs.data(), bs.data(), wp, n, k, fn0_s, num_s,
                                                                          den_s);
            }
            {
                ScopedTakxSimd const g(true);
                fsq_r =
                    takx::simd::burg_update_and_dot_inplace_fast_d_simd(fr.data(), br.data(), wp, n, k, num_r, den_r);
            }
            double const fn0_r = fr[0];
            CHECK_EQ(std::bit_cast<uint64_t>(fn0_s), std::bit_cast<uint64_t>(fn0_r));
            CHECK_EQ(std::bit_cast<uint64_t>(num_s), std::bit_cast<uint64_t>(num_r));
            CHECK_EQ(std::bit_cast<uint64_t>(den_s), std::bit_cast<uint64_t>(den_r));
            CHECK(std::abs(fsq_s - fsq_r) <= 1e-9 * std::max(1.0, std::abs(fsq_r)));
            for (int i = 0; i < n - 1; ++i) {
                CHECK_EQ(std::bit_cast<uint64_t>(fs[static_cast<size_t>(i)]),
                         std::bit_cast<uint64_t>(fr[static_cast<size_t>(i + 1)]));
                CHECK_EQ(std::bit_cast<uint64_t>(bs[static_cast<size_t>(i)]),
                         std::bit_cast<uint64_t>(br[static_cast<size_t>(i)]));
            }
        }
    }
    {
        constexpr int kLen = 512;
        std::vector<int64_t> sig(kLen, 0);
        uint32_t rng = 0x60960033u;
        for (int i = 0; i < kLen; ++i) {
            rng = rng * 1664525u + 1013904223u;
            int64_t const prev = (i > 0) ? sig[static_cast<size_t>(i - 1)] : 0;
            sig[static_cast<size_t>(i)] = (prev * 3) / 4 + static_cast<int16_t>(rng >> 18);
        }
        std::array<uint8_t, 2> const grids = {0u, 1u};
        std::vector<std::vector<int32_t>> qs_s, qs_c;
        std::vector<double> g_s, g_c;
        {
            ScopedTakxSimd const g(false);
            compute_closed_loop_burg_multi(sig.data(), kLen, 32, 0u, grids, nullptr, qs_s, nullptr, &g_s);
        }
        {
            ScopedTakxSimd const g(true);
            compute_closed_loop_burg_multi(sig.data(), kLen, 32, 0u, grids, nullptr, qs_c, nullptr, &g_c);
        }
        CHECK(qs_s[0] == qs_c[0]);
        CHECK(qs_s[1] == qs_c[1]);
        CHECK(g_s == g_c);
    }

    // 4. plan_fast_rans16 mod_mode=0 uncached + cached AVX2 vs scalar.
    {
        using namespace takx::rans;
        constexpr int kLen = 512;
        std::vector<int64_t> res(kLen, 0);
        std::vector<uint64_t> abs_r(kLen, 0ULL);
        uint64_t nz_cnt = 0ULL;
        uint32_t rng = 0x60960004u;
        for (int i = 0; i < kLen; ++i) {
            rng = rng * 1664525u + 1013904223u;
            int64_t v = static_cast<int64_t>(static_cast<int32_t>(rng) >> 20);
            if (i == 17 || i == 251) v = 131072; // force escape q >= 256
            res[static_cast<size_t>(i)] = v;
            uint64_t const a = static_cast<uint64_t>(v < 0 ? -v : v);
            abs_r[static_cast<size_t>(i)] = a;
            if (a != 0ULL) ++nz_cnt;
        }
        for (int const seg_idx : {0, 1, 2, 3}) {
            for (bool const wide_dp : {false, true}) {
                FastRansMod0SegCache cache_s, cache_c;
                cache_s.reset(kLen);
                cache_c.reset(kLen);
                for (int const shape : {0, 3, 7}) {
                    FastRans16Plan ps, pc;
                    {
                        ScopedTakxSimd const g(false);
                        ps = plan_fast_rans16(res.data(), kLen, seg_idx, shape, 0u, abs_r.data(), nz_cnt, nullptr,
                                              nullptr, wide_dp, nullptr, 0u, &cache_s);
                    }
                    {
                        ScopedTakxSimd const g(true);
                        pc = plan_fast_rans16(res.data(), kLen, seg_idx, shape, 0u, abs_r.data(), nz_cnt, nullptr,
                                              nullptr, wide_dp, nullptr, 0u, &cache_c);
                    }
                    CHECK(ps.seg_m == pc.seg_m);
                    CHECK_EQ(ps.est_q6, pc.est_q6);
                }
            }
        }
    }
#endif
}

TEST_CASE("item9_round7_polish_pair_nlms_b4_fused_quick_cost_bit_exact") {
#if TAK_X86_SIMD
    using namespace takx::detail;
    struct ScopedTakxSimd {
        bool prev = false;
        explicit ScopedTakxSimd(bool disable) noexcept : prev(takx::simd::simd_disabled()) {
            takx::simd::set_simd_disabled(disable);
        }
        ~ScopedTakxSimd() noexcept { takx::simd::set_simd_disabled(prev); }
    };
    if (!takx::simd::cpu_supports_avx2()) return;

    // 1. polish_parcor_codes with defer_initial_e1 = true and false (sf_len = 512 and 4096, P = 32 and 48).
    for (int const sf_len : {512, 4096}) {
        constexpr int kPos = 96;
        std::vector<int64_t> x(static_cast<size_t>(kPos + sf_len), 0);
        uint32_t rng = 0x70970001u + static_cast<uint32_t>(sf_len);
        for (size_t i = 0; i < x.size(); ++i) {
            rng = rng * 1664525u + 1013904223u;
            int64_t const prev = (i > 0) ? x[i - 1] : 0;
            x[i] = (prev * 7) / 8 + static_cast<int64_t>(static_cast<int32_t>(rng) >> 18);
        }
        PreparedLpcInput prep{};
        fill_prepared_lpc_input(x.data(), 0, static_cast<int>(x.size()), 0, prep);
        for (int const P : {32, 48}) {
            std::vector<int32_t> q0;
            compute_windowed_parcor(x.data() + kPos, sf_len, P, 0, 0u, q0);
            ExpandedLpc el{};
            CHECK(try_expand_parcor_levinson(q0, 0u, false, el, 15));
            std::vector<int64_t> e_init(static_cast<size_t>(sf_len), 0);
            CHECK(apply_expanded_lpc_fwd_at(x.data(), kPos, sf_len, el, 0, {}, e_init.data(), &prep));
            double const rd_init = takx::rans::estimate_residual_bits(e_init.data(), sf_len) +
                                   static_cast<double>(estimate_parcor_pack_bits(q0, 0u));

            std::vector<int32_t> q_s_def = q0, q_c_def = q0, q_s_mat = q0;
            std::vector<int64_t> e_s_def(static_cast<size_t>(sf_len), 0), e_c_def(static_cast<size_t>(sf_len), 0),
                e_s_mat = e_init;
            double rd_s_def = rd_init, rd_c_def = rd_init, rd_s_mat = rd_init;
            {
                ScopedTakxSimd const g(false);
                polish_parcor_codes(x.data(), kPos, sf_len, q_s_def, 0u, 15, 0, {}, P, 2, false, e_s_def, rd_s_def, 0.0,
                                    &prep, true);
                polish_parcor_codes(x.data(), kPos, sf_len, q_s_mat, 0u, 15, 0, {}, P, 2, false, e_s_mat, rd_s_mat, 0.0,
                                    &prep, false);
            }
            {
                ScopedTakxSimd const g(true);
                polish_parcor_codes(x.data(), kPos, sf_len, q_c_def, 0u, 15, 0, {}, P, 2, false, e_c_def, rd_c_def, 0.0,
                                    &prep, true);
            }
            CHECK(q_s_def == q_c_def);
            CHECK(e_s_def == e_c_def);
            CHECK_EQ(std::bit_cast<uint64_t>(rd_s_def), std::bit_cast<uint64_t>(rd_c_def));
            CHECK(q_s_def == q_s_mat);
            CHECK(e_s_def == e_s_mat);
            CHECK_EQ(std::bit_cast<uint64_t>(rd_s_def), std::bit_cast<uint64_t>(rd_s_mat));
        }
    }

    // 2. eval_expanded_lpc_fwd_{probe,full}_bits_pair: i32_pair (i+=8), mismatched orders, and P=48/64.
    for (int const shift_bits : {17, 4}) {
        constexpr int kPos = 96;
        constexpr int kSfLen = 4096;
        std::vector<int64_t> x(static_cast<size_t>(kPos + kSfLen), 0);
        uint32_t rng = 0x70970002u + static_cast<uint32_t>(shift_bits) * 131u;
        for (size_t i = 0; i < x.size(); ++i) {
            rng = rng * 1664525u + 1013904223u;
            x[i] = static_cast<int64_t>(static_cast<int32_t>(rng) >> shift_bits);
        }
        PreparedLpcInput prep{};
        fill_prepared_lpc_input(x.data(), 0, static_cast<int>(x.size()), 0, prep);
        LpcProbeLayout const lay = make_lpc_probe_layout(kSfLen, 8, false);
        CHECK(lay.n_blocks > 0);
        int const total_probe = lay.total_samples;

        for (const auto &ord_pair : std::vector<std::pair<int, int>>{{16, 64}, {20, 32}, {48, 48}, {64, 64}}) {
            ExpandedLpc la{}, lb{};
            la.order = ord_pair.first;
            lb.order = ord_pair.second;
            la.qbits = lb.qbits = 15;
            for (int j = 0; j < la.order; ++j) {
                int32_t const v = (shift_bits == 4 && j < 6) ? ((j & 1) ? 47000 : -47000) : ((j & 1) ? 680 : -590);
                la.c_rev32[static_cast<size_t>(j)] = v;
                la.sum_abs += std::abs(static_cast<int64_t>(v));
                la.max_abs = std::max(la.max_abs, std::abs(static_cast<int64_t>(v)));
            }
            for (int j = 0; j < lb.order; ++j) {
                int32_t const v = (shift_bits == 4 && j < 8) ? ((j & 1) ? 43000 : -43000) : ((j & 1) ? 540 : -510);
                lb.c_rev32[static_cast<size_t>(j)] = v;
                lb.sum_abs += std::abs(static_cast<int64_t>(v));
                lb.max_abs = std::max(lb.max_abs, std::abs(static_cast<int64_t>(v)));
            }
            build_lpc_i16_split(la, false);
            build_lpc_i16_split(lb, false);

            for (bool const cl_on : {false, true}) {
                RangeClamp const cl{cl_on, -67108864LL, 67108863LL};
                std::vector<int64_t> tmp_pa(static_cast<size_t>(total_probe), 0);
                std::vector<int64_t> tmp_pb(static_cast<size_t>(total_probe), 0);
                std::vector<int64_t> tmp_fa(static_cast<size_t>(kSfLen), 0);
                std::vector<int64_t> tmp_fb(static_cast<size_t>(kSfLen), 0);
                bool ref_poa = false, ref_pob = false, ref_foa = false, ref_fob = false;
                double ref_pba = 0.0, ref_pbb = 0.0, ref_fba = 0.0, ref_fbb = 0.0;
                {
                    ScopedTakxSimd const g(true);
                    ref_poa = apply_expanded_lpc_fwd_probe(x.data(), kPos, lay, la, 0, cl, tmp_pa.data(), &prep);
                    if (ref_poa) ref_pba = takx::rans::estimate_residual_bits(tmp_pa.data(), total_probe);
                    ref_pob = apply_expanded_lpc_fwd_probe(x.data(), kPos, lay, lb, 0, cl, tmp_pb.data(), &prep);
                    if (ref_pob) ref_pbb = takx::rans::estimate_residual_bits(tmp_pb.data(), total_probe);
                    ref_foa = apply_expanded_lpc_fwd_at(x.data(), kPos, kSfLen, la, 0, cl, tmp_fa.data(), &prep);
                    if (ref_foa) ref_fba = takx::rans::estimate_residual_bits(tmp_fa.data(), kSfLen);
                    ref_fob = apply_expanded_lpc_fwd_at(x.data(), kPos, kSfLen, lb, 0, cl, tmp_fb.data(), &prep);
                    if (ref_fob) ref_fbb = takx::rans::estimate_residual_bits(tmp_fb.data(), kSfLen);
                }
                bool pair_poa = false, pair_pob = false, pair_foa = false, pair_fob = false;
                double pair_pba = 0.0, pair_pbb = 0.0, pair_fba = 0.0, pair_fbb = 0.0;
                {
                    ScopedTakxSimd const g(false);
                    eval_expanded_lpc_fwd_probe_bits_pair(x.data(), kPos, lay, la, lb, 0, cl, &prep, pair_poa, pair_pba,
                                                          pair_pob, pair_pbb);
                    eval_expanded_lpc_fwd_full_bits_pair(x.data(), kPos, kSfLen, la, lb, 0, cl, &prep, pair_foa,
                                                         pair_fba, pair_fob, pair_fbb);
                }
                CHECK_EQ(pair_poa, ref_poa);
                CHECK_EQ(pair_pob, ref_pob);
                if (pair_poa) CHECK_EQ(std::bit_cast<uint64_t>(pair_pba), std::bit_cast<uint64_t>(ref_pba));
                if (pair_pob) CHECK_EQ(std::bit_cast<uint64_t>(pair_pbb), std::bit_cast<uint64_t>(ref_pbb));
                CHECK_EQ(pair_foa, ref_foa);
                CHECK_EQ(pair_fob, ref_fob);
                if (pair_foa) CHECK_EQ(std::bit_cast<uint64_t>(pair_fba), std::bit_cast<uint64_t>(ref_fba));
                if (pair_fob) CHECK_EQ(std::bit_cast<uint64_t>(pair_fbb), std::bit_cast<uint64_t>(ref_fbb));
            }
        }
    }

    // 3. Huber-NLMS T = 128, 256, 512 for B == 4 and B == 8, FastShift true/false, Leak true/false,
    // including loud signals that push w_tracker across kMaxSafeSumW mid-block.
    for (uint8_t const tc : {uint8_t{3u}, uint8_t{4u}, uint8_t{5u}}) {
        int const T = kHuberTaps[tc];
        constexpr int kLen = 1024;
        std::vector<int64_t> sig(kLen, 0);
        uint32_t rng = 0x70970003u + static_cast<uint32_t>(T);
        for (int i = 0; i < kLen; ++i) {
            rng = rng * 1664525u + 1013904223u;
            int64_t v = static_cast<int16_t>(rng >> 16);
            if (i >= 128 && i < 200) {
                v = 0;
            } else if (i >= 256 && i < 640) {
                // Loud high-amplitude burst to drive weights across kMaxSafeSumW mid-block.
                v = ((i & 1) ? 32767 : -32768);
            }
            sig[static_cast<size_t>(i)] = v;
        }
        for (uint8_t const bc : {uint8_t{0u}, uint8_t{1u}}) {
            for (bool const leak : {false, true}) {
                for (int const sh : {0, 1}) {
                    HuberNlmsStage st{};
                    st.tap_code = tc;
                    st.mu_code = (sh == 0) ? 7u : 5u;
                    st.batch_code = bc;
                    st.leak = leak;
                    st.shift_s = static_cast<int8_t>(sh);
                    st.huber_code = leak ? 2u : 0u;
                    st.init_reg_code = 0u;
                    std::vector<int16_t> reg;
                    uint64_t init_E = 0ULL;
                    prepare_huber_nlms_reg(sig.data(), kLen, T, false, st.shift_s, reg, init_E);
                    HuberNlmsState ss{}, sc{};
                    ss.E = sc.E = init_E;
                    std::vector<int64_t> os(kLen, 0), oc(kLen, 0);
                    {
                        ScopedTakxSimd const g(false);
                        run_huber_nlms_encode_range(sig.data(), reg.data(), os.data(), 0, kLen, kLen, st, ss);
                    }
                    {
                        ScopedTakxSimd const g(true);
                        run_huber_nlms_encode_range(sig.data(), reg.data(), oc.data(), 0, kLen, kLen, st, sc);
                    }
                    CHECK(os == oc);
                    CHECK_EQ(ss.E, sc.E);
                    CHECK_EQ(ss.err_ema, sc.err_ema);
                    CHECK_EQ(std::memcmp(ss.w, sc.w, sizeof(ss.w)), 0);
                }
            }
        }
    }

    // 4. quick_channel_cost (normal, odd length, low-energy early-break) 0-ULP memcmp parity.
    for (int const mode : {0, 1, 2}) {
        int const len = (mode == 1) ? 4097 : 4096;
        std::vector<int64_t> sig(static_cast<size_t>(len), 0);
        uint32_t rng = 0x70970004u + static_cast<uint32_t>(mode) * 17u;
        for (int i = 0; i < len; ++i) {
            rng = rng * 1664525u + 1013904223u;
            if (mode == 2) {
                sig[static_cast<size_t>(i)] = (i & 1) ? 1 : -1;
            } else {
                int64_t const prev = (i > 0) ? sig[static_cast<size_t>(i - 1)] : 0;
                sig[static_cast<size_t>(i)] = (prev * 5) / 8 + static_cast<int16_t>(rng >> 17);
            }
        }
        double cs = 0.0, cc = 0.0;
        {
            ScopedTakxSimd const g(false);
            cs = quick_channel_cost(sig.data(), len);
        }
        {
            ScopedTakxSimd const g(true);
            cc = quick_channel_cost(sig.data(), len);
        }
        CHECK_EQ(std::bit_cast<uint64_t>(cs), std::bit_cast<uint64_t>(cc));
    }
#endif
}

TEST_CASE("item9_round8_cache_nlms_hiblk_shortlist_bit_exact") {
#if TAK_X86_SIMD
    using namespace takx::detail;
    struct ScopedTakxSimd {
        bool prev = false;
        explicit ScopedTakxSimd(bool disable) noexcept : prev(takx::simd::simd_disabled()) {
            takx::simd::set_simd_disabled(disable);
        }
        ~ScopedTakxSimd() noexcept { takx::simd::set_simd_disabled(prev); }
    };
    if (!takx::simd::cpu_supports_avx2()) return;

    // 1. ChannelPlanCache with -p4m across fd=0 and fd=1 topologies + encode_int_frame SIMD vs scalar.
    {
        constexpr int kN = 4096;
        std::vector<int64_t> L(kN), R(kN), Ld(kN), Rd(kN);
        uint32_t rng = 0x80980001u;
        for (int i = 0; i < kN; ++i) {
            rng = rng * 1664525u + 1013904223u;
            int64_t const s = static_cast<int64_t>(takx::det::round_bounded_i64(
                                  9000.0 * takx::det::det_sin(0.04 * static_cast<double>(i)))) +
                              static_cast<int64_t>(static_cast<int32_t>(rng) >> 22);
            rng = rng * 1664525u + 1013904223u;
            L[static_cast<size_t>(i)] = s;
            R[static_cast<size_t>(i)] = (i > 0 ? s - L[static_cast<size_t>(i - 1)] / 4 : s) +
                                        static_cast<int64_t>(static_cast<int32_t>(rng) >> 23);
        }
        Ld[0] = L[0];
        Rd[0] = R[0];
        for (int i = 1; i < kN; ++i) {
            Ld[static_cast<size_t>(i)] = L[static_cast<size_t>(i)] - L[static_cast<size_t>(i - 1)];
            Rd[static_cast<size_t>(i)] = R[static_cast<size_t>(i)] - R[static_cast<size_t>(i - 1)];
        }
        takx::TakxConfig cfg{};
        cfg.preset = 4;
        cfg.max_compression = true;
        cfg.decode_complexity_lambda = 0.0;
        std::vector<std::vector<int64_t>> w0{L, R};
        std::vector<std::vector<int64_t>> w1{Ld, Rd};
        takx::FrameStats s0{}, s1{}, s0c{}, s1c{};
        size_t scr0 = 0, scr1 = 0, scr0c = 0, scr1c = 0;
        auto ref_s0 = encode_candidate_topology(0u, 0u, 0u, {}, w0, kN, cfg, 0.0, false, s0, &scr0, nullptr);
        auto ref_s1 = encode_candidate_topology(0u, 1u, 0u, {}, w1, kN, cfg, 0.0, false, s1, &scr1, nullptr);
        auto ref_f0 = encode_candidate_topology(0u, 0u, 0u, {}, w0, kN, cfg, 0.0, false, s0, nullptr, nullptr);
        auto ref_f1 = encode_candidate_topology(0u, 1u, 0u, {}, w1, kN, cfg, 0.0, false, s1, nullptr, nullptr);
        (void)ref_s0;
        (void)ref_s1;
        ChannelPlanCache cache;
        auto c_s0 = encode_candidate_topology(0u, 0u, 0u, {}, w0, kN, cfg, 0.0, false, s0c, &scr0c, &cache);
        auto c_s1 = encode_candidate_topology(0u, 1u, 0u, {}, w1, kN, cfg, 0.0, false, s1c, &scr1c, &cache);
        auto c_f0 = encode_candidate_topology(0u, 0u, 0u, {}, w0, kN, cfg, 0.0, false, s0c, nullptr, &cache);
        auto c_f1 = encode_candidate_topology(0u, 1u, 0u, {}, w1, kN, cfg, 0.0, false, s1c, nullptr, &cache);
        (void)c_s0;
        (void)c_s1;
        CHECK_EQ(scr0c, scr0);
        CHECK_EQ(scr1c, scr1);
        CHECK(c_f0 == ref_f0);
        CHECK(c_f1 == ref_f1);

        std::vector<uint8_t> fr_simd, fr_scalar;
        {
            ScopedTakxSimd const g(false);
            fr_simd = encode_int_frame(w0, kN, cfg, nullptr);
        }
        {
            ScopedTakxSimd const g(true);
            fr_scalar = encode_int_frame(w0, kN, cfg, nullptr);
        }
        CHECK(fr_simd == fr_scalar);
    }

    // 2. eval_expanded_lpc_fwd_{probe,full}_bits_pair with non-zero c_hi_blk_mask (1 & 2 blocks, same/diff mask).
    for (int const shift_bits : {17, 6}) {
        constexpr int kPos = 96;
        constexpr int kSfLen = 4096;
        std::vector<int64_t> x(static_cast<size_t>(kPos + kSfLen), 0);
        uint32_t rng = 0x80980002u + static_cast<uint32_t>(shift_bits) * 71u;
        for (size_t i = 0; i < x.size(); ++i) {
            rng = rng * 1664525u + 1013904223u;
            x[i] = static_cast<int64_t>(static_cast<int32_t>(rng) >> shift_bits);
        }
        PreparedLpcInput prep{};
        fill_prepared_lpc_input(x.data(), 0, static_cast<int>(x.size()), 0, prep);
        LpcProbeLayout const lay = make_lpc_probe_layout(kSfLen, 8, false);
        CHECK(lay.n_blocks > 0);
        int const total_probe = lay.total_samples;

        for (int const mask_case : {0, 1}) {
            ExpandedLpc la{}, lb{};
            la.order = lb.order = 48;
            la.qbits = lb.qbits = 15;
            for (int j = 0; j < 48; ++j) {
                la.c_rev32[static_cast<size_t>(j)] = (j & 1) ? 400 : -350;
                lb.c_rev32[static_cast<size_t>(j)] = (j & 1) ? 380 : -310;
            }
            // Block 0 active in both; block 2 active in both when mask_case == 0, only in lb when mask_case == 1.
            la.c_rev32[3] = 75000;
            lb.c_rev32[5] = -75000;
            if (mask_case == 0) {
                la.c_rev32[34] = -75000;
                lb.c_rev32[36] = 75000;
            } else {
                lb.c_rev32[36] = 75000;
            }
            for (int j = 0; j < 48; ++j) {
                la.sum_abs += std::abs(static_cast<int64_t>(la.c_rev32[static_cast<size_t>(j)]));
                la.max_abs = std::max(la.max_abs, std::abs(static_cast<int64_t>(la.c_rev32[static_cast<size_t>(j)])));
                lb.sum_abs += std::abs(static_cast<int64_t>(lb.c_rev32[static_cast<size_t>(j)]));
                lb.max_abs = std::max(lb.max_abs, std::abs(static_cast<int64_t>(lb.c_rev32[static_cast<size_t>(j)])));
            }
            build_lpc_i16_split(la, false);
            build_lpc_i16_split(lb, false);
            CHECK(la.c_hi_blk_mask != 0u);
            CHECK(lb.c_hi_blk_mask != 0u);
            if (mask_case == 0) {
                CHECK_EQ(la.c_hi_blk_mask, lb.c_hi_blk_mask);
            } else {
                CHECK(la.c_hi_blk_mask != lb.c_hi_blk_mask);
            }

            for (bool const cl_on : {false, true}) {
                RangeClamp const cl{cl_on, -67108864LL, 67108863LL};
                std::vector<int64_t> tmp_pa(static_cast<size_t>(total_probe), 0);
                std::vector<int64_t> tmp_pb(static_cast<size_t>(total_probe), 0);
                std::vector<int64_t> tmp_fa(static_cast<size_t>(kSfLen), 0);
                std::vector<int64_t> tmp_fb(static_cast<size_t>(kSfLen), 0);
                bool ref_poa = false, ref_pob = false, ref_foa = false, ref_fob = false;
                double ref_pba = 0.0, ref_pbb = 0.0, ref_fba = 0.0, ref_fbb = 0.0;
                {
                    ScopedTakxSimd const g(true);
                    ref_poa = apply_expanded_lpc_fwd_probe(x.data(), kPos, lay, la, 0, cl, tmp_pa.data(), &prep);
                    if (ref_poa) ref_pba = takx::rans::estimate_residual_bits(tmp_pa.data(), total_probe);
                    ref_pob = apply_expanded_lpc_fwd_probe(x.data(), kPos, lay, lb, 0, cl, tmp_pb.data(), &prep);
                    if (ref_pob) ref_pbb = takx::rans::estimate_residual_bits(tmp_pb.data(), total_probe);
                    ref_foa = apply_expanded_lpc_fwd_at(x.data(), kPos, kSfLen, la, 0, cl, tmp_fa.data(), &prep);
                    if (ref_foa) ref_fba = takx::rans::estimate_residual_bits(tmp_fa.data(), kSfLen);
                    ref_fob = apply_expanded_lpc_fwd_at(x.data(), kPos, kSfLen, lb, 0, cl, tmp_fb.data(), &prep);
                    if (ref_fob) ref_fbb = takx::rans::estimate_residual_bits(tmp_fb.data(), kSfLen);
                }
                bool pair_poa = false, pair_pob = false, pair_foa = false, pair_fob = false;
                double pair_pba = 0.0, pair_pbb = 0.0, pair_fba = 0.0, pair_fbb = 0.0;
                {
                    ScopedTakxSimd const g(false);
                    eval_expanded_lpc_fwd_probe_bits_pair(x.data(), kPos, lay, la, lb, 0, cl, &prep, pair_poa, pair_pba,
                                                          pair_pob, pair_pbb);
                    eval_expanded_lpc_fwd_full_bits_pair(x.data(), kPos, kSfLen, la, lb, 0, cl, &prep, pair_foa,
                                                         pair_fba, pair_fob, pair_fbb);
                }
                CHECK_EQ(pair_poa, ref_poa);
                CHECK_EQ(pair_pob, ref_pob);
                if (pair_poa) CHECK_EQ(std::bit_cast<uint64_t>(pair_pba), std::bit_cast<uint64_t>(ref_pba));
                if (pair_pob) CHECK_EQ(std::bit_cast<uint64_t>(pair_pbb), std::bit_cast<uint64_t>(ref_pbb));
                CHECK_EQ(pair_foa, ref_foa);
                CHECK_EQ(pair_fob, ref_fob);
                if (pair_foa) CHECK_EQ(std::bit_cast<uint64_t>(pair_fba), std::bit_cast<uint64_t>(ref_fba));
                if (pair_fob) CHECK_EQ(std::bit_cast<uint64_t>(pair_fbb), std::bit_cast<uint64_t>(ref_fbb));
            }
        }
    }

    // 3. Huber-NLMS T = 16,32,64,128,256,512, B = 4 & 8, Leak true/false, FastShift true/false on quiet & loud signals.
    for (bool const quiet : {true, false}) {
        for (uint8_t const tc : {uint8_t{0u}, uint8_t{1u}, uint8_t{2u}, uint8_t{3u}, uint8_t{4u}, uint8_t{5u}}) {
            int const T = kHuberTaps[tc];
            constexpr int kLen = 1024;
            std::vector<int64_t> sig(kLen, 0);
            uint32_t rng = 0x80980003u + static_cast<uint32_t>(T) + (quiet ? 0u : 999u);
            for (int i = 0; i < kLen; ++i) {
                rng = rng * 1664525u + 1013904223u;
                if (quiet) {
                    sig[static_cast<size_t>(i)] = static_cast<int64_t>(static_cast<int>(rng % 401u) - 200);
                } else {
                    sig[static_cast<size_t>(i)] = static_cast<int16_t>(rng >> 16);
                }
            }
            for (uint8_t const bc : {uint8_t{0u}, uint8_t{1u}}) {
                if (tc == 0u && bc == 0u) continue; // T=16,B=1 already covered separately
                for (bool const leak : {false, true}) {
                    for (int const sh : {0, 1}) {
                        HuberNlmsStage st{};
                        st.tap_code = tc;
                        st.mu_code = (sh == 0) ? 7u : 5u;
                        st.batch_code = bc;
                        st.leak = leak;
                        st.shift_s = static_cast<int8_t>(sh);
                        st.huber_code = leak ? 2u : 0u;
                        st.init_reg_code = 0u;
                        std::vector<int16_t> reg;
                        uint64_t init_E = 0ULL;
                        prepare_huber_nlms_reg(sig.data(), kLen, T, false, st.shift_s, reg, init_E);
                        HuberNlmsState ss{}, sc{};
                        ss.E = sc.E = init_E;
                        std::vector<int64_t> os(kLen, 0), oc(kLen, 0);
                        {
                            ScopedTakxSimd const g(false);
                            run_huber_nlms_encode_range(sig.data(), reg.data(), os.data(), 0, kLen, kLen, st, ss);
                        }
                        {
                            ScopedTakxSimd const g(true);
                            run_huber_nlms_encode_range(sig.data(), reg.data(), oc.data(), 0, kLen, kLen, st, sc);
                        }
                        CHECK(os == oc);
                        CHECK_EQ(ss.E, sc.E);
                        CHECK_EQ(ss.err_ema, sc.err_ema);
                        CHECK_EQ(ss.pos, sc.pos);
                        CHECK_EQ(std::memcmp(ss.w, sc.w, sizeof(ss.w)), 0);
                    }
                }
            }
        }
    }

    // 4. fit_subframe_model (-p4m, len = 4096) SIMD vs scalar exact hdr_bytes and residuals parity.
    {
        constexpr int kLen = 4096;
        std::vector<int64_t> sig(kLen, 0);
        uint32_t rng = 0x80980004u;
        for (int i = 0; i < kLen; ++i) {
            rng = rng * 1664525u + 1013904223u;
            int64_t const prev = (i > 0) ? sig[static_cast<size_t>(i - 1)] : 0;
            sig[static_cast<size_t>(i)] = (prev * 7) / 8 + static_cast<int64_t>(static_cast<int32_t>(rng) >> 18);
        }
        takx::TakxConfig cfg{};
        cfg.preset = 4;
        cfg.max_compression = true;
        cfg.decode_complexity_lambda = 0.0;
        std::vector<int64_t> res_s(kLen, 0), res_c(kLen, 0);
        SubframeModel ms, mc;
        {
            ScopedTakxSimd const g(false);
            ms = fit_subframe_model(sig.data(), 0, kLen, cfg, {}, res_s.data(), false, 0);
        }
        {
            ScopedTakxSimd const g(true);
            mc = fit_subframe_model(sig.data(), 0, kLen, cfg, {}, res_c.data(), false, 0);
        }
        CHECK(ms.hdr_bytes == mc.hdr_bytes);
        CHECK(res_s == res_c);
    }
#endif
}

TEST_CASE("item9_round9_prog_levinson_warmup_nlms_lazy_dp_bit_exact") {
#if TAK_X86_SIMD
    using namespace takx::detail;
    struct ScopedTakxSimd {
        bool prev = false;
        explicit ScopedTakxSimd(bool disable) noexcept : prev(takx::simd::simd_disabled()) {
            takx::simd::set_simd_disabled(disable);
        }
        ~ScopedTakxSimd() noexcept { takx::simd::set_simd_disabled(prev); }
    };
    if (!takx::simd::cpu_supports_avx2()) return;

    // 1. eval_expanded_lpc_fwd_full_bits_pair when ok_a != ok_b (warmup overflow on one candidate).
    {
        constexpr int kPos = 0;
        constexpr int kSfLen = 512;
        std::vector<int64_t> x(kSfLen, 0);
        uint32_t rng = 0x80990001u;
        for (int i = 0; i < kSfLen; ++i) {
            rng = rng * 1664525u + 1013904223u;
            x[static_cast<size_t>(i)] = static_cast<int64_t>(static_cast<int32_t>(rng) >> 6);
        }
        PreparedLpcInput prep{};
        fill_prepared_lpc_input(x.data(), 0, kSfLen, 0, prep);
        std::vector<int32_t> qa(48, 0), qb(48, 0);
        for (int i = 0; i < 48; ++i) {
            qa[static_cast<size_t>(i)] = (i < 2) ? 450 : ((i & 1) ? 40 : -35);
            qb[static_cast<size_t>(i)] = (i < 2) ? 200 : ((i & 1) ? 18 : -16);
        }
        ExpandedLpc la{}, lb{};
        CHECK(try_expand_parcor_levinson(qa, 1u, true, la, 15));
        CHECK(try_expand_parcor_levinson(qb, 1u, true, lb, 15));
        // Force candidate A's progressive row 1 to overflow 38-bit residual in warmup (pos == 0)
        // by pushing a huge value into x[0] and amplifying la's prog_rev[1][0], while lb stays well within range.
        x[0] = (1LL << 31) - 1LL;
        fill_prepared_lpc_input(x.data(), 0, kSfLen, 0, prep);
        la.prog_rev[1][0] = (1 << 30);
        lb.prog_rev[1][0] = 100;
        RangeClamp const cl{false, 0LL, 0LL};
        std::vector<int64_t> tmp_a(kSfLen, 0), tmp_b(kSfLen, 0);
        bool ref_oa = false, ref_ob = false;
        double ref_ba = 0.0, ref_bb = 0.0;
        {
            ScopedTakxSimd const g(true);
            ref_oa = apply_expanded_lpc_fwd_at(x.data(), kPos, kSfLen, la, 0, cl, tmp_a.data(), &prep);
            if (ref_oa) ref_ba = takx::rans::estimate_residual_bits(tmp_a.data(), kSfLen);
            ref_ob = apply_expanded_lpc_fwd_at(x.data(), kPos, kSfLen, lb, 0, cl, tmp_b.data(), &prep);
            if (ref_ob) ref_bb = takx::rans::estimate_residual_bits(tmp_b.data(), kSfLen);
        }
        CHECK(ref_oa != ref_ob);
        bool pair_oa = false, pair_ob = false;
        double pair_ba = 0.0, pair_bb = 0.0;
        {
            ScopedTakxSimd const g(false);
            eval_expanded_lpc_fwd_full_bits_pair(x.data(), kPos, kSfLen, la, lb, 0, cl, &prep, pair_oa, pair_ba,
                                                 pair_ob, pair_bb);
        }
        CHECK_EQ(pair_oa, ref_oa);
        CHECK_EQ(pair_ob, ref_ob);
        if (pair_oa) CHECK_EQ(std::bit_cast<uint64_t>(pair_ba), std::bit_cast<uint64_t>(ref_ba));
        if (pair_ob) CHECK_EQ(std::bit_cast<uint64_t>(pair_bb), std::bit_cast<uint64_t>(ref_bb));
        // Also test swapped order (ok_a == true, ok_b == false).
        bool ref_oa2 = ref_ob, ref_ob2 = ref_oa;
        double ref_ba2 = ref_bb, ref_bb2 = ref_ba;
        bool pair_oa2 = false, pair_ob2 = false;
        double pair_ba2 = 0.0, pair_bb2 = 0.0;
        {
            ScopedTakxSimd const g(false);
            eval_expanded_lpc_fwd_full_bits_pair(x.data(), kPos, kSfLen, lb, la, 0, cl, &prep, pair_oa2, pair_ba2,
                                                 pair_ob2, pair_bb2);
        }
        CHECK_EQ(pair_oa2, ref_oa2);
        CHECK_EQ(pair_ob2, ref_ob2);
        if (pair_oa2) CHECK_EQ(std::bit_cast<uint64_t>(pair_ba2), std::bit_cast<uint64_t>(ref_ba2));
        if (pair_ob2) CHECK_EQ(std::bit_cast<uint64_t>(pair_bb2), std::bit_cast<uint64_t>(ref_bb2));
    }

    // 2. pos == 0 polish_parcor_codes at P = 48 and P = 160 (SIMD vs scalar bit-exact q, best_e1, best_rd).
    for (int const P : {48, 160}) {
        constexpr int kSfLen = 4096;
        std::vector<int64_t> x(kSfLen, 0);
        uint32_t rng = 0x80990002u + static_cast<uint32_t>(P) * 13u;
        for (int i = 0; i < kSfLen; ++i) {
            rng = rng * 1664525u + 1013904223u;
            int64_t const prev = (i > 0) ? x[static_cast<size_t>(i - 1)] : 0;
            x[static_cast<size_t>(i)] = (prev * 6) / 8 + static_cast<int64_t>(static_cast<int32_t>(rng) >> 18);
        }
        PreparedLpcInput prep{};
        fill_prepared_lpc_input(x.data(), 0, kSfLen, 0, prep);
        std::vector<int32_t> q0;
        std::vector<double> e_ord;
        compute_closed_loop_burg(x.data(), kSfLen, P, 1u, nullptr, q0, e_ord, nullptr);
        q0.resize(static_cast<size_t>(P), 0);

        RangeClamp const cl{false, 0LL, 0LL};
        std::vector<int32_t> qs = q0, qc = q0;
        std::vector<int64_t> e1_s(kSfLen, 0), e1_c(kSfLen, 0);
        double rd_s = 0.0, rd_c = 0.0;
        {
            ScopedTakxSimd const g(true);
            polish_parcor_codes(x.data(), 0, kSfLen, qc, 1u, 15, 0, cl, P, 1, false, e1_c, rd_c, 0.5, &prep, false);
        }
        {
            ScopedTakxSimd const g(false);
            polish_parcor_codes(x.data(), 0, kSfLen, qs, 1u, 15, 0, cl, P, 1, false, e1_s, rd_s, 0.5, &prep, false);
        }
        CHECK(qs == qc);
        CHECK(e1_s == e1_c);
        CHECK_EQ(std::bit_cast<uint64_t>(rd_s), std::bit_cast<uint64_t>(rd_c));
    }

    // 3. Huber-NLMS lazy vlane tracking across kMaxSafeSumW for T = 16..512, B = 1/4/8, Leak true/false, quiet & loud.
    for (int const sig_kind : {0, 1, 2}) {
        for (uint8_t const tc : {uint8_t{0u}, uint8_t{1u}, uint8_t{2u}, uint8_t{3u}, uint8_t{4u}, uint8_t{5u}}) {
            int const T = kHuberTaps[tc];
            constexpr int kLen = 1024;
            std::vector<int64_t> sig(kLen, 0);
            uint32_t rng = 0x80990003u + static_cast<uint32_t>(T) + static_cast<uint32_t>(sig_kind) * 777u;
            for (int i = 0; i < kLen; ++i) {
                rng = rng * 1664525u + 1013904223u;
                if (sig_kind == 0) {
                    sig[static_cast<size_t>(i)] = static_cast<int64_t>(static_cast<int>(rng % 301u) - 150);
                } else if (sig_kind == 1) {
                    sig[static_cast<size_t>(i)] = static_cast<int16_t>(rng >> 16);
                } else {
                    // Alternating coherent bursts to push NLMS weights up across the lazy safe-sum boundary.
                    int64_t const amp = ((i / 16) & 1) ? 14000LL : -14000LL;
                    sig[static_cast<size_t>(i)] = amp + static_cast<int64_t>(static_cast<int>(rng % 2001u) - 1000);
                }
            }
            for (uint8_t const bc : {uint8_t{0u}, uint8_t{1u}}) {
                for (bool const leak : {false, true}) {
                    HuberNlmsStage st{};
                    st.tap_code = tc;
                    st.mu_code = (sig_kind == 2) ? 7u : 5u;
                    st.batch_code = bc;
                    st.leak = leak;
                    st.shift_s = 0;
                    st.huber_code = leak ? 2u : 0u;
                    st.init_reg_code = 0u;
                    std::vector<int16_t> reg;
                    uint64_t init_E = 0ULL;
                    prepare_huber_nlms_reg(sig.data(), kLen, T, false, st.shift_s, reg, init_E);
                    HuberNlmsState ss{}, sc{};
                    ss.E = sc.E = init_E;
                    if (sig_kind == 2) {
                        for (int j = 0; j < T; ++j) {
                            ss.w[j] = sc.w[j] = static_cast<int16_t>((j & 1) ? 2000 : -2000);
                        }
                    }
                    std::vector<int64_t> os(kLen, 0), oc(kLen, 0);
                    {
                        ScopedTakxSimd const g(false);
                        run_huber_nlms_encode_range(sig.data(), reg.data(), os.data(), 0, kLen, kLen, st, ss);
                    }
                    {
                        ScopedTakxSimd const g(true);
                        run_huber_nlms_encode_range(sig.data(), reg.data(), oc.data(), 0, kLen, kLen, st, sc);
                    }
                    CHECK(os == oc);
                    CHECK_EQ(ss.E, sc.E);
                    CHECK_EQ(ss.err_ema, sc.err_ema);
                    CHECK_EQ(std::memcmp(ss.w, sc.w, sizeof(ss.w)), 0);
                }
            }
        }
    }

    // 4. dp_choose_subframe_candidates with zero/degenerate and mixed lanes (dp_interval_cost_x4_avx2 parity).
    {
        constexpr int kN = 16384;
        std::vector<int64_t> x(kN, 0);
        uint32_t rng = 0x80990004u;
        for (int i = 0; i < kN; ++i) {
            rng = rng * 1664525u + 1013904223u;
            if (i < 4096) {
                x[static_cast<size_t>(i)] = 0; // degenerate zero segment
            } else if (i < 8192) {
                x[static_cast<size_t>(i)] = 1234; // constant segment
            } else if (i < 12288) {
                x[static_cast<size_t>(i)] = ((i & 1) ? 10000LL : -10000LL); // high-correlation alternating
            } else {
                x[static_cast<size_t>(i)] = static_cast<int16_t>(rng >> 16);
            }
        }
        std::vector<std::vector<int>> sp_s, sp_c;
        {
            ScopedTakxSimd const g(false);
            sp_s = dp_choose_subframe_candidates(x.data(), kN, 8, false);
        }
        {
            ScopedTakxSimd const g(true);
            sp_c = dp_choose_subframe_candidates(x.data(), kN, 8, false);
        }
        CHECK(sp_s == sp_c);
    }

    // 5. fit_sparse_lpc (std::partial_sort) and compute_autocorr_fft (fft_max_abs_d_avx2).
    {
        constexpr int kN = 2048;
        std::vector<int64_t> e2(kN, 0);
        std::vector<double> xd(kN, 0.0);
        uint32_t rng = 0x80990005u;
        for (int i = 0; i < kN; ++i) {
            rng = rng * 1664525u + 1013904223u;
            int64_t v = static_cast<int64_t>(static_cast<int32_t>(rng) >> 20);
            if (i >= 137) v += (e2[static_cast<size_t>(i - 137)] * 3) / 4;
            if (i >= 293) v -= (e2[static_cast<size_t>(i - 293)] * 2) / 5;
            e2[static_cast<size_t>(i)] = v;
            xd[static_cast<size_t>(i)] = static_cast<double>(v);
        }
        SparseParams sp_s{}, sp_c{};
        std::vector<int64_t> e3_s, e3_c;
        PitchParams ltp{};
        bool ok_s = false, ok_c = false;
        {
            ScopedTakxSimd const g(false);
            ok_s = fit_sparse_lpc(e2, 32, kMaxSparseTaps, ltp, sp_s, e3_s);
        }
        {
            ScopedTakxSimd const g(true);
            ok_c = fit_sparse_lpc(e2, 32, kMaxSparseTaps, ltp, sp_c, e3_c);
        }
        CHECK_EQ(ok_s, ok_c);
        CHECK(sp_s.lags == sp_c.lags);
        CHECK(sp_s.taps == sp_c.taps);
        CHECK(e3_s == e3_c);

        std::vector<double> rs(257, 0.0), rc(257, 0.0);
        {
            ScopedTakxSimd const g(false);
            compute_autocorr_fft(xd.data(), kN, 256, rs.data());
        }
        {
            ScopedTakxSimd const g(true);
            compute_autocorr_fft(xd.data(), kN, 256, rc.data());
        }
        CHECK_EQ(std::memcmp(rs.data(), rc.data(), rs.size() * sizeof(double)), 0);
    }

    // 6. Full -p4m encode_int_frame SIMD vs scalar byte-identical output.
    {
        constexpr int kN = 8192;
        std::vector<std::vector<int64_t>> w(2, std::vector<int64_t>(kN, 0));
        uint32_t rng = 0x80990006u;
        for (int i = 0; i < kN; ++i) {
            rng = rng * 1664525u + 1013904223u;
            int64_t const prev = (i > 0) ? w[0][static_cast<size_t>(i - 1)] : 0;
            w[0][static_cast<size_t>(i)] = (prev * 7) / 8 + static_cast<int64_t>(static_cast<int32_t>(rng) >> 18);
            rng = rng * 1664525u + 1013904223u;
            w[1][static_cast<size_t>(i)] =
                w[0][static_cast<size_t>(i)] + static_cast<int64_t>(static_cast<int32_t>(rng) >> 21);
        }
        takx::TakxConfig cfg{};
        cfg.preset = 4;
        cfg.max_compression = true;
        cfg.decode_complexity_lambda = 0.0;
        std::vector<uint8_t> fr_s, fr_c;
        {
            ScopedTakxSimd const g(false);
            fr_s = encode_int_frame(w, kN, cfg, nullptr);
        }
        {
            ScopedTakxSimd const g(true);
            fr_c = encode_int_frame(w, kN, cfg, nullptr);
        }
        CHECK(fr_s == fr_c);
    }
#endif
}

TEST_CASE("pr83_probe_eval_cache_prog_rev") {
    using namespace takx::detail;
    auto fnv1a_i64 = [](const std::vector<int64_t> &v) noexcept -> uint64_t {
        uint64_t h = 14695981039346656037ULL;
        for (int64_t const x : v) {
            uint64_t u = static_cast<uint64_t>(x);
            for (int b = 0; b < 8; ++b) {
                h ^= (u & 0xFFULL);
                h *= 1099511628211ULL;
                u >>= 8;
            }
        }
        return h;
    };
    auto fnv1a_u8 = [](const std::vector<uint8_t> &v) noexcept -> uint64_t {
        uint64_t h = 14695981039346656037ULL;
        for (uint8_t const b : v) {
            h ^= b;
            h *= 1099511628211ULL;
        }
        return h;
    };
#if TAK_X86_SIMD
    struct ScopedTakxSimd {
        bool prev;
        explicit ScopedTakxSimd(bool disable) noexcept : prev(takx::simd::simd_disabled()) {
            takx::simd::set_simd_disabled(disable);
        }
        ~ScopedTakxSimd() noexcept { takx::simd::set_simd_disabled(prev); }
    };
#endif

    takx::TakxConfig cfg{};
    cfg.preset = 4;
    cfg.max_compression = true;
    cfg.decode_complexity_lambda = 0.0;

    auto verify_case = [&](const std::vector<int64_t> &sig, const std::vector<uint8_t> &exp_hdr, uint64_t exp_res_fnv,
                           size_t exp_frame_len, uint64_t exp_frame_fnv) {
        int const kLen = static_cast<int>(sig.size());
        std::vector<int64_t> res(static_cast<size_t>(kLen), 0);
        SubframeModel const m = fit_subframe_model(sig.data(), 0, kLen, cfg, RangeClamp{}, res.data(), false, 0);
        CHECK(m.hdr_bytes == exp_hdr);
        CHECK_EQ(fnv1a_i64(res), exp_res_fnv);

        std::vector<std::vector<int64_t>> const w{sig};
        std::vector<uint8_t> const frame = encode_int_frame(w, kLen, cfg, nullptr);
        CHECK_EQ(frame.size(), exp_frame_len);
        CHECK_EQ(fnv1a_u8(frame), exp_frame_fnv);

        std::vector<std::vector<int64_t>> dec;
        decode_int_frame(frame, 1, kLen, dec);
        CHECK_EQ(dec.size(), size_t{1});
        CHECK(dec[0] == sig);

#if TAK_X86_SIMD
        std::vector<int64_t> res_sc(static_cast<size_t>(kLen), 0);
        SubframeModel m_sc{};
        std::vector<uint8_t> frame_sc;
        {
            ScopedTakxSimd const g(true);
            m_sc = fit_subframe_model(sig.data(), 0, kLen, cfg, RangeClamp{}, res_sc.data(), false, 0);
            frame_sc = encode_int_frame(w, kLen, cfg, nullptr);
        }
        CHECK(m_sc.hdr_bytes == m.hdr_bytes);
        CHECK(res_sc == res);
        CHECK(frame_sc == frame);
#endif
    };

    // Subtest A: exact 256-sample alternating 200/700 signal from PR #83 review comment 5006294521.
    // Must match v2.11.1 bytes exactly.
    std::vector<int64_t> alt(256, 0);
    for (int i = 0; i < 256; ++i) {
        alt[static_cast<size_t>(i)] = ((i & 1) == 0) ? 200LL : 700LL;
    }
    verify_case(alt, {0x20, 0x02, 0x03, 0xc9, 0x74, 0x80}, 0x184e6c79e6056be8ULL, 48u, 0x92921d84d93f2239ULL);

    // Subtest B: 256-sample alternating 200/700 + deterministic +/-2 jitter where omitting prog_rev from
    // ProbeEvalCache swaps prog1=17376 with an earlier c=[32752,8] candidate (cached 1131.42 vs fresh 1131.25 bits),
    // changing fit_subframe_model hdr_bytes/residuals and encode_int_frame output away from v2.11.1.
    uint32_t rng = 0x51A7B001u;
    std::vector<int64_t> alt_jit(256, 0);
    for (int t = 0; t <= 290; ++t) {
        int64_t const sc = static_cast<int64_t>(1 + (t % 5));
        int64_t const a = 200LL * sc;
        int64_t const b = 700LL * sc;
        for (int i = 0; i < 256; ++i) {
            rng = rng * 1664525u + 1013904223u;
            int64_t const jit = static_cast<int64_t>(rng % static_cast<uint32_t>(sc * 4LL + 1LL)) - (sc * 2LL);
            if (t == 290) {
                alt_jit[static_cast<size_t>(i)] = (((i & 1) == 0) ? a : b) + jit;
            }
        }
    }
    verify_case(alt_jit, {0x20, 0x02, 0x03, 0xb9, 0x74, 0x80}, 0xdeef06a54258738eULL, 149u, 0x153e405e60de309fULL);
}

namespace {
#if TAK_X86_SIMD
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("sse2")))
#endif
    uint32_t call_hsum_epi32_128(int32_t a, int32_t b, int32_t c, int32_t d) {
        return takx::simd::hsum_epi32_128(_mm_set_epi32(d, c, b, a));
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2,fma")))
#endif
    double call_hsum_pd_256(double a, double b, double c, double d) {
        return takx::simd::hsum_pd_256(_mm256_set_pd(d, c, b, a));
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    double call_burg_update_and_dot_inplace_fast_d_avx2(double *f_inout, double *b_inout, const double *wp_next, int n,
                                                        double k, double &next_num_out, double &next_den_out) {
        return takx::simd::burg_update_and_dot_inplace_fast_d_avx2(f_inout, b_inout, wp_next, n, k, next_num_out,
                                                                   next_den_out);
    }
#endif
} // namespace

TEST_CASE("item6_simd_primitives_and_nlms_fast_vs_scalar_parity") {
    using namespace takx::detail;
    struct ScopedTakxSimd {
        bool prev = false;
        explicit ScopedTakxSimd(bool disable) noexcept : prev(takx::simd::simd_disabled()) {
            takx::simd::set_simd_disabled(disable);
        }
        ~ScopedTakxSimd() noexcept { takx::simd::set_simd_disabled(prev); }
    };

    // 1. SIMD capability state & simd_primitives.hpp utility/dispatch parity.
    {
        bool const initial_disabled = takx::simd::simd_disabled();
        CHECK_EQ(takx::simd::simd_disable_state().load(std::memory_order_relaxed), initial_disabled);
        {
            ScopedTakxSimd const off(true);
            CHECK(!takx::simd::cpu_supports_sse2());
            CHECK(!takx::simd::cpu_supports_avx2());
            CHECK(!takx::simd::cpu_supports_avx2_fma());
        }
#if TAK_X86_SIMD
        {
            ScopedTakxSimd const on(false);
            if (takx::simd::cpu_supports_sse2()) {
                uint32_t const got = call_hsum_epi32_128(11, -23, 37, 41);
                uint32_t const exp = static_cast<uint32_t>(11 + (-23) + 37 + 41);
                CHECK_EQ(got, exp);
            }
            if (takx::simd::cpu_supports_avx2_fma()) {
                double const got = call_hsum_pd_256(1.25, -2.5, 3.75, 4.5);
                double const exp = 1.25 + (-2.5) + 3.75 + 4.5;
                CHECK_EQ(std::bit_cast<uint64_t>(got), std::bit_cast<uint64_t>(exp));
            }
            if (takx::simd::cpu_supports_avx2()) {
                uint32_t rng = 0x601600A2u;
                for (int const n : {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 15, 16, 17, 33}) {
                    std::vector<double> f0(static_cast<size_t>(n));
                    std::vector<double> b0(static_cast<size_t>(n));
                    std::vector<double> w(static_cast<size_t>(n));
                    for (int i = 0; i < n; ++i) {
                        rng = rng * 1664525u + 1013904223u;
                        f0[static_cast<size_t>(i)] = static_cast<double>(static_cast<int32_t>(rng) >> 12) * 0.25;
                        rng = rng * 1664525u + 1013904223u;
                        b0[static_cast<size_t>(i)] = static_cast<double>(static_cast<int32_t>(rng) >> 12) * 0.25;
                        rng = rng * 1664525u + 1013904223u;
                        w[static_cast<size_t>(i)] = 0.25 + static_cast<double>(rng & 1023u) / 1024.0;
                    }
                    for (bool const use_w : {false, true}) {
                        const double *wp = (use_w && n > 1) ? (w.data() + 1) : nullptr;
                        for (double const k : {-0.75, 0.0, 0.625}) {
                            std::vector<double> fa = f0, ba = b0, fs = f0, bs = b0;
                            double na = 0.0, da = 0.0, ns = 0.0, ds = 0.0;
                            double const ra =
                                call_burg_update_and_dot_inplace_fast_d_avx2(fa.data(), ba.data(), wp, n, k, na, da);
                            double rs = 0.0;
                            {
                                ScopedTakxSimd const off(true);
                                rs = takx::simd::burg_update_and_dot_inplace_d_simd<false>(fs.data(), bs.data(), wp, n,
                                                                                           k, ns, ds);
                            }
                            CHECK(std::abs(ra - rs) <= 1e-12 * std::max(1.0, std::abs(rs)));
                            CHECK_EQ(std::bit_cast<uint64_t>(na), std::bit_cast<uint64_t>(ns));
                            CHECK_EQ(std::bit_cast<uint64_t>(da), std::bit_cast<uint64_t>(ds));
                            CHECK_EQ(std::memcmp(fa.data(), fs.data(), static_cast<size_t>(n) * sizeof(double)), 0);
                            CHECK_EQ(std::memcmp(ba.data(), bs.data(), static_cast<size_t>(n) * sizeof(double)), 0);
                        }
                    }
                }
            }
        }
#endif
    }

    // 2. All takx::simd Burg & autocorr functions across tail/unroll lengths and wp == nullptr / != nullptr.
    {
        uint32_t rng = 0x60160001u;
        for (int const len : {1, 3, 4, 5, 8, 9, 17, 33}) {
            std::vector<double> data(static_cast<size_t>(len), 0.0);
            for (int i = 0; i < len; ++i) {
                rng = rng * 1664525u + 1013904223u;
                data[static_cast<size_t>(i)] = static_cast<double>(static_cast<int16_t>(rng >> 16)) * 0.25;
            }
            int const lag_hi = std::min(len - 1, 8);
            std::vector<double> r_simd(static_cast<size_t>(lag_hi) + 1u, 0.0);
            std::vector<double> r_scal(static_cast<size_t>(lag_hi) + 1u, 0.0);
            {
                ScopedTakxSimd const on(false);
                takx::simd::autocorr_range_d_simd(data.data(), len, r_simd.data(), 0, lag_hi);
            }
            {
                ScopedTakxSimd const off(true);
                takx::simd::autocorr_range_d_simd(data.data(), len, r_scal.data(), 0, lag_hi);
            }
            CHECK_EQ(std::memcmp(r_simd.data(), r_scal.data(), r_simd.size() * sizeof(double)), 0);
        }

        const std::array<int, 21> kLens = {1, 2, 3, 4, 5, 6, 7, 8, 9, 11, 12, 13, 15, 16, 17, 20, 24, 25, 31, 32, 33};
        double const k_refl = -0.4375;
        for (int const n : kLens) {
            size_t const nu = static_cast<size_t>(n);
            std::vector<double> f0(nu, 0.0), b0(nu, 0.0), w0(nu, 0.0);
            for (int i = 0; i < n; ++i) {
                rng = rng * 1664525u + 1013904223u;
                f0[static_cast<size_t>(i)] = static_cast<double>(static_cast<int16_t>(rng >> 16)) * 0.125;
                rng = rng * 1664525u + 1013904223u;
                b0[static_cast<size_t>(i)] = static_cast<double>(static_cast<int16_t>(rng >> 16)) * 0.125;
                rng = rng * 1664525u + 1013904223u;
                w0[static_cast<size_t>(i)] = 0.25 + static_cast<double>(rng & 255u) / 256.0;
            }

            // burg_update_d_simd
            {
                std::vector<double> fs = f0, fc = f0, bs(nu, 0.0), bc(nu, 0.0);
                double sq_s = 0.0, sq_c = 0.0;
                {
                    ScopedTakxSimd const on(false);
                    sq_s = takx::simd::burg_update_d_simd(fs.data(), b0.data(), bs.data(), n, k_refl);
                }
                {
                    ScopedTakxSimd const off(true);
                    sq_c = takx::simd::burg_update_d_simd(fc.data(), b0.data(), bc.data(), n, k_refl);
                }
                CHECK_EQ(std::bit_cast<uint64_t>(sq_s), std::bit_cast<uint64_t>(sq_c));
                CHECK_EQ(std::memcmp(fs.data(), fc.data(), nu * sizeof(double)), 0);
                CHECK_EQ(std::memcmp(bs.data(), bc.data(), nu * sizeof(double)), 0);
            }

            // burg_update_inplace_d_simd<true> and <false>
            {
                std::vector<double> fs = f0, bs = b0, fc = f0, bc = b0;
                double sq_s = 0.0, sq_c = 0.0;
                {
                    ScopedTakxSimd const on(false);
                    sq_s = takx::simd::burg_update_inplace_d_simd<true>(fs.data(), bs.data(), n, k_refl);
                }
                {
                    ScopedTakxSimd const off(true);
                    sq_c = takx::simd::burg_update_inplace_d_simd<true>(fc.data(), bc.data(), n, k_refl);
                }
                CHECK_EQ(std::bit_cast<uint64_t>(sq_s), std::bit_cast<uint64_t>(sq_c));
                CHECK_EQ(std::memcmp(fs.data(), fc.data(), nu * sizeof(double)), 0);
                CHECK_EQ(std::memcmp(bs.data(), bc.data(), nu * sizeof(double)), 0);
            }
            {
                std::vector<double> fs = f0, bs = b0, fc = f0, bc = b0;
                double sq_s = 0.0, sq_c = 0.0;
                {
                    ScopedTakxSimd const on(false);
                    sq_s = takx::simd::burg_update_inplace_d_simd<false>(fs.data(), bs.data(), n, k_refl);
                }
                {
                    ScopedTakxSimd const off(true);
                    sq_c = takx::simd::burg_update_inplace_d_simd<false>(fc.data(), bc.data(), n, k_refl);
                }
                CHECK_EQ(std::bit_cast<uint64_t>(sq_s), std::bit_cast<uint64_t>(sq_c));
                CHECK_EQ(std::memcmp(fs.data(), fc.data(), nu * sizeof(double)), 0);
                CHECK_EQ(std::memcmp(bs.data(), bc.data(), nu * sizeof(double)), 0);
            }

            for (bool const use_w : {false, true}) {
                const double *wp = use_w ? w0.data() : nullptr;

                // burg_dot_d_simd
                {
                    double ns = 0.0, ds = 0.0, nc = 0.0, dc = 0.0;
                    {
                        ScopedTakxSimd const on(false);
                        takx::simd::burg_dot_d_simd(f0.data(), b0.data(), wp, n, ns, ds);
                    }
                    {
                        ScopedTakxSimd const off(true);
                        takx::simd::burg_dot_d_simd(f0.data(), b0.data(), wp, n, nc, dc);
                    }
                    CHECK_EQ(std::bit_cast<uint64_t>(ns), std::bit_cast<uint64_t>(nc));
                    CHECK_EQ(std::bit_cast<uint64_t>(ds), std::bit_cast<uint64_t>(dc));
                }

                // burg_update_and_dot_d_simd
                {
                    std::vector<double> fs = f0, fc = f0, bs(nu, 0.0), bc(nu, 0.0);
                    double ns = 0.0, ds = 0.0, nc = 0.0, dc = 0.0;
                    double sq_s = 0.0, sq_c = 0.0;
                    {
                        ScopedTakxSimd const on(false);
                        sq_s = takx::simd::burg_update_and_dot_d_simd(fs.data(), b0.data(), bs.data(), wp, n, k_refl,
                                                                      ns, ds);
                    }
                    {
                        ScopedTakxSimd const off(true);
                        sq_c = takx::simd::burg_update_and_dot_d_simd(fc.data(), b0.data(), bc.data(), wp, n, k_refl,
                                                                      nc, dc);
                    }
                    CHECK_EQ(std::bit_cast<uint64_t>(sq_s), std::bit_cast<uint64_t>(sq_c));
                    CHECK_EQ(std::bit_cast<uint64_t>(ns), std::bit_cast<uint64_t>(nc));
                    CHECK_EQ(std::bit_cast<uint64_t>(ds), std::bit_cast<uint64_t>(dc));
                    CHECK_EQ(std::memcmp(fs.data(), fc.data(), nu * sizeof(double)), 0);
                    CHECK_EQ(std::memcmp(bs.data(), bc.data(), nu * sizeof(double)), 0);
                }

                // burg_update_and_dot_inplace_d_simd<true> and <false>
                {
                    std::vector<double> fs = f0, bs = b0, fc = f0, bc = b0;
                    double ns = 0.0, ds = 0.0, nc = 0.0, dc = 0.0;
                    double sq_s = 0.0, sq_c = 0.0;
                    {
                        ScopedTakxSimd const on(false);
                        sq_s = takx::simd::burg_update_and_dot_inplace_d_simd<true>(fs.data(), bs.data(), wp, n, k_refl,
                                                                                    ns, ds);
                    }
                    {
                        ScopedTakxSimd const off(true);
                        sq_c = takx::simd::burg_update_and_dot_inplace_d_simd<true>(fc.data(), bc.data(), wp, n, k_refl,
                                                                                    nc, dc);
                    }
                    CHECK_EQ(std::bit_cast<uint64_t>(sq_s), std::bit_cast<uint64_t>(sq_c));
                    CHECK_EQ(std::bit_cast<uint64_t>(ns), std::bit_cast<uint64_t>(nc));
                    CHECK_EQ(std::bit_cast<uint64_t>(ds), std::bit_cast<uint64_t>(dc));
                    CHECK_EQ(std::memcmp(fs.data(), fc.data(), nu * sizeof(double)), 0);
                    CHECK_EQ(std::memcmp(bs.data(), bc.data(), nu * sizeof(double)), 0);
                }
                {
                    std::vector<double> fs = f0, bs = b0, fc = f0, bc = b0;
                    double ns = 0.0, ds = 0.0, nc = 0.0, dc = 0.0;
                    double sq_s = 0.0, sq_c = 0.0;
                    {
                        ScopedTakxSimd const on(false);
                        sq_s = takx::simd::burg_update_and_dot_inplace_d_simd<false>(fs.data(), bs.data(), wp, n,
                                                                                     k_refl, ns, ds);
                    }
                    {
                        ScopedTakxSimd const off(true);
                        sq_c = takx::simd::burg_update_and_dot_inplace_d_simd<false>(fc.data(), bc.data(), wp, n,
                                                                                     k_refl, nc, dc);
                    }
                    CHECK_EQ(std::bit_cast<uint64_t>(sq_s), std::bit_cast<uint64_t>(sq_c));
                    CHECK_EQ(std::bit_cast<uint64_t>(ns), std::bit_cast<uint64_t>(nc));
                    CHECK_EQ(std::bit_cast<uint64_t>(ds), std::bit_cast<uint64_t>(dc));
                    CHECK_EQ(std::memcmp(fs.data(), fc.data(), nu * sizeof(double)), 0);
                    CHECK_EQ(std::memcmp(bs.data(), bc.data(), nu * sizeof(double)), 0);
                }

                // burg_update_and_dot_inplace_fast_d_simd
                {
                    std::vector<double> fs = f0, bs = b0, fc = f0, bc = b0;
                    double ns = 0.0, ds = 0.0, nc = 0.0, dc = 0.0;
                    double sq_s = 0.0, sq_c = 0.0;
                    {
                        ScopedTakxSimd const on(false);
                        sq_s = takx::simd::burg_update_and_dot_inplace_fast_d_simd(fs.data(), bs.data(), wp, n, k_refl,
                                                                                   ns, ds);
                    }
                    {
                        ScopedTakxSimd const off(true);
                        sq_c = takx::simd::burg_update_and_dot_inplace_fast_d_simd(fc.data(), bc.data(), wp, n, k_refl,
                                                                                   nc, dc);
                    }
                    CHECK(std::abs(sq_s - sq_c) <= 1e-12 * std::max(1.0, std::abs(sq_c)));
                    CHECK_EQ(std::bit_cast<uint64_t>(ns), std::bit_cast<uint64_t>(nc));
                    CHECK_EQ(std::bit_cast<uint64_t>(ds), std::bit_cast<uint64_t>(dc));
                    CHECK_EQ(std::memcmp(fs.data(), fc.data(), nu * sizeof(double)), 0);
                    CHECK_EQ(std::memcmp(bs.data(), bc.data(), nu * sizeof(double)), 0);
                }

                // burg_update_shift_and_dot_fast_d_simd
                {
                    std::vector<double> fs = f0, bs = b0, fc = f0, bc = b0;
                    double fn0_s = 0.0, fn0_c = 0.0, ns = 0.0, ds = 0.0, nc = 0.0, dc = 0.0;
                    double sq_s = 0.0, sq_c = 0.0;
                    {
                        ScopedTakxSimd const on(false);
                        sq_s = takx::simd::burg_update_shift_and_dot_fast_d_simd(fs.data(), bs.data(), wp, n, k_refl,
                                                                                 fn0_s, ns, ds);
                    }
                    {
                        ScopedTakxSimd const off(true);
                        sq_c = takx::simd::burg_update_shift_and_dot_fast_d_simd(fc.data(), bc.data(), wp, n, k_refl,
                                                                                 fn0_c, nc, dc);
                    }
                    CHECK(std::abs(sq_s - sq_c) <= 1e-12 * std::max(1.0, std::abs(sq_c)));
                    CHECK_EQ(std::bit_cast<uint64_t>(fn0_s), std::bit_cast<uint64_t>(fn0_c));
                    CHECK_EQ(std::bit_cast<uint64_t>(ns), std::bit_cast<uint64_t>(nc));
                    CHECK_EQ(std::bit_cast<uint64_t>(ds), std::bit_cast<uint64_t>(dc));
                    if (n > 1) {
                        size_t const tail_bytes = static_cast<size_t>(n - 1) * sizeof(double);
                        CHECK_EQ(std::memcmp(fs.data(), fc.data(), tail_bytes), 0);
                        CHECK_EQ(std::memcmp(bs.data(), bc.data(), tail_bytes), 0);
                    }
                }
            }
        }
    }

    // 3. fit_sparse_lpc with len = 5003 (scan_step == 2, odd tail), K >= 5, precomp_autocorr & ltp exclusion.
    {
        constexpr int kLen = 5003;
        std::vector<int64_t> e2(static_cast<size_t>(kLen), 0);
        std::vector<double> yd(static_cast<size_t>(kLen), 0.0);
        uint32_t rng = 0x60160003u;
        const std::array<int, 7> kLags = {41, 79, 127, 173, 229, 281, 337};
        const std::array<int64_t, 7> kWeightsQ10 = {220, -200, 190, 175, -165, 150, 135};
        for (int i = 0; i < kLen; ++i) {
            rng = rng * 1664525u + 1013904223u;
            int64_t v = static_cast<int64_t>(static_cast<int32_t>(rng) >> 20);
            for (size_t k = 0; k < kLags.size(); ++k) {
                int const lag = kLags[k];
                if (i >= lag) {
                    v += (e2[static_cast<size_t>(i - lag)] * kWeightsQ10[k]) / 1024LL;
                }
            }
            v = std::clamp<int64_t>(v, -(1LL << 26), (1LL << 26));
            e2[static_cast<size_t>(i)] = v;
            yd[static_cast<size_t>(i)] = static_cast<double>(v);
        }

        // Case A: precomp_autocorr == nullptr, ltp.active == false (must reach K >= 5).
        {
            SparseParams sp_s{}, sp_c{};
            std::vector<int64_t> e3_s, e3_c;
            PitchParams ltp{};
            bool ok_s = false, ok_c = false;
            {
                ScopedTakxSimd const on(false);
                ok_s = fit_sparse_lpc(e2, 8, kMaxSparseTaps, ltp, sp_s, e3_s, nullptr);
            }
            {
                ScopedTakxSimd const off(true);
                ok_c = fit_sparse_lpc(e2, 8, kMaxSparseTaps, ltp, sp_c, e3_c, nullptr);
            }
            CHECK_EQ(ok_s, ok_c);
            CHECK(ok_s);
            CHECK(sp_s.lags.size() >= size_t{5});
            CHECK(sp_s.lags == sp_c.lags);
            CHECK(sp_s.taps == sp_c.taps);
            CHECK(e3_s == e3_c);
        }

        // Case B: precomputed autocorr + active LTP exclusion around lag 79.
        {
            int const max_lag = std::min(kMaxSparseLag, kLen / 2);
            std::vector<double> precomp_r(static_cast<size_t>(max_lag) + 1u, 0.0);
            compute_autocorr_fft(yd.data(), kLen, max_lag, precomp_r.data());
            PitchParams ltp{};
            ltp.active = true;
            ltp.lag = 79u;
            SparseParams sp_s{}, sp_c{};
            std::vector<int64_t> e3_s, e3_c;
            bool ok_s = false, ok_c = false;
            {
                ScopedTakxSimd const on(false);
                ok_s = fit_sparse_lpc(e2, 8, kMaxSparseTaps, ltp, sp_s, e3_s, &precomp_r);
            }
            {
                ScopedTakxSimd const off(true);
                ok_c = fit_sparse_lpc(e2, 8, kMaxSparseTaps, ltp, sp_c, e3_c, &precomp_r);
            }
            CHECK_EQ(ok_s, ok_c);
            CHECK(ok_s);
            CHECK(sp_s.lags == sp_c.lags);
            CHECK(sp_s.taps == sp_c.taps);
            CHECK(e3_s == e3_c);
            for (uint16_t const lag : sp_s.lags) {
                CHECK(std::abs(static_cast<int>(lag) - static_cast<int>(ltp.lag)) > 2);
            }
        }
    }

    // 4. prepare_huber_nlms_reg parity (non-multiple-of-8 len, cross & non-cross, negative/zero/positive shifts).
    {
        constexpr int kLen = 133;
        std::vector<int64_t> src(static_cast<size_t>(kLen), 0);
        uint32_t rng = 0x60160004u;
        for (int i = 0; i < kLen; ++i) {
            rng = rng * 1664525u + 1013904223u;
            src[static_cast<size_t>(i)] = static_cast<int64_t>(static_cast<int32_t>(rng) >> 12);
        }
        src[10] = 1000000LL;
        src[11] = -1000000LL;
        for (bool const is_cross : {false, true}) {
            for (int const sh : {-3, 0, 4, 15}) {
                std::vector<int16_t> reg_s, reg_c;
                uint64_t init_E_s = 0ULL, init_E_c = 0ULL;
                {
                    ScopedTakxSimd const on(false);
                    prepare_huber_nlms_reg(src.data(), kLen, 64, is_cross, sh, reg_s, init_E_s);
                }
                {
                    ScopedTakxSimd const off(true);
                    prepare_huber_nlms_reg(src.data(), kLen, 64, is_cross, sh, reg_c, init_E_c);
                }
                CHECK(reg_s == reg_c);
                CHECK_EQ(init_E_s, init_E_c);
            }
        }
    }

    // 5. run_huber_nlms_encode_range B == 1 (T=16, batch_code=0): quiet & saturated (w_bound/rescan_cooldown).
    {
        constexpr int kLen = 192;
        for (bool const saturated : {false, true}) {
            std::vector<int64_t> sig(static_cast<size_t>(kLen), 0);
            uint32_t rng = 0x60160005u + (saturated ? 99u : 0u);
            for (int i = 0; i < kLen; ++i) {
                rng = rng * 1664525u + 1013904223u;
                if (saturated) {
                    sig[static_cast<size_t>(i)] =
                        ((i & 1) ? 16383LL : -16383LL) + static_cast<int64_t>(static_cast<int>(rng % 17u) - 8);
                } else {
                    sig[static_cast<size_t>(i)] = static_cast<int64_t>(static_cast<int>(rng % 401u) - 200);
                }
            }
            for (int8_t const sh : {int8_t{-3}, int8_t{0}, int8_t{4}, int8_t{15}}) {
                for (uint8_t const hc : {uint8_t{0u}, uint8_t{3u}}) {
                    for (bool const leak : {false, true}) {
                        HuberNlmsStage st{};
                        st.tap_code = 0u;
                        st.mu_code = saturated ? 7u : 4u;
                        st.batch_code = 0u;
                        st.leak = leak;
                        st.shift_s = sh;
                        st.huber_code = hc;
                        st.init_reg_code = 0u;
                        std::vector<int16_t> reg;
                        uint64_t init_E = 0ULL;
                        prepare_huber_nlms_reg(sig.data(), kLen, 16, false, st.shift_s, reg, init_E);
                        HuberNlmsState ss{}, sc{};
                        ss.E = sc.E = init_E;
                        if (saturated) {
                            for (int j = 0; j < 16; ++j) {
                                ss.w[j] = sc.w[j] = static_cast<int16_t>((j & 1) ? 10000 : -10000);
                            }
                        }
                        std::vector<int64_t> os(static_cast<size_t>(kLen), 0), oc(static_cast<size_t>(kLen), 0);
                        {
                            ScopedTakxSimd const on(false);
                            run_huber_nlms_encode_range(sig.data(), reg.data(), os.data(), 0, kLen, kLen, st, ss);
                        }
                        {
                            ScopedTakxSimd const off(true);
                            run_huber_nlms_encode_range(sig.data(), reg.data(), oc.data(), 0, kLen, kLen, st, sc);
                        }
                        CHECK(os == oc);
                        CHECK_EQ(ss.E, sc.E);
                        CHECK_EQ(ss.err_ema, sc.err_ema);
                        CHECK_EQ(ss.pos, sc.pos);
                        CHECK_EQ(std::memcmp(ss.w, sc.w, sizeof(ss.w)), 0);
                    }
                }
            }
        }
    }

    // 6a. run_huber_nlms_encode_range FastShift == false + split range + final tail + cross tap codes 6, 7.
    {
        constexpr int kLen = 261;
        std::vector<int64_t> sig(static_cast<size_t>(kLen), 0);
        uint32_t rng = 0x60160006u;
        for (int i = 0; i < kLen; ++i) {
            rng = rng * 1664525u + 1013904223u;
            sig[static_cast<size_t>(i)] = static_cast<int16_t>(rng >> 16);
        }
        for (uint8_t tc = 0u; tc < 8u; ++tc) {
            int const T = kHuberTaps[tc];
            bool const is_cross = kHuberIsCross[tc];
            for (uint8_t const bc : {uint8_t{0u}, uint8_t{1u}}) {
                if (tc == 0u && bc == 0u) continue; // B=1 covered above
                for (int8_t const sh : {int8_t{-3}, int8_t{15}}) {
                    for (bool const leak : {false, true}) {
                        HuberNlmsStage st{};
                        st.tap_code = tc;
                        st.mu_code = 5u;
                        st.batch_code = bc;
                        st.leak = leak;
                        st.shift_s = sh;
                        st.huber_code = leak ? 2u : 0u;
                        st.init_reg_code = 1u;
                        std::vector<int16_t> reg;
                        uint64_t init_E = 0ULL;
                        prepare_huber_nlms_reg(sig.data(), kLen, T, is_cross, st.shift_s, reg, init_E);
                        HuberNlmsState ss{}, sc{};
                        ss.E = sc.E = init_E;
                        std::vector<int64_t> os(static_cast<size_t>(kLen), 0), oc(static_cast<size_t>(kLen), 0);
                        {
                            ScopedTakxSimd const on(false);
                            run_huber_nlms_encode_range(sig.data(), reg.data(), os.data(), 0, 128, kLen, st, ss);
                            run_huber_nlms_encode_range(sig.data(), reg.data(), os.data(), 128, kLen, kLen, st, ss);
                        }
                        {
                            ScopedTakxSimd const off(true);
                            run_huber_nlms_encode_range(sig.data(), reg.data(), oc.data(), 0, 128, kLen, st, sc);
                            run_huber_nlms_encode_range(sig.data(), reg.data(), oc.data(), 128, kLen, kLen, st, sc);
                        }
                        CHECK(os == oc);
                        CHECK_EQ(ss.E, sc.E);
                        CHECK_EQ(ss.err_ema, sc.err_ema);
                        CHECK_EQ(ss.pos, sc.pos);
                        CHECK_EQ(std::memcmp(ss.w, sc.w, sizeof(ss.w)), 0);
                    }
                }
            }
        }
    }

    // 6b. Explicit nz_cnt sweep (0..B, covering 0..8) for T=64 (register-resident) and T=128 (memory-backed).
    {
        constexpr int kLen = 256;
        for (uint8_t const tc : {uint8_t{2u}, uint8_t{3u}}) {
            int const T = kHuberTaps[tc];
            for (uint8_t const bc : {uint8_t{0u}, uint8_t{1u}}) {
                int const B = (bc == 0u) ? 4 : 8;
                std::vector<int64_t> sig(static_cast<size_t>(kLen), 0);
                std::vector<int64_t> reg_src(static_cast<size_t>(kLen), 0);
                for (int blk = 0; blk * B < kLen; ++blk) {
                    int const m = blk % (B + 1);
                    for (int k = 0; k < B && blk * B + k < kLen; ++k) {
                        size_t const idx = static_cast<size_t>(blk) * static_cast<size_t>(B) + static_cast<size_t>(k);
                        sig[idx] = (k < m) ? (((blk + k) & 1) ? 12000LL : -12000LL) : 0LL;
                        reg_src[idx] = (m == 0) ? 0LL : (((blk + k) & 1) ? 100LL : -100LL);
                    }
                }
                for (bool const leak : {false, true}) {
                    for (int8_t const sh : {int8_t{0}, int8_t{-2}}) {
                        HuberNlmsStage st{};
                        st.tap_code = tc;
                        st.mu_code = 7u;
                        st.batch_code = bc;
                        st.leak = leak;
                        st.shift_s = sh;
                        st.huber_code = 0u;
                        st.init_reg_code = 0u;
                        std::vector<int16_t> reg;
                        uint64_t init_E = 0ULL;
                        prepare_huber_nlms_reg(reg_src.data(), kLen, T, false, st.shift_s, reg, init_E);
                        HuberNlmsState ss{}, sc{};
                        ss.E = sc.E = init_E;
                        std::vector<int64_t> os(static_cast<size_t>(kLen), 0), oc(static_cast<size_t>(kLen), 0);
                        {
                            ScopedTakxSimd const on(false);
                            run_huber_nlms_encode_range(sig.data(), reg.data(), os.data(), 0, kLen, kLen, st, ss);
                        }
                        {
                            ScopedTakxSimd const off(true);
                            run_huber_nlms_encode_range(sig.data(), reg.data(), oc.data(), 0, kLen, kLen, st, sc);
                        }
                        CHECK(os == oc);
                        CHECK_EQ(ss.E, sc.E);
                        CHECK_EQ(ss.err_ema, sc.err_ema);
                        CHECK_EQ(ss.pos, sc.pos);
                        CHECK_EQ(std::memcmp(ss.w, sc.w, sizeof(ss.w)), 0);
                    }
                }
            }
        }
    }

    // 6c. Explicit w_tracker regimes (T=64 u64+need_track, T=128 single-chunk u64, T=512 chunked 64-tap fallback).
    {
        struct RegimeCase {
            uint8_t tc;
            int16_t init_w;
        };
        const std::array<RegimeCase, 3> kRegimes = {{{2u, 15000}, {3u, 2000}, {5u, 16000}}};
        constexpr int kLen = 197;
        std::vector<int64_t> sig(static_cast<size_t>(kLen), 0);
        for (int i = 0; i < kLen; ++i) {
            if (i >= 64 && i < 96) {
                sig[static_cast<size_t>(i)] = 0LL; // zero block for nz_cnt == 0
            } else if (i >= 96 && i < 128 && (i % 4 == 0)) {
                sig[static_cast<size_t>(i)] = 0LL; // sparse nz_cnt blocks
            } else {
                sig[static_cast<size_t>(i)] = (i & 1) ? 16383LL : -16383LL;
            }
        }
        for (const RegimeCase &rc : kRegimes) {
            int const T = kHuberTaps[rc.tc];
            for (uint8_t const bc : {uint8_t{0u}, uint8_t{1u}}) {
                for (bool const leak : {false, true}) {
                    for (int8_t const sh : {int8_t{0}, int8_t{15}}) {
                        HuberNlmsStage st{};
                        st.tap_code = rc.tc;
                        st.mu_code = 7u;
                        st.batch_code = bc;
                        st.leak = leak;
                        st.shift_s = sh;
                        st.huber_code = leak ? 2u : 0u;
                        st.init_reg_code = 0u;
                        std::vector<int16_t> reg;
                        uint64_t init_E = 0ULL;
                        prepare_huber_nlms_reg(sig.data(), kLen, T, false, st.shift_s, reg, init_E);
                        if (sh != 0) {
                            // Force max_reg == 16383 even for shift_s == 15 so kMaxSafeSumW == 131079.
                            for (size_t j = 0; j < reg.size(); ++j) {
                                reg[j] = (j & 1u) ? int16_t{16383} : int16_t{-16383};
                            }
                        }
                        HuberNlmsState ss{}, sc{};
                        ss.E = sc.E = init_E;
                        for (int j = 0; j < T; ++j) {
                            ss.w[j] = sc.w[j] = rc.init_w;
                        }
                        std::vector<int64_t> os(static_cast<size_t>(kLen), 0), oc(static_cast<size_t>(kLen), 0);
                        {
                            ScopedTakxSimd const on(false);
                            run_huber_nlms_encode_range(sig.data(), reg.data(), os.data(), 0, kLen, kLen, st, ss);
                        }
                        {
                            ScopedTakxSimd const off(true);
                            run_huber_nlms_encode_range(sig.data(), reg.data(), oc.data(), 0, kLen, kLen, st, sc);
                        }
                        CHECK(os == oc);
                        CHECK_EQ(ss.E, sc.E);
                        CHECK_EQ(ss.err_ema, sc.err_ema);
                        CHECK_EQ(ss.pos, sc.pos);
                        CHECK_EQ(std::memcmp(ss.w, sc.w, sizeof(ss.w)), 0);
                    }
                }
            }
        }
    }

    // 7. run_huber_nlms B == 1 parity + missing-parent and IIR overflow exception checks (SIMD & scalar).
    {
        constexpr int kLen = 97;
        std::vector<int64_t> sig(static_cast<size_t>(kLen), 0);
        uint32_t rng = 0x60160007u;
        for (int i = 0; i < kLen; ++i) {
            rng = rng * 1664525u + 1013904223u;
            sig[static_cast<size_t>(i)] = static_cast<int16_t>(rng >> 16);
        }
        for (int8_t const sh : {int8_t{-2}, int8_t{0}, int8_t{15}}) {
            for (uint8_t const hc : {uint8_t{0u}, uint8_t{3u}}) {
                for (bool const leak : {false, true}) {
                    HuberNlmsStage st{};
                    st.tap_code = 0u;
                    st.mu_code = 5u;
                    st.batch_code = 0u;
                    st.leak = leak;
                    st.shift_s = sh;
                    st.huber_code = hc;
                    st.init_reg_code = 0u;
                    std::vector<int64_t> es(static_cast<size_t>(kLen), 0), ec(static_cast<size_t>(kLen), 0);
                    std::vector<int64_t> ds(static_cast<size_t>(kLen), 0), dc(static_cast<size_t>(kLen), 0);
                    {
                        ScopedTakxSimd const on(false);
                        run_huber_nlms(true, sig.data(), es.data(), kLen, st, nullptr);
                        run_huber_nlms(false, es.data(), ds.data(), kLen, st, nullptr);
                    }
                    {
                        ScopedTakxSimd const off(true);
                        run_huber_nlms(true, sig.data(), ec.data(), kLen, st, nullptr);
                        run_huber_nlms(false, ec.data(), dc.data(), kLen, st, nullptr);
                    }
                    CHECK(es == ec);
                    CHECK(ds == dc);
                    CHECK(ds == sig);
                }
            }
        }

        for (bool const disable_simd : {false, true}) {
            ScopedTakxSimd const guard(disable_simd);

            // Missing parent on cross-channel stage.
            {
                HuberNlmsStage st_cross{};
                st_cross.tap_code = 6u;
                st_cross.batch_code = 0u;
                std::vector<int64_t> in_s(16, 0), out_s(16, 0);
                CHECK_THROWS_CONTAINS(run_huber_nlms(true, in_s.data(), out_s.data(), 16, st_cross, nullptr),
                                      "missing parent");
            }

            // Huber-NLMS IIR overflow: B=1, B=4 (main & tail), B=8 (main & tail).
            auto check_huber_ovf = [](uint8_t tc, uint8_t bc, int len, int ovf_idx) {
                HuberNlmsStage st{};
                st.tap_code = tc;
                st.batch_code = bc;
                std::vector<int64_t> in_s(static_cast<size_t>(len), 0), out_s(static_cast<size_t>(len), 0);
                in_s[static_cast<size_t>(ovf_idx)] = kSampleSafetyLimit + 100LL;
                CHECK_THROWS_CONTAINS(run_huber_nlms(false, in_s.data(), out_s.data(), len, st, nullptr), "overflow");
            };
            check_huber_ovf(0u, 0u, 8, 3);   // B=1
            check_huber_ovf(1u, 0u, 8, 3);   // B=4 main
            check_huber_ovf(1u, 0u, 7, 6);   // B=4 tail
            check_huber_ovf(1u, 1u, 16, 5);  // B=8 main
            check_huber_ovf(1u, 1u, 13, 12); // B=8 tail

            // Legacy NLMS decode IIR overflow.
            {
                std::vector<int64_t> in_s(16, 0), out_s(16, 0);
                in_s[4] = kSampleSafetyLimit + 100LL;
                CHECK_THROWS_CONTAINS(run_nlms_decode(in_s.data(), out_s.data(), 16, 1u, 0, nullptr), "overflow");
            }
        }
    }

    // 8. High-amplitude FastShift == true (shift_s == 0) encode-range parity with !always_safe_sum (T=64,128; B=4,8).
    {
        constexpr int kLen = 384;
        std::vector<int64_t> sig(static_cast<size_t>(kLen), 0);
        uint32_t rng = 0x60160088u;
        for (int i = 0; i < kLen; ++i) {
            rng = rng * 1664525u + 1013904223u;
            int64_t const mag = 200000LL + static_cast<int64_t>(rng & 0x3FFFu);
            sig[static_cast<size_t>(i)] = ((i & 1) != 0) ? mag : -mag;
        }
        for (uint8_t const tc : {uint8_t{2u}, uint8_t{3u}}) {
            int const T = kHuberTaps[tc];
            for (uint8_t const bc : {uint8_t{0u}, uint8_t{1u}}) {
                for (bool const leak : {false, true}) {
                    HuberNlmsStage st{};
                    st.tap_code = tc;
                    st.mu_code = 7u;
                    st.batch_code = bc;
                    st.leak = leak;
                    st.shift_s = 0;
                    st.huber_code = leak ? 2u : 0u;
                    st.init_reg_code = 0u;
                    std::vector<int16_t> reg;
                    uint64_t init_E = 0ULL;
                    prepare_huber_nlms_reg(sig.data(), kLen, T, false, st.shift_s, reg, init_E);
                    HuberNlmsState ss{}, sc{};
                    ss.E = sc.E = init_E;
                    for (int j = 0; j < T; ++j) {
                        ss.w[j] = sc.w[j] = ((j & 1) != 0) ? int16_t{15000} : int16_t{-15000};
                    }
                    std::vector<int64_t> os(static_cast<size_t>(kLen), 0), oc(static_cast<size_t>(kLen), 0);
                    {
                        ScopedTakxSimd const on(false);
                        run_huber_nlms_encode_range(sig.data(), reg.data(), os.data(), 0, kLen, kLen, st, ss);
                    }
                    {
                        ScopedTakxSimd const off(true);
                        run_huber_nlms_encode_range(sig.data(), reg.data(), oc.data(), 0, kLen, kLen, st, sc);
                    }
                    CHECK(os == oc);
                    CHECK_EQ(ss.E, sc.E);
                    CHECK_EQ(ss.err_ema, sc.err_ema);
                    CHECK_EQ(ss.pos, sc.pos);
                    CHECK_EQ(std::memcmp(ss.w, sc.w, sizeof(ss.w)), 0);
                }
            }
        }
    }
}
