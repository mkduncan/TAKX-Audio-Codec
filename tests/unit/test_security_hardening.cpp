// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "audio_transcoder_internal.hpp"
#include "tak_decoder/seek_index.hpp"
#include "tak_encoder/encoder.hpp"
#include "takx/byte_reader.hpp"
#include "takx/takx_codec.hpp"
#include "takx_predictor_internal.hpp"
#include "test_harness.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace {

    void put_le16(std::vector<uint8_t> &b, uint16_t v) {
        b.push_back(static_cast<uint8_t>(v & 0xFFu));
        b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    }

    void put_le32(std::vector<uint8_t> &b, uint32_t v) {
        b.push_back(static_cast<uint8_t>(v & 0xFFu));
        b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        b.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
        b.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    }

    void put_le64(std::vector<uint8_t> &b, uint64_t v) {
        for (int i = 0; i < 8; ++i) b.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
    }

    void put_be16(std::vector<uint8_t> &b, uint16_t v) {
        b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        b.push_back(static_cast<uint8_t>(v & 0xFFu));
    }

    void put_be32(std::vector<uint8_t> &b, uint32_t v) {
        b.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
        b.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
        b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        b.push_back(static_cast<uint8_t>(v & 0xFFu));
    }

    void put_be64(std::vector<uint8_t> &b, uint64_t v) {
        for (int i = 7; i >= 0; --i) b.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
    }

    void put_str(std::vector<uint8_t> &b, const char *s, size_t n) {
        b.insert(b.end(), reinterpret_cast<const uint8_t *>(s), reinterpret_cast<const uint8_t *>(s) + n);
    }

    void append_takx_chunk(std::vector<uint8_t> &out, uint8_t type, const std::vector<uint8_t> &payload) {
        out.push_back(type);
        put_le64(out, static_cast<uint64_t>(payload.size()));
        out.insert(out.end(), payload.begin(), payload.end());
        uint32_t const crc = takx::detail::crc32_chunk(type, static_cast<uint64_t>(payload.size()), payload.data());
        put_le32(out, crc);
    }

    std::vector<uint8_t> build_takx_header(uint8_t flags, uint8_t fmt = 1u, uint8_t bps = 16u, uint32_t sr = 44100u,
                                           uint16_t ch = 2u) {
        std::vector<uint8_t> h;
        put_str(h, "TKX2", 4);
        h.push_back(2u); // version
        h.push_back(flags);
        h.push_back(fmt);
        h.push_back(bps);
        put_le32(h, sr);
        put_le16(h, ch);
        put_le32(h, 0u); // channel_mask
        put_le64(h, 0ULL);
        h.push_back(2u); // preset
        h.push_back(0u); // lossy_quality
        h.push_back(0u);
        h.push_back(0u);
        uint32_t const crc = takx::detail::crc32_ieee(h.data(), h.size());
        put_le32(h, crc);
        return h;
    }

    std::vector<uint8_t> build_takx_footer(uint64_t total_samples = 0ULL, uint64_t total_frames = 0ULL,
                                           uint64_t seek_off = 0ULL) {
        std::vector<uint8_t> f;
        f.push_back(0xFFu);
        put_le64(f, total_samples);
        put_le64(f, total_frames);
        put_le64(f, seek_off);
        for (int i = 0; i < 16; ++i) f.push_back(0u); // md5
        put_str(f, "XEND", 4);
        uint32_t const crc = takx::detail::crc32_ieee(f.data(), f.size());
        put_le32(f, crc);
        return f;
    }

    std::vector<uint8_t> build_takxc_header(uint8_t flags = 0x05u, uint8_t fmt = 1u, uint8_t bps = 16u,
                                            uint32_t sr = 44100u, uint16_t ch = 2u) {
        std::vector<uint8_t> h;
        put_str(h, "TKXC", 4);
        h.push_back(2u); // version
        h.push_back(fmt);
        h.push_back(bps);
        h.push_back(flags);
        put_le32(h, sr);
        put_le16(h, ch);
        put_le64(h, 0ULL);
        for (int i = 0; i < 32; ++i) h.push_back(0u); // lossy_md5 + orig_md5
        put_le32(h, 0u);                              // reserved
        uint32_t const crc = takx::detail::crc32_ieee(h.data(), h.size());
        put_le32(h, crc);
        return h;
    }

    std::vector<uint8_t> build_takxc_footer(uint64_t total_samples = 0ULL, uint64_t total_frames = 0ULL,
                                            uint64_t seek_off = 0ULL) {
        std::vector<uint8_t> f;
        f.push_back(0xFFu);
        put_le64(f, total_samples);
        put_le64(f, total_frames);
        put_le64(f, seek_off);
        for (int i = 0; i < 32; ++i) f.push_back(0u); // lossy_md5 + orig_md5
        put_str(f, "CEND", 4);
        uint32_t const crc = takx::detail::crc32_ieee(f.data(), f.size());
        put_le32(f, crc);
        return f;
    }

    std::string to_str(const std::vector<uint8_t> &v) {
        return std::string(reinterpret_cast<const char *>(v.data()), v.size());
    }

} // namespace

TEST_CASE("byte_reader_and_int128_arithmetic") {
    using namespace takx;

    // Overflow-free safety limit checks including INT64_MIN / INT64_MAX.
    CHECK(exceeds_safety_limit(std::numeric_limits<int64_t>::min()));
    CHECK(exceeds_safety_limit(std::numeric_limits<int64_t>::max()));
    CHECK(!exceeds_safety_limit(1LL << 42));
    CHECK(!exceeds_safety_limit(-(1LL << 42)));
    CHECK(exceeds_safety_limit((1LL << 42) + 1LL));
    CHECK(exceeds_safety_limit(-(1LL << 42) - 1LL));

    // ByteReader subtraction checks against huge lengths.
    std::array<uint8_t, 8> buf{1, 2, 3, 4, 5, 6, 7, 8};
    ByteReader r(buf);
    CHECK_EQ(r.read_u32_le("err"), 0x04030201u);
    CHECK_THROWS_CONTAINS(r.skip(std::numeric_limits<size_t>::max(), "overflow skip"), "overflow skip");
    CHECK_THROWS_CONTAINS(r.skip_u64(std::numeric_limits<uint64_t>::max(), "overflow u64"), "overflow u64");
    CHECK_THROWS_CONTAINS((void)r.read_span(0xFFFFFFFFu, "wrap span"), "wrap span");
    CHECK_EQ(r.remaining(), size_t{4});

    // Int128 portable multiplication cross-check against native __int128 (when available) and known values.
    const std::array<int64_t, 9> vals = {0LL,
                                         1LL,
                                         -1LL,
                                         16777215LL,
                                         -16777215LL,
                                         (1LL << 42),
                                         -(1LL << 42),
                                         std::numeric_limits<int64_t>::max(),
                                         std::numeric_limits<int64_t>::min()};
    for (int64_t a : vals) {
        for (int64_t b : vals) {
            Int128 const p_port = Int128::mul_portable(a, b);
            Int128 const p_nat = Int128::mul(a, b);
            CHECK(p_port == p_nat);
        }
    }
    // (1LL << 42) * 16777215 >> 15 == 16777215 * (1LL << 27)
    Int128 const big = Int128::mul(16777215LL, 1LL << 42).shr(15);
    CHECK(big.fits_i64());
    CHECK_EQ(big.to_i64(), 16777215LL * (1LL << 27));
    Int128 const neg_big = Int128::mul(-16777215LL, 1LL << 42).shr(15);
    CHECK(neg_big.fits_i64());
    CHECK_EQ(neg_big.to_i64(), -16777215LL * (1LL << 27));
}

TEST_CASE("wavemeta_64bit_wrap_rejected_main_and_sidecar") {
    using namespace takx;

    // 1. Main .takx with HasWaveMeta | ExactFile (0x09) and 16-byte WaveMeta where 16 + hlen + tlen wraps to 16.
    std::vector<uint8_t> stream = build_takx_header(0x09u);
    std::vector<uint8_t> wm_payload;
    put_le64(wm_payload, 4096ULL);
    put_le64(wm_payload, 0ULL - 4096ULL); // wraps 16 + 4096 + (2^64 - 4096) == 16
    append_takx_chunk(stream, 0x01u, wm_payload);
    auto footer = build_takx_footer();
    stream.insert(stream.end(), footer.begin(), footer.end());

    std::istringstream iss(to_str(stream));
    std::ostringstream wav_out;
    TakxDecodeOptions opts;
    opts.verify_only = false;
    opts.restore_wave_meta = true;
    CHECK_THROWS_CONTAINS(TakxCodec::decode_stream(iss, &wav_out, opts), "malformed WaveMeta");
    CHECK_EQ(wav_out.str().size(), size_t{0});

    // 2. Sidecar .takxc with the same wrapped WaveMeta.
    std::vector<uint8_t> main_ok = build_takx_header(0x09u); // HasMd5 | Lossy
    main_ok.insert(main_ok.end(), footer.begin(), footer.end());

    std::vector<uint8_t> sidecar = build_takxc_header(0x04u); // ExactFile
    append_takx_chunk(sidecar, 0x01u, wm_payload);
    auto cfooter = build_takxc_footer();
    sidecar.insert(sidecar.end(), cfooter.begin(), cfooter.end());

    std::istringstream main_in(to_str(main_ok));
    std::istringstream corr_in(to_str(sidecar));
    std::ostringstream wav_out2;
    CHECK_THROWS_CONTAINS(TakxCodec::decode_stream(main_in, &wav_out2, opts, &corr_in), "malformed .takxc WaveMeta");
    CHECK_EQ(wav_out2.str().size(), size_t{0});
}

