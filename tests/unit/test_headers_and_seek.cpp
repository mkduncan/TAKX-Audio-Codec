// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "tak_decoder/decoder.hpp"
#include "tak_decoder/seek_index.hpp"
#include "tak_encoder/frame_encoder.hpp"
#include "takx/takx_codec.hpp"
#include "test_harness.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

namespace {

    std::string build_wav_s16_stereo(uint32_t sr, uint32_t n_frames) {
        uint32_t const data_bytes = n_frames * 4u;
        uint32_t const riff_size = 36u + data_bytes;
        std::string buf;
        buf.reserve(44u + data_bytes);
        auto put_u16 = [&](uint16_t v) {
            buf.push_back(static_cast<char>(v & 0xFFu));
            buf.push_back(static_cast<char>((v >> 8) & 0xFFu));
        };
        auto put_u32 = [&](uint32_t v) {
            buf.push_back(static_cast<char>(v & 0xFFu));
            buf.push_back(static_cast<char>((v >> 8) & 0xFFu));
            buf.push_back(static_cast<char>((v >> 16) & 0xFFu));
            buf.push_back(static_cast<char>((v >> 24) & 0xFFu));
        };
        buf.append("RIFF", 4);
        put_u32(riff_size);
        buf.append("WAVEfmt ", 8);
        put_u32(16u);
        put_u16(1u);
        put_u16(2u);
        put_u32(sr);
        put_u32(sr * 4u);
        put_u16(4u);
        put_u16(16u);
        buf.append("data", 4);
        put_u32(data_bytes);
        for (uint32_t i = 0; i < n_frames; ++i) {
            double const t = 6.28318530717958647692 * 440.0 * static_cast<double>(i) / static_cast<double>(sr);
            int16_t const l = static_cast<int16_t>(std::llround(20000.0 * std::sin(t)));
            int16_t const r = static_cast<int16_t>(std::llround(18000.0 * std::cos(t * 0.5)));
            put_u16(static_cast<uint16_t>(l));
            put_u16(static_cast<uint16_t>(r));
        }
        return buf;
    }

} // namespace

