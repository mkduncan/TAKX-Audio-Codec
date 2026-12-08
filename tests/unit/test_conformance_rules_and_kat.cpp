// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/md5.hpp"
#include "takx/takx_codec.hpp"
#include "takx/takx_rans.hpp"
#include "takx_predictor_internal.hpp"
#include "test_harness.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

namespace {

    void push_u16(std::vector<uint8_t> &b, uint16_t v) {
        b.push_back(static_cast<uint8_t>(v & 0xFFu));
        b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    }

    void push_i16(std::vector<uint8_t> &b, int16_t v) {
        push_u16(b, static_cast<uint16_t>(v));
    }

    void push_u32(std::vector<uint8_t> &b, uint32_t v) {
        for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
    }

    void push_i32(std::vector<uint8_t> &b, int32_t v) {
        push_u32(b, static_cast<uint32_t>(v));
    }

    void push_u64(std::vector<uint8_t> &b, uint64_t v) {
        for (int i = 0; i < 8; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
    }

    std::vector<uint8_t> make_tkx2_header(uint8_t flags, uint8_t fmt, uint8_t bps, uint32_t sr, uint16_t ch,
                                          uint64_t total_samples = 0) {
        std::vector<uint8_t> h(34u, 0u);
        std::memcpy(h.data(), "TKX2", 4);
        h[4] = 2u;
        h[5] = flags;
        h[6] = fmt;
        h[7] = bps;
        h[8] = static_cast<uint8_t>(sr & 0xFFu);
        h[9] = static_cast<uint8_t>((sr >> 8) & 0xFFu);
        h[10] = static_cast<uint8_t>((sr >> 16) & 0xFFu);
        h[11] = static_cast<uint8_t>((sr >> 24) & 0xFFu);
        h[12] = static_cast<uint8_t>(ch & 0xFFu);
        h[13] = static_cast<uint8_t>((ch >> 8) & 0xFFu);
        for (int i = 0; i < 8; ++i)
            h[18u + static_cast<size_t>(i)] = static_cast<uint8_t>((total_samples >> (i * 8)) & 0xFFu);
        uint32_t const crc = takx::detail::crc32_ieee(h.data(), 30u);
        for (int i = 0; i < 4; ++i) h[30u + static_cast<size_t>(i)] = static_cast<uint8_t>((crc >> (i * 8)) & 0xFFu);
        return h;
    }

    void append_chunk(std::vector<uint8_t> &dst, uint8_t ctype, const std::vector<uint8_t> &payload) {
        dst.push_back(ctype);
        push_u64(dst, static_cast<uint64_t>(payload.size()));
        dst.insert(dst.end(), payload.begin(), payload.end());
        uint32_t const crc = takx::detail::crc32_chunk(ctype, static_cast<uint64_t>(payload.size()), payload.data());
        push_u32(dst, crc);
    }

    void append_footer(std::vector<uint8_t> &dst, uint64_t total_samples, uint64_t total_frames, uint64_t seek_off = 0,
                       const char magic[4] = "2XKT") {
        std::array<uint8_t, 49> f{};
        f[0] = 0xFFu;
        for (int i = 0; i < 8; ++i)
            f[1u + static_cast<size_t>(i)] = static_cast<uint8_t>((total_samples >> (i * 8)) & 0xFFu);
        for (int i = 0; i < 8; ++i)
            f[9u + static_cast<size_t>(i)] = static_cast<uint8_t>((total_frames >> (i * 8)) & 0xFFu);
        for (int i = 0; i < 8; ++i)
            f[17u + static_cast<size_t>(i)] = static_cast<uint8_t>((seek_off >> (i * 8)) & 0xFFu);
        uint32_t const crc = takx::detail::crc32_ieee(f.data(), 41u);
        for (int i = 0; i < 4; ++i) f[41u + static_cast<size_t>(i)] = static_cast<uint8_t>((crc >> (i * 8)) & 0xFFu);
        std::memcpy(f.data() + 45u, magic, 4);
        dst.insert(dst.end(), f.begin(), f.end());
    }

    std::string to_str(const std::vector<uint8_t> &v) {
        return std::string(reinterpret_cast<const char *>(v.data()), v.size());
    }

    std::string build_wav_s16_stereo(uint32_t sr, uint32_t n_frames, double freq_hz) {
        uint32_t const data_bytes = n_frames * 4u;
        std::string buf;
        buf.reserve(44u + data_bytes);
        auto put16 = [&](uint16_t v) {
            buf.push_back(static_cast<char>(v & 0xFFu));
            buf.push_back(static_cast<char>((v >> 8) & 0xFFu));
        };
        auto put32 = [&](uint32_t v) {
            for (int i = 0; i < 4; ++i) buf.push_back(static_cast<char>((v >> (i * 8)) & 0xFFu));
        };
        buf.append("RIFF", 4);
        put32(36u + data_bytes);
        buf.append("WAVEfmt ", 8);
        put32(16u);
        put16(1u);
        put16(2u);
        put32(sr);
        put32(sr * 4u);
        put16(4u);
        put16(16u);
        buf.append("data", 4);
        put32(data_bytes);
        for (uint32_t i = 0; i < n_frames; ++i) {
            double const t = 6.28318530717958647692 * freq_hz * static_cast<double>(i) / static_cast<double>(sr);
            // Rich broadband + harmonic content so lossy3 introduces non-zero quantization error
            double const noise = std::sin(t * 17.31) * 3000.0 + std::cos(t * 29.7) * 2500.0;
            int16_t const l = static_cast<int16_t>(std::llround(16000.0 * std::sin(t) + noise));
            int16_t const r = static_cast<int16_t>(std::llround(15000.0 * std::cos(t * 1.13) - noise * 0.8));
            put16(static_cast<uint16_t>(l));
            put16(static_cast<uint16_t>(r));
        }
        return buf;
    }

    void recompute_corr_hdr_crc(std::string &s) {
        uint32_t const crc = takx::detail::crc32_ieee(reinterpret_cast<const uint8_t *>(s.data()), 58u);
        for (int i = 0; i < 4; ++i) s[58u + static_cast<size_t>(i)] = static_cast<char>((crc >> (i * 8)) & 0xFFu);
    }

    void recompute_corr_ftr_crc(std::string &s, size_t foff) {
        uint32_t const crc = takx::detail::crc32_ieee(reinterpret_cast<const uint8_t *>(s.data() + foff), 57u);
        for (int i = 0; i < 4; ++i)
            s[foff + 57u + static_cast<size_t>(i)] = static_cast<char>((crc >> (i * 8)) & 0xFFu);
    }

    // Minimal valid single-channel frame body with AllZero residuals (n_samples samples)
    std::vector<uint8_t> make_zero_int_frame_body(int channels) {
        std::vector<uint8_t> b = {0x00u, 0x00u, 0x00u};        // hdr0=0, decorr=0, post_fir=0
        for (int c = 0; c < channels; ++c) b.push_back(0x01u); // all_zero channel
        return b;
    }

} // namespace

// =========================================================================
// App1-E2: Container rejection unit tests with valid CRCs
// =========================================================================
TEST_CASE("container_rejection_with_valid_crcs") {
    using namespace takx;

    auto verify_fail = [](const std::vector<uint8_t> &raw, const std::string &needle) {
        std::istringstream iss(to_str(raw));
        TakxDecodeOptions opts;
        opts.verify_only = true;
        CHECK_THROWS_CONTAINS(TakxCodec::decode_stream(iss, nullptr, opts), needle);
    };

    // 1. Unknown chunk types (0x42 and 0x11 CorrFrame inside .takx) with valid CRC
    for (uint8_t bad_type : {uint8_t{0x42u}, uint8_t{0x11u}}) {
        auto s = make_tkx2_header(0u, 1u, 16u, 44100u, 1u, 0u);
        append_chunk(s, bad_type, {1u, 2u, 3u, 4u});
        append_footer(s, 0u, 0u);
        verify_fail(s, "unknown container chunk type");
    }

    // 2. Chunk length exceeding per-type cap (> 256 MiB WaveMeta, > 64 MiB AudioFrame/SeekTable/TagMeta)
    for (auto [ctype, bad_len] : std::vector<std::pair<uint8_t, uint64_t>>{
             {uint8_t{0x01u}, (256ULL << 20) + 1ULL},
             {uint8_t{0x02u}, (64ULL << 20) + 1ULL},
             {uint8_t{0x03u}, (64ULL << 20) + 1ULL},
             {uint8_t{0x10u}, (64ULL << 20) + 1ULL},
         }) {
        auto s = make_tkx2_header(0u, 1u, 16u, 44100u, 1u, 0u);
        s.push_back(ctype);
        push_u64(s, bad_len);
        verify_fail(s, "exceeds safety limit");
    }

    // 3. AudioFrame n_samples == 0 and n_samples == 65537 (valid chunk CRC)
    for (uint32_t bad_n : {0u, 65537u}) {
        auto s = make_tkx2_header(0u, 1u, 16u, 44100u, 1u, 0u);
        std::vector<uint8_t> af;
        push_u64(af, 0ULL);
        push_u32(af, bad_n);
        auto body = make_zero_int_frame_body(1);
        af.insert(af.end(), body.begin(), body.end());
        append_chunk(s, 0x10u, af);
        append_footer(s, bad_n, 1u);
        verify_fail(s, "invalid frame sample count");
    }

    // 4. AudioFrame shorter than 12 bytes (valid CRC)
    {
        auto s = make_tkx2_header(0u, 1u, 16u, 44100u, 1u, 0u);
        append_chunk(s, 0x10u, {0u, 1u, 2u, 3u, 4u});
        append_footer(s, 0u, 0u);
        verify_fail(s, "too small");
    }

    // 5. Footer TotalSamples off-by-one, TotalFrames off-by-one, wrong footer magic with valid CRC
    {
        auto make_one_frame = [&]() {
            auto s = make_tkx2_header(0u, 1u, 16u, 44100u, 1u, 16u);
            std::vector<uint8_t> af;
            push_u64(af, 0ULL);
            push_u32(af, 16u);
            auto body = make_zero_int_frame_body(1);
            af.insert(af.end(), body.begin(), body.end());
            append_chunk(s, 0x10u, af);
            return s;
        };
        auto s1 = make_one_frame();
        append_footer(s1, 17u, 1u);
        verify_fail(s1, "sample count does not match footer");

        auto s2 = make_one_frame();
        append_footer(s2, 16u, 2u);
        verify_fail(s2, "frame count does not match footer");

        auto s3 = make_one_frame();
        append_footer(s3, 16u, 1u, 0u, "BADM");
        verify_fail(s3, "invalid footer magic");
    }

    // 6. SeekTable edge cases with valid CRC: count=0 len 5, count=1 len 19, count=11184809
    {
        auto s1 = make_tkx2_header(0u, 1u, 16u, 44100u, 1u, 0u);
        append_chunk(s1, 0x02u, {0u, 0u, 0u, 0u, 0u});
        append_footer(s1, 0u, 0u);
        verify_fail(s1, "empty seek table");

        auto s2 = make_tkx2_header(0u, 1u, 16u, 44100u, 1u, 0u);
        std::vector<uint8_t> st19(19u, 0u);
        st19[0] = 1u;
        append_chunk(s2, 0x02u, st19);
        append_footer(s2, 0u, 0u);
        verify_fail(s2, "seek table");

        auto s3 = make_tkx2_header(0u, 1u, 16u, 44100u, 1u, 0u);
        std::vector<uint8_t> st_big(12u, 0u);
        uint32_t const bad_cnt = 11184809u;
        st_big[0] = static_cast<uint8_t>(bad_cnt & 0xFFu);
        st_big[1] = static_cast<uint8_t>((bad_cnt >> 8) & 0xFFu);
        st_big[2] = static_cast<uint8_t>((bad_cnt >> 16) & 0xFFu);
        st_big[3] = static_cast<uint8_t>((bad_cnt >> 24) & 0xFFu);
        append_chunk(s3, 0x02u, st_big);
        append_footer(s3, 0u, 0u);
        verify_fail(s3, "seek table");
    }

    // 7. TagMeta edge cases with valid CRC: count=65537, key_len=0, key_len > 1 MiB, val_len > 16 MiB, trailing byte
    {
        auto run_tag = [&](const std::vector<uint8_t> &tp, const std::string &needle) {
            auto s = make_tkx2_header(0u, 1u, 16u, 44100u, 1u, 0u);
            append_chunk(s, 0x03u, tp);
            append_footer(s, 0u, 0u);
            verify_fail(s, needle);
        };
        std::vector<uint8_t> t_cnt;
        push_u32(t_cnt, 65537u);
        run_tag(t_cnt, "excessive tag count");

        std::vector<uint8_t> t_k0;
        push_u32(t_k0, 1u);
        push_u32(t_k0, 0u);
        push_u32(t_k0, 0u);
        run_tag(t_k0, "invalid tag entry lengths");

        std::vector<uint8_t> t_kbig;
        push_u32(t_kbig, 1u);
        push_u32(t_kbig, (1u << 20) + 1u);
        push_u32(t_kbig, 0u);
        run_tag(t_kbig, "invalid tag entry lengths");

        std::vector<uint8_t> t_vbig;
        push_u32(t_vbig, 1u);
        push_u32(t_vbig, 1u);
        push_u32(t_vbig, (16u << 20) + 1u);
        t_vbig.push_back('a');
        run_tag(t_vbig, "invalid tag entry lengths");

        std::vector<uint8_t> t_trail;
        push_u32(t_trail, 1u);
        push_u32(t_trail, 1u);
        push_u32(t_trail, 1u);
        t_trail.push_back('k');
        t_trail.push_back('v');
        t_trail.push_back(0x00u); // trailing byte
        run_tag(t_trail, "trailing garbage");
    }
}

// =========================================================================
// App1-E3: Frame-level rejection unit tests (decode_int_frame rules 191-311)
// =========================================================================
TEST_CASE("int_frame_level_rejection_rules") {
    using namespace takx::detail;

    std::vector<std::vector<int64_t>> out;
    auto expect_bad = [&](const std::vector<uint8_t> &payload, int ch, int n, const std::string &needle) {
        CHECK_THROWS_CONTAINS(decode_int_frame(payload, ch, n, out), needle);
    };

    // hdr0 & 0x80, frame_diff = 3, decorr_type = 8, stereo mode on 1 channel
    expect_bad({0x80u, 0x00u, 0x00u}, 1, 16, "reserved bit");
    expect_bad({0x60u, 0x00u, 0x00u}, 1, 16, "frame_diff");
    expect_bad({0x00u, 0x08u, 0x00u}, 2, 16, "decorrelation type");
    expect_bad({0x00u, 0x01u, 0x00u}, 1, 16, "stereo decorrelation");
    expect_bad({0x00u, 0x06u, 0x00u}, 1, 16, "stereo decorrelation");

    // Bad DecorrEdge fields (parent>=C, parent==child, delay=13, bad n_taps=2)
    expect_bad({0x00u, 0x04u, 0x01u, 0x02u, 0x01u, 0x00u, 0x00u, 0x00u}, 2, 16, "topology");
    expect_bad({0x00u, 0x04u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u}, 2, 16, "topology");
    expect_bad({0x00u, 0x04u, 0x01u, 0x00u, 0x01u, 0x0Du, 0x00u, 0x00u}, 2, 16, "delay");
    expect_bad({0x00u, 0x04u, 0x01u, 0x00u, 0x01u, 0x00u, 0x02u, 0x00u}, 2, 16, "tap count");

    // Forest: cyclic (0->1, 1->0 on 3ch), duplicate child (0->2, 1->2), non-topological order (1->2 then 0->1)
    expect_bad({0x00u, 0x04u, 0x02u, 0, 1, 0, 0, 1, 0, 0, 0, 0}, 3, 16, "cycle");
    expect_bad({0x00u, 0x04u, 0x02u, 0, 2, 0, 0, 1, 2, 0, 0, 0}, 3, 16, "duplicate");
    expect_bad({0x00u, 0x04u, 0x02u, 1, 2, 0, 0, 0, 1, 0, 0, 0}, 3, 16, "non-topological");

    // Mode 6 wrong edge count, Mode 7 bad count & bad direction, post_fir_flag = 2
    expect_bad({0x00u, 0x06u, 0x02u, 0x00u}, 2, 16, "3 lifting edges");
    expect_bad({0x00u, 0x07u, 0x01u, 0x00u}, 2, 16, "sub-block count");
    expect_bad({0x00u, 0x07u, 0x02u, 1, 0, 0, 0, 0, 1, 0, 0, 0}, 2, 16, "direction");
    expect_bad({0x00u, 0x00u, 0x02u}, 1, 16, "post-FIR flag");

    // Legacy nlms_shift = 25 (25 << 2 = 0x64)
    expect_bad({0x00u, 0x00u, 0x00u, 0x00u, 0x64u}, 1, 16, "NLMS shift");

    // Extended nlms_hdr reserved bits 0x70, 5 Huber stages, shift_s = -9 and +25
    expect_bad({0x00u, 0x00u, 0x00u, 0x00u, 0x90u}, 1, 16, "reserved bits");
    expect_bad({0x00u, 0x00u, 0x00u, 0x00u, 0x85u}, 1, 16, "stage count");
    expect_bad({0x00u, 0x00u, 0x00u, 0x00u, 0x81u, 0x00u, static_cast<uint8_t>(static_cast<int8_t>(-9)), 0x00u}, 1, 16,
               "shift");
    expect_bad({0x00u, 0x00u, 0x00u, 0x00u, 0x81u, 0x00u, 25u, 0x00u}, 1, 16, "shift");

    // RangeClamp ctype = 3, ctype = 1 with lo > hi, and ctype = 2 with lo > hi
    expect_bad({0x00u, 0x00u, 0x00u, 0x00u, 0x88u, 0x03u}, 1, 16, "RangeClamp type");
    {
        std::vector<uint8_t> b = {0x00u, 0x00u, 0x00u, 0x00u, 0x88u, 0x01u};
        push_i16(b, 100);
        push_i16(b, -100);
        expect_bad(b, 1, 16, "RangeClamp bounds");
    }
    {
        std::vector<uint8_t> b = {0x00u, 0x00u, 0x00u, 0x00u, 0x88u, 0x02u};
        push_i32(b, 100000);
        push_i32(b, -100000);
        expect_bad(b, 1, 16, "RangeClamp bounds");
    }

    // Multi-subframe n_sf = 1 and 17, sl = 0, sum == N
    expect_bad({0x00u, 0x00u, 0x00u, 0x80u, 0x00u, 0x01u}, 1, 16, "subframe count");
    expect_bad({0x00u, 0x00u, 0x00u, 0x80u, 0x00u, 17u}, 1, 16, "subframe count");
    expect_bad({0x00u, 0x00u, 0x00u, 0x80u, 0x00u, 0x02u, 0x00u, 0x00u}, 1, 16, "subframe length");
    expect_bad({0x00u, 0x00u, 0x00u, 0x80u, 0x00u, 0x02u, 16u, 0x00u}, 1, 16, "subframe length");

    // sf_flags & 0x80, dshift = 0 and 13
    expect_bad({0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x80u}, 1, 16, "subframe reserved");
    expect_bad({0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x04u, 0x00u}, 1, 16, "dshift");
    expect_bad({0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x04u, 13u}, 1, 16, "dshift");

    // P = 253, P > pos + len (P = 20 on n = 16 with valid 3-byte all-zero PARCOR groups), nbytes = 1025
    expect_bad({0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 253u}, 1, 300, "order");
    expect_bad({0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 20u, 3u, 0u, 0u, 0u}, 1, 16, "exceeds available");
    {
        // nbytes = 1025 encoded as 2-byte varint: (1025 & 0x7F)|0x80 = 0x81, 1025 >> 7 = 8
        std::vector<uint8_t> b = {0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 4u, 0x81u, 0x08u};
        b.resize(b.size() + 1025u, 0u);
        expect_bad(b, 1, 16, "PARCOR payload");
    }

    // Direct LPC: code = 20, and tap = -524288
    {
        takx::rans::FastBitWriter bw;
        bw.write_bits(20u, 5);
        bw.flush();
        std::vector<uint8_t> b = {0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x40u, 1u, static_cast<uint8_t>(bw.data().size())};
        b.insert(b.end(), bw.data().begin(), bw.data().end());
        expect_bad(b, 1, 16, "direct LPC");
    }
    {
        // code=19 -> w=20 signed bits; raw=(1<<19) -> (raw ^ (1<<19)) - (1<<19) = -524288 (must be rejected)
        takx::rans::FastBitWriter bw;
        bw.write_bits(19u, 5);
        bw.write_bits(1ULL << 19, 20);
        bw.flush();
        std::vector<uint8_t> b = {0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x40u, 1u, static_cast<uint8_t>(bw.data().size())};
        b.insert(b.end(), bw.data().begin(), bw.data().end());
        expect_bad(b, 1, 16, "direct LPC");
    }

    // PARCOR code above grid limit (grid 0, m=0 limit=511; write w=11 signed code = 600)
    {
        takx::rans::FastBitWriter bw;
        bw.write_bits(10u, 4); // w=11
        uint32_t const sign_bit = 1u << 10;
        bw.write_bits(static_cast<uint64_t>(600 + static_cast<int>(sign_bit)) ^ sign_bit, 11);
        bw.flush();
        std::vector<uint8_t> b = {0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 1u, static_cast<uint8_t>(bw.data().size())};
        b.insert(b.end(), bw.data().begin(), bw.data().end());
        expect_bad(b, 1, 16, "PARCOR");
    }

    // LTP pitch_lag = 31, 2049, and lag + 1 == len (lag=32 on n=33)
    for (auto [lag, n_len] :
         std::vector<std::pair<uint16_t, int>>{{uint16_t{31u}, 64}, {uint16_t{2049u}, 4096}, {uint16_t{32u}, 33}}) {
        std::vector<uint8_t> b = {0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x08u, 0u}; // has_ltp, P=0
        push_u16(b, lag);
        push_i16(b, 0);
        push_i16(b, 0);
        push_i16(b, 0);
        expect_bad(b, 1, n_len, "LTP pitch lag");
    }

    // Sparse LPC: k_sparse = 0 and 9; sp_lag = 0 and 513
    expect_bad({0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x10u, 0u, 0u}, 1, 64, "sparse tap count");
    expect_bad({0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x10u, 0u, 9u}, 1, 64, "sparse tap count");
    for (uint16_t bad_slag : {uint16_t{0}, uint16_t{513}}) {
        std::vector<uint8_t> b = {0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x10u, 0u, 1u};
        push_u16(b, bad_slag);
        push_i16(b, 100);
        expect_bad(b, 1, 64, "sparse lag");
    }

    // Legacy NLMS mode 3 and cross-channel Huber stage without parent channel (1 ch)
    {
        std::vector<uint8_t> b = {0x00u, 0x00u, 0x00u, 0x00u, 0x03u, 0x00u, 0u}; // nlms_mode=3
        push_u32(b, 1u);
        b.push_back(0x00u); // Mode 0 AllZero residual
        expect_bad(b, 1, 16, "cross-channel NLMS missing parent");
    }
    {
        std::vector<uint8_t> b = {0x00u, 0x00u, 0x00u, 0x00u, 0x81u,
                                  0x06u, 0x00u, 0x00u, 0x00u, 0u}; // tap_code=6 (cross32)
        push_u32(b, 1u);
        b.push_back(0x00u);
        expect_bad(b, 1, 16, "cross-channel Huber-NLMS missing parent");
    }

    // Residual above 2^42
    {
        std::vector<uint8_t> b = {0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0u};
        push_u32(b, 9u);
        b.push_back(0x01u); // Mode 1 Constant
        push_u64(b, (1ULL << 42) + 1ULL);
        expect_bad(b, 1, 16, "residual overflow");
    }
}

// =========================================================================
// App1-E4: Known-answer arithmetic tests (expected values from independent
//          tests/reference_decoder.py written straight from docs/TAKX_FORMAT.md)
// =========================================================================
TEST_CASE("known_answer_predictor_arithmetic_from_spec") {
    using namespace takx::detail;

    // 1. dequant_parcor_q15 at every breakpoint of grids 0..3
    struct Bp {
        int m;
        int q;
        uint8_t grid;
        int32_t expected;
    };
    const Bp bps[] = {
        {0, 0, 0u, 0},          {0, 256, 0u, 24576},   {0, 257, 0u, 24624},   {0, 384, 0u, 30720},
        {0, 385, 0u, 30736},    {0, 511, 0u, 32752},   {0, -511, 0u, -32752}, {2, 127, 0u, 32512},
        {2, -64, 0u, -16384},   {4, 63, 0u, 32256},    {8, -63, 0u, -32256},  {0, 512, 1u, 24576},
        {0, 513, 1u, 24600},    {0, 768, 1u, 30720},   {0, 769, 1u, 30728},   {0, 1023, 1u, 32760},
        {2, 255, 1u, 32640},    {8, -127, 1u, -32512}, {0, 1024, 2u, 24576},  {0, 1536, 2u, 30720},
        {0, 2047, 2u, 32764},   {2, 1536, 2u, 27648},  {2, 1537, 2u, 27658},  {2, 2047, 2u, 32758},
        {8, -2047, 2u, -32752}, {32, 1365, 2u, 32760}, {0, 256, 3u, 24576},   {0, 384, 3u, 30720},
        {0, 511, 3u, 32752},    {2, 63, 3u, 32256},    {4, -31, 3u, -31744},
    };
    for (const auto &bp : bps) {
        CHECK_EQ(dequant_parcor_q15(bp.m, bp.q, bp.grid), bp.expected);
    }

    // 2. expand_parcor_levinson (Q13 and Q15 + progressive taps)
    {
        const std::vector<int32_t> q_vec = {-220, 140, -45, 22, -10, 5};
        ExpandedLpc lpc13;
        expand_parcor_levinson(q_vec, 0u, true, lpc13, 13);
        const std::vector<int32_t> exp13 = {-640, 2010, -3434, 5884, -7908, 9442};
        CHECK_EQ(lpc13.order, 6);
        for (size_t i = 0; i < 6u; ++i) CHECK_EQ(lpc13.c_rev32[i], exp13[i]);
        CHECK_EQ(lpc13.prog_rev[1][0], 5280);
        CHECK_EQ(lpc13.prog_rev[2][0], -3360);
        CHECK_EQ(lpc13.prog_rev[2][1], 7446);
        CHECK_EQ(lpc13.prog_rev[5][0], 1280);
        CHECK_EQ(lpc13.prog_rev[5][4], 9342);

        ExpandedLpc lpc15;
        expand_parcor_levinson(q_vec, 0u, true, lpc15, 15);
        const std::vector<int32_t> exp15 = {-2560, 8039, -13735, 23534, -31632, 37767};
        CHECK_EQ(lpc15.order, 6);
        for (size_t i = 0; i < 6u; ++i) CHECK_EQ(lpc15.c_rev32[i], exp15[i]);
        CHECK_EQ(lpc15.prog_rev[1][0], 21120);
        CHECK_EQ(lpc15.prog_rev[2][0], -13440);
        CHECK_EQ(lpc15.prog_rev[2][1], 29782);
        CHECK_EQ(lpc15.prog_rev[5][0], 5120);
        CHECK_EQ(lpc15.prog_rev[5][4], 37367);
    }

    // 2b. D4 KAT: intermediates peaking strictly in (2^44, 2^48] MUST be accepted with exact 2.1.1 taps,
    //     while intermediates peaking > 2^48 MUST be rejected.
    {
        // 30 codes of +2047 in grid 2: peak |a[k]| = 161,578,961,906,677 (~2^47.3), inside (2^44, 2^48]
        // and UB-free in 2.1.1 signed 64-bit arithmetic (|Km * peak| < INT64_MAX).
        const std::vector<int32_t> q30(30u, 2047);
        ExpandedLpc lpc30;
        CHECK(try_expand_parcor_levinson(q30, 2u, false, lpc30, 15));
        CHECK_EQ(lpc30.order, 30);
        CHECK_EQ(lpc30.c_rev32[0], -32752);
        CHECK_EQ(lpc30.c_rev32[1], -981768);
        CHECK_EQ(lpc30.c_rev32[2], -14224982);
        CHECK_EQ(lpc30.c_rev32[3], -16777215);
        CHECK_EQ(lpc30.c_rev32[28], -14231004);
        CHECK_EQ(lpc30.c_rev32[29], -982216);

        // 29 codes of +2047 followed by -2047 in grid 2: peak |a[k]| = 80,810,570,467,438 (~2^46.2).
        std::vector<int32_t> q30_alt(29u, 2047);
        q30_alt.push_back(-2047);
        ExpandedLpc lpc30_alt;
        CHECK(try_expand_parcor_levinson(q30_alt, 2u, false, lpc30_alt, 15));
        CHECK_EQ(lpc30_alt.order, 30);
        CHECK_EQ(lpc30_alt.c_rev32[0], 32752);
        CHECK_EQ(lpc30_alt.c_rev32[1], 916264);
        CHECK_EQ(lpc30_alt.c_rev32[2], 12326885);
        CHECK_EQ(lpc30_alt.c_rev32[28], -12333834);
        CHECK_EQ(lpc30_alt.c_rev32[29], -916744);

        // 31 codes of +2047 in grid 2: peak |a[k]| = 312,987,100,758,935 > 2^48 (281,474,976,710,656) -> reject.
        const std::vector<int32_t> q31(31u, 2047);
        ExpandedLpc lpc31;
        CHECK(!try_expand_parcor_levinson(q31, 2u, false, lpc31, 15));
        CHECK_THROWS_CONTAINS(expand_parcor_levinson(q31, 2u, false, lpc31, 15), "Levinson expansion overflow");
    }

    // 3. apply_edge_fir_range at both frame edges with delay = -3, 0, +3
    {
        const std::vector<int64_t> par = {1000, -2500, 4200, -1800, 900, 3100, -4000, 1200, 500, -700, 2200, -3300};
        DecorrEdge edge{};
        edge.parent = 0u;
        edge.child = 1u;
        edge.n_taps = 5u;
        edge.taps[0] = 1024;
        edge.taps[1] = -2048;
        edge.taps[2] = 4096;
        edge.taps[3] = 1536;
        edge.taps[4] = -512;

        const std::vector<std::pair<int8_t, std::vector<int64_t>>> cases = {
            {-3, {-2787, 1856, -25, -2669, 2025, -819, 394, 919, -1987, 1500, 88, 600}},
            {0, {-731, -1000, 2156, -2487, 2156, 275, -2369, 2325, -519, 694, 1219, -1687}},
            {3, {-500, -462, 44, -431, -700, 2456, -2187, 2456, 575, -2069, 2625, -219}},
        };
        for (const auto &[delay, expected] : cases) {
            edge.delay = delay;
            std::vector<int64_t> child(12u);
            for (int i = 0; i < 12; ++i) child[static_cast<size_t>(i)] = static_cast<int64_t>(100 * i - 500);
            apply_edge_add(par, child, edge);
            CHECK(child == expected);
        }
    }

    // 4. run_nlms modes 1, 2, 3 (inverse direction against spec expectations)
    {
        std::vector<int64_t> inp(80u), par(80u), out(80u);
        for (int i = 0; i < 80; ++i) {
            inp[static_cast<size_t>(i)] = static_cast<int64_t>(((i * 137 + 19) % 401) - 200) * 50LL;
            par[static_cast<size_t>(i)] = static_cast<int64_t>(((i * 89 + 7) % 501) - 250) * 50LL;
        }
        const std::array<std::array<int64_t, 8>, 3> exp_last8 = {{
            {2936, 9850, -3440, 3434, -9702, -2920, 3954, -9240},
            {2918, 10050, -3638, 3418, -9510, -3064, 3996, -9186},
            {2954, 9814, -3394, 3456, -9746, -2902, 3964, -9234},
        }};
        for (uint8_t mode = 1u; mode <= 3u; ++mode) {
            run_nlms_decode(inp.data(), out.data(), 80, mode, 1, (mode == 3u) ? par.data() : nullptr);
            for (size_t k = 0; k < 8u; ++k) {
                CHECK_EQ(out[72u + k], exp_last8[mode - 1u][k]);
            }
        }
    }

    // 5. run_huber_nlms across all tap codes (0..7), block sizes (1,4,8), leak, Huber off, shifts -8,0,14,15,24
    {
        std::vector<int64_t> inp_med(80u), par_med(80u), inp_hi14(80u), inp_hi24(80u), inp_lo(80u);
        for (int i = 0; i < 80; ++i) {
            int64_t const base = static_cast<int64_t>(((i * 137 + 19) % 401) - 200);
            inp_med[static_cast<size_t>(i)] = base * 50LL;
            par_med[static_cast<size_t>(i)] = static_cast<int64_t>(((i * 89 + 7) % 501) - 250) * 50LL;
            inp_hi14[static_cast<size_t>(i)] = base * (1LL << 14);
            inp_hi24[static_cast<size_t>(i)] = base * (1LL << 24);
            inp_lo[static_cast<size_t>(i)] = static_cast<int64_t>(((i * 137 + 19) % 41) - 20);
        }
        struct HuberCase {
            const std::vector<int64_t> *x;
            const std::vector<int64_t> *p;
            HuberNlmsStage st;
            std::array<int64_t, 6> exp_last6;
        };
        const std::vector<HuberCase> hcases = {
            {&inp_med, nullptr, {0u, 5u, 0u, false, 0, 4u, 1u}, {-48578, 38289, -2656, -43619, 44587, -13893}},
            {&inp_hi14,
             nullptr,
             {1u, 6u, 0u, true, 14, 6u, 2u},
             {-1909879, 1689660, -2948116, -1750945, 1994608, -2992612}},
            {&inp_hi14,
             nullptr,
             {2u, 6u, 1u, false, 15, 0u, 1u},
             {-1594513, 1453896, -3060597, -1385480, 1665093, -3023240}},
            {&inp_lo, nullptr, {1u, 5u, 0u, false, -8, 3u, 2u}, {136, -164, 33, 120, -178, 64}},
            {&inp_hi24,
             nullptr,
             {2u, 6u, 1u, true, 24, 5u, 1u},
             {-2240182272LL, 1923596800LL, -2986935808LL, -1984396800LL, 2208583168LL, -3099737600LL}},
            {&inp_med, &par_med, {6u, 5u, 0u, false, 2, 4u, 1u}, {-3825, 3082, -9088, -2408, 4121, -9038}},
            {&inp_med, &par_med, {7u, 5u, 1u, true, 1, 0u, 1u}, {-3443, 3076, -8833, -2231, 3531, -9406}},
            {&inp_med, nullptr, {3u, 4u, 0u, false, 1, 2u, 2u}, {-54466, 41184, 1543, -53383, 49967, -8562}},
            {&inp_med, nullptr, {4u, 4u, 1u, true, 1, 0u, 2u}, {-56036, 2885, 42591, -60520, 13554, 36727}},
            {&inp_med, nullptr, {5u, 4u, 1u, false, 1, 3u, 2u}, {-66576, 41115, 12222, -64782, 51492, 1091}},
        };
        for (const auto &hc : hcases) {
            std::vector<int64_t> out(80u);
            run_huber_nlms(false, hc.x->data(), out.data(), 80, hc.st, hc.p ? hc.p->data() : nullptr);
            for (size_t k = 0; k < 6u; ++k) {
                CHECK_EQ(out[74u + k], hc.exp_last6[k]);
            }
        }
    }
}

// =========================================================================
// App2-E8: Sidecar (.takxc) rejection unit tests with repaired CRCs
// =========================================================================
TEST_CASE("sidecar_rejection_with_repaired_crcs") {
    using namespace takx;

    // Encode two distinct hybrid streams so we can test swapped sidecars and mutations
    auto encode_pair = [](double freq_hz) -> std::pair<std::string, std::string> {
        std::string const wav = build_wav_s16_stereo(44100u, 4096u, freq_hz);
        std::istringstream win(wav);
        std::ostringstream tout, cout;
        TakxConfig cfg;
        cfg.preset = 1;
        cfg.threads = 1;
        cfg.lossy_quality = 2;
        cfg.write_correction = true;
        cfg.write_md5 = true;
        (void)TakxCodec::encode_stream(win, tout, cfg, wav.size(), &cout);
        return {tout.str(), cout.str()};
    };
    auto [takx1, corr1] = encode_pair(440.0);
    auto [takx2, corr2] = encode_pair(660.0);
    CHECK(corr1.size() > 127u);

    auto decode_expect = [](const std::string &tx, const std::string &cx, const std::string &needle) {
        std::istringstream ti(tx), ci(cx);
        TakxDecodeOptions opts;
        opts.verify_only = true;
        opts.verify_md5 = true;
        CHECK_THROWS_CONTAINS(TakxCodec::decode_stream(ti, nullptr, opts, &ci), needle);
    };

    // 1. Swapped sidecar from second encode -> lossy MD5 error
    decode_expect(takx1, corr2, "lossy MD5 mismatch");

    // 2. Wrong header magic with repaired CRC
    {
        std::string c = corr1;
        c[3] = 'Z';
        recompute_corr_hdr_crc(c);
        decode_expect(takx1, c, "invalid correction file magic");
    }
    // 3. Unsupported version 3 with repaired CRC
    {
        std::string c = corr1;
        c[4] = 3;
        recompute_corr_hdr_crc(c);
        decode_expect(takx1, c, "unsupported correction version");
    }
    // 4. Format, rate, and channel mismatch with repaired CRC
    {
        std::string c = corr1;
        c[5] = static_cast<char>(SampleFormat::Int24);
        c[6] = 24;
        recompute_corr_hdr_crc(c);
        decode_expect(takx1, c, "does not match .takx");
    }
    {
        std::string c = corr1;
        uint32_t const sr = 48000u;
        for (int i = 0; i < 4; ++i) c[8u + static_cast<size_t>(i)] = static_cast<char>((sr >> (i * 8)) & 0xFFu);
        recompute_corr_hdr_crc(c);
        decode_expect(takx1, c, "does not match .takx");
    }
    {
        std::string c = corr1;
        c[12] = 1;
        c[13] = 0;
        recompute_corr_hdr_crc(c);
        decode_expect(takx1, c, "does not match .takx");
    }

    // Locate first CorrFrame (0x11) and CorrFooter (0xFF) in corr1
    size_t cf_off = 0, ftr_off = 0;
    {
        size_t pos = 62u;
        while (pos < corr1.size()) {
            uint8_t const ct = static_cast<uint8_t>(corr1[pos]);
            if (ct == 0xFFu) {
                ftr_off = pos;
                break;
            }
            uint64_t plen = 0;
            for (int i = 0; i < 8; ++i) {
                plen |= static_cast<uint64_t>(static_cast<uint8_t>(corr1[pos + 1u + static_cast<size_t>(i)]))
                        << (i * 8);
            }
            if (ct == 0x11u && cf_off == 0u) cf_off = pos;
            pos += 9u + static_cast<size_t>(plen) + 4u;
        }
    }
    CHECK(cf_off > 0u);
    CHECK(ftr_off > cf_off);

    // 5. Misaligned start_sample and n_samples in CorrFrame (with repaired chunk CRC)
    for (int which : {0, 1}) {
        std::string c = corr1;
        uint64_t plen = 0;
        for (int i = 0; i < 8; ++i) {
            plen |= static_cast<uint64_t>(static_cast<uint8_t>(c[cf_off + 1u + static_cast<size_t>(i)])) << (i * 8);
        }
        if (which == 0) {
            c[cf_off + 9u] ^= 1; // start_sample += 1
        } else {
            c[cf_off + 17u] ^= 1; // n_samples ^= 1
        }
        uint32_t const ncrc =
            takx::detail::crc32_chunk(0x11u, plen, reinterpret_cast<const uint8_t *>(c.data() + cf_off + 9u));
        for (int i = 0; i < 4; ++i) {
            c[cf_off + 9u + static_cast<size_t>(plen) + static_cast<size_t>(i)] =
                static_cast<char>((ncrc >> (i * 8)) & 0xFFu);
        }
        decode_expect(takx1, c, "alignment mismatch");
    }

    // 6. Missing footer
    decode_expect(takx1, corr1.substr(0u, ftr_off), "missing CXKT footer");

    // 7. Wrong footer magic with repaired CRC
    {
        std::string c = corr1;
        c[ftr_off + 61u] = 'Z';
        recompute_corr_ftr_crc(c, ftr_off);
        decode_expect(takx1, c, "invalid correction footer magic");
    }

    // 8. Footer TotalSamples and TotalFrames count mismatch with repaired CRC
    {
        std::string c = corr1;
        c[ftr_off + 1u] ^= 1;
        recompute_corr_ftr_crc(c, ftr_off);
        decode_expect(takx1, c, "count mismatch");
    }
    {
        std::string c = corr1;
        c[ftr_off + 9u] ^= 1;
        recompute_corr_ftr_crc(c, ftr_off);
        decode_expect(takx1, c, "count mismatch");
    }

    // 9. Unknown chunk type (0x42) inside .takxc before CorrFrame (with valid CRC)
    {
        std::vector<uint8_t> unk;
        append_chunk(unk, 0x42u, {1u, 2u, 3u});
        std::string c = corr1.substr(0u, cf_off) + to_str(unk) + corr1.substr(cf_off);
        decode_expect(takx1, c, "unknown .takxc chunk type");
    }
}

// =========================================================================
// Guards for D15, S1, S5, S8, S12, and App2-A2 (single correction flip)
// =========================================================================
TEST_CASE("guards_for_d15_s1_s5_s8_s12_and_app2_a2") {
    using namespace takx;

    auto make_mono_const_frame = [](int64_t val) -> std::vector<uint8_t> {
        std::vector<uint8_t> body = {0u, 0u, 0u, 0u, 0u, 0u, 0u};
        push_u32(body, 9u);
        body.push_back(1u); // ResidualMode::Constant
        push_u64(body, static_cast<uint64_t>(val));
        return body;
    };

    auto build_mono16_pair = [&](int64_t main_val, int64_t corr_val, uint64_t n_samp,
                                 const std::array<uint8_t, 16> &lossy_md5, const std::array<uint8_t, 16> &orig_md5,
                                 uint8_t main_flags) -> std::pair<std::string, std::string> {
        // Main .takx
        std::vector<uint8_t> tx;
        std::vector<uint8_t> hdr =
            make_tkx2_header(main_flags, static_cast<uint8_t>(SampleFormat::Int16), 16u, 44100u, 1u, n_samp);
        hdr[26] = 2u; // lossy quality 2 (valid when Lossy flag is set)
        uint32_t const mhcrc = detail::crc32_ieee(hdr.data(), 30u);
        for (int i = 0; i < 4; ++i)
            hdr[30u + static_cast<size_t>(i)] = static_cast<uint8_t>((mhcrc >> (i * 8)) & 0xFFu);
        tx.insert(tx.end(), hdr.begin(), hdr.end());
        std::vector<uint8_t> fp;
        push_u64(fp, 0ULL);
        push_u32(fp, static_cast<uint32_t>(n_samp));
        auto fb = make_mono_const_frame(main_val);
        fp.insert(fp.end(), fb.begin(), fb.end());
        append_chunk(tx, 0x10u, fp);
        std::vector<uint8_t> ftr(49u, 0u);
        ftr[0] = 0xFFu;
        for (int i = 0; i < 8; ++i)
            ftr[1u + static_cast<size_t>(i)] = static_cast<uint8_t>((n_samp >> (i * 8)) & 0xFFu);
        ftr[9] = 1u; // total_frames = 1
        std::memcpy(ftr.data() + 25u, lossy_md5.data(), 16u);
        uint32_t const fcrc = detail::crc32_ieee(ftr.data(), 41u);
        for (int i = 0; i < 4; ++i) ftr[41u + static_cast<size_t>(i)] = static_cast<uint8_t>((fcrc >> (i * 8)) & 0xFFu);
        ftr[45] = '2';
        ftr[46] = 'X';
        ftr[47] = 'K';
        ftr[48] = 'T';
        tx.insert(tx.end(), ftr.begin(), ftr.end());

        // Sidecar .takxc
        std::vector<uint8_t> cx(62u, 0u);
        cx[0] = 'T';
        cx[1] = 'K';
        cx[2] = 'X';
        cx[3] = 'C';
        cx[4] = 2u;
        cx[5] = static_cast<uint8_t>(SampleFormat::Int16);
        cx[6] = 16u;
        cx[7] = 0u;
        uint32_t const sr = 44100u;
        for (int i = 0; i < 4; ++i) cx[8u + static_cast<size_t>(i)] = static_cast<uint8_t>((sr >> (i * 8)) & 0xFFu);
        cx[12] = 1u;
        cx[13] = 0u;
        for (int i = 0; i < 8; ++i)
            cx[14u + static_cast<size_t>(i)] = static_cast<uint8_t>((n_samp >> (i * 8)) & 0xFFu);
        std::memcpy(cx.data() + 22u, lossy_md5.data(), 16u);
        std::memcpy(cx.data() + 38u, orig_md5.data(), 16u);
        uint32_t const hcrc = detail::crc32_ieee(cx.data(), 58u);
        for (int i = 0; i < 4; ++i) cx[58u + static_cast<size_t>(i)] = static_cast<uint8_t>((hcrc >> (i * 8)) & 0xFFu);

        std::vector<uint8_t> cfp;
        push_u64(cfp, 0ULL);
        push_u32(cfp, static_cast<uint32_t>(n_samp));
        auto cfb = make_mono_const_frame(corr_val);
        cfp.insert(cfp.end(), cfb.begin(), cfb.end());
        append_chunk(cx, 0x11u, cfp);

        std::vector<uint8_t> cftr(65u, 0u);
        cftr[0] = 0xFFu;
        for (int i = 0; i < 8; ++i)
            cftr[1u + static_cast<size_t>(i)] = static_cast<uint8_t>((n_samp >> (i * 8)) & 0xFFu);
        cftr[9] = 1u;
        std::memcpy(cftr.data() + 25u, lossy_md5.data(), 16u);
        std::memcpy(cftr.data() + 41u, orig_md5.data(), 16u);
        uint32_t const cfcrc = detail::crc32_ieee(cftr.data(), 57u);
        for (int i = 0; i < 4; ++i)
            cftr[57u + static_cast<size_t>(i)] = static_cast<uint8_t>((cfcrc >> (i * 8)) & 0xFFu);
        cftr[61] = 'C';
        cftr[62] = 'X';
        cftr[63] = 'K';
        cftr[64] = 'T';
        cx.insert(cx.end(), cftr.begin(), cftr.end());
        return {to_str(tx), to_str(cx)};
    };

    auto md5_of_const_s16 = [](int16_t v, size_t n) -> std::array<uint8_t, 16> {
        std::vector<uint8_t> raw(n * 2u);
        for (size_t i = 0; i < n; ++i) {
            raw[i * 2u] = static_cast<uint8_t>(static_cast<uint16_t>(v) & 0xFFu);
            raw[i * 2u + 1u] = static_cast<uint8_t>((static_cast<uint16_t>(v) >> 8) & 0xFFu);
        }
        takx::Md5 m;
        m.update(raw.data(), raw.size());
        m.finalize();
        return m.digest();
    };

    // 1. App2-A2: Single correction sample flip inside valid-CRC CorrFrame must fail hybrid lossless MD5.
    {
        auto const l_md5 = md5_of_const_s16(1000, 16u);
        auto const o_md5 = md5_of_const_s16(1005, 16u);
        auto [tx_ok, cx_ok] = build_mono16_pair(1000, 5, 16u, l_md5, o_md5, 0x24u);
        {
            std::istringstream ti(tx_ok), ci(cx_ok);
            TakxDecodeOptions opts;
            opts.verify_only = true;
            opts.verify_md5 = true;
            auto r = TakxCodec::decode_stream(ti, nullptr, opts, &ci);
            CHECK(r.md5_verified);
            CHECK(r.used_correction);
        }
        auto [tx_bad, cx_bad] = build_mono16_pair(1000, 6, 16u, l_md5, o_md5, 0x24u);
        std::istringstream ti(tx_bad), ci(cx_bad);
        TakxDecodeOptions opts;
        opts.verify_only = true;
        opts.verify_md5 = true;
        CHECK_THROWS_CONTAINS(TakxCodec::decode_stream(ti, nullptr, opts, &ci),
                              "hybrid lossless MD5 verification FAILED");
    }

    // 2. D15: Swapped sidecar under --seek with HasMd5 flag CLEAR (0x20) but non-zero footer digest (2.1.1 stream).
    {
        auto const l_md5_a = md5_of_const_s16(1000, 16u);
        auto const l_md5_b = md5_of_const_s16(2000, 16u);
        auto const o_md5_b = md5_of_const_s16(2005, 16u);
        auto [tx_a, cx_a] = build_mono16_pair(1000, 5, 16u, l_md5_a, md5_of_const_s16(1005, 16u), 0x20u); // HasMd5=0!
        auto [tx_b, cx_b] = build_mono16_pair(2000, 5, 16u, l_md5_b, o_md5_b, 0x20u);
        (void)cx_a;
        (void)tx_b;
        std::istringstream ti(tx_a), ci(cx_b);
        std::ostringstream wo;
        TakxDecodeOptions opts;
        opts.has_range = true;
        opts.start_sample = 0u;
        opts.has_end_sample = true;
        opts.end_sample = 8u;
        CHECK_THROWS_CONTAINS(TakxCodec::decode_stream(ti, &wo, opts, &ci), "lossy MD5 mismatch");
    }

    // 3. S12: Out-of-range lossy sample (+40000) compensated by sidecar (-40000 -> 0) MUST still be rejected on --seek.
    {
        std::array<uint8_t, 16> zero_md5{};
        auto [tx_s12, cx_s12] = build_mono16_pair(40000, -40000, 16u, zero_md5, zero_md5, 0x20u);
        std::istringstream ti(tx_s12), ci(cx_s12);
        std::ostringstream wo;
        TakxDecodeOptions opts;
        opts.has_range = true;
        opts.start_sample = 0u;
        opts.has_end_sample = true;
        opts.end_sample = 8u;
        CHECK_THROWS_CONTAINS(TakxCodec::decode_stream(ti, &wo, opts, &ci), "decoded 16-bit sample out of range");
    }

    // 4. S8: Corrupt CorrFrame CRC with payload < 12 bytes under --seek MUST report CRC mismatch before frame size.
    {
        auto const l_md5 = md5_of_const_s16(1000, 16u);
        auto const o_md5 = md5_of_const_s16(1005, 16u);
        auto [tx, cx] = build_mono16_pair(1000, 5, 16u, l_md5, o_md5, 0x24u);
        // Replace CorrFrame (at byte 62) with a 4-byte payload (< 12) whose CRC is deliberately corrupted.
        std::string bad_cx = cx.substr(0u, 62u);
        std::vector<uint8_t> short_cf;
        append_chunk(short_cf, 0x11u, {0x01u, 0x02u, 0x03u, 0x04u});
        short_cf.back() ^= 0xFFu; // corrupt CRC
        bad_cx += to_str(short_cf);
        bad_cx += cx.substr(cx.size() - 65u); // valid CorrFooter

        std::istringstream ti(tx), ci(bad_cx);
        std::ostringstream wo;
        TakxDecodeOptions opts;
        opts.has_range = true;
        opts.start_sample = 0u;
        opts.has_end_sample = true;
        opts.end_sample = 8u;
        CHECK_THROWS_CONTAINS(TakxCodec::decode_stream(ti, &wo, opts, &ci), "CRC-32 mismatch");
    }

    // 5. S1: WaveMeta appearing AFTER the first AudioFrame MUST be ignored identically for threads=1 and threads=4.
    {
        std::string const wav = build_wav_s16_stereo(44100u, 2048u, 440.0);
        std::istringstream wi(wav);
        std::ostringstream to;
        TakxConfig cfg;
        cfg.preset = 0;
        cfg.threads = 1;
        cfg.wave_metadata_mode = 0; // no leading WaveMeta
        (void)TakxCodec::encode_stream(wi, to, cfg, wav.size());
        std::string s = to.str();
        // Set ExactFile + HasWaveMeta flags in header and insert a custom WaveMeta chunk AFTER the audio frame.
        s[5] = static_cast<char>(static_cast<uint8_t>(s[5]) | 0x09u);
        uint32_t const hcrc = detail::crc32_ieee(reinterpret_cast<const uint8_t *>(s.data()), 30u);
        for (int i = 0; i < 4; ++i) s[30u + static_cast<size_t>(i)] = static_cast<char>((hcrc >> (i * 8)) & 0xFFu);

        std::vector<uint8_t> fake_wm_pay;
        std::string const custom_head = "FAKE_POST_FRAME_WAVEMETA_HEADER_0123456789ABCDEF";
        push_u64(fake_wm_pay, custom_head.size());
        push_u64(fake_wm_pay, 0ULL);
        fake_wm_pay.insert(fake_wm_pay.end(), custom_head.begin(), custom_head.end());
        std::vector<uint8_t> wm_chunk;
        append_chunk(wm_chunk, 0x01u, fake_wm_pay);

        size_t const foff = s.size() - 49u;
        std::string const s_post_wm = s.substr(0u, foff) + to_str(wm_chunk) + s.substr(foff);

        std::string out_t1, out_t4;
        for (int th : {1, 4}) {
            std::istringstream ti(s_post_wm);
            std::ostringstream wo;
            TakxDecodeOptions opts;
            opts.threads = th;
            opts.restore_wave_meta = true;
            (void)TakxCodec::decode_stream(ti, &wo, opts);
            std::string const got = wo.str();
            CHECK(got.size() >= 44u);
            CHECK(got.substr(0u, 4u) == "RIFF");
            CHECK(got.find("FAKE_POST_FRAME") == std::string::npos);
            if (th == 1)
                out_t1 = got;
            else
                out_t4 = got;
        }
        CHECK_EQ(out_t1, out_t4);
    }

    // 6. S5: Corrupt CRC-valid SeekTable payload falls back cleanly to linear scan under --seek.
    {
        std::string const wav = build_wav_s16_stereo(44100u, 20000u, 330.0);
        std::istringstream wi(wav);
        std::ostringstream to;
        TakxConfig cfg;
        cfg.preset = 0;
        cfg.threads = 1;
        cfg.wave_metadata_mode = 0;
        cfg.write_seek_table = true;
        (void)TakxCodec::encode_stream(wi, to, cfg, wav.size());
        std::string const valid = to.str();

        std::istringstream ii(valid);
        TakxStreamInfo const info = TakxCodec::inspect_stream(ii);
        CHECK(info.has_seek_table);
        CHECK(info.seek_table_offset >= 34ULL);

        // Reference slice via valid stream
        std::string exp_slice;
        {
            std::istringstream ti(valid);
            std::ostringstream wo;
            TakxDecodeOptions opts;
            opts.has_range = true;
            opts.start_sample = 4000u;
            opts.has_end_sample = true;
            opts.end_sample = 12000u;
            (void)TakxCodec::decode_stream(ti, &wo, opts);
            exp_slice = wo.str();
        }

        // Corrupt SeekTable count field to 9999 (mismatching payload length) AND repair SeekTable CRC.
        std::string bad_st = valid;
        size_t const st_off = static_cast<size_t>(info.seek_table_offset);
        uint64_t plen = 0;
        for (int i = 0; i < 8; ++i) {
            plen |= static_cast<uint64_t>(static_cast<uint8_t>(bad_st[st_off + 1u + static_cast<size_t>(i)]))
                    << (i * 8);
        }
        uint32_t const bad_cnt = 9999u;
        for (int i = 0; i < 4; ++i) {
            bad_st[st_off + 9u + static_cast<size_t>(i)] = static_cast<char>((bad_cnt >> (i * 8)) & 0xFFu);
        }
        uint32_t const ncrc =
            detail::crc32_chunk(0x02u, plen, reinterpret_cast<const uint8_t *>(bad_st.data() + st_off + 9u));
        for (int i = 0; i < 4; ++i) {
            bad_st[st_off + 9u + static_cast<size_t>(plen) + static_cast<size_t>(i)] =
                static_cast<char>((ncrc >> (i * 8)) & 0xFFu);
        }

        std::istringstream ti(bad_st);
        std::ostringstream wo;
        TakxDecodeOptions opts;
        opts.has_range = true;
        opts.start_sample = 4000u;
        opts.has_end_sample = true;
        opts.end_sample = 12000u;
        auto r = TakxCodec::decode_stream(ti, &wo, opts);
        CHECK_EQ(r.decoded_samples, uint64_t{8000});
        CHECK_EQ(wo.str(), exp_slice);
    }
}

// =========================================================================
// Spec/Code Parity Guards: S2, S3, S4, S7, S11
// =========================================================================
TEST_CASE("spec_parity_s2_s3_s4_s7_s11") {
    using namespace takx;

    auto make_mono_const_frame = [](int64_t val) -> std::vector<uint8_t> {
        std::vector<uint8_t> body = {0u, 0u, 0u, 0u, 0u, 0u, 0u};
        push_u32(body, 9u);
        body.push_back(1u); // ResidualMode::Constant
        push_u64(body, static_cast<uint64_t>(val));
        return body;
    };

    auto md5_of_const_s16 = [](int16_t v, size_t n) -> std::array<uint8_t, 16> {
        std::vector<uint8_t> raw(n * 2u);
        for (size_t i = 0; i < n; ++i) {
            raw[i * 2u] = static_cast<uint8_t>(static_cast<uint16_t>(v) & 0xFFu);
            raw[i * 2u + 1u] = static_cast<uint8_t>((static_cast<uint16_t>(v) >> 8) & 0xFFu);
        }
        takx::Md5 m;
        m.update(raw.data(), raw.size());
        m.finalize();
        return m.digest();
    };

    auto build_wm_chunk = [](const std::string &h, const std::string &t) -> std::vector<uint8_t> {
        std::vector<uint8_t> pay;
        push_u64(pay, h.size());
        push_u64(pay, t.size());
        pay.insert(pay.end(), h.begin(), h.end());
        pay.insert(pay.end(), t.begin(), t.end());
        std::vector<uint8_t> ch;
        append_chunk(ch, 0x01u, pay);
        return ch;
    };

    auto build_custom_pair =
        [&](const std::vector<uint8_t> &main_wm, uint8_t main_flags, const std::vector<uint8_t> &corr_wm,
            uint8_t corr_flags,
            const std::vector<uint8_t> &corr_trailing_chunk) -> std::pair<std::string, std::string> {
        constexpr uint64_t kN = 16ULL;
        auto const l_md5 = md5_of_const_s16(100, kN);
        auto const o_md5 = md5_of_const_s16(105, kN);

        std::vector<uint8_t> tx =
            make_tkx2_header(main_flags, static_cast<uint8_t>(SampleFormat::Int16), 16u, 44100u, 1u, kN);
        tx[26] = 2u;
        uint32_t const mhcrc = detail::crc32_ieee(tx.data(), 30u);
        for (int i = 0; i < 4; ++i) tx[30u + static_cast<size_t>(i)] = static_cast<uint8_t>((mhcrc >> (i * 8)) & 0xFFu);
        tx.insert(tx.end(), main_wm.begin(), main_wm.end());

        std::vector<uint8_t> fp;
        push_u64(fp, 0ULL);
        push_u32(fp, static_cast<uint32_t>(kN));
        auto fb = make_mono_const_frame(100);
        fp.insert(fp.end(), fb.begin(), fb.end());
        append_chunk(tx, 0x10u, fp);

        std::vector<uint8_t> ftr(49u, 0u);
        ftr[0] = 0xFFu;
        for (int i = 0; i < 8; ++i) ftr[1u + static_cast<size_t>(i)] = static_cast<uint8_t>((kN >> (i * 8)) & 0xFFu);
        ftr[9] = 1u;
        std::memcpy(ftr.data() + 25u, l_md5.data(), 16u);
        uint32_t const fcrc = detail::crc32_ieee(ftr.data(), 41u);
        for (int i = 0; i < 4; ++i) ftr[41u + static_cast<size_t>(i)] = static_cast<uint8_t>((fcrc >> (i * 8)) & 0xFFu);
        std::memcpy(ftr.data() + 45u, "2XKT", 4u);
        tx.insert(tx.end(), ftr.begin(), ftr.end());

        std::vector<uint8_t> cx(62u, 0u);
        std::memcpy(cx.data(), "TKXC", 4u);
        cx[4] = 2u;
        cx[5] = static_cast<uint8_t>(SampleFormat::Int16);
        cx[6] = 16u;
        cx[7] = corr_flags;
        uint32_t const sr = 44100u;
        for (int i = 0; i < 4; ++i) cx[8u + static_cast<size_t>(i)] = static_cast<uint8_t>((sr >> (i * 8)) & 0xFFu);
        cx[12] = 1u;
        for (int i = 0; i < 8; ++i) cx[14u + static_cast<size_t>(i)] = static_cast<uint8_t>((kN >> (i * 8)) & 0xFFu);
        std::memcpy(cx.data() + 22u, l_md5.data(), 16u);
        std::memcpy(cx.data() + 38u, o_md5.data(), 16u);
        uint32_t const ch_crc = detail::crc32_ieee(cx.data(), 58u);
        for (int i = 0; i < 4; ++i)
            cx[58u + static_cast<size_t>(i)] = static_cast<uint8_t>((ch_crc >> (i * 8)) & 0xFFu);
        cx.insert(cx.end(), corr_wm.begin(), corr_wm.end());

        std::vector<uint8_t> cfp;
        push_u64(cfp, 0ULL);
        push_u32(cfp, static_cast<uint32_t>(kN));
        auto cfb = make_mono_const_frame(5);
        cfp.insert(cfp.end(), cfb.begin(), cfb.end());
        append_chunk(cx, 0x11u, cfp);
        cx.insert(cx.end(), corr_trailing_chunk.begin(), corr_trailing_chunk.end());

        std::vector<uint8_t> cftr(65u, 0u);
        cftr[0] = 0xFFu;
        for (int i = 0; i < 8; ++i) cftr[1u + static_cast<size_t>(i)] = static_cast<uint8_t>((kN >> (i * 8)) & 0xFFu);
        cftr[9] = 1u;
        std::memcpy(cftr.data() + 25u, l_md5.data(), 16u);
        std::memcpy(cftr.data() + 41u, o_md5.data(), 16u);
        uint32_t const cfcrc = detail::crc32_ieee(cftr.data(), 57u);
        for (int i = 0; i < 4; ++i)
            cftr[57u + static_cast<size_t>(i)] = static_cast<uint8_t>((cfcrc >> (i * 8)) & 0xFFu);
        std::memcpy(cftr.data() + 61u, "CXKT", 4u);
        cx.insert(cx.end(), cftr.begin(), cftr.end());
        return {to_str(tx), to_str(cx)};
    };

    // 1. S2: .takxc without WaveMeta falls back to main .takx WaveMeta when main ExactFile is set.
    {
        auto main_wm = build_wm_chunk("MAIN_CUSTOM_HEAD", "MAIN_TAIL");
        auto [tx, cx] = build_custom_pair(main_wm, 0x2Du, {}, 0x00u, {});
        std::istringstream ti(tx), ci(cx);
        std::ostringstream wo;
        TakxDecodeOptions opts;
        opts.restore_wave_meta = true;
        (void)TakxCodec::decode_stream(ti, &wo, opts, &ci);
        std::string const got = wo.str();
        CHECK(got.starts_with("MAIN_CUSTOM_HEAD"));
        CHECK(got.ends_with("MAIN_TAIL"));
        CHECK_EQ(got.size(), size_t{16} + 32u + 9u);
    }

    // 2. S3: .takxc with valid WaveMeta having head_len == 0 emits empty header + PCM + tail (no synthesized RIFF).
    {
        auto main_wm = build_wm_chunk("MAIN_IGNORED", "");
        auto corr_wm = build_wm_chunk("", "CORR_ONLY_TAIL");
        auto [tx, cx] = build_custom_pair(main_wm, 0x2Du, corr_wm, 0x09u, {});
        std::istringstream ti(tx), ci(cx);
        std::ostringstream wo;
        TakxDecodeOptions opts;
        opts.restore_wave_meta = true;
        (void)TakxCodec::decode_stream(ti, &wo, opts, &ci);
        std::string const got = wo.str();
        CHECK(got.substr(0u, 4u) != "RIFF");
        CHECK(got.ends_with("CORR_ONLY_TAIL"));
        CHECK_EQ(got.size(), size_t{32} + 14u);
    }

    // 3. S7: Malformed trailing WaveMeta (valid CRC, bad head_len) inside .takxc MUST be rejected.
    {
        std::vector<uint8_t> bad_wm_pay;
        push_u64(bad_wm_pay, 9999ULL); // exceeds remaining
        push_u64(bad_wm_pay, 0ULL);
        std::vector<uint8_t> bad_wm_chunk;
        append_chunk(bad_wm_chunk, 0x01u, bad_wm_pay);
        auto [tx, cx] = build_custom_pair({}, 0x24u, {}, 0x00u, bad_wm_chunk);
        std::istringstream ti(tx), ci(cx);
        TakxDecodeOptions opts;
        opts.verify_only = true;
        CHECK_THROWS_CONTAINS(TakxCodec::decode_stream(ti, nullptr, opts, &ci), "malformed .takxc WaveMeta");
    }

    // 4. S4: 2-frame stream with advisory Header.TotalSamples > 4 GiB (so frame 0 drains before footer and writes
    //    an 80-byte RF64 header). Patching back to 32 samples at EOF MUST keep the 80-byte RF64 header intact
    //    instead of overwriting bytes [0..43] with a 44-byte RIFF header.
    {
        std::vector<uint8_t> tx =
            make_tkx2_header(0x00u, static_cast<uint8_t>(SampleFormat::Int16), 16u, 44100u, 1u, 3000000000ULL);
        for (uint64_t fstart : {0ULL, 16ULL}) {
            std::vector<uint8_t> fp;
            push_u64(fp, fstart);
            push_u32(fp, 16u);
            auto fb = make_mono_const_frame(1234);
            fp.insert(fp.end(), fb.begin(), fb.end());
            append_chunk(tx, 0x10u, fp);
        }
        append_footer(tx, 32ULL, 2ULL);

        std::istringstream ti(to_str(tx));
        std::ostringstream wo;
        TakxDecodeOptions opts;
        opts.threads = 1;
        opts.restore_wave_meta = false;
        (void)TakxCodec::decode_stream(ti, &wo, opts);
        std::string const got = wo.str();
        CHECK(got.starts_with("RF64"));
        CHECK_EQ(got.size(), size_t{80} + 64u);
        // Verify first decoded PCM sample at byte 80 is intact (1234 LE = 0xD2, 0x04).
        CHECK_EQ(static_cast<uint8_t>(got[80]), uint8_t{0xD2u});
        CHECK_EQ(static_cast<uint8_t>(got[81]), uint8_t{0x04u});
    }

    // 5. S11: Cumulative TagMeta accumulation across repeated chunks enforces 64 MiB cap.
    {
        std::map<std::string, std::string> accum;
        std::vector<uint8_t> chunk1 = detail::serialize_tags_payload_internal({{"a", std::string(15u << 20, 'x')},
                                                                               {"b", std::string(15u << 20, 'x')},
                                                                               {"c", std::string(15u << 20, 'x')}});
        detail::parse_tags_payload_internal(chunk1, accum);
        CHECK_EQ(accum.size(), size_t{3});
        std::vector<uint8_t> chunk2 = detail::serialize_tags_payload_internal(
            {{"d", std::string(15u << 20, 'y')}, {"e", std::string(10u << 20, 'y')}});
        CHECK_THROWS_CONTAINS(detail::parse_tags_payload_internal(chunk2, accum), "exceeds 64 MiB");
    }
}