TEST_CASE("sidecar_seek_skip_oversized_length_no_hang") {
    using namespace takx;

    // Encode a valid tiny hybrid pair so the main stream has a real audio frame to seek into.
    std::vector<uint8_t> wav;
    put_str(wav, "RIFF", 4);
    put_le32(wav, 36u + 64u * 4u);
    put_str(wav, "WAVEfmt ", 8);
    put_le32(wav, 16u);
    put_le16(wav, 1u);
    put_le16(wav, 2u);
    put_le32(wav, 44100u);
    put_le32(wav, 44100u * 4u);
    put_le16(wav, 4u);
    put_le16(wav, 16u);
    put_str(wav, "data", 4);
    put_le32(wav, 64u * 4u);
    for (int i = 0; i < 64 * 2; ++i) put_le16(wav, static_cast<uint16_t>(i * 100));

    std::istringstream wav_in(to_str(wav));
    std::ostringstream main_out;
    std::ostringstream corr_out;
    TakxConfig cfg;
    cfg.preset = 0;
    cfg.threads = 1;
    cfg.lossy_quality = 3;
    cfg.write_correction = true;
    cfg.write_seek_table = false;
    (void)TakxCodec::encode_stream(wav_in, main_out, cfg, wav.size(), &corr_out);

    // Craft a sidecar matching the main header/footer, with a WaveMeta chunk declaring length 0xFFFFFFFFFFFFFFF3
    // right after the 62-byte header (previously caused seekg(-9, cur) infinite loop).
    std::string corr_str = corr_out.str();
    CHECK(corr_str.size() > 62u + 65u);
    std::string crafted_corr = corr_str.substr(0u, 62u);
    crafted_corr.push_back(static_cast<char>(0x01u)); // WaveMeta chunk type
    uint64_t const evil_len = 0xFFFFFFFFFFFFFFF3ULL;
    for (int i = 0; i < 8; ++i) {
        crafted_corr.push_back(static_cast<char>((evil_len >> (8 * i)) & 0xFFu));
    }
    crafted_corr.append(corr_str.substr(corr_str.size() - 65u)); // valid footer with matching lossy_md5

    std::istringstream main_in(main_out.str());
    std::istringstream evil_corr_in(crafted_corr);
    std::ostringstream dec_out;
    TakxDecodeOptions opts;
    opts.has_range = true;
    opts.start_sample = 0u;
    opts.has_end_sample = true;
    opts.end_sample = 16u;
    CHECK_THROWS_CONTAINS(TakxCodec::decode_stream(main_in, &dec_out, opts, &evil_corr_in), "oversized .takxc chunk");
}

TEST_CASE("length_wrap_32bit_rejected") {
    using namespace takx;

    // 1. decode_int_frame with res_len = 0xFFFFFFFF (wraps on 32-bit if added to off).
    std::vector<uint8_t> int_frame = {
        0x00u,                     // hdr0
        0x00u,                     // decorr_type = 0
        0x00u,                     // post_fir_flag = 0
        0x00u,                     // ch0 hdr (single subframe, not all-zero)
        0x00u,                     // legacy nlms_hdr (mode 0, shift 0)
        0x00u,                     // sf_flags (0)
        0x00u,                     // P = 0
        0xFFu, 0xFFu, 0xFFu, 0xFFu // res_len = 0xFFFFFFFF
    };
    std::vector<std::vector<int64_t>> planar;
    CHECK_THROWS_CONTAINS(detail::decode_int_frame(int_frame, 1, 16, planar), "truncated channel residual payload");

    // 2. decode_float32_frame with int_len = 0xFFFFFFFF.
    std::vector<uint8_t> f32_wrap = {0x02u, 0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu};
    std::vector<std::vector<uint32_t>> f32_out;
    CHECK_THROWS_CONTAINS(detail::decode_float32_frame(f32_wrap, 1, 16, f32_out), "truncated float32 integer layer");

    // 3. decode_float64_frame with int_len = 0xFFFFFFFF.
    std::vector<uint8_t> f64_wrap = {0x01u, 0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu};
    std::vector<std::vector<uint64_t>> f64_out;
    CHECK_THROWS_CONTAINS(detail::decode_float64_frame(f64_wrap, 1, 16, f64_out), "truncated float64 integer layer");

    // 4. TKST seek index 32-bit wrap: 12 + 0x40000001 * 12 == 24 (mod 2^32) for body_len == 24.
    std::vector<uint8_t> tkst;
    put_str(tkst, "TKST", 4);
    tkst.push_back(1u);                              // version
    tkst.push_back(0u);                              // flags
    put_le16(tkst, 1u);                              // interval
    put_le32(tkst, 0x40000001u);                     // cnt wrapping 12 + cnt * 12 == 24 on 32-bit
    for (int i = 0; i < 12; ++i) tkst.push_back(0u); // 12 bytes -> body_len = 24
    uint32_t const crc = takdecomp::compute_crc24(tkst.data(), tkst.size());
    tkst.push_back(static_cast<uint8_t>((crc >> 16) & 0xFFu));
    tkst.push_back(static_cast<uint8_t>((crc >> 8) & 0xFFu));
    tkst.push_back(static_cast<uint8_t>(crc & 0xFFu));
    takdecomp::SeekIndex idx;
    CHECK(!idx.parse_tkst(tkst.data(), tkst.size()));
}

TEST_CASE("int64_min_residual_rejected_int_and_float32") {
    using namespace takx;

    // 1-channel integer frame with Mode 1 (Constant) residual = INT64_MIN (0x8000000000000000).
    std::vector<uint8_t> int_frame = {
        0x00u,                                                 // hdr0
        0x00u,                                                 // decorr_type = 0
        0x00u,                                                 // post_fir_flag = 0
        0x00u,                                                 // ch0 hdr
        0x00u,                                                 // nlms_hdr = 0
        0x00u,                                                 // sf_flags = 0
        0x00u,                                                 // P = 0
        9u,    0u,    0u,    0u,                               // res_len = 9
        0x01u,                                                 // ResidualMode::Constant
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x80u // INT64_MIN
    };
    std::vector<std::vector<int64_t>> planar;
    CHECK_THROWS_CONTAINS(detail::decode_int_frame(int_frame, 1, 8, planar), "decoded residual overflow");

    // Same payload wrapped inside a Float32 frame (mode 0x02).
    std::vector<uint8_t> f32_frame;
    f32_frame.push_back(0x02u);
    f32_frame.push_back(0x00u); // exp_shift = 0
    put_le32(f32_frame, static_cast<uint32_t>(int_frame.size()));
    f32_frame.insert(f32_frame.end(), int_frame.begin(), int_frame.end());
    f32_frame.push_back(24u); // mant_tz = 24
    std::vector<std::vector<uint32_t>> f32_out;
    CHECK_THROWS_CONTAINS(detail::decode_float32_frame(f32_frame, 1, 8, f32_out), "decoded residual overflow");
}