TEST_CASE("takx_malformed_header_and_chunk_rejection") {
    using namespace takx;

    // 1. Empty & truncated headers (< 34 bytes)
    for (size_t sz : {size_t{0}, size_t{4}, size_t{16}, size_t{33}}) {
        std::string bad(sz, '\0');
        if (sz >= 4u) std::memcpy(bad.data(), "TKX2", 4);
        std::istringstream iss(bad);
        CHECK_THROWS(TakxCodec::inspect_stream(iss));
        std::istringstream iss2(bad);
        TakxDecodeOptions opts;
        opts.verify_only = true;
        CHECK_THROWS(TakxCodec::decode_stream(iss2, nullptr, opts));
    }

    // Encode a valid short TAK-X stream in memory as baseline for targeted header mutations
    std::string const wav = build_wav_s16_stereo(44100u, 8192u);
    std::istringstream wav_in(wav);
    std::ostringstream takx_out;
    TakxConfig cfg;
    cfg.preset = 0;
    cfg.threads = 1;
    (void)TakxCodec::encode_stream(wav_in, takx_out, cfg, wav.size());
    std::string const valid = takx_out.str();
    CHECK(valid.size() > 83u);

    auto recompute_hdr_crc = [](std::string &m) {
        uint32_t const crc = takx::detail::crc32_ieee(reinterpret_cast<const uint8_t *>(m.data()), 30u);
        m[30] = static_cast<char>(crc & 0xFFu);
        m[31] = static_cast<char>((crc >> 8) & 0xFFu);
        m[32] = static_cast<char>((crc >> 16) & 0xFFu);
        m[33] = static_cast<char>((crc >> 24) & 0xFFu);
    };
    auto expect_decode_fail = [](const std::string &stream_bytes, const std::string &needle) {
        std::istringstream iss(stream_bytes);
        TakxDecodeOptions opts;
        opts.verify_only = true;
        CHECK_THROWS_CONTAINS(TakxCodec::decode_stream(iss, nullptr, opts), needle);
    };

    // 2. Bad magic (CRC recomputed so magic check fires first)
    {
        std::string m = valid;
        m[3] = '9';
        recompute_hdr_crc(m);
        expect_decode_fail(m, "invalid file magic");
    }
    // 3. Unsupported version byte (version != 2, valid CRC)
    {
        std::string m = valid;
        m[4] = static_cast<char>(99);
        recompute_hdr_crc(m);
        expect_decode_fail(m, "unsupported container version");
    }
    // 4. Reserved header flag bit 6 (0x40) and bit 7 (0x80) with valid CRC
    for (uint8_t bit : {uint8_t{0x40u}, uint8_t{0x80u}}) {
        std::string m = valid;
        m[5] = static_cast<char>(static_cast<uint8_t>(m[5]) | bit);
        recompute_hdr_crc(m);
        expect_decode_fail(m, "unknown reserved header flags");
    }
    // 5. Invalid sample format enum (> 5, valid CRC)
    {
        std::string m = valid;
        m[6] = static_cast<char>(9);
        recompute_hdr_crc(m);
        expect_decode_fail(m, "unknown sample format");
    }
    // 6. BitsPerSample mismatch with SampleFormat (valid CRC)
    {
        std::string m = valid;
        m[7] = static_cast<char>(24); // Int16 expects 16
        recompute_hdr_crc(m);
        expect_decode_fail(m, "bits_per_sample mismatch");
    }
    // 7. Invalid LossyQuality = 6 with Lossy flag set (valid CRC)
    {
        std::string m = valid;
        m[5] = static_cast<char>(static_cast<uint8_t>(m[5]) | 0x20u);
        m[26] = static_cast<char>(6);
        recompute_hdr_crc(m);
        expect_decode_fail(m, "invalid lossy quality");
    }
    // 8. Invalid sample rate (0 and 768001, valid CRC)
    for (uint32_t bad_sr : {0u, 768001u}) {
        std::string m = valid;
        m[8] = static_cast<char>(bad_sr & 0xFFu);
        m[9] = static_cast<char>((bad_sr >> 8) & 0xFFu);
        m[10] = static_cast<char>((bad_sr >> 16) & 0xFFu);
        m[11] = static_cast<char>((bad_sr >> 24) & 0xFFu);
        recompute_hdr_crc(m);
        expect_decode_fail(m, "stream parameters out of valid range");
    }
    // 9. Invalid channel count (0 and 33, valid CRC)
    for (uint16_t bad_ch : {uint16_t{0}, uint16_t{33}}) {
        std::string m = valid;
        m[12] = static_cast<char>(bad_ch & 0xFFu);
        m[13] = static_cast<char>((bad_ch >> 8) & 0xFFu);
        recompute_hdr_crc(m);
        expect_decode_fail(m, "stream parameters out of valid range");
    }
    // 10. Corrupted header CRC-32 (bytes 30..33)
    {
        std::string m = valid;
        m[30] ^= static_cast<char>(0x01);
        expect_decode_fail(m, "header CRC-32 mismatch");
    }
    // 11. Corrupted payload byte inside chunk (breaks chunk CRC-32)
    {
        std::string m = valid;
        m[valid.size() / 2u] ^= static_cast<char>(0x80);
        expect_decode_fail(m, "CRC-32 mismatch");
    }
    // 12. Truncated footer
    {
        std::string m = valid.substr(0u, valid.size() - 10u);
        expect_decode_fail(m, "truncated");
    }
}