TEST_CASE("levinson_and_dense_lpc_signed_overflow_safe") {
    using namespace takx::detail;

    // 1. 64 codes of +2047 in grid 2 previously triggered signed 64-bit overflow UB in expand_parcor_levinson.
    std::vector<int32_t> q64(64u, 2047);
    ExpandedLpc lpc;
    CHECK_THROWS_CONTAINS(expand_parcor_levinson(q64, 2u, false, lpc, 15), "Levinson expansion overflow");
    CHECK(!try_expand_parcor_levinson(q64, 2u, false, lpc, 15));

    // 2. Scalar dense LPC with max taps (+16777215) and history at +(1LL << 42) (unclamped -> clean throw, no UB).
    DecodedSubframeParams p{};
    p.lpc.order = 8;
    p.lpc.qbits = 15;
    p.lpc.fits_i16 = false;
    for (int j = 0; j < 8; ++j) p.lpc.c_rev32[static_cast<size_t>(j)] = 16777215;
    p.dshift = 0;

    std::vector<int64_t> buf(16u, 0LL);
    for (int i = 0; i < 8; ++i) buf[static_cast<size_t>(i)] = (1LL << 42);
    RangeClamp no_clamp{};
    CHECK_THROWS_CONTAINS(invert_subframe_predictor(buf.data(), 8, 8, p, no_clamp), "dense LPC IIR overflow");

    // 3. Same extreme history & taps with RangeClamp active: must clamp cleanly with zero UB.
    std::vector<int64_t> buf_clamped(16u, 0LL);
    for (int i = 0; i < 8; ++i) buf_clamped[static_cast<size_t>(i)] = (1LL << 42);
    RangeClamp clamp{};
    clamp.active = true;
    clamp.lo = -32768LL;
    clamp.hi = 32767LL;
    invert_subframe_predictor(buf_clamped.data(), 8, 8, p, clamp);
    CHECK_EQ(buf_clamped[8], 32767LL);

    // 4. Small-order (P == 4) extreme history & taps: zero UB.
    DecodedSubframeParams p4{};
    p4.lpc.order = 4;
    p4.lpc.qbits = 15;
    for (int j = 0; j < 4; ++j) p4.lpc.c_rev32[static_cast<size_t>(j)] = -16777215;
    std::vector<int64_t> buf4(8u, 0LL);
    for (int i = 0; i < 4; ++i) buf4[static_cast<size_t>(i)] = (1LL << 42);
    CHECK_THROWS_CONTAINS(invert_subframe_predictor(buf4.data(), 4, 4, p4, no_clamp), "dense LPC IIR overflow");
}