TEST_CASE("takx_seek_table_sample_accurate_slicing_and_bounds") {
    using namespace takx;

    // 44100 samples (1.0 s) spans multiple frames so SeekTable has >1 entry
    std::string const wav = build_wav_s16_stereo(44100u, 44100u);
    std::istringstream wav_in(wav);
    std::ostringstream takx_out;
    TakxConfig cfg;
    cfg.preset = 0;
    cfg.threads = 1;
    cfg.write_seek_table = true;
    (void)TakxCodec::encode_stream(wav_in, takx_out, cfg, wav.size());
    std::string const encoded = takx_out.str();

    std::istringstream insp_in(encoded);
    TakxStreamInfo info = TakxCodec::inspect_stream(insp_in);
    CHECK(info.has_seek_table);
    CHECK(info.seek_table.size() >= 2u);
    CHECK_EQ(info.total_samples, uint64_t{44100});

    // Verify monotonicity and coverage of SeekTable entries
    uint64_t covered = 0;
    for (size_t i = 0; i < info.seek_table.size(); ++i) {
        CHECK_EQ(info.seek_table[i].start_sample, covered);
        CHECK(info.seek_table[i].n_samples > 0u);
        if (i > 0u) {
            CHECK(info.seek_table[i].file_offset > info.seek_table[i - 1u].file_offset);
        }
        covered += info.seek_table[i].n_samples;
    }
    CHECK_EQ(covered, info.total_samples);

    // Sample-accurate slice crossing frame boundaries
    struct Range {
        uint64_t s;
        uint64_t e;
    };
    const Range ranges[] = {{0, 1}, {100, 500}, {8190, 20000}, {44099, 44100}};
    for (const auto &rg : ranges) {
        std::istringstream din(encoded);
        std::ostringstream dout;
        TakxDecodeOptions opts;
        opts.has_range = true;
        opts.start_sample = rg.s;
        opts.has_end_sample = true;
        opts.end_sample = rg.e;
        opts.verify_md5 = false;
        TakxDecodeResult res = TakxCodec::decode_stream(din, &dout, opts);
        CHECK_EQ(res.decoded_samples, rg.e - rg.s);

        std::string const sliced_wav = dout.str();
        size_t const expected_pcm_bytes = static_cast<size_t>(rg.e - rg.s) * 4u;
        CHECK_EQ(sliced_wav.size(), size_t{44} + expected_pcm_bytes);
        std::string const got_pcm = sliced_wav.substr(44u);
        std::string const exp_pcm = wav.substr(44u + static_cast<size_t>(rg.s) * 4u, expected_pcm_bytes);
        CHECK(got_pcm == exp_pcm);
    }

    // Empty and past-EOF seek ranges clamp cleanly at the library API layer and emit 0 samples.
    {
        std::istringstream din(encoded);
        std::ostringstream dout;
        TakxDecodeOptions opts;
        opts.has_range = true;
        opts.start_sample = 5000;
        opts.has_end_sample = true;
        opts.end_sample = 5000;
        opts.verify_md5 = false;
        TakxDecodeResult res = TakxCodec::decode_stream(din, &dout, opts);
        CHECK_EQ(res.decoded_samples, uint64_t{0});
        CHECK_EQ(dout.str().size(), size_t{44});
    }
    {
        std::istringstream din(encoded);
        std::ostringstream dout;
        TakxDecodeOptions opts;
        opts.has_range = true;
        opts.start_sample = 44100;
        opts.verify_md5 = false;
        TakxDecodeResult res = TakxCodec::decode_stream(din, &dout, opts);
        CHECK_EQ(res.decoded_samples, uint64_t{0});
        CHECK_EQ(dout.str().size(), size_t{44});
    }
    {
        std::istringstream din(encoded);
        std::ostringstream dout;
        TakxDecodeOptions opts;
        opts.has_range = true;
        opts.start_sample = 40000;
        opts.has_end_sample = true;
        opts.end_sample = 99999; // clamped to 44100
        opts.verify_md5 = false;
        TakxDecodeResult res = TakxCodec::decode_stream(din, &dout, opts);
        CHECK_EQ(res.decoded_samples, uint64_t{4100});
        CHECK_EQ(dout.str().size(), size_t{44} + size_t{4100} * 4u);
    }
}

TEST_CASE("tak233_seek_index_tkst_serialize_parse_and_corruption") {
    using namespace takdecomp;

    // 1. Valid multi-entry TKST table roundtrip
    std::vector<SeekIndex::Entry> entries;
    entries.reserve(50u);
    for (uint32_t i = 0; i < 50u; ++i) {
        entries.push_back({i * 4u, static_cast<uint64_t>(i) * 16384ULL});
    }
    std::vector<uint8_t> blob = SeekIndex::serialize(entries, 4u);
    CHECK(!blob.empty());

    SeekIndex idx;
    CHECK(idx.parse_tkst(blob.data(), blob.size()));
    CHECK(idx.has_entries());
    CHECK_EQ(idx.size(), size_t{50});
    CHECK_EQ(idx.interval_frames(), uint16_t{4});
    CHECK_EQ(idx.entries().front().frame_num, 0u);
    CHECK_EQ(idx.entries().back().frame_num, 196u);
    CHECK_EQ(idx.entries().back().rel_offset, 49ULL * 16384ULL);

    // 2. Corrupted CRC-24 must fail parse_tkst cleanly
    {
        auto bad = blob;
        bad.back() ^= 0x01u;
        SeekIndex bad_idx;
        CHECK(!bad_idx.parse_tkst(bad.data(), bad.size()));
        CHECK(!bad_idx.has_entries());
    }
    // 3. Bad magic / version / truncated payload must fail cleanly
    {
        auto bad = blob;
        bad[0] = 'X';
        SeekIndex bad_idx;
        CHECK(!bad_idx.parse_tkst(bad.data(), bad.size()));
    }
    {
        SeekIndex bad_idx;
        CHECK(!bad_idx.parse_tkst(blob.data(), 10u));
    }
    // 4. Non-monotonic frame_num must fail cleanly (recompute CRC so monotonicity check is tested)
    {
        std::vector<SeekIndex::Entry> non_mono = {{0u, 0ULL}, {10u, 1000ULL}, {5u, 2000ULL}};
        auto bad = SeekIndex::serialize(non_mono, 1u);
        SeekIndex bad_idx;
        CHECK(!bad_idx.parse_tkst(bad.data(), bad.size()));
    }
    // 5. Empty entries list returns false on parse_tkst
    {
        auto empty_blob = SeekIndex::serialize({}, 1u);
        SeekIndex empty_idx;
        CHECK(!empty_idx.parse_tkst(empty_blob.data(), empty_blob.size()));
    }

    // 6. Out-of-range sample lookup on resolve_sample returns false
    {
        std::istringstream dummy("0123456789");
        StreamInfo si;
        si.frame_samples = 4096;
        si.samples = 8192;
        SeekIndex::SeekTarget tgt;
        CHECK(!idx.resolve_sample(dummy, 0u, 10u, si, 8192u, tgt));
        CHECK(idx.resolve_sample(dummy, 0u, 10u, si, 0u, tgt));
        CHECK_EQ(tgt.target_frame, 0u);
        CHECK_EQ(tgt.skip_samples, 0u);
        CHECK_EQ(tgt.abs_offset, 0u);
    }
}

TEST_CASE("tak233_decoder_rejects_malformed_frame_headers") {
    using namespace takdecomp;

    // Bad sync word
    {
        std::vector<uint8_t> junk = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09};
        StreamInfo si;
        BitStreamReader gb(junk);
        CHECK_THROWS(Decoder::decode_frame_header(gb, si));
    }
    // Truncated after valid sync word 0xA0FF (little-endian: 0xFF 0xA0)
    {
        std::vector<uint8_t> trunc_sync = {0xFFu, 0xA0u, 0x00u};
        StreamInfo si;
        BitStreamReader gb(trunc_sync);
        CHECK_THROWS(Decoder::decode_frame_header(gb, si));
    }
}