TEST_CASE("io_containers_memory_safety_and_hangs") {
    using namespace takio::detail;

    // 1. 64-channel IMA-ADPCM WAV (previously overflowed int16_t sub_s[8][32] on stack).
    {
        std::vector<uint8_t> wav;
        put_str(wav, "RIFF", 4);
        put_le32(wav, 36u + 512u);
        put_str(wav, "WAVEfmt ", 8);
        put_le32(wav, 16u);
        put_le16(wav, 0x0011u); // IMA-ADPCM
        put_le16(wav, 64u);     // 64 channels > 32
        put_le32(wav, 44100u);
        put_le32(wav, 44100u * 512u);
        put_le16(wav, 512u);
        put_le16(wav, 4u);
        put_str(wav, "data", 4);
        put_le32(wav, 512u);
        wav.resize(wav.size() + 512u, 0u);
        CHECK_THROWS_CONTAINS((void)read_wav_bytes_any(wav.data(), wav.size()), "channel count");
    }

    // 2. RF64 with ds64 data size exceeding buffer size (previously heap over-read).
    {
        std::vector<uint8_t> rf64;
        put_str(rf64, "RF64", 4);
        put_le32(rf64, 0xFFFFFFFFu);
        put_str(rf64, "WAVEds64", 8);
        put_le32(rf64, 28u);
        put_le64(rf64, 0x100000000ULL); // riffSize
        put_le64(rf64, 0x100000000ULL); // dataSize >> file size
        put_le64(rf64, 0x040000000ULL); // sampleCount
        put_le32(rf64, 0u);
        put_str(rf64, "fmt ", 4);
        put_le32(rf64, 16u);
        put_le16(rf64, 1u);
        put_le16(rf64, 2u);
        put_le32(rf64, 44100u);
        put_le32(rf64, 44100u * 4u);
        put_le16(rf64, 4u);
        put_le16(rf64, 16u);
        put_str(rf64, "data", 4);
        put_le32(rf64, 0xFFFFFFFFu);
        rf64.resize(rf64.size() + 16u, 0u);
        CHECK_THROWS_CONTAINS((void)read_wav_bytes_any(rf64.data(), rf64.size()), "ds64 data size exceeds");
    }

    // 3. WAV with bad block_align, invalid float bps, and 0-channel G.711 mu-law.
    {
        std::vector<uint8_t> bad_ba;
        put_str(bad_ba, "RIFF", 4);
        put_le32(bad_ba, 44u);
        put_str(bad_ba, "WAVEfmt ", 8);
        put_le32(bad_ba, 16u);
        put_le16(bad_ba, 1u);
        put_le16(bad_ba, 2u);
        put_le32(bad_ba, 44100u);
        put_le32(bad_ba, 44100u * 4u);
        put_le16(bad_ba, 3u); // != 2 * 2
        put_le16(bad_ba, 16u);
        put_str(bad_ba, "data", 4);
        put_le32(bad_ba, 8u);
        bad_ba.resize(bad_ba.size() + 8u, 0u);
        CHECK_THROWS_CONTAINS((void)read_wav_bytes_any(bad_ba.data(), bad_ba.size()), "block_align");

        std::vector<uint8_t> ulaw0 = bad_ba;
        ulaw0[20] = 7u; // mu-law
        ulaw0[22] = 0u; // 0 channels
        CHECK_THROWS_CONTAINS((void)read_wav_bytes_any(ulaw0.data(), ulaw0.size()), "channel count");
    }

    // 4. AIFF SSND offset 32-bit wrap (8 + 0xFFFFFFFC wraps to 4 <= csz=16).
    {
        std::vector<uint8_t> aiff;
        put_str(aiff, "FORM", 4);
        put_be32(aiff, 50u);
        put_str(aiff, "AIFFCOMM", 8);
        put_be32(aiff, 18u);
        put_be16(aiff, 1u);  // ch
        put_be32(aiff, 4u);  // n_frames
        put_be16(aiff, 16u); // bps
        for (int i = 0; i < 10; ++i) aiff.push_back(0u);
        put_str(aiff, "SSND", 4);
        put_be32(aiff, 16u);
        put_be32(aiff, 0xFFFFFFFCu); // wraps 8 + offset in 32-bit
        put_be32(aiff, 0u);
        for (int i = 0; i < 8; ++i) aiff.push_back(0u);
        CHECK_THROWS_CONTAINS((void)decode_aiff_bytes(aiff.data(), aiff.size()), "SSND offset");
    }

    // 5. Wave64 infinite loop (chunk size 0xFFFFFFFFFFFFFFF8) and unknown format tag.
    {
        static constexpr uint8_t kRiff[16] = {'r',  'i',  'f',  'f',  0x2E, 0x91, 0xCF, 0x11,
                                              0xA5, 0xD6, 0x28, 0xDB, 0x04, 0xC1, 0x00, 0x00};
        static constexpr uint8_t kWave[16] = {'w',  'a',  'v',  'e',  0xF3, 0xAC, 0xD3, 0x11,
                                              0x8C, 0xD1, 0x00, 0xC0, 0x4F, 0x8E, 0xDB, 0x8A};
        static constexpr uint8_t kFmt[16] = {'f',  'm',  't',  ' ',  0xF3, 0xAC, 0xD3, 0x11,
                                             0x8C, 0xD1, 0x00, 0xC0, 0x4F, 0x8E, 0xDB, 0x8A};
        std::vector<uint8_t> w64;
        w64.insert(w64.end(), kRiff, kRiff + 16);
        put_le64(w64, 64ULL);
        w64.insert(w64.end(), kWave, kWave + 16);
        // Dummy chunk with wrapping size 0xFFFFFFFFFFFFFFF8ULL
        for (int i = 0; i < 16; ++i) w64.push_back(0xAAu);
        put_le64(w64, 0xFFFFFFFFFFFFFFF8ULL);
        CHECK_THROWS_CONTAINS((void)decode_w64_bytes(w64.data(), w64.size()), "missing data chunk");

        // Unknown format tag in Wave64 fmt chunk
        std::vector<uint8_t> w64_bad;
        w64_bad.insert(w64_bad.end(), kRiff, kRiff + 16);
        put_le64(w64_bad, 80ULL);
        w64_bad.insert(w64_bad.end(), kWave, kWave + 16);
        w64_bad.insert(w64_bad.end(), kFmt, kFmt + 16);
        put_le64(w64_bad, 40ULL);
        put_le16(w64_bad, 0x9999u); // unsupported tag
        put_le16(w64_bad, 2u);
        put_le32(w64_bad, 44100u);
        put_le32(w64_bad, 44100u * 4u);
        put_le16(w64_bad, 4u);
        put_le16(w64_bad, 16u);
        CHECK_THROWS_CONTAINS((void)decode_w64_bytes(w64_bad.data(), w64_bad.size()), "Unsupported Wave64 format tag");
    }

    // 6. CAF invalid bpp (does not match ch * bpc / 8).
    {
        std::vector<uint8_t> caf;
        put_str(caf, "caff", 4);
        put_be16(caf, 1u);
        put_be16(caf, 0u);
        put_str(caf, "desc", 4);
        put_be64(caf, 32ULL);
        put_be64(caf, std::bit_cast<uint64_t>(44100.0));
        put_str(caf, "lpcm", 4);
        put_be32(caf, 2u); // LE int
        put_be32(caf, 1u); // bogus bpp != 2 * 2
        put_be32(caf, 1u);
        put_be32(caf, 2u);  // ch
        put_be32(caf, 16u); // bpc
        put_str(caf, "data", 4);
        put_be64(caf, 12ULL);
        put_be32(caf, 0u);
        for (int i = 0; i < 8; ++i) caf.push_back(0u);
        CHECK_THROWS_CONTAINS((void)decode_caf_bytes(caf.data(), caf.size()), "bytes-per-packet");
    }

    // 7. FLAC with max 36-bit STREAMINFO total_samples (previously huge reserve OOM).
    {
        std::vector<uint8_t> flac;
        put_str(flac, "fLaC", 4);
        flac.push_back(0x80u); // last=1, type=0 (STREAMINFO)
        flac.push_back(0u);
        flac.push_back(0u);
        flac.push_back(34u);
        for (int i = 0; i < 10; ++i) flac.push_back(0u);
        // sr=44100 (20b), ch-1=1 (3b), bps-1=15 (5b), total_samples=(1<<36)-1 (36b)
        uint64_t const x = (44100ULL << 44) | (1ULL << 41) | (15ULL << 36) | 0xFFFFFFFFFULL;
        put_be64(flac, x);
        for (int i = 0; i < 16; ++i) flac.push_back(0u); // md5 = 0
        // No frames -> decodes 0 samples cleanly without allocating gigabytes.
        auto dec = decode_flac_bytes(flac.data(), flac.size());
        CHECK_EQ(dec.num_frames, uint64_t{0});
    }

    // 8. QOA huge total_samples rejected on malformed frame + QOA encoder full-scale square wave (no int overflow UB).
    {
        std::vector<uint8_t> qoa;
        put_str(qoa, "qoaf", 4);
        put_be32(qoa, 0xFFFFFFFFu); // huge total_samples
        qoa.push_back(2u);          // ch
        qoa.push_back(0u);
        qoa.push_back(0xACu);
        qoa.push_back(0x44u); // 44100 Hz
        put_be16(qoa, 100u);  // fsamples
        put_be16(qoa, 1000u); // fsize > remaining
        CHECK_THROWS_CONTAINS((void)decode_qoa_bytes(qoa.data(), qoa.size()), "Invalid or truncated QOA frame");

        // Full-scale +-32767 square wave QOA encode & decode round-trip (previously overflowed 32-bit int multiply).
        DecodedAudio sq;
        sq.kind = PcmKind::Int16;
        sq.sample_rate = 44100u;
        sq.channels = 2u;
        sq.num_frames = 256u;
        sq.wav_pcm.resize(size_t{256} * 4u);
        for (size_t i = 0; i < 256u; ++i) {
            int16_t const v = ((i & 1u) == 0u) ? int16_t{32767} : int16_t{-32768};
            wr_le16(sq.wav_pcm.data() + i * 4u, static_cast<uint16_t>(v));
            wr_le16(sq.wav_pcm.data() + i * 4u + 2u, static_cast<uint16_t>(-v - 1));
        }
        std::ostringstream qoa_out;
        write_qoa_stream(qoa_out, sq);
        std::string const qbytes = qoa_out.str();
        auto qdec = decode_qoa_bytes(reinterpret_cast<const uint8_t *>(qbytes.data()), qbytes.size());
        CHECK_EQ(qdec.num_frames, uint64_t{256});
        CHECK_EQ(qdec.channels, uint16_t{2});

        // QOA with 3 trailing padding bytes must decode cleanly (matching reference qoa.h).
        std::string qbytes_pad = qbytes;
        qbytes_pad.push_back('\x00');
        qbytes_pad.push_back('\x11');
        qbytes_pad.push_back('\x22');
        auto qdec_pad = decode_qoa_bytes(reinterpret_cast<const uint8_t *>(qbytes_pad.data()), qbytes_pad.size());
        CHECK_EQ(qdec_pad.num_frames, uint64_t{256});
        CHECK(qdec_pad.wav_pcm == qdec.wav_pcm);
    }

    // 9. MS-ADPCM crafted max delta (32767) with 0x88 nibbles must not overflow signed int.
    {
        std::vector<uint8_t> wav;
        put_str(wav, "RIFF", 4);
        put_le32(wav, 0u);
        put_str(wav, "WAVE", 4);
        put_str(wav, "fmt ", 4);
        put_le32(wav, 50u); // 18 + 32 extra bytes (7 MS-ADPCM coeff pairs)
        put_le16(wav, 2u);  // WAVE_FORMAT_ADPCM (MS-ADPCM)
        put_le16(wav, 1u);  // mono
        put_le32(wav, 44100u);
        put_le32(wav, 22050u);
        put_le16(wav, 23u); // block_align: 7-byte header + 16 nibble bytes
        put_le16(wav, 4u);  // bits_per_sample
        put_le16(wav, 32u); // cbSize
        put_le16(wav, 34u); // samples_per_block
        put_le16(wav, 7u);  // num_coeff
        static constexpr int16_t kCoeffs[14] = {256, 0, 512, -256, 0, 0, 192, 64, 240, 0, 460, -208, 392, -232};
        for (int16_t c : kCoeffs) put_le16(wav, static_cast<uint16_t>(c));
        put_str(wav, "data", 4);
        put_le32(wav, 23u);
        wav.push_back(1u);                                     // bpred = 1 (coeff1=512, coeff2=-256)
        put_le16(wav, static_cast<uint16_t>(int16_t{32767}));  // delta = 32767
        put_le16(wav, static_cast<uint16_t>(int16_t{32767}));  // s1
        put_le16(wav, static_cast<uint16_t>(int16_t{-32768})); // s2
        for (int i = 0; i < 16; ++i) wav.push_back(0x88u);     // repeated max-adapt (-8) nibbles
        uint32_t const riff_sz = static_cast<uint32_t>(wav.size() - 8u);
        wr_le32(wav.data() + 4u, riff_sz);
        auto dec = read_wav_bytes_any(wav.data(), wav.size());
        CHECK_EQ(dec.channels, uint16_t{1});
        CHECK_EQ(dec.num_frames, uint64_t{34});
        // Exact FFmpeg libavcodec/adpcm.c sample verification (INT_MAX / 768 step clamp):
        // s2 = -32768, s1 = 32767, then 32 clamped -32768 samples with zero signed overflow UB.
        CHECK_EQ(dec.wav_pcm.size(), size_t{68});
        auto rd_s16 = [&](size_t idx) -> int16_t {
            uint16_t const u = static_cast<uint16_t>(dec.wav_pcm[idx * 2u]) |
                               static_cast<uint16_t>(static_cast<uint16_t>(dec.wav_pcm[idx * 2u + 1u]) << 8);
            return static_cast<int16_t>(u);
        };
        CHECK_EQ(rd_s16(0u), int16_t{-32768});
        CHECK_EQ(rd_s16(1u), int16_t{32767});
        for (size_t i = 2u; i < 34u; ++i) CHECK_EQ(rd_s16(i), int16_t{-32768});
    }

    // 10. A1-08: Truncated TAK-X declaring a 256 MiB WaveMeta chunk must reject immediately via slab reads
    //     without allocating 256 MiB; QOA/ADPCM huge sample counts cap initial reservation cleanly.
    {
        std::string fake_takx;
        fake_takx.reserve(64u);
        std::array<uint8_t, 34> hdr{};
        hdr[0] = 'T';
        hdr[1] = 'K';
        hdr[2] = 'X';
        hdr[3] = '2';
        hdr[4] = 2u;
        hdr[5] = 0u; // flags
        hdr[6] = static_cast<uint8_t>(takx::SampleFormat::Int16);
        hdr[7] = 16u; // bps
        wr_le32(hdr.data() + 8u, 44100u);
        hdr[12] = 2u;
        hdr[13] = 0u;
        uint32_t const hcrc = takx::detail::crc32_ieee(hdr.data(), 30u);
        wr_le32(hdr.data() + 30u, hcrc);
        fake_takx.append(reinterpret_cast<const char *>(hdr.data()), hdr.size());
        fake_takx.push_back(static_cast<char>(0x01u)); // kChunkWaveMeta
        uint8_t plen_b[8]{};
        uint64_t const huge_wm = 256ULL * 1024ULL * 1024ULL;
        for (int i = 0; i < 8; ++i) plen_b[i] = static_cast<uint8_t>((huge_wm >> (8 * i)) & 0xFFu);
        fake_takx.append(reinterpret_cast<const char *>(plen_b), 8u);
        fake_takx.append(16u, '\0');

        std::istringstream iss1(fake_takx);
        CHECK_THROWS_CONTAINS((void)takx::TakxCodec::inspect_stream(iss1), "truncated metadata body");
        std::istringstream iss2(fake_takx);
        takx::TakxDecodeOptions opts;
        opts.verify_only = true;
        CHECK_THROWS_CONTAINS((void)takx::TakxCodec::decode_stream(iss2, nullptr, opts), "truncated chunk body");

        // QOA valid-header file claiming 0xFFFFFFFF samples with 1 valid 20-sample frame reaches reserve cap safely.
        std::vector<uint8_t> qoa_huge;
        put_str(qoa_huge, "qoaf", 4);
        put_be32(qoa_huge, 0xFFFFFFFFu); // huge total_samples
        qoa_huge.push_back(1u);          // mono
        qoa_huge.push_back(0u);
        qoa_huge.push_back(0xACu);
        qoa_huge.push_back(0x44u); // 44100 Hz
        put_be16(qoa_huge, 20u);   // 20 samples in frame
        put_be16(qoa_huge, 32u);   // 8 (hdr) + 16 (lms) + 8 (1 slice) = 32 bytes
        for (int i = 0; i < 24; ++i) qoa_huge.push_back(0u);
        auto qdec = decode_qoa_bytes(qoa_huge.data(), qoa_huge.size());
        CHECK_EQ(qdec.num_frames, uint64_t{20});
        CHECK_EQ(qdec.channels, uint16_t{1});

        // IMA-ADPCM WAV claiming 2 GiB data chunk in a 90-byte buffer: rejects/caps cleanly without huge alloc.
        std::vector<uint8_t> ima_huge;
        put_str(ima_huge, "RIFF", 4);
        put_le32(ima_huge, 82u);
        put_str(ima_huge, "WAVEfmt ", 8);
        put_le32(ima_huge, 20u);
        put_le16(ima_huge, 0x0011u); // IMA-ADPCM
        put_le16(ima_huge, 1u);      // mono
        put_le32(ima_huge, 44100u);
        put_le32(ima_huge, 22050u);
        put_le16(ima_huge, 16u); // block_align
        put_le16(ima_huge, 4u);
        put_le16(ima_huge, 2u);
        put_le16(ima_huge, 25u);
        put_str(ima_huge, "data", 4);
        put_le32(ima_huge, 0x7FFFFFFFu); // huge claimed data size in tiny buffer
        ima_huge.resize(ima_huge.size() + 16u, 0u);
        auto idec = read_wav_bytes_any(ima_huge.data(), ima_huge.size());
        CHECK_EQ(idec.channels, uint16_t{1});
        CHECK(idec.num_frames <= 64u);
    }
}