TEST_CASE("tak233_frame_encoder_roundtrip_and_validation") {
    using namespace takenc;
    using namespace takdecomp;

    EncoderConfig cfg;
    cfg.preset = 1;
    cfg.frame_size_limit = 512;

    int const sr = 44100;
    int const ch = 2;
    int const bps = 16;
    FrameEncoder fe(sr, ch, bps, cfg, 0);
    int const fs = fe.frame_samples();
    CHECK(fs > 0 && fs <= 512);

    int const last_n = fs / 2 + 13;
    uint64_t const total_n = static_cast<uint64_t>(fs) * 2ULL + static_cast<uint64_t>(last_n);
    FrameEncoder fe_full(sr, ch, bps, cfg, total_n);

    // Non-last frame shorter than frame_samples() must be rejected.
    {
        std::vector<std::vector<int32_t>> short_buf(2u, std::vector<int32_t>(static_cast<size_t>(fs - 1), 0));
        CHECK_THROWS_CONTAINS((void)fe_full.encode_planar_frame(short_buf, fs - 1, 0u, false),
                              "shorter than frame_samples");
    }

    // Encode 3 frames: two full frames + one short final frame, supplying oversized
    // buffers on frame 2 to verify channel slicing to n_samples.
    std::vector<std::vector<int32_t>> orig_ch(2u, std::vector<int32_t>(static_cast<size_t>(total_n)));
    for (size_t i = 0; i < static_cast<size_t>(total_n); ++i) {
        double const t = 2.0 * 3.14159265358979323846 * static_cast<double>(i) / static_cast<double>(sr);
        orig_ch[0][i] =
            static_cast<int32_t>(std::lround(14000.0 * std::sin(440.0 * t) + 3000.0 * std::cos(1320.0 * t)));
        orig_ch[1][i] =
            static_cast<int32_t>(std::lround(11000.0 * std::sin(440.0 * t + 0.4) - 2500.0 * std::sin(880.0 * t)));
    }

    std::vector<uint8_t> hdr = fe_full.build_container_header(total_n);
    CHECK(hdr.size() >= 12u && std::memcmp(hdr.data(), "tBaK", 4u) == 0);

    std::vector<std::vector<uint8_t>> frames;
    for (uint32_t f = 0; f < 3u; ++f) {
        int const n = (f < 2u) ? fs : last_n;
        size_t const off = static_cast<size_t>(f) * static_cast<size_t>(fs);
        // Oversize buffer by +37 sentinel samples to prove FrameEncoder slices to n_samples.
        std::vector<std::vector<int32_t>> p(2u, std::vector<int32_t>(static_cast<size_t>(n + 37), 32000));
        for (int c = 0; c < ch; ++c) {
            std::copy(orig_ch[static_cast<size_t>(c)].begin() + static_cast<std::ptrdiff_t>(off),
                      orig_ch[static_cast<size_t>(c)].begin() +
                          static_cast<std::ptrdiff_t>(off + static_cast<size_t>(n)),
                      p[static_cast<size_t>(c)].begin());
        }
        frames.push_back(fe_full.encode_planar_frame(p, n, f, f == 2u, f == 0u));
    }

    // Decode all 3 frames via takdecomp::Decoder and verify exact sample-for-sample match.
    Decoder dec;
    StreamInfo si{};
    for (uint32_t f = 0; f < 3u; ++f) {
        int const exp_n = (f < 2u) ? fs : last_n;
        size_t const off = static_cast<size_t>(f) * static_cast<size_t>(fs);
        std::vector<std::vector<int32_t>> dec_out;
        size_t const consumed = dec.decode_frame(frames[f], si, dec_out);
        CHECK_EQ(consumed, frames[f].size());
        CHECK_EQ(dec_out.size(), size_t{2});
        CHECK_EQ(dec_out[0].size(), static_cast<size_t>(exp_n));
        CHECK_EQ(dec_out[1].size(), static_cast<size_t>(exp_n));
        for (int c = 0; c < ch; ++c) {
            for (int i = 0; i < exp_n; ++i) {
                CHECK_EQ(dec_out[static_cast<size_t>(c)][static_cast<size_t>(i)],
                         orig_ch[static_cast<size_t>(c)][off + static_cast<size_t>(i)]);
            }
        }
    }
}