TEST_CASE("file_cleanup_guards_no_use_after_scope_on_failure") {
    namespace fs = std::filesystem;
    auto const stamp =
        std::to_string(static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::path const tmp_dir = fs::temp_directory_path() / ("takx_n1_guard_" + stamp);
    fs::create_directories(tmp_dir);
    struct DirCleanup {
        fs::path d;
        ~DirCleanup() noexcept {
            std::error_code ec;
            fs::remove_all(d, ec);
        }
    } dir_guard{tmp_dir};

    auto write_bytes = [](const fs::path &p, const std::string &s) {
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        f.write(s.data(), static_cast<std::streamsize>(s.size()));
    };
    auto read_bytes = [](const fs::path &p) -> std::string {
        std::ifstream f(p, std::ios::binary);
        std::ostringstream ss;
        ss << f.rdbuf();
        return ss.str();
    };
    auto count_entries = [&]() -> size_t {
        size_t n = 0;
        for (auto const &e : fs::directory_iterator(tmp_dir)) {
            (void)e;
            ++n;
        }
        return n;
    };

    // 1. TakxCodec::decode_file failure path (corrupt .takx): exercises DecodeCleanupGuard unwind.
    {
        fs::path const bad_takx = tmp_dir / "bad.takx";
        fs::path const out_wav = tmp_dir / "keep.wav";
        write_bytes(bad_takx, "NOT_A_VALID_TAKX_STREAM_0123456789ABCDEF");
        std::string const sentinel = "KEEP-EXISTING-WAV-SENTINEL";
        write_bytes(out_wav, sentinel);
        size_t const before = count_entries();

        takx::TakxDecodeOptions opts;
        CHECK_THROWS_CONTAINS((void)takx::TakxCodec::decode_file(bad_takx.string(), out_wav.string(), opts), "TAK-X");
        CHECK_EQ(read_bytes(out_wav), sentinel);
        CHECK_EQ(count_entries(), before);
    }

    // 2. TakxCodec::encode_file failure path (truncated WAV): exercises FileCleanupGuard unwind.
    {
        fs::path const bad_wav = tmp_dir / "bad_takx_in.wav";
        fs::path const out_takx = tmp_dir / "keep.takx";
        write_bytes(bad_wav, std::string("RIFF\x24\x00\x00\x00WAVEfmt ", 16u));
        std::string const sentinel = "KEEP-EXISTING-TAKX-SENTINEL";
        write_bytes(out_takx, sentinel);
        size_t const before = count_entries();

        takx::TakxConfig cfg;
        cfg.preset = 0;
        CHECK_THROWS_CONTAINS((void)takx::TakxCodec::encode_file(bad_wav.string(), out_takx.string(), cfg), "WAV");
        CHECK_EQ(read_bytes(out_takx), sentinel);
        CHECK_EQ(count_entries(), before);
    }

    // 3. takenc::Encoder::encode_file mid-stream failure (valid header claiming 20000 frames, truncated after 4096):
    //    header parsing succeeds, output temp file is opened, frame 0 encodes, then mid-stream read fails.
    {
        std::vector<uint8_t> wav;
        put_str(wav, "RIFF", 4);
        uint32_t const claimed_data = 20000u * 4u; // 20000 stereo 16-bit frames
        put_le32(wav, 36u + claimed_data);
        put_str(wav, "WAVEfmt ", 8);
        put_le32(wav, 16u);
        put_le16(wav, 1u);
        put_le16(wav, 2u);
        put_le32(wav, 44100u);
        put_le32(wav, 44100u * 4u);
        put_le16(wav, 4u);
        put_le16(wav, 16u);
        put_str(wav, "data", 4);
        put_le32(wav, claimed_data);
        // Supply 5000 frames + 2 trailing partial-sample bytes with ignore_header_size=true so
        // read_wav_header succeeds, output temp file is opened and frame 0 written, then mid-stream
        // read throws "Input ends with an incomplete audio sample".
        wav.resize(wav.size() + size_t{5000} * 4u + 2u, 0x11u);

        fs::path const mid_wav = tmp_dir / "mid_trunc.wav";
        fs::path const out_tak = tmp_dir / "keep.tak";
        {
            std::ofstream f(mid_wav, std::ios::binary | std::ios::trunc);
            f.write(reinterpret_cast<const char *>(wav.data()), static_cast<std::streamsize>(wav.size()));
        }
        std::string const sentinel = "KEEP-EXISTING-TAK-SENTINEL";
        write_bytes(out_tak, sentinel);
        size_t const before = count_entries();

        takenc::EncoderConfig cfg;
        cfg.preset = 0;
        cfg.threads = 1;
        cfg.ignore_header_size = true;
        CHECK_THROWS_CONTAINS(
            (void)takenc::Encoder::encode_file(mid_wav.string().c_str(), out_tak.string().c_str(), cfg),
            "incomplete audio sample");
        CHECK_EQ(read_bytes(out_tak), sentinel);
        CHECK_EQ(count_entries(), before);
    }
}

TEST_CASE("ffmpeg_multivalue_tag_patch_and_sanitize") {
    using takio::detail::sanitize_ffmpeg_metadata_value;
    using takio::detail::split_multivalue_tag_parts;

    auto put_synchsafe = [](std::vector<uint8_t> &b, uint32_t v) {
        b.push_back(static_cast<uint8_t>((v >> 21) & 0x7Fu));
        b.push_back(static_cast<uint8_t>((v >> 14) & 0x7Fu));
        b.push_back(static_cast<uint8_t>((v >> 7) & 0x7Fu));
        b.push_back(static_cast<uint8_t>(v & 0x7Fu));
    };
    auto make_id3_frame = [&](const char *fid, const std::vector<uint8_t> &payload) {
        std::vector<uint8_t> f;
        put_str(f, fid, 4u);
        put_synchsafe(f, static_cast<uint32_t>(payload.size()));
        f.push_back(0u);
        f.push_back(0u);
        f.insert(f.end(), payload.begin(), payload.end());
        return f;
    };
    auto make_mp4_box = [](const char *fcc, const std::vector<uint8_t> &payload) {
        std::vector<uint8_t> b;
        put_be32(b, static_cast<uint32_t>(8u + payload.size()));
        put_str(b, fcc, 4u);
        b.insert(b.end(), payload.begin(), payload.end());
        return b;
    };

    // Runs the patcher on a file with the given content and returns whether it changed anything.
    size_t left_out = 0u;
    auto const patch_path =
        std::filesystem::temp_directory_path() /
        ("takx_multivalue_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin");
    auto patch = [&](std::vector<uint8_t> &bytes, takio::AudioFormat fmt,
                     const std::map<std::string, std::string> &file_tags) {
        {
            std::ofstream f(patch_path, std::ios::binary | std::ios::trunc);
            f.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        }
        bool const changed = takio::detail::patch_tags_in_file(patch_path.string(), fmt, file_tags, left_out);
        bytes = takio::detail::slurp_file_or_stdin(patch_path.string());
        std::filesystem::remove(patch_path);
        return changed;
    };

    // 1. split & sanitize helpers
    CHECK(split_multivalue_tag_parts("").empty());
    CHECK(split_multivalue_tag_parts(std::string("\0\0", 2u)).empty());
    CHECK_EQ(split_multivalue_tag_parts("Solo").size(), size_t{1});
    std::string const three_artists = std::string("Alice\0Bob\0Charl\xC3\xA8ne", 19u);
    auto const parts = split_multivalue_tag_parts(three_artists);
    CHECK_EQ(parts.size(), size_t{3});
    CHECK_EQ(parts[0], "Alice");
    CHECK_EQ(parts[1], "Bob");
    CHECK_EQ(parts[2], "Charl\xC3\xA8ne");
    CHECK_EQ(sanitize_ffmpeg_metadata_value(three_artists), "Alice; Bob; Charl\xC3\xA8ne");
    CHECK_EQ(sanitize_ffmpeg_metadata_value(std::string("\0Alice\0\0Bob\0", 12u)), "Alice; Bob");

    std::map<std::string, std::string> tags;
    tags["ARTIST"] = three_artists;
    tags["GENRE"] = std::string("Jazz\0Fusion\0Live", 16u);
    tags["MOOD"] = std::string("Calm\0Warm", 9u);

    // 2. ID3v2.4 patcher (TPE1, TCON, TXXX) + untouched MP3 tail
    {
        std::vector<uint8_t> body;
        std::vector<uint8_t> const p_tpe1{0x03u, 'X'};
        std::vector<uint8_t> const p_tcon{0x03u, 'Y'};
        std::vector<uint8_t> p_txxx{0x03u};
        put_str(p_txxx, "MOOD", 4u);
        p_txxx.push_back(0u);
        put_str(p_txxx, "Z", 1u);
        auto f1 = make_id3_frame("TPE1", p_tpe1);
        auto f2 = make_id3_frame("TCON", p_tcon);
        auto f3 = make_id3_frame("TXXX", p_txxx);
        body.insert(body.end(), f1.begin(), f1.end());
        body.insert(body.end(), f2.begin(), f2.end());
        body.insert(body.end(), f3.begin(), f3.end());
        std::vector<uint8_t> mp3;
        put_str(mp3, "ID3", 3u);
        mp3.push_back(4u);
        mp3.push_back(0u);
        mp3.push_back(0u);
        put_synchsafe(mp3, static_cast<uint32_t>(body.size()));
        mp3.insert(mp3.end(), body.begin(), body.end());
        std::vector<uint8_t> const audio_tail{0xFFu, 0xFBu, 0x90u, 0x64u, 0x12u, 0x34u};
        mp3.insert(mp3.end(), audio_tail.begin(), audio_tail.end());

        CHECK(patch(mp3, takio::AudioFormat::Mp3, tags));
        CHECK_EQ(mp3.size() >= 10u + audio_tail.size(), true);
        CHECK(std::equal(audio_tail.begin(), audio_tail.end(),
                         mp3.end() - static_cast<std::ptrdiff_t>(audio_tail.size())));
        std::string const raw(reinterpret_cast<const char *>(mp3.data()), mp3.size());
        CHECK(raw.find(std::string("TPE1", 4u)) != std::string::npos);
        CHECK(raw.find(std::string("\x03"
                                   "Alice\0Bob\0Charl\xC3\xA8ne",
                                   20u)) != std::string::npos);
        CHECK(raw.find(std::string("\x03"
                                   "Jazz\0Fusion\0Live",
                                   17u)) != std::string::npos);
        CHECK(raw.find(std::string("\x03"
                                   "MOOD\0Calm\0Warm",
                                   15u)) != std::string::npos);

        // Reject ID3v2.3, unsync flag, and truncated header/frame safely.
        auto v23 = mp3;
        v23[3] = 3u;
        CHECK(!patch(v23, takio::AudioFormat::Mp3, tags));
        auto unsync = mp3;
        unsync[5] = 0x80u;
        CHECK(!patch(unsync, takio::AudioFormat::Mp3, tags));
        std::vector<uint8_t> trunc(mp3.begin(), mp3.begin() + 14);
        CHECK(!patch(trunc, takio::AudioFormat::Mp3, tags));
    }

    // 3. MP4 ilst patcher (moov after mdat) + negative safety checks
    {
        std::vector<uint8_t> const ftyp = make_mp4_box("ftyp", {0x4Du, 0x34u, 0x41u, 0x20u});
        std::vector<uint8_t> const mdat = make_mp4_box("mdat", {0xDEu, 0xADu, 0xBEu, 0xEFu});
        std::vector<uint8_t> data_old;
        put_be32(data_old, 1u);
        put_be32(data_old, 0u);
        put_str(data_old, "Old", 3u);
        auto data_box = make_mp4_box("data", data_old);
        auto art_box = make_mp4_box("\xA9"
                                    "ART",
                                    data_box);
        auto gen_box = make_mp4_box("\xA9"
                                    "gen",
                                    data_box);
        std::vector<uint8_t> ilst_in;
        ilst_in.insert(ilst_in.end(), art_box.begin(), art_box.end());
        ilst_in.insert(ilst_in.end(), gen_box.begin(), gen_box.end());
        auto ilst_box = make_mp4_box("ilst", ilst_in);
        std::vector<uint8_t> meta_in(4u, 0u);
        meta_in.insert(meta_in.end(), ilst_box.begin(), ilst_box.end());
        auto meta_box = make_mp4_box("meta", meta_in);
        auto udta_box = make_mp4_box("udta", meta_box);
        auto moov_box = make_mp4_box("moov", udta_box);

        std::vector<uint8_t> mp4;
        mp4.insert(mp4.end(), ftyp.begin(), ftyp.end());
        mp4.insert(mp4.end(), mdat.begin(), mdat.end());
        mp4.insert(mp4.end(), moov_box.begin(), moov_box.end());

        auto const unpatched = mp4;
        CHECK(patch(mp4, takio::AudioFormat::M4a, tags));
        // ftyp and mdat prefix remain byte-identical.
        CHECK(std::equal(ftyp.begin(), ftyp.end(), mp4.begin()));
        CHECK(std::equal(mdat.begin(), mdat.end(), mp4.begin() + static_cast<std::ptrdiff_t>(ftyp.size())));
        // Top-level moov size matches remaining buffer size.
        size_t const new_moov_off = ftyp.size() + mdat.size();
        CHECK_EQ(static_cast<size_t>(takio::detail::rd_be32(mp4.data() + new_moov_off)), mp4.size() - new_moov_off);
        std::string const raw(reinterpret_cast<const char *>(mp4.data()), mp4.size());
        CHECK(raw.find("Alice") != std::string::npos);
        CHECK(raw.find("Bob") != std::string::npos);
        CHECK(raw.find("Charl\xC3\xA8ne") != std::string::npos);
        CHECK(raw.find("Fusion") != std::string::npos);

        // moov before mdat must be refused untouched.
        std::vector<uint8_t> faststart;
        faststart.insert(faststart.end(), ftyp.begin(), ftyp.end());
        faststart.insert(faststart.end(), moov_box.begin(), moov_box.end());
        faststart.insert(faststart.end(), mdat.begin(), mdat.end());
        auto const orig = faststart;
        CHECK(!patch(faststart, takio::AudioFormat::M4a, tags));
        CHECK(faststart == orig);

        // Shorter tags than FFmpeg wrote: the file shrinks and nothing of the old metadata stays behind it.
        auto shrunk = mp4;
        std::map<std::string, std::string> const short_tags{{"ARTIST", std::string("A\0B", 3u)},
                                                            {"GENRE", std::string("C\0D", 3u)}};
        CHECK(patch(shrunk, takio::AudioFormat::M4a, short_tags));
        CHECK(shrunk.size() < mp4.size());
        CHECK_EQ(static_cast<size_t>(takio::detail::rd_be32(shrunk.data() + new_moov_off)),
                 shrunk.size() - new_moov_off);

        // An mdat box with a 64-bit size, as FFmpeg writes for more than 4 GiB of audio.
        std::vector<uint8_t> large = ftyp;
        put_be32(large, 1u);
        put_str(large, "mdat", 4u);
        put_be32(large, 0u);
        put_be32(large, 20u);
        put_be32(large, 0xDEADBEEFu);
        size_t const large_moov_off = large.size();
        large.insert(large.end(), moov_box.begin(), moov_box.end());
        CHECK(patch(large, takio::AudioFormat::M4a, tags));
        CHECK(std::equal(mp4.begin() + static_cast<std::ptrdiff_t>(new_moov_off), mp4.end(),
                         large.begin() + static_cast<std::ptrdiff_t>(large_moov_off), large.end()));

        // Data after moov: changing moov's size would move it, so the file stays as it is.
        auto trailing = unpatched;
        trailing.insert(trailing.end(), mdat.begin(), mdat.end());
        auto const trailing_orig = trailing;
        CHECK(!patch(trailing, takio::AudioFormat::M4a, tags));
        CHECK(trailing == trailing_orig);
    }

    // 4. FLAC picture parsing + MP3 APIC / MP4 covr embedding
    {
        auto b64_enc = [](const std::vector<uint8_t> &raw) {
            static constexpr char kAlpha[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            std::string out;
            size_t i = 0u;
            while (i + 3u <= raw.size()) {
                uint32_t const n = (static_cast<uint32_t>(raw[i]) << 16) | (static_cast<uint32_t>(raw[i + 1u]) << 8) |
                                   static_cast<uint32_t>(raw[i + 2u]);
                out.push_back(kAlpha[(n >> 18) & 0x3Fu]);
                out.push_back(kAlpha[(n >> 12) & 0x3Fu]);
                out.push_back(kAlpha[(n >> 6) & 0x3Fu]);
                out.push_back(kAlpha[n & 0x3Fu]);
                i += 3u;
            }
            size_t const rem = raw.size() - i;
            if (rem == 1u) {
                uint32_t const n = static_cast<uint32_t>(raw[i]) << 16;
                out.push_back(kAlpha[(n >> 18) & 0x3Fu]);
                out.push_back(kAlpha[(n >> 12) & 0x3Fu]);
                out.push_back('=');
                out.push_back('=');
            } else if (rem == 2u) {
                uint32_t const n = (static_cast<uint32_t>(raw[i]) << 16) | (static_cast<uint32_t>(raw[i + 1u]) << 8);
                out.push_back(kAlpha[(n >> 18) & 0x3Fu]);
                out.push_back(kAlpha[(n >> 12) & 0x3Fu]);
                out.push_back(kAlpha[(n >> 6) & 0x3Fu]);
                out.push_back('=');
            }
            return out;
        };
        auto make_pic_block = [](uint32_t type, const std::string &mime, const std::string &desc,
                                 const std::vector<uint8_t> &img) {
            std::vector<uint8_t> blk;
            put_be32(blk, type);
            put_be32(blk, static_cast<uint32_t>(mime.size()));
            put_str(blk, mime.data(), mime.size());
            put_be32(blk, static_cast<uint32_t>(desc.size()));
            put_str(blk, desc.data(), desc.size());
            put_be32(blk, 1u);
            put_be32(blk, 1u);
            put_be32(blk, 24u);
            put_be32(blk, 0u);
            put_be32(blk, static_cast<uint32_t>(img.size()));
            blk.insert(blk.end(), img.begin(), img.end());
            return blk;
        };

        std::vector<uint8_t> const jpeg_img{0xFFu, 0xD8u, 0xFFu, 0xE0u, 0x01u, 0x02u, 0xFFu, 0xD9u};
        std::vector<uint8_t> const png_img{0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au, 0xAAu, 0xBBu};
        auto const jpeg_blk = make_pic_block(3u, "image/jpeg", "Front", jpeg_img);
        auto const png_blk = make_pic_block(4u, "image/jpeg", "Front", png_img);

        takio::detail::FlacPicture parsed;
        CHECK(takio::detail::parse_flac_picture_block(jpeg_blk, parsed));
        CHECK_EQ(parsed.type, uint32_t{3});
        CHECK(parsed.mime_type == "image/jpeg");
        CHECK(parsed.description == "Front");
        CHECK(std::equal(parsed.data.begin(), parsed.data.end(), jpeg_img.begin(), jpeg_img.end()));

        // Truncated and overflowing picture lengths must be rejected.
        std::vector<uint8_t> trunc_pic(jpeg_blk.begin(), jpeg_blk.begin() + 20);
        CHECK(!takio::detail::parse_flac_picture_block(trunc_pic, parsed));
        auto bad_len_pic = jpeg_blk;
        bad_len_pic[4] = 0x7Fu; // mime_len huge
        CHECK(!takio::detail::parse_flac_picture_block(bad_len_pic, parsed));
        auto extra_byte_pic = jpeg_blk;
        extra_byte_pic.push_back(0x42u);
        CHECK(!takio::detail::parse_flac_picture_block(extra_byte_pic, parsed));

        std::map<std::string, std::string> pic_tags;
        pic_tags["METADATA_BLOCK_PICTURE"] = b64_enc(jpeg_blk) + std::string(1u, '\0') + b64_enc(png_blk);

        // Both pictures go in front of the padding; equal descriptions are told apart.
        std::vector<uint8_t> const audio_tail{0xFFu, 0xFBu, 0x90u, 0x64u, 0x55u, 0x66u};
        std::vector<uint8_t> id3_body = make_id3_frame("TSSE", {0x03u, 'L'});
        id3_body.insert(id3_body.end(), 16u, 0u); // padding
        std::vector<uint8_t> mp3;
        put_str(mp3, "ID3\x04\0\0", 6u);
        put_synchsafe(mp3, static_cast<uint32_t>(id3_body.size()));
        mp3.insert(mp3.end(), id3_body.begin(), id3_body.end());
        mp3.insert(mp3.end(), audio_tail.begin(), audio_tail.end());
        auto const plain_mp3 = mp3;
        CHECK(patch(mp3, takio::AudioFormat::Mp3, pic_tags));
        CHECK_EQ(left_out, size_t{0});
        std::string const mp3_s(reinterpret_cast<const char *>(mp3.data()), mp3.size());
        std::string const front_text("\x03image/jpeg\0\x03"
                                     "Front\0\xFF\xD8\xFF",
                                     22u);
        std::string const back_text("\x03image/png\0\x04"
                                    "Front (2)\0\x89PNG",
                                    26u);
        size_t const front_at = mp3_s.find(front_text);
        size_t const back_at = mp3_s.find(back_text);
        CHECK(front_at != std::string::npos);
        CHECK(back_at != std::string::npos);
        CHECK(front_at < back_at);
        CHECK(mp3_s.ends_with(std::string(16u, '\0') +
                              std::string(reinterpret_cast<const char *>(audio_tail.data()), audio_tail.size())));

        // A number that a picture already has in its description is not given to another one.
        std::map<std::string, std::string> numbered_tags;
        numbered_tags["METADATA_BLOCK_PICTURE"] = b64_enc(jpeg_blk) + std::string(1u, '\0') + b64_enc(png_blk) +
                                                  std::string(1u, '\0') +
                                                  b64_enc(make_pic_block(5u, "image/png", "Front (2)", png_img));
        auto numbered = plain_mp3;
        CHECK(patch(numbered, takio::AudioFormat::Mp3, numbered_tags));
        std::string const numbered_s(reinterpret_cast<const char *>(numbered.data()), numbered.size());
        CHECK(numbered_s.find(front_text) != std::string::npos);
        CHECK(numbered_s.find(std::string("\x03image/png\0\x04"
                                          "Front (3)\0\x89PNG",
                                          26u)) != std::string::npos);
        CHECK(numbered_s.find(std::string("\x03image/png\0\x05"
                                          "Front (2)\0\x89PNG",
                                          26u)) != std::string::npos);

        // A picture that cannot be read, or a file that cannot be changed, is counted as left out.
        std::map<std::string, std::string> bad_tags;
        bad_tags["METADATA_BLOCK_PICTURE"] = "not base64";
        auto unchanged = plain_mp3;
        CHECK(!patch(unchanged, takio::AudioFormat::Mp3, bad_tags));
        CHECK_EQ(left_out, size_t{1});
        CHECK(unchanged == plain_mp3);
        auto no_header = audio_tail;
        no_header.resize(64u, 0x55u);
        CHECK(!patch(no_header, takio::AudioFormat::Mp3, pic_tags));
        CHECK_EQ(left_out, size_t{2});

        // MP4 with moov after mdat gets covr box containing type=13 (JPEG) and type=14 (PNG).
        std::vector<uint8_t> const ftyp = make_mp4_box("ftyp", {0x4Du, 0x34u, 0x41u, 0x20u});
        std::vector<uint8_t> const mdat = make_mp4_box("mdat", {0xDEu, 0xADu, 0xBEu, 0xEFu});
        std::vector<uint8_t> ilst_in;
        auto ilst_box = make_mp4_box("ilst", ilst_in);
        std::vector<uint8_t> meta_in(4u, 0u);
        meta_in.insert(meta_in.end(), ilst_box.begin(), ilst_box.end());
        auto meta_box = make_mp4_box("meta", meta_in);
        auto udta_box = make_mp4_box("udta", meta_box);
        auto moov_box = make_mp4_box("moov", udta_box);
        std::vector<uint8_t> mp4;
        mp4.insert(mp4.end(), ftyp.begin(), ftyp.end());
        mp4.insert(mp4.end(), mdat.begin(), mdat.end());
        mp4.insert(mp4.end(), moov_box.begin(), moov_box.end());
        auto const plain_mp4 = mp4;
        CHECK(patch(mp4, takio::AudioFormat::M4a, pic_tags));
        CHECK_EQ(left_out, size_t{0});
        size_t const moov_off = ftyp.size() + mdat.size();
        CHECK_EQ(static_cast<size_t>(takio::detail::rd_be32(mp4.data() + moov_off)), mp4.size() - moov_off);
        std::string const mp4_s(reinterpret_cast<const char *>(mp4.data()), mp4.size());
        size_t const covr_pos = mp4_s.find("covr");
        CHECK(covr_pos != std::string::npos);
        CHECK(mp4_s.find("data\x00\x00\x00\x0D\x00\x00\x00\x00", covr_pos, 12u) != std::string::npos);
        CHECK(mp4_s.find("data\x00\x00\x00\x0E\x00\x00\x00\x00", covr_pos, 12u) != std::string::npos);
        // moov before mdat must refuse cover embedding untouched.
        std::vector<uint8_t> fs_mp4;
        fs_mp4.insert(fs_mp4.end(), ftyp.begin(), ftyp.end());
        fs_mp4.insert(fs_mp4.end(), moov_box.begin(), moov_box.end());
        fs_mp4.insert(fs_mp4.end(), mdat.begin(), mdat.end());
        auto const fs_orig = fs_mp4;
        CHECK(!patch(fs_mp4, takio::AudioFormat::M4a, pic_tags));
        CHECK_EQ(left_out, size_t{2});
        CHECK(fs_mp4 == fs_orig);

        // M4A takes no GIF, whatever type the picture declares; MP3 keeps it.
        std::vector<uint8_t> const gif_img{'G', 'I', 'F', '8', '9', 'a'};
        std::map<std::string, std::string> gif_tags;
        gif_tags["METADATA_BLOCK_PICTURE"] =
            b64_enc(make_pic_block(3u, "image/png", "", gif_img)) + std::string(1u, '\0') + b64_enc(png_blk);
        auto gif_mp4 = plain_mp4;
        CHECK(patch(gif_mp4, takio::AudioFormat::M4a, gif_tags));
        CHECK_EQ(left_out, size_t{1});
        CHECK(std::string(gif_mp4.begin(), gif_mp4.end()).find("GIF89a") == std::string::npos);
        auto gif_mp3 = plain_mp3;
        CHECK(patch(gif_mp3, takio::AudioFormat::Mp3, gif_tags));
        CHECK_EQ(left_out, size_t{0});
        CHECK(std::string(gif_mp3.begin(), gif_mp3.end()).find("GIF89a") != std::string::npos);
    }
}

TEST_CASE("folder_memory_estimate_uses_the_wider_samples") {
    constexpr uint64_t kMiB = 1ULL << 20;
    // Three files of 150 MiB with 8-bit samples hold 1,350 MiB after --pcm-bits=24.
    CHECK_EQ(3u * takio::widest_pcm_bytes(150u * kMiB, 8, 24), 1350u * kMiB);
    CHECK_EQ(takio::widest_pcm_bytes(1000u, 8, 0), uint64_t{1000});
    CHECK_EQ(takio::widest_pcm_bytes(1000u, 24, 16), uint64_t{3000});  // the source is in memory too
    CHECK_EQ(takio::widest_pcm_bytes(1000u, 64, 24), uint64_t{8000});  // 64-bit float
    CHECK_EQ(takio::widest_pcm_bytes(1ULL << 32, 16, 32), 1ULL << 34); // in 32-bit builds too

    // The comparison of a new .flac file reserves the size of its audio, instead of growing past it.
    takio::detail::DecodedAudio silence;
    silence.kind = takio::detail::PcmKind::Int16;
    silence.channels = 2u;
    silence.sample_rate = 44100u;
    silence.num_frames = 300001u;
    silence.wav_pcm.assign(size_t{300001} * 4u, uint8_t{0});
    std::ostringstream os(std::ios::binary);
    takio::detail::write_flac_stream(os, silence, 2, {});
    std::string const flac = os.str();
    auto const back = takio::detail::decode_flac_bytes(reinterpret_cast<const uint8_t *>(flac.data()), flac.size(),
                                                       nullptr, silence.wav_pcm.size());
    CHECK(back.wav_pcm == silence.wav_pcm);
    CHECK(back.wav_pcm.capacity() < silence.wav_pcm.size() + 4096u);
}

TEST_CASE("flac_cuesheet_validation") {
    using takio::detail::is_valid_flac_cuesheet_block;

    auto make_track = [](uint64_t offset, uint8_t num, const char *isrc, uint8_t flags,
                         const std::vector<std::pair<uint64_t, uint8_t>> &indices) {
        std::vector<uint8_t> t;
        put_be64(t, offset);
        t.push_back(num);
        std::string isrc_s(isrc);
        isrc_s.resize(12u, '\0');
        t.insert(t.end(), isrc_s.begin(), isrc_s.end());
        t.push_back(flags);
        t.insert(t.end(), 13u, 0u);
        t.push_back(static_cast<uint8_t>(indices.size()));
        for (const auto &[ioff, inum] : indices) {
            put_be64(t, ioff);
            t.push_back(inum);
            t.insert(t.end(), 3u, 0u);
        }
        return t;
    };

    std::vector<uint8_t> cue;
    std::string mcn = "1234567890123";
    mcn.resize(128u, '\0');
    cue.insert(cue.end(), mcn.begin(), mcn.end());
    put_be64(cue, 88200ULL); // lead-in
    cue.push_back(0x80u);    // is_cd = 1
    cue.insert(cue.end(), 258u, 0u);
    cue.push_back(3u); // 2 audio tracks + lead-out
    auto t1 = make_track(0ULL, 1u, "USRC17607839", 0x00u, {{0ULL, uint8_t{0}}, {588ULL, uint8_t{1}}});
    auto t2 = make_track(88200ULL, 2u, "", 0x40u, {{0ULL, uint8_t{1}}});
    auto tl = make_track(176400ULL, 170u, "", 0x00u, {});
    cue.insert(cue.end(), t1.begin(), t1.end());
    cue.insert(cue.end(), t2.begin(), t2.end());
    cue.insert(cue.end(), tl.begin(), tl.end());

    CHECK(is_valid_flac_cuesheet_block(cue));

    // Reject too-short block (< 396 bytes)
    std::vector<uint8_t> too_short(395u, 0u);
    CHECK(!is_valid_flac_cuesheet_block(too_short));

    // Reject zero tracks
    std::vector<uint8_t> zero_tracks(396u, 0u);
    CHECK(!is_valid_flac_cuesheet_block(zero_tracks));

    // Reject truncated track header
    std::vector<uint8_t> trunc_track(cue.begin(), cue.begin() + 410);
    CHECK(!is_valid_flac_cuesheet_block(trunc_track));

    // Reject truncated index entry
    std::vector<uint8_t> trunc_idx(cue.begin(), cue.end() - 5);
    CHECK(!is_valid_flac_cuesheet_block(trunc_idx));

    // Reject trailing extra byte
    auto extra = cue;
    extra.push_back(0u);
    CHECK(!is_valid_flac_cuesheet_block(extra));
}
