// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "audio_transcoder_internal.hpp"

namespace takio::detail {

    namespace {
        // =====================================================================
        // ITU-T G.711 mu-law & A-law + IMA/MS ADPCM Codecs
        // =====================================================================
        int16_t ulaw_to_s16(uint8_t u) noexcept {
            u = static_cast<uint8_t>(~u);
            int const t = (((static_cast<int>(u & 0x0Fu)) << 3) + 0x84) << ((u & 0x70u) >> 4);
            return static_cast<int16_t>(((u & 0x80u) != 0u) ? (0x84 - t) : (t - 0x84));
        }

        uint8_t s16_to_ulaw(int16_t pcm_val) noexcept {
            int pcm = static_cast<int>(pcm_val);
            int mask = 0xFF;
            if (pcm < 0) {
                pcm = -pcm;
                mask = 0x7F;
            }
            if (pcm > 32635) pcm = 32635;
            pcm += 0x84;
            int seg = 0;
            static constexpr int kSegEnd[8] = {0xFF, 0x1FF, 0x3FF, 0x7FF, 0xFFF, 0x1FFF, 0x3FFF, 0x7FFF};
            while (seg < 8 && pcm > kSegEnd[seg]) ++seg;
            if (seg >= 8) return static_cast<uint8_t>(0x7F ^ mask);
            uint8_t const uval = static_cast<uint8_t>((seg << 4) | ((pcm >> (seg + 3)) & 0x0F));
            return static_cast<uint8_t>(uval ^ mask);
        }

        int16_t alaw_to_s16(uint8_t a) noexcept {
            a ^= 0x55u;
            int t = static_cast<int>(a & 0x0Fu) << 4;
            int const seg = static_cast<int>((a & 0x70u) >> 4);
            if (seg == 0) {
                t += 8;
            } else if (seg == 1) {
                t += 0x108;
            } else {
                t += 0x108;
                t <<= (seg - 1);
            }
            return static_cast<int16_t>(((a & 0x80u) != 0u) ? t : -t);
        }

        uint8_t s16_to_alaw(int16_t pcm_val) noexcept {
            int pcm = static_cast<int>(pcm_val);
            int mask = 0xD5;
            if (pcm < 0) {
                pcm = -pcm - 1;
                mask = 0x55;
            }
            if (pcm > 32767) pcm = 32767;
            static constexpr int kSegEnd[8] = {0x1F, 0x3F, 0x7F, 0xFF, 0x1FF, 0x3FF, 0x7FF, 0xFFF};
            int const sr = pcm >> 3;
            int seg = 0;
            while (seg < 8 && sr > kSegEnd[seg]) ++seg;
            if (seg >= 8) return static_cast<uint8_t>(0x7F ^ mask);
            uint8_t const aval =
                static_cast<uint8_t>((seg << 4) | ((seg < 2) ? ((pcm >> 4) & 0x0F) : ((pcm >> (seg + 3)) & 0x0F)));
            return static_cast<uint8_t>(aval ^ mask);
        }

        constexpr int kImaIndexTable[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};
        constexpr int kImaStepTable[89] = {
            7,    8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,   28,
            31,   34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,    107,  118,
            130,  143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,  494,
            544,  598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878, 2066,
            2272, 2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845, 8630,
            9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};

        int16_t ima_decode_nibble(uint8_t nib, int &pred, int &step_idx) noexcept {
            int const step = kImaStepTable[step_idx];
            int diff = step >> 3;
            if ((nib & 4u) != 0u) diff += step;
            if ((nib & 2u) != 0u) diff += (step >> 1);
            if ((nib & 1u) != 0u) diff += (step >> 2);
            if ((nib & 8u) != 0u)
                pred -= diff;
            else
                pred += diff;
            pred = std::clamp(pred, -32768, 32767);
            step_idx = std::clamp(step_idx + kImaIndexTable[nib & 0x0Fu], 0, 88);
            return static_cast<int16_t>(pred);
        }

        uint8_t ima_encode_sample(int16_t sample, int &pred, int &step_idx) noexcept {
            int const step = kImaStepTable[step_idx];
            int diff = static_cast<int>(sample) - pred;
            uint8_t nib = 0u;
            if (diff < 0) {
                nib = 8u;
                diff = -diff;
            }
            int vpdiff = step >> 3;
            if (diff >= step) {
                nib |= 4u;
                diff -= step;
                vpdiff += step;
            }
            if (diff >= (step >> 1)) {
                nib |= 2u;
                diff -= (step >> 1);
                vpdiff += (step >> 1);
            }
            if (diff >= (step >> 2)) {
                nib |= 1u;
                vpdiff += (step >> 2);
            }
            if ((nib & 8u) != 0u)
                pred -= vpdiff;
            else
                pred += vpdiff;
            pred = std::clamp(pred, -32768, 32767);
            step_idx = std::clamp(step_idx + kImaIndexTable[nib], 0, 88);
            return nib;
        }
    } // namespace

    // Sample conversion helpers between DecodedAudio and signed int32 / double.
    double read_norm_sample(const DecodedAudio &a, uint64_t frame, uint16_t ch) noexcept {
        size_t const bps_b = pcm_kind_bits(a.kind) / 8u;
        size_t const idx = (static_cast<size_t>(frame) * a.channels + ch) * bps_b;
        const uint8_t *p = a.wav_pcm.data() + idx;
        if (a.kind == PcmKind::Int8) {
            return (static_cast<int>(p[0]) - 128) / 128.0;
        }
        if (a.kind == PcmKind::Int16) {
            return static_cast<double>(static_cast<int16_t>(rd_le16(p))) / 32768.0;
        }
        if (a.kind == PcmKind::Int24) {
            return static_cast<double>(sign_extend24(rd_le24(p))) / 8388608.0;
        }
        if (a.kind == PcmKind::Int32) {
            return static_cast<double>(static_cast<int32_t>(rd_le32(p))) / 2147483648.0;
        }
        if (a.kind == PcmKind::Float32) {
            float const f = std::bit_cast<float>(rd_le32(p));
            return std::isfinite(f) ? static_cast<double>(f) : 0.0;
        }
        double const d = std::bit_cast<double>(rd_le64(p));
        return std::isfinite(d) ? d : 0.0;
    }

    int32_t read_int_sample(const DecodedAudio &a, uint64_t frame, uint16_t ch, int target_bits) noexcept {
        size_t const bps_b = pcm_kind_bits(a.kind) / 8u;
        size_t const idx = (static_cast<size_t>(frame) * a.channels + ch) * bps_b;
        const uint8_t *p = a.wav_pcm.data() + idx;
        int src_bits = static_cast<int>(pcm_kind_bits(a.kind));
        if (a.kind == PcmKind::Float32 || a.kind == PcmKind::Float64) {
            double const d = std::clamp(read_norm_sample(a, frame, ch), -1.0, 1.0);
            double const scale = std::ldexp(1.0, target_bits - 1);
            long long const q = std::llround(d * scale);
            int64_t const lo = -(1LL << (target_bits - 1));
            int64_t const hi = (1LL << (target_bits - 1)) - 1LL;
            return static_cast<int32_t>(std::clamp<int64_t>(q, lo, hi));
        }
        int64_t v = 0;
        if (a.kind == PcmKind::Int8)
            v = static_cast<int64_t>(p[0]) - 128LL;
        else if (a.kind == PcmKind::Int16)
            v = static_cast<int16_t>(rd_le16(p));
        else if (a.kind == PcmKind::Int24)
            v = sign_extend24(rd_le24(p));
        else
            v = static_cast<int32_t>(rd_le32(p));

        if (target_bits == src_bits) return static_cast<int32_t>(v);
        if (target_bits > src_bits) {
            return static_cast<int32_t>(static_cast<uint64_t>(v) << (target_bits - src_bits));
        }
        int const sh = src_bits - target_bits;
        int64_t const rounded = (v + (1LL << (sh - 1))) >> sh;
        int64_t const lo = -(1LL << (target_bits - 1));
        int64_t const hi = (1LL << (target_bits - 1)) - 1LL;
        return static_cast<int32_t>(std::clamp<int64_t>(rounded, lo, hi));
    }

    void convert_pcm_bits_in_place(DecodedAudio &a, int target_bits) {
        if (target_bits != 8 && target_bits != 16 && target_bits != 24 && target_bits != 32) {
            throw std::runtime_error("Invalid --pcm-bits target (expected 8, 16, 24, or 32)");
        }
        PcmKind const dst_k =
            (target_bits == 8)
                ? PcmKind::Int8
                : ((target_bits == 16) ? PcmKind::Int16 : ((target_bits == 24) ? PcmKind::Int24 : PcmKind::Int32));
        if (a.kind == dst_k) return;
        size_t const dst_b = static_cast<size_t>(target_bits / 8);
        std::vector<uint8_t> out(static_cast<size_t>(a.num_frames) * a.channels * dst_b);
        uint8_t *dst = out.data();
        for (uint64_t f = 0; f < a.num_frames; ++f) {
            for (uint16_t c = 0; c < a.channels; ++c) {
                int32_t const s = read_int_sample(a, f, c, target_bits);
                if (target_bits == 8) {
                    *dst++ = static_cast<uint8_t>(s + 128);
                } else if (target_bits == 16) {
                    wr_le16(dst, static_cast<uint16_t>(static_cast<int16_t>(s)));
                    dst += 2;
                } else if (target_bits == 24) {
                    uint32_t const u = static_cast<uint32_t>(s);
                    dst[0] = static_cast<uint8_t>(u & 0xFFu);
                    dst[1] = static_cast<uint8_t>((u >> 8) & 0xFFu);
                    dst[2] = static_cast<uint8_t>((u >> 16) & 0xFFu);
                    dst += 3;
                } else {
                    wr_le32(dst, static_cast<uint32_t>(s));
                    dst += 4;
                }
            }
        }
        a.kind = dst_k;
        a.wav_pcm = std::move(out);
    }

    // =====================================================================
    // Canonical RIFF / RF64 WAV Reader & Writer (including G.711 and ADPCM WAV)
    // =====================================================================
    void write_canonical_wav_stream(std::ostream &os, const DecodedAudio &a, bool force_rf64) {
        uint16_t const bps = pcm_kind_bits(a.kind);
        uint16_t const ba = static_cast<uint16_t>(a.channels * (bps / 8u));
        uint32_t const br = a.sample_rate * static_cast<uint32_t>(ba);
        bool const is_flt = (a.kind == PcmKind::Float32 || a.kind == PcmKind::Float64);
        bool const ext = (a.channels > 2u || a.channel_mask != 0u);
        uint32_t const fmt_sz = ext ? 40u : 16u;
        uint64_t const data_len = static_cast<uint64_t>(a.wav_pcm.size());
        bool const rf64 = force_rf64 || (data_len > 0xFFFFFF00ULL);
        uint64_t const riff_sz = 4ULL + (rf64 ? 36ULL : 0ULL) + (8ULL + fmt_sz) + 8ULL + data_len + (data_len & 1ULL);

        std::vector<uint8_t> h;
        h.reserve(128u);
        auto p4 = [&](const char *s) { h.insert(h.end(), s, s + 4); };
        p4(rf64 ? "RF64" : "RIFF");
        push_le32(h, rf64 ? 0xFFFFFFFFu : static_cast<uint32_t>(riff_sz));
        p4("WAVE");
        if (rf64) {
            p4("ds64");
            push_le32(h, 28u);
            push_le64(h, riff_sz);
            push_le64(h, data_len);
            push_le64(h, a.num_frames);
            push_le32(h, 0u);
        }
        p4("fmt ");
        push_le32(h, fmt_sz);
        push_le16(h, ext ? 0xFFFEu : (is_flt ? 3u : 1u));
        push_le16(h, a.channels);
        push_le32(h, a.sample_rate);
        push_le32(h, br);
        push_le16(h, ba);
        push_le16(h, bps);
        if (ext) {
            push_le16(h, 22u);
            push_le16(h, bps);
            push_le32(h, a.channel_mask);
            static constexpr uint8_t kGuidPcm[16] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                                     0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
            static constexpr uint8_t kGuidFloat[16] = {0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                                       0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
            const uint8_t *g = is_flt ? kGuidFloat : kGuidPcm;
            h.insert(h.end(), g, g + 16);
        }
        p4("data");
        push_le32(h, rf64 ? 0xFFFFFFFFu : static_cast<uint32_t>(data_len));
        os.write(reinterpret_cast<const char *>(h.data()), static_cast<std::streamsize>(h.size()));
        if (!a.wav_pcm.empty()) {
            os.write(reinterpret_cast<const char *>(a.wav_pcm.data()), static_cast<std::streamsize>(a.wav_pcm.size()));
            if ((data_len & 1ULL) != 0ULL) {
                char const pad = 0;
                os.write(&pad, 1);
            }
        }
        if (!os) throw std::runtime_error("Failed writing canonical WAV output");
    }

    void write_canonical_wav_file(const std::string &path, const DecodedAudio &a, bool force_rf64) {
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        if (!ofs) throw std::runtime_error("Cannot create WAV file: " + path);
        write_canonical_wav_stream(ofs, a, force_rf64);
    }

    DecodedAudio read_wav_bytes_any(const uint8_t *data, size_t size) {
        takx::ByteReader br(data, size);
        if (!br.has(12u) || (!br.match_bytes("RIFF", 4u) && !br.match_bytes("RF64", 4u))) {
            throw std::runtime_error("Invalid RIFF/RF64 WAVE header");
        }
        bool const is_rf64 = br.match_bytes("RF64", 4u);
        br.skip(8u, "Invalid RIFF/RF64 WAVE header");
        if (!br.match_bytes("WAVE", 4u)) {
            throw std::runtime_error("Invalid RIFF/RF64 WAVE header");
        }
        br.skip(4u, "Invalid RIFF/RF64 WAVE header");

        uint64_t ds64_data_sz = 0ULL;
        bool got_ds64 = false;
        bool got_fmt = false;
        uint16_t fmt_tag = 0, ch = 0, ba = 0, bps = 0;
        uint32_t sr = 0, ch_mask = 0;
        std::vector<uint8_t> fmt_extra;

        DecodedAudio out;
        while (br.has(8u)) {
            auto cid = br.read_span(4u, "Truncated WAV chunk header");
            uint32_t const csz32 = br.read_u32_le("Truncated WAV chunk header");
            uint64_t csz = csz32;
            if (std::memcmp(cid.data(), "data", 4) == 0) {
                if (!got_fmt) throw std::runtime_error("WAV data chunk before fmt chunk");
                if (ch == 0u || ch > 32u || sr == 0u) {
                    throw std::runtime_error("Invalid WAV format parameters");
                }
                if (is_rf64 && csz32 == 0xFFFFFFFFu && got_ds64) {
                    if (ds64_data_sz > static_cast<uint64_t>(br.remaining())) {
                        throw std::runtime_error("RF64 ds64 data size exceeds file size");
                    }
                    csz = ds64_data_sz;
                } else if (csz32 == 0xFFFFFFFFu || csz > static_cast<uint64_t>(br.remaining())) {
                    csz = br.remaining();
                }

                auto dspan = br.read_span_u64(csz, "Truncated WAV data chunk");
                const uint8_t *dptr = dspan.data();
                size_t const dlen = dspan.size();
                out.sample_rate = sr;
                out.channels = ch;
                out.channel_mask = ch_mask;

                uint16_t eff_tag = fmt_tag;
                if (fmt_tag == 0xFFFEu) {
                    if (fmt_extra.size() < 22u) {
                        throw std::runtime_error("Invalid WAVEFORMATEXTENSIBLE fmt chunk");
                    }
                    eff_tag = rd_le16(fmt_extra.data() + 6u);
                }

                if (eff_tag == 1u || eff_tag == 3u) {
                    if (eff_tag == 3u) {
                        if (bps == 32u)
                            out.kind = PcmKind::Float32;
                        else if (bps == 64u)
                            out.kind = PcmKind::Float64;
                        else
                            throw std::runtime_error("Unsupported WAV IEEE float bit depth");
                    } else {
                        if (bps == 8u)
                            out.kind = PcmKind::Int8;
                        else if (bps == 16u)
                            out.kind = PcmKind::Int16;
                        else if (bps == 24u)
                            out.kind = PcmKind::Int24;
                        else if (bps == 32u)
                            out.kind = PcmKind::Int32;
                        else
                            throw std::runtime_error("Unsupported WAV PCM bit depth");
                    }
                    uint32_t const expected_ba = static_cast<uint32_t>(ch) * static_cast<uint32_t>(bps / 8u);
                    if (ba == 0u || static_cast<uint32_t>(ba) != expected_ba) {
                        throw std::runtime_error("Invalid WAV block_align");
                    }
                    out.num_frames = dlen / ba;
                    out.wav_pcm.assign(dptr, dptr + static_cast<size_t>(out.num_frames) * ba);
                    return out;
                }
                if (eff_tag == 6u || eff_tag == 7u) {
                    // ITU-T G.711 A-law (6) or mu-law (7) -> 16-bit PCM.
                    out.kind = PcmKind::Int16;
                    out.num_frames = dlen / ch;
                    out.wav_pcm.resize(static_cast<size_t>(out.num_frames) * ch * 2u);
                    for (size_t i = 0; i < static_cast<size_t>(out.num_frames) * ch; ++i) {
                        int16_t const s = (eff_tag == 6u) ? alaw_to_s16(dptr[i]) : ulaw_to_s16(dptr[i]);
                        wr_le16(out.wav_pcm.data() + i * 2u, static_cast<uint16_t>(s));
                    }
                    return out;
                }
                if (eff_tag == 0x0011u) {
                    // IMA / DVI ADPCM WAV -> 16-bit PCM.
                    uint32_t const hdr_bytes = 4u * static_cast<uint32_t>(ch);
                    if (static_cast<uint32_t>(ba) < hdr_bytes) {
                        throw std::runtime_error("Invalid IMA-ADPCM WAV block_align");
                    }
                    out.kind = PcmKind::Int16;
                    size_t const n_blocks = dlen / ba;
                    std::vector<uint8_t> pcm16;
                    size_t const cap_bytes = std::min<size_t>(dlen, size_t{16} * 1024u * 1024u) * 4u;
                    pcm16.reserve(cap_bytes);
                    std::vector<int> pred(ch, 0);
                    std::vector<int> sidx(ch, 0);
                    for (size_t b = 0; b < n_blocks; ++b) {
                        const uint8_t *bp = dptr + b * ba;
                        for (uint16_t c = 0; c < ch; ++c) {
                            pred[c] = static_cast<int16_t>(rd_le16(bp + static_cast<size_t>(c) * 4u));
                            sidx[c] = std::clamp<int>(bp[static_cast<size_t>(c) * 4u + 2u], 0, 88);
                            push_le16(pcm16, static_cast<uint16_t>(static_cast<int16_t>(pred[c])));
                        }
                        size_t boff = static_cast<size_t>(hdr_bytes);
                        while (static_cast<size_t>(ba) - boff >= static_cast<size_t>(hdr_bytes)) {
                            int16_t sub_s[8][32]{};
                            for (uint16_t c = 0; c < ch; ++c) {
                                for (size_t k = 0; k < 4u; ++k) {
                                    uint8_t const byte = bp[boff + static_cast<size_t>(c) * 4u + k];
                                    sub_s[k * 2u][c] = ima_decode_nibble(byte & 0x0Fu, pred[c], sidx[c]);
                                    sub_s[k * 2u + 1u][c] = ima_decode_nibble((byte >> 4) & 0x0Fu, pred[c], sidx[c]);
                                }
                            }
                            for (int s = 0; s < 8; ++s) {
                                for (uint16_t c = 0; c < ch; ++c) {
                                    push_le16(pcm16, static_cast<uint16_t>(sub_s[s][c]));
                                }
                            }
                            boff += static_cast<size_t>(hdr_bytes);
                        }
                    }
                    out.num_frames = pcm16.size() / (static_cast<size_t>(ch) * 2u);
                    out.wav_pcm = std::move(pcm16);
                    return out;
                }
                if (eff_tag == 0x0002u) {
                    // Microsoft ADPCM (0x0002) -> 16-bit PCM.
                    if (ch > 2u || static_cast<uint32_t>(ba) < 7u * static_cast<uint32_t>(ch)) {
                        throw std::runtime_error("Unsupported MS-ADPCM WAV layout");
                    }
                    static constexpr int kAdaptTable[16] = {230, 230, 230, 230, 307, 409, 512, 614,
                                                            768, 614, 512, 409, 307, 230, 230, 230};
                    int coeff1[16] = {256, 512, 0, 192, 240, 460, 392};
                    int coeff2[16] = {0, -256, 0, 64, 0, -208, -232};
                    int num_coeff = 7;
                    if (fmt_extra.size() >= 4u) {
                        num_coeff = std::clamp<int>(rd_le16(fmt_extra.data() + 2u), 1, 16);
                        if (fmt_extra.size() >= size_t{4} + static_cast<size_t>(num_coeff) * 4u) {
                            for (int k = 0; k < num_coeff; ++k) {
                                coeff1[k] =
                                    static_cast<int16_t>(rd_le16(fmt_extra.data() + 4u + static_cast<size_t>(k * 4)));
                                coeff2[k] =
                                    static_cast<int16_t>(rd_le16(fmt_extra.data() + 6u + static_cast<size_t>(k * 4)));
                            }
                        }
                    }
                    out.kind = PcmKind::Int16;
                    size_t const n_blocks = dlen / ba;
                    std::vector<uint8_t> pcm16;
                    size_t const cap_bytes = std::min<size_t>(dlen, size_t{16} * 1024u * 1024u) * 4u;
                    pcm16.reserve(cap_bytes);
                    for (size_t b = 0; b < n_blocks; ++b) {
                        const uint8_t *bp = dptr + b * ba;
                        int bpred[2]{}, delta[2]{}, s1[2]{}, s2[2]{};
                        size_t o = 0;
                        for (uint16_t c = 0; c < ch; ++c) bpred[c] = std::clamp<int>(bp[o++], 0, num_coeff - 1);
                        for (uint16_t c = 0; c < ch; ++c) {
                            delta[c] = static_cast<int16_t>(rd_le16(bp + o));
                            o += 2u;
                        }
                        for (uint16_t c = 0; c < ch; ++c) {
                            s1[c] = static_cast<int16_t>(rd_le16(bp + o));
                            o += 2u;
                        }
                        for (uint16_t c = 0; c < ch; ++c) {
                            s2[c] = static_cast<int16_t>(rd_le16(bp + o));
                            o += 2u;
                        }
                        for (uint16_t c = 0; c < ch; ++c)
                            push_le16(pcm16, static_cast<uint16_t>(static_cast<int16_t>(s2[c])));
                        for (uint16_t c = 0; c < ch; ++c)
                            push_le16(pcm16, static_cast<uint16_t>(static_cast<int16_t>(s1[c])));
                        uint16_t cur_c = 0;
                        for (; o < ba; ++o) {
                            uint8_t const byte = bp[o];
                            for (int shift : {4, 0}) {
                                uint8_t const u4 = (byte >> shift) & 0x0Fu;
                                int const snib = (u4 >= 8u) ? (static_cast<int>(u4) - 16) : static_cast<int>(u4);
                                int64_t const pred_base = (static_cast<int64_t>(s1[cur_c]) * coeff1[bpred[cur_c]] +
                                                           static_cast<int64_t>(s2[cur_c]) * coeff2[bpred[cur_c]]) /
                                                          256;
                                int const pred = static_cast<int>(std::clamp<int64_t>(
                                    pred_base + static_cast<int64_t>(snib) * delta[cur_c], -32768, 32767));
                                s2[cur_c] = s1[cur_c];
                                s1[cur_c] = pred;
                                // Clamp step size to [16, INT_MAX / 768] matching FFmpeg libavcodec/adpcm.c
                                // so kAdaptTable[u4] * delta and snib * delta cannot overflow signed 32-bit int.
                                constexpr int64_t kMaxMsAdpcmDelta =
                                    static_cast<int64_t>(std::numeric_limits<int>::max() / 768);
                                int64_t const next_delta = (static_cast<int64_t>(kAdaptTable[u4]) * delta[cur_c]) / 256;
                                delta[cur_c] = static_cast<int>(std::clamp<int64_t>(next_delta, 16, kMaxMsAdpcmDelta));
                                push_le16(pcm16, static_cast<uint16_t>(static_cast<int16_t>(pred)));
                                cur_c = static_cast<uint16_t>((cur_c + 1u) % ch);
                            }
                        }
                    }
                    out.num_frames = pcm16.size() / (static_cast<size_t>(ch) * 2u);
                    out.wav_pcm = std::move(pcm16);
                    return out;
                }
                throw std::runtime_error("Unsupported compressed WAV format tag");
            }

            if (!br.has_u64(csz)) break;
            auto body = br.read_span_u64(csz, "Truncated WAV chunk");
            if (std::memcmp(cid.data(), "ds64", 4) == 0 && body.size() >= 28u) {
                ds64_data_sz = rd_le64(body.data() + 8u);
                got_ds64 = true;
            } else if (std::memcmp(cid.data(), "fmt ", 4) == 0 && body.size() >= 16u) {
                const uint8_t *f = body.data();
                fmt_tag = rd_le16(f);
                ch = rd_le16(f + 2u);
                sr = rd_le32(f + 4u);
                ba = rd_le16(f + 12u);
                bps = rd_le16(f + 14u);
                if (ch == 0u || ch > 32u) {
                    throw std::runtime_error("Invalid WAV channel count");
                }
                if (body.size() > 18u) {
                    uint16_t const cb = rd_le16(f + 16u);
                    size_t const avail = std::min<size_t>(cb, body.size() - 18u);
                    fmt_extra.assign(f + 18u, f + 18u + avail);
                    if (fmt_tag == 0xFFFEu && avail >= 22u) {
                        ch_mask = rd_le32(fmt_extra.data() + 2u);
                    }
                }
                got_fmt = true;
            }
            if ((csz & 1ULL) != 0ULL && !br.eof()) {
                br.skip(1u, "Truncated WAV pad byte");
            }
        }
        throw std::runtime_error("WAV file missing data chunk");
    }

    // Write G.711 (ulaw/alaw) or IMA-ADPCM WAV when --out-codec=ulaw|alaw|adpcm on .wav.
    void write_compressed_wav_stream(std::ostream &os, const DecodedAudio &a, const std::string &codec) {
        std::string const c = to_lower_ascii(codec);
        uint64_t const total_samples = a.num_frames * a.channels;
        if (c == "ulaw" || c == "mulaw" || c == "alaw") {
            bool const is_alaw = (c == "alaw");
            uint16_t const tag = is_alaw ? 6u : 7u;
            std::vector<uint8_t> enc(static_cast<size_t>(total_samples));
            size_t k = 0;
            for (uint64_t f = 0; f < a.num_frames; ++f) {
                for (uint16_t ch = 0; ch < a.channels; ++ch) {
                    int16_t const s16 = static_cast<int16_t>(read_int_sample(a, f, ch, 16));
                    enc[k++] = is_alaw ? s16_to_alaw(s16) : s16_to_ulaw(s16);
                }
            }
            std::vector<uint8_t> h;
            auto p4 = [&](const char *s) { h.insert(h.end(), s, s + 4); };
            uint32_t const dsz = static_cast<uint32_t>(enc.size());
            uint32_t const rsz = 4u + 26u + 12u + 8u + dsz + (dsz & 1u);
            p4("RIFF");
            push_le32(h, rsz);
            p4("WAVE");
            p4("fmt ");
            push_le32(h, 18u);
            push_le16(h, tag);
            push_le16(h, a.channels);
            push_le32(h, a.sample_rate);
            push_le32(h, a.sample_rate * a.channels);
            push_le16(h, a.channels);
            push_le16(h, 8u);
            push_le16(h, 0u); // cbSize = 0
            p4("fact");
            push_le32(h, 4u);
            push_le32(h, static_cast<uint32_t>(a.num_frames));
            p4("data");
            push_le32(h, dsz);
            os.write(reinterpret_cast<const char *>(h.data()), static_cast<std::streamsize>(h.size()));
            if (!enc.empty()) {
                os.write(reinterpret_cast<const char *>(enc.data()), static_cast<std::streamsize>(enc.size()));
                if ((dsz & 1u) != 0u) {
                    char const pad = 0;
                    os.write(&pad, 1);
                }
            }
            return;
        }
        if (c == "adpcm" || c == "ima" || c == "ima_adpcm") {
            uint16_t const ch = a.channels;
            uint16_t const spb = 505u; // 1 header sample + 63 * 8 nibble samples = 505 samples/block
            uint16_t const ba = static_cast<uint16_t>(4u * ch + 63u * 4u * ch);
            std::vector<int> pred(ch, 0);
            std::vector<int> sidx(ch, 0);
            std::vector<uint8_t> blocks;
            uint64_t pos = 0;
            while (pos < a.num_frames) {
                size_t const boff = blocks.size();
                blocks.resize(boff + ba, 0u);
                uint8_t *bp = blocks.data() + boff;
                for (uint16_t ch_i = 0; ch_i < ch; ++ch_i) {
                    int16_t const s0 = static_cast<int16_t>(read_int_sample(a, pos, ch_i, 16));
                    pred[ch_i] = s0;
                    size_t const coff = static_cast<size_t>(ch_i) * 4u;
                    wr_le16(bp + coff, static_cast<uint16_t>(s0));
                    bp[coff + 2u] = static_cast<uint8_t>(sidx[ch_i]);
                    bp[coff + 3u] = 0u;
                }
                ++pos;
                for (int g = 0; g < 63; ++g) {
                    uint8_t *gp = bp + (size_t{4} * ch) + static_cast<size_t>(g) * 4u * ch;
                    for (uint16_t ch_i = 0; ch_i < ch; ++ch_i) {
                        for (int k = 0; k < 4; ++k) {
                            uint64_t const f0 = pos + static_cast<uint64_t>(g * 8 + k * 2);
                            uint64_t const f1 = f0 + 1ULL;
                            int16_t const v0 = (f0 < a.num_frames)
                                                   ? static_cast<int16_t>(read_int_sample(a, f0, ch_i, 16))
                                                   : int16_t{0};
                            int16_t const v1 = (f1 < a.num_frames)
                                                   ? static_cast<int16_t>(read_int_sample(a, f1, ch_i, 16))
                                                   : int16_t{0};
                            uint8_t const n0 = ima_encode_sample(v0, pred[ch_i], sidx[ch_i]);
                            uint8_t const n1 = ima_encode_sample(v1, pred[ch_i], sidx[ch_i]);
                            gp[static_cast<size_t>(ch_i) * 4u + static_cast<size_t>(k)] =
                                static_cast<uint8_t>(n0 | (n1 << 4));
                        }
                    }
                }
                pos += 504ULL;
            }
            std::vector<uint8_t> h;
            auto p4 = [&](const char *s) { h.insert(h.end(), s, s + 4); };
            uint32_t const dsz = static_cast<uint32_t>(blocks.size());
            uint32_t const br = static_cast<uint32_t>((static_cast<uint64_t>(a.sample_rate) * ba) / spb);
            uint32_t const rsz = 4u + 28u + 12u + 8u + dsz;
            p4("RIFF");
            push_le32(h, rsz);
            p4("WAVE");
            p4("fmt ");
            push_le32(h, 20u);
            push_le16(h, 0x0011u);
            push_le16(h, ch);
            push_le32(h, a.sample_rate);
            push_le32(h, br);
            push_le16(h, ba);
            push_le16(h, 4u);
            push_le16(h, 2u);
            push_le16(h, spb);
            p4("fact");
            push_le32(h, 4u);
            push_le32(h, static_cast<uint32_t>(a.num_frames));
            p4("data");
            push_le32(h, dsz);
            os.write(reinterpret_cast<const char *>(h.data()), static_cast<std::streamsize>(h.size()));
            if (!blocks.empty()) {
                os.write(reinterpret_cast<const char *>(blocks.data()), static_cast<std::streamsize>(blocks.size()));
            }
            return;
        }
        throw std::runtime_error("Unsupported WAV --out-codec '" + codec + "' (expected pcm, ulaw, alaw, or adpcm)");
    }

    // =====================================================================
    // Native Apple AIFF / AIFF-C, Sony Wave64, Apple CAF, Sun AU & Raw I/O
    // =====================================================================
    DecodedAudio decode_aiff_bytes(const uint8_t *data, size_t size) {
        takx::ByteReader br(data, size);
        if (!br.has(12u) || !br.match_bytes("FORM", 4u)) {
            throw std::runtime_error("Invalid AIFF/AIFC header");
        }
        br.skip(8u, "Invalid AIFF/AIFC header");
        if (!br.match_bytes("AIFF", 4u) && !br.match_bytes("AIFC", 4u)) {
            throw std::runtime_error("Invalid AIFF/AIFC header");
        }
        bool const is_aifc = br.match_bytes("AIFC", 4u);
        br.skip(4u, "Invalid AIFF/AIFC header");

        bool got_comm = false;
        uint16_t ch = 0, bps = 0;
        uint32_t n_frames = 0, sr = 44100;
        std::string comp = "NONE";
        const uint8_t *ssnd_ptr = nullptr;
        size_t ssnd_len = 0;

        while (br.has(8u)) {
            auto cid = br.read_span(4u, "Truncated AIFF chunk header");
            uint32_t const csz = br.read_u32_be("Truncated AIFF chunk header");
            if (!br.has(static_cast<size_t>(csz))) break;
            auto body = br.read_span(static_cast<size_t>(csz), "Truncated AIFF chunk body");
            if (std::memcmp(cid.data(), "COMM", 4) == 0 && body.size() >= 18u) {
                ch = rd_be16(body.data());
                if (ch == 0u || ch > 32u) throw std::runtime_error("Invalid AIFF channel count");
                n_frames = rd_be32(body.data() + 2u);
                bps = rd_be16(body.data() + 6u);
                double const fs = decode_apple_ext80(body.data() + 8u);
                sr = (fs >= 1.0 && fs <= 768000.0) ? static_cast<uint32_t>(std::llround(fs)) : 44100u;
                if (is_aifc && body.size() >= 22u) {
                    comp.assign(reinterpret_cast<const char *>(body.data() + 18u), 4u);
                }
                got_comm = true;
            } else if (std::memcmp(cid.data(), "SSND", 4) == 0 && body.size() >= 8u) {
                uint32_t const offset = rd_be32(body.data());
                if (static_cast<size_t>(offset) > body.size() - 8u) {
                    throw std::runtime_error("Invalid AIFF SSND offset");
                }
                ssnd_ptr = body.data() + 8u + static_cast<size_t>(offset);
                ssnd_len = body.size() - 8u - static_cast<size_t>(offset);
            }
            if ((csz & 1u) != 0u && !br.eof()) {
                br.skip(1u, "Truncated AIFF pad byte");
            }
        }
        if (!got_comm || ssnd_ptr == nullptr || ch == 0u || ch > 32u) {
            throw std::runtime_error("Incomplete AIFF/AIFC file (missing COMM or SSND)");
        }

        DecodedAudio out;
        out.sample_rate = sr;
        out.channels = ch;
        std::string const cl = to_lower_ascii(comp);

        if (cl == "ulaw" || cl == "alaw") {
            bool const al = (cl == "alaw");
            out.kind = PcmKind::Int16;
            out.num_frames = std::min<uint64_t>(n_frames, ssnd_len / ch);
            out.wav_pcm.resize(static_cast<size_t>(out.num_frames) * ch * 2u);
            for (size_t i = 0; i < static_cast<size_t>(out.num_frames) * ch; ++i) {
                int16_t const s = al ? alaw_to_s16(ssnd_ptr[i]) : ulaw_to_s16(ssnd_ptr[i]);
                wr_le16(out.wav_pcm.data() + i * 2u, static_cast<uint16_t>(s));
            }
            return out;
        }
        if (cl == "fl32" || cl == "fl64") {
            bool const f64 = (cl == "fl64");
            size_t const sb = f64 ? 8u : 4u;
            out.kind = f64 ? PcmKind::Float64 : PcmKind::Float32;
            out.num_frames =
                std::min<uint64_t>(n_frames, ssnd_len / (static_cast<size_t>(ch) * static_cast<size_t>(sb)));
            out.wav_pcm.resize(static_cast<size_t>(out.num_frames) * ch * sb);
            size_t const tot = static_cast<size_t>(out.num_frames) * ch;
            for (size_t i = 0; i < tot; ++i) {
                if (f64)
                    wr_le64(out.wav_pcm.data() + i * 8u, rd_be64(ssnd_ptr + i * 8u));
                else
                    wr_le32(out.wav_pcm.data() + i * 4u, rd_be32(ssnd_ptr + i * 4u));
            }
            return out;
        }

        bool const le = (cl == "sowt");
        bool const u8_raw = (cl == "raw ");
        if (!le && !u8_raw && cl != "none" && cl != "twos") {
            throw std::runtime_error("Unsupported AIFC compression type: " + comp);
        }
        uint16_t const sb = static_cast<uint16_t>((bps + 7u) / 8u);
        if (sb < 1u || sb > 4u) throw std::runtime_error("Unsupported AIFF sample width");
        out.kind =
            (sb == 1u) ? PcmKind::Int8 : ((sb == 2u) ? PcmKind::Int16 : ((sb == 3u) ? PcmKind::Int24 : PcmKind::Int32));
        out.num_frames = std::min<uint64_t>(n_frames, ssnd_len / (static_cast<size_t>(ch) * static_cast<size_t>(sb)));
        size_t const tot = static_cast<size_t>(out.num_frames) * ch;
        out.wav_pcm.resize(tot * sb);
        for (size_t i = 0; i < tot; ++i) {
            const uint8_t *sp = ssnd_ptr + i * sb;
            uint8_t *dp = out.wav_pcm.data() + i * sb;
            if (sb == 1u) {
                dp[0] = u8_raw ? sp[0] : static_cast<uint8_t>(sp[0] ^ 0x80u);
            } else if (le) {
                std::memcpy(dp, sp, sb);
            } else {
                for (uint16_t b = 0; b < sb; ++b) dp[b] = sp[sb - 1u - b];
            }
        }
        return out;
    }

    void write_aiff_stream(std::ostream &os, const DecodedAudio &a, const std::string &out_codec, bool force_aifc) {
        std::string const oc = to_lower_ascii(out_codec);
        bool const use_ulaw = (oc == "ulaw" || oc == "mulaw");
        bool const use_alaw = (oc == "alaw");
        bool const is_flt = (!use_ulaw && !use_alaw) && (a.kind == PcmKind::Float32 || a.kind == PcmKind::Float64);
        bool const aifc = force_aifc || is_flt || use_ulaw || use_alaw;

        std::vector<uint8_t> ssnd_body;
        uint16_t comm_bps = pcm_kind_bits(a.kind);
        const char *comp_id = "NONE";

        if (use_ulaw || use_alaw) {
            comm_bps = 16u;
            comp_id = use_alaw ? "alaw" : "ulaw";
            ssnd_body.resize(static_cast<size_t>(a.num_frames) * a.channels);
            size_t k = 0;
            for (uint64_t f = 0; f < a.num_frames; ++f) {
                for (uint16_t c = 0; c < a.channels; ++c) {
                    int16_t const s16 = static_cast<int16_t>(read_int_sample(a, f, c, 16));
                    ssnd_body[k++] = use_alaw ? s16_to_alaw(s16) : s16_to_ulaw(s16);
                }
            }
        } else if (is_flt) {
            comp_id = (a.kind == PcmKind::Float64) ? "fl64" : "fl32";
            size_t const sb = (a.kind == PcmKind::Float64) ? 8u : 4u;
            size_t const tot = static_cast<size_t>(a.num_frames) * a.channels;
            ssnd_body.resize(tot * sb);
            for (size_t i = 0; i < tot; ++i) {
                if (sb == 8u)
                    wr_be64(ssnd_body.data() + i * 8u, rd_le64(a.wav_pcm.data() + i * 8u));
                else
                    wr_be32(ssnd_body.data() + i * 4u, rd_le32(a.wav_pcm.data() + i * 4u));
            }
        } else {
            size_t const sb = comm_bps / 8u;
            size_t const tot = static_cast<size_t>(a.num_frames) * a.channels;
            ssnd_body.resize(tot * sb);
            for (size_t i = 0; i < tot; ++i) {
                const uint8_t *sp = a.wav_pcm.data() + i * sb;
                uint8_t *dp = ssnd_body.data() + i * sb;
                if (sb == 1u)
                    dp[0] = static_cast<uint8_t>(sp[0] ^ 0x80u);
                else
                    for (size_t b = 0; b < sb; ++b) dp[b] = sp[sb - 1u - b];
            }
        }

        std::vector<uint8_t> comm;
        push_be16(comm, a.channels);
        push_be32(comm, static_cast<uint32_t>(a.num_frames));
        push_be16(comm, comm_bps);
        uint8_t sr80[10]{};
        encode_apple_ext80(static_cast<double>(a.sample_rate), sr80);
        comm.insert(comm.end(), sr80, sr80 + 10u);
        if (aifc) {
            comm.insert(comm.end(), comp_id, comp_id + 4u);
            comm.push_back(0u); // empty Pascal string
            comm.push_back(0u); // pad to even
        }

        uint32_t const fver_total = aifc ? 12u : 0u;
        uint32_t const comm_total = 8u + static_cast<uint32_t>(comm.size());
        uint32_t const ssnd_sz = 8u + static_cast<uint32_t>(ssnd_body.size());
        uint32_t const ssnd_total = 8u + ssnd_sz + (ssnd_sz & 1u);
        uint32_t const form_sz = 4u + fver_total + comm_total + ssnd_total;

        std::vector<uint8_t> hdr;
        auto p4 = [&](const char *s) { hdr.insert(hdr.end(), s, s + 4); };
        p4("FORM");
        push_be32(hdr, form_sz);
        p4(aifc ? "AIFC" : "AIFF");
        if (aifc) {
            p4("FVER");
            push_be32(hdr, 4u);
            push_be32(hdr, 0xA2805140u);
        }
        p4("COMM");
        push_be32(hdr, static_cast<uint32_t>(comm.size()));
        hdr.insert(hdr.end(), comm.begin(), comm.end());
        p4("SSND");
        push_be32(hdr, ssnd_sz);
        push_be32(hdr, 0u); // offset
        push_be32(hdr, 0u); // blockSize

        os.write(reinterpret_cast<const char *>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
        if (!ssnd_body.empty()) {
            os.write(reinterpret_cast<const char *>(ssnd_body.data()), static_cast<std::streamsize>(ssnd_body.size()));
            if ((ssnd_body.size() & 1u) != 0u) {
                char const pad = 0;
                os.write(&pad, 1);
            }
        }
        if (!os) throw std::runtime_error("Failed writing AIFF/AIFC stream");
    }

    // Sony Wave64 (.w64) GUIDs
    constexpr uint8_t kW64GuidRiff[16] = {'r',  'i',  'f',  'f',  0x2E, 0x91, 0xCF, 0x11,
                                          0xA5, 0xD6, 0x28, 0xDB, 0x04, 0xC1, 0x00, 0x00};
    constexpr uint8_t kW64GuidWave[16] = {'w',  'a',  'v',  'e',  0xF3, 0xAC, 0xD3, 0x11,
                                          0x8C, 0xD1, 0x00, 0xC0, 0x4F, 0x8E, 0xDB, 0x8A};
    constexpr uint8_t kW64GuidFmt[16] = {'f',  'm',  't',  ' ',  0xF3, 0xAC, 0xD3, 0x11,
                                         0x8C, 0xD1, 0x00, 0xC0, 0x4F, 0x8E, 0xDB, 0x8A};
    constexpr uint8_t kW64GuidData[16] = {'d',  'a',  't',  'a',  0xF3, 0xAC, 0xD3, 0x11,
                                          0x8C, 0xD1, 0x00, 0xC0, 0x4F, 0x8E, 0xDB, 0x8A};

    DecodedAudio decode_w64_bytes(const uint8_t *data, size_t size) {
        takx::ByteReader br(data, size);
        if (!br.has(40u) || !br.match_bytes(kW64GuidRiff, 16u)) {
            throw std::runtime_error("Invalid Sony Wave64 (.w64) header");
        }
        br.skip(24u, "Invalid Sony Wave64 (.w64) header");
        if (!br.match_bytes(kW64GuidWave, 16u)) {
            throw std::runtime_error("Invalid Sony Wave64 (.w64) header");
        }
        br.skip(16u, "Invalid Sony Wave64 (.w64) header");

        bool got_fmt = false;
        uint16_t fmt_tag = 0, ch = 0, ba = 0, bps = 0;
        uint32_t sr = 0, mask = 0;
        while (br.has(24u)) {
            size_t const chunk_start = br.pos();
            auto guid = br.read_span(16u, "Truncated Wave64 chunk header");
            uint64_t const csz = br.read_u64_le("Truncated Wave64 chunk header");
            if (csz < 24ULL) break;
            uint64_t const body = csz - 24ULL;
            if (std::memcmp(guid.data(), kW64GuidFmt, 16) == 0) {
                if (body < 16ULL || !br.has(16u)) {
                    throw std::runtime_error("Truncated Wave64 fmt chunk");
                }
                const uint8_t *f = br.cur();
                fmt_tag = rd_le16(f);
                ch = rd_le16(f + 2u);
                sr = rd_le32(f + 4u);
                ba = rd_le16(f + 12u);
                bps = rd_le16(f + 14u);
                if (fmt_tag == 0xFFFEu) {
                    if (body < 40ULL || !br.has(40u)) {
                        throw std::runtime_error("Truncated Wave64 WAVEFORMATEXTENSIBLE fmt chunk");
                    }
                    mask = rd_le32(f + 20u);
                    fmt_tag = rd_le16(f + 24u);
                }
                if (ch == 0u || ch > 32u || sr == 0u) {
                    throw std::runtime_error("Invalid Wave64 channel count or sample rate");
                }
                if (fmt_tag != 1u && fmt_tag != 3u) {
                    throw std::runtime_error("Unsupported Wave64 format tag");
                }
                if (fmt_tag == 3u) {
                    if (bps != 32u && bps != 64u) throw std::runtime_error("Unsupported Wave64 float bit depth");
                } else {
                    if (bps != 8u && bps != 16u && bps != 24u && bps != 32u) {
                        throw std::runtime_error("Unsupported Wave64 PCM bit depth");
                    }
                }
                uint32_t const expected_ba = static_cast<uint32_t>(ch) * static_cast<uint32_t>(bps / 8u);
                if (ba == 0u || static_cast<uint32_t>(ba) != expected_ba) {
                    throw std::runtime_error("Invalid Wave64 block_align");
                }
                got_fmt = true;
            } else if (std::memcmp(guid.data(), kW64GuidData, 16) == 0) {
                if (!got_fmt || ba == 0u) throw std::runtime_error("Wave64 data before fmt");
                uint64_t const avail_u64 = std::min<uint64_t>(body, static_cast<uint64_t>(br.remaining()));
                auto dspan = br.read_span_u64(avail_u64, "Truncated Wave64 data");
                DecodedAudio out;
                out.sample_rate = sr;
                out.channels = ch;
                out.channel_mask = mask;
                if (fmt_tag == 3u) {
                    out.kind = (bps == 64u) ? PcmKind::Float64 : PcmKind::Float32;
                } else {
                    out.kind = (bps == 8u)
                                   ? PcmKind::Int8
                                   : ((bps == 16u) ? PcmKind::Int16 : ((bps == 24u) ? PcmKind::Int24 : PcmKind::Int32));
                }
                out.num_frames = dspan.size() / ba;
                out.wav_pcm.assign(dspan.data(), dspan.data() + static_cast<size_t>(out.num_frames) * ba);
                return out;
            }
            uint64_t const rem_from_chunk = static_cast<uint64_t>(size - chunk_start);
            if (csz > rem_from_chunk) break;
            uint64_t const rem_after = rem_from_chunk - csz;
            uint64_t const pad = (8ULL - (csz & 7ULL)) & 7ULL;
            if (pad > rem_after) break;
            br.seek(chunk_start + static_cast<size_t>(csz + pad), "Wave64 chunk seek out of bounds");
        }
        throw std::runtime_error("Wave64 file missing data chunk");
    }

    void write_w64_stream(std::ostream &os, const DecodedAudio &a) {
        uint16_t const bps = pcm_kind_bits(a.kind);
        uint16_t const ba = static_cast<uint16_t>(a.channels * (bps / 8u));
        bool const is_flt = (a.kind == PcmKind::Float32 || a.kind == PcmKind::Float64);
        bool const ext = (a.channels > 2u || a.channel_mask != 0u);
        uint64_t const fmt_body = ext ? 40ULL : 16ULL;
        uint64_t const fmt_chunk = 24ULL + fmt_body; // 40 or 64 -> already 8-byte aligned.
        uint64_t const data_body = a.wav_pcm.size();
        uint64_t const data_chunk = 24ULL + data_body;
        uint64_t const data_pad = ((data_chunk + 7ULL) & ~7ULL) - data_chunk;
        uint64_t const riff_total =
            40ULL + fmt_chunk + data_chunk; // FFmpeg w64 convention: exact unpadded end on final chunk

        std::vector<uint8_t> h;
        h.insert(h.end(), kW64GuidRiff, kW64GuidRiff + 16);
        push_le64(h, riff_total + data_pad);
        h.insert(h.end(), kW64GuidWave, kW64GuidWave + 16);
        h.insert(h.end(), kW64GuidFmt, kW64GuidFmt + 16);
        push_le64(h, fmt_chunk);
        push_le16(h, ext ? 0xFFFEu : (is_flt ? 3u : 1u));
        push_le16(h, a.channels);
        push_le32(h, a.sample_rate);
        push_le32(h, a.sample_rate * static_cast<uint32_t>(ba));
        push_le16(h, ba);
        push_le16(h, bps);
        if (ext) {
            push_le16(h, 22u);
            push_le16(h, bps);
            push_le32(h, a.channel_mask);
            static constexpr uint8_t kGuidPcm[16] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                                     0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
            static constexpr uint8_t kGuidFloat[16] = {0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                                       0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
            const uint8_t *g = is_flt ? kGuidFloat : kGuidPcm;
            h.insert(h.end(), g, g + 16);
        }
        h.insert(h.end(), kW64GuidData, kW64GuidData + 16);
        push_le64(h, data_chunk);
        os.write(reinterpret_cast<const char *>(h.data()), static_cast<std::streamsize>(h.size()));
        if (!a.wav_pcm.empty()) {
            os.write(reinterpret_cast<const char *>(a.wav_pcm.data()), static_cast<std::streamsize>(a.wav_pcm.size()));
            if (data_pad > 0ULL) {
                uint8_t const zeros[8]{};
                os.write(reinterpret_cast<const char *>(zeros), static_cast<std::streamsize>(data_pad));
            }
        }
    }

    // Apple Core Audio Format (.caf)
    DecodedAudio decode_caf_bytes(const uint8_t *data, size_t size) {
        takx::ByteReader br(data, size);
        if (!br.has(8u) || !br.match_bytes("caff", 4u)) {
            throw std::runtime_error("Invalid Apple CAF header");
        }
        br.skip(4u, "Invalid Apple CAF header");
        if (br.read_u16_be("Invalid Apple CAF header") != 1u) {
            throw std::runtime_error("Invalid Apple CAF header");
        }
        br.skip(2u, "Invalid Apple CAF header");

        bool got_desc = false;
        uint32_t sr = 44100, flags = 0, bpp = 0, ch = 0, bpc = 0;
        std::string fmt_id;
        while (br.has(12u)) {
            auto ctype = br.read_span(4u, "Truncated CAF chunk header");
            int64_t const csz = br.read_i64_be("Truncated CAF chunk header");
            size_t const body_len = (csz < 0) ? br.remaining()
                                              : static_cast<size_t>(std::min<uint64_t>(
                                                    static_cast<uint64_t>(csz), static_cast<uint64_t>(br.remaining())));
            auto body = br.read_span(body_len, "Truncated CAF chunk body");
            if (std::memcmp(ctype.data(), "desc", 4) == 0 && body.size() >= 32u) {
                double const fs = std::bit_cast<double>(rd_be64(body.data()));
                sr = (fs >= 1.0 && fs <= 768000.0) ? static_cast<uint32_t>(std::llround(fs)) : 44100u;
                fmt_id.assign(reinterpret_cast<const char *>(body.data() + 8u), 4u);
                flags = rd_be32(body.data() + 12u);
                bpp = rd_be32(body.data() + 16u);
                ch = rd_be32(body.data() + 24u);
                bpc = rd_be32(body.data() + 28u);
                if (ch == 0u || ch > 32u) throw std::runtime_error("Invalid CAF channel count");
                got_desc = true;
            } else if (std::memcmp(ctype.data(), "data", 4) == 0 && body.size() >= 4u) {
                if (!got_desc || ch == 0u || ch > 32u) throw std::runtime_error("CAF data before valid desc");
                const uint8_t *sp = body.data() + 4u;
                size_t const dlen = body.size() - 4u;
                DecodedAudio out;
                out.sample_rate = sr;
                out.channels = static_cast<uint16_t>(ch);
                if (fmt_id == "ulaw" || fmt_id == "alaw") {
                    bool const al = (fmt_id == "alaw");
                    out.kind = PcmKind::Int16;
                    out.num_frames = dlen / ch;
                    out.wav_pcm.resize(static_cast<size_t>(out.num_frames) * ch * 2u);
                    for (size_t i = 0; i < static_cast<size_t>(out.num_frames) * ch; ++i) {
                        wr_le16(out.wav_pcm.data() + i * 2u,
                                static_cast<uint16_t>(al ? alaw_to_s16(sp[i]) : ulaw_to_s16(sp[i])));
                    }
                    return out;
                }
                if (fmt_id != "lpcm") throw std::runtime_error("Unsupported CAF codec: " + fmt_id);
                bool const is_flt = (flags & 1u) != 0u;
                bool const is_le = (flags & 2u) != 0u;
                if (is_flt) {
                    if (bpc != 32u && bpc != 64u) throw std::runtime_error("Invalid CAF float bit depth");
                } else {
                    if (bpc != 8u && bpc != 16u && bpc != 24u && bpc != 32u) {
                        throw std::runtime_error("Invalid CAF lpcm bit depth");
                    }
                }
                size_t const sb = bpc / 8u;
                uint64_t const expected_bpp = static_cast<uint64_t>(ch) * static_cast<uint64_t>(sb);
                if (bpp == 0u || static_cast<uint64_t>(bpp) != expected_bpp) {
                    throw std::runtime_error("Invalid CAF bytes-per-packet");
                }
                out.kind = is_flt ? ((bpc == 64u) ? PcmKind::Float64 : PcmKind::Float32)
                                  : ((bpc == 8u) ? PcmKind::Int8
                                                 : ((bpc == 16u) ? PcmKind::Int16
                                                                 : ((bpc == 24u) ? PcmKind::Int24 : PcmKind::Int32)));
                out.num_frames = dlen / (ch * sb);
                size_t const tot = static_cast<size_t>(out.num_frames) * ch;
                out.wav_pcm.resize(tot * sb);
                for (size_t i = 0; i < tot; ++i) {
                    const uint8_t *src = sp + i * sb;
                    uint8_t *dst = out.wav_pcm.data() + i * sb;
                    if (sb == 1u)
                        dst[0] = static_cast<uint8_t>(src[0] ^ 0x80u); // CAF s8 -> WAV u8
                    else if (is_le)
                        std::memcpy(dst, src, sb);
                    else
                        for (size_t b = 0; b < sb; ++b) dst[b] = src[sb - 1u - b];
                }
                return out;
            }
            if (csz < 0) break;
        }
        throw std::runtime_error("CAF file missing data chunk");
    }

    void write_caf_stream(std::ostream &os, const DecodedAudio &a, const std::string &out_codec) {
        std::string const oc = to_lower_ascii(out_codec);
        bool const ul = (oc == "ulaw" || oc == "mulaw");
        bool const al = (oc == "alaw");
        std::vector<uint8_t> body;
        uint32_t flags = 0u;
        uint32_t bpc = pcm_kind_bits(a.kind);
        const char *fid = "lpcm";

        if (ul || al) {
            fid = al ? "alaw" : "ulaw";
            bpc = 8u;
            body.resize(static_cast<size_t>(a.num_frames) * a.channels);
            size_t k = 0;
            for (uint64_t f = 0; f < a.num_frames; ++f) {
                for (uint16_t c = 0; c < a.channels; ++c) {
                    int16_t const s16 = static_cast<int16_t>(read_int_sample(a, f, c, 16));
                    body[k++] = al ? s16_to_alaw(s16) : s16_to_ulaw(s16);
                }
            }
        } else {
            if (a.kind == PcmKind::Float32 || a.kind == PcmKind::Float64) flags |= 1u;
            flags |= 2u; // little-endian lpcm
            if (a.kind == PcmKind::Int8) {
                body.resize(a.wav_pcm.size());
                for (size_t i = 0; i < a.wav_pcm.size(); ++i) body[i] = static_cast<uint8_t>(a.wav_pcm[i] ^ 0x80u);
            } else {
                body = a.wav_pcm;
            }
        }

        uint32_t const bpp = static_cast<uint32_t>(a.channels) * (bpc / 8u);
        std::vector<uint8_t> h;
        auto p4 = [&](const char *s) { h.insert(h.end(), s, s + 4); };
        p4("caff");
        push_be16(h, 1u);
        push_be16(h, 0u);
        p4("desc");
        push_be64(h, 32ULL);
        push_be64(h, std::bit_cast<uint64_t>(static_cast<double>(a.sample_rate)));
        p4(fid);
        push_be32(h, flags);
        push_be32(h, bpp);
        push_be32(h, 1u);
        push_be32(h, a.channels);
        push_be32(h, bpc);
        p4("data");
        push_be64(h, 4ULL + body.size());
        push_be32(h, 0u); // mEditCount
        os.write(reinterpret_cast<const char *>(h.data()), static_cast<std::streamsize>(h.size()));
        if (!body.empty())
            os.write(reinterpret_cast<const char *>(body.data()), static_cast<std::streamsize>(body.size()));
    }

    // Sun / NeXT AU (.au / .snd)
    DecodedAudio decode_au_bytes(const uint8_t *data, size_t size) {
        takx::ByteReader br(data, size);
        if (!br.has(24u) || !br.match_bytes(".snd", 4u)) throw std::runtime_error("Invalid Sun/NeXT AU header");
        br.skip(4u, "Invalid Sun/NeXT AU header");
        uint32_t const doff = br.read_u32_be("Invalid Sun/NeXT AU header");
        uint32_t const dsz = br.read_u32_be("Invalid Sun/NeXT AU header");
        uint32_t const enc = br.read_u32_be("Invalid Sun/NeXT AU header");
        uint32_t const sr = br.read_u32_be("Invalid Sun/NeXT AU header");
        uint32_t const ch = br.read_u32_be("Invalid Sun/NeXT AU header");
        if (doff < 24u || static_cast<size_t>(doff) > size || ch == 0u || ch > 32u || sr == 0u) {
            throw std::runtime_error("Invalid AU header parameters");
        }
        br.seek(static_cast<size_t>(doff), "Invalid AU data offset");
        size_t const avail = (dsz == 0xFFFFFFFFu) ? br.remaining() : std::min<size_t>(dsz, br.remaining());
        auto dspan = br.read_span(avail, "Truncated AU data");
        const uint8_t *sp = dspan.data();
        DecodedAudio out;
        out.sample_rate = sr;
        out.channels = static_cast<uint16_t>(ch);
        if (enc == 1u || enc == 27u) {
            bool const al = (enc == 27u);
            out.kind = PcmKind::Int16;
            out.num_frames = avail / ch;
            out.wav_pcm.resize(static_cast<size_t>(out.num_frames) * ch * 2u);
            for (size_t i = 0; i < static_cast<size_t>(out.num_frames) * ch; ++i) {
                wr_le16(out.wav_pcm.data() + i * 2u,
                        static_cast<uint16_t>(al ? alaw_to_s16(sp[i]) : ulaw_to_s16(sp[i])));
            }
            return out;
        }
        size_t sb = 0u;
        if (enc == 2u) {
            sb = 1u;
            out.kind = PcmKind::Int8;
        } else if (enc == 3u) {
            sb = 2u;
            out.kind = PcmKind::Int16;
        } else if (enc == 4u) {
            sb = 3u;
            out.kind = PcmKind::Int24;
        } else if (enc == 5u) {
            sb = 4u;
            out.kind = PcmKind::Int32;
        } else if (enc == 6u) {
            sb = 4u;
            out.kind = PcmKind::Float32;
        } else if (enc == 7u) {
            sb = 8u;
            out.kind = PcmKind::Float64;
        } else
            throw std::runtime_error("Unsupported AU encoding code");

        out.num_frames = avail / (ch * sb);
        size_t const tot = static_cast<size_t>(out.num_frames) * ch;
        out.wav_pcm.resize(tot * sb);
        for (size_t i = 0; i < tot; ++i) {
            const uint8_t *s = sp + i * sb;
            uint8_t *d = out.wav_pcm.data() + i * sb;
            if (sb == 1u)
                d[0] = static_cast<uint8_t>(s[0] ^ 0x80u);
            else
                for (size_t b = 0; b < sb; ++b) d[b] = s[sb - 1u - b];
        }
        return out;
    }

    void write_au_stream(std::ostream &os, const DecodedAudio &a, const std::string &out_codec) {
        std::string const oc = to_lower_ascii(out_codec);
        bool const ul = (oc == "ulaw" || oc == "mulaw");
        bool const al = (oc == "alaw");
        uint32_t enc = 3u;
        std::vector<uint8_t> body;
        if (ul || al) {
            enc = al ? 27u : 1u;
            body.resize(static_cast<size_t>(a.num_frames) * a.channels);
            size_t k = 0;
            for (uint64_t f = 0; f < a.num_frames; ++f) {
                for (uint16_t c = 0; c < a.channels; ++c) {
                    int16_t const s16 = static_cast<int16_t>(read_int_sample(a, f, c, 16));
                    body[k++] = al ? s16_to_alaw(s16) : s16_to_ulaw(s16);
                }
            }
        } else {
            if (a.kind == PcmKind::Int8)
                enc = 2u;
            else if (a.kind == PcmKind::Int16)
                enc = 3u;
            else if (a.kind == PcmKind::Int24)
                enc = 4u;
            else if (a.kind == PcmKind::Int32)
                enc = 5u;
            else if (a.kind == PcmKind::Float32)
                enc = 6u;
            else
                enc = 7u;
            size_t const sb = pcm_kind_bits(a.kind) / 8u;
            size_t const tot = static_cast<size_t>(a.num_frames) * a.channels;
            body.resize(tot * sb);
            for (size_t i = 0; i < tot; ++i) {
                const uint8_t *s = a.wav_pcm.data() + i * sb;
                uint8_t *d = body.data() + i * sb;
                if (sb == 1u)
                    d[0] = static_cast<uint8_t>(s[0] ^ 0x80u);
                else
                    for (size_t b = 0; b < sb; ++b) d[b] = s[sb - 1u - b];
            }
        }
        uint8_t h[24]{'.', 's', 'n', 'd'};
        wr_be32(h + 4u, 24u);
        wr_be32(h + 8u, body.size() > 0xFFFFFFFEULL ? 0xFFFFFFFFu : static_cast<uint32_t>(body.size()));
        wr_be32(h + 12u, enc);
        wr_be32(h + 16u, a.sample_rate);
        wr_be32(h + 20u, a.channels);
        os.write(reinterpret_cast<const char *>(h), 24);
        if (!body.empty())
            os.write(reinterpret_cast<const char *>(body.data()), static_cast<std::streamsize>(body.size()));
    }

    // Raw Headerless Audio (.raw / .pcm / .ulaw / .alaw)
    DecodedAudio decode_raw_bytes(const uint8_t *data, size_t size, const RawAudioSpec &spec) {
        if (!spec.valid || spec.channels == 0u || spec.sample_rate == 0u) {
            throw std::runtime_error("Raw audio input requires --raw=<sr>:<ch>:<fmt> (e.g. --raw=44100:2:s16le)");
        }
        DecodedAudio out;
        out.sample_rate = spec.sample_rate;
        out.channels = spec.channels;
        if (spec.is_ulaw || spec.is_alaw) {
            out.kind = PcmKind::Int16;
            out.num_frames = size / spec.channels;
            out.wav_pcm.resize(static_cast<size_t>(out.num_frames) * spec.channels * 2u);
            for (size_t i = 0; i < static_cast<size_t>(out.num_frames) * spec.channels; ++i) {
                int16_t const s = spec.is_alaw ? alaw_to_s16(data[i]) : ulaw_to_s16(data[i]);
                wr_le16(out.wav_pcm.data() + i * 2u, static_cast<uint16_t>(s));
            }
            return out;
        }
        size_t const sb = spec.bits_per_sample / 8u;
        out.kind = spec.is_float
                       ? ((spec.bits_per_sample == 64u) ? PcmKind::Float64 : PcmKind::Float32)
                       : ((sb == 1u) ? PcmKind::Int8
                                     : ((sb == 2u) ? PcmKind::Int16 : ((sb == 3u) ? PcmKind::Int24 : PcmKind::Int32)));
        out.num_frames = size / (spec.channels * sb);
        size_t const tot = static_cast<size_t>(out.num_frames) * spec.channels;
        out.wav_pcm.resize(tot * sb);
        for (size_t i = 0; i < tot; ++i) {
            const uint8_t *s = data + i * sb;
            uint8_t *d = out.wav_pcm.data() + i * sb;
            if (sb == 1u) {
                d[0] = spec.is_unsigned ? s[0] : static_cast<uint8_t>(s[0] ^ 0x80u);
            } else if (!spec.big_endian) {
                std::memcpy(d, s, sb);
                if (spec.is_unsigned && !spec.is_float) d[sb - 1u] ^= 0x80u;
            } else {
                for (size_t b = 0; b < sb; ++b) d[b] = s[sb - 1u - b];
                if (spec.is_unsigned && !spec.is_float) d[sb - 1u] ^= 0x80u;
            }
        }
        return out;
    }

    void write_raw_stream(std::ostream &os, const DecodedAudio &a, const RawAudioSpec &spec, AudioFormat fmt) {
        if (fmt == AudioFormat::Ulaw || fmt == AudioFormat::Alaw || spec.is_ulaw || spec.is_alaw) {
            bool const al = (fmt == AudioFormat::Alaw || spec.is_alaw);
            std::vector<uint8_t> buf(static_cast<size_t>(a.num_frames) * a.channels);
            size_t k = 0;
            for (uint64_t f = 0; f < a.num_frames; ++f) {
                for (uint16_t c = 0; c < a.channels; ++c) {
                    int16_t const s16 = static_cast<int16_t>(read_int_sample(a, f, c, 16));
                    buf[k++] = al ? s16_to_alaw(s16) : s16_to_ulaw(s16);
                }
            }
            if (!buf.empty())
                os.write(reinterpret_cast<const char *>(buf.data()), static_cast<std::streamsize>(buf.size()));
            return;
        }
        if (!spec.valid) {
            if (!a.wav_pcm.empty()) {
                os.write(reinterpret_cast<const char *>(a.wav_pcm.data()),
                         static_cast<std::streamsize>(a.wav_pcm.size()));
            }
            return;
        }
        DecodedAudio conv = a;
        if (spec.is_float) {
            PcmKind const dst_k = (spec.bits_per_sample == 64u) ? PcmKind::Float64 : PcmKind::Float32;
            if (conv.kind != dst_k) {
                size_t const dst_b = (dst_k == PcmKind::Float64) ? 8u : 4u;
                std::vector<uint8_t> flt_pcm(static_cast<size_t>(conv.num_frames) * conv.channels * dst_b);
                uint8_t *dst = flt_pcm.data();
                for (uint64_t f = 0; f < conv.num_frames; ++f) {
                    for (uint16_t c = 0; c < conv.channels; ++c) {
                        double const d = read_norm_sample(conv, f, c);
                        if (dst_k == PcmKind::Float64) {
                            wr_le64(dst, std::bit_cast<uint64_t>(d));
                            dst += 8;
                        } else {
                            float const fv = static_cast<float>(d);
                            wr_le32(dst, std::bit_cast<uint32_t>(fv));
                            dst += 4;
                        }
                    }
                }
                conv.kind = dst_k;
                conv.wav_pcm = std::move(flt_pcm);
            }
        } else if (conv.kind == PcmKind::Float32 || conv.kind == PcmKind::Float64 ||
                   spec.bits_per_sample != pcm_kind_bits(conv.kind)) {
            convert_pcm_bits_in_place(conv, spec.bits_per_sample);
        }
        size_t const sb = pcm_kind_bits(conv.kind) / 8u;
        size_t const tot = static_cast<size_t>(conv.num_frames) * conv.channels;
        std::vector<uint8_t> out(tot * sb);
        for (size_t i = 0; i < tot; ++i) {
            const uint8_t *s = conv.wav_pcm.data() + i * sb;
            uint8_t *d = out.data() + i * sb;
            if (sb == 1u) {
                d[0] = spec.is_unsigned ? s[0] : static_cast<uint8_t>(s[0] ^ 0x80u);
            } else {
                uint8_t tmp[8]{};
                std::memcpy(tmp, s, sb);
                if (spec.is_unsigned && !spec.is_float) tmp[sb - 1u] ^= 0x80u;
                if (!spec.big_endian)
                    std::memcpy(d, tmp, sb);
                else
                    for (size_t b = 0; b < sb; ++b) d[b] = tmp[sb - 1u - b];
            }
        }
        if (!out.empty())
            os.write(reinterpret_cast<const char *>(out.data()), static_cast<std::streamsize>(out.size()));
    }

    bool probe_pcm_container_header(const std::string &path, AudioFormat fmt, AudioStreamHeader &out) {
        out = AudioStreamHeader{};
        std::ifstream ifs(path_from_utf8(path), std::ios::binary);
        if (!ifs) return false;

        if (fmt == AudioFormat::Wav || fmt == AudioFormat::Rf64) {
            uint8_t hdr[12]{};
            ifs.read(reinterpret_cast<char *>(hdr), 12);
            if (ifs.gcount() != 12) return false;
            if ((std::memcmp(hdr, "RIFF", 4) != 0 && std::memcmp(hdr, "RF64", 4) != 0) ||
                std::memcmp(hdr + 8u, "WAVE", 4) != 0) {
                return false;
            }
            for (;;) {
                uint8_t chdr[8]{};
                ifs.read(reinterpret_cast<char *>(chdr), 8);
                if (ifs.gcount() != 8) return false;
                uint32_t const csz = rd_le32(chdr + 4u);
                if (std::memcmp(chdr, "fmt ", 4) == 0) {
                    if (csz < 16u) return false;
                    uint8_t fbuf[40]{};
                    size_t const want = std::min<size_t>(csz, sizeof(fbuf));
                    ifs.read(reinterpret_cast<char *>(fbuf), static_cast<std::streamsize>(want));
                    if (static_cast<size_t>(ifs.gcount()) < 16u) return false;
                    uint16_t ftag = rd_le16(fbuf);
                    uint16_t const ch = rd_le16(fbuf + 2u);
                    uint32_t const sr = rd_le32(fbuf + 4u);
                    uint16_t const bps = rd_le16(fbuf + 14u);
                    if (ftag == 0xFFFEu) {
                        if (want < 40u || static_cast<size_t>(ifs.gcount()) < 40u) return false;
                        ftag = rd_le16(fbuf + 24u);
                    }
                    if ((ftag != 1u && ftag != 3u) || ch == 0u || ch > 32u || sr == 0u) return false;
                    bool const is_flt = (ftag == 3u);
                    if (is_flt ? (bps != 32u && bps != 64u) : (bps != 8u && bps != 16u && bps != 24u && bps != 32u)) {
                        return false;
                    }
                    out.valid = true;
                    out.sample_rate = sr;
                    out.channels = ch;
                    out.bits_per_sample = bps;
                    out.is_float = is_flt;
                    return true;
                }
                uint64_t const skip = static_cast<uint64_t>(csz) + static_cast<uint64_t>(csz & 1u);
                if (skip != 0u) ifs.seekg(static_cast<std::streamoff>(skip), std::ios::cur);
                if (!ifs) return false;
            }
        }

        if (fmt == AudioFormat::Wave64) {
            uint8_t hdr[40]{};
            ifs.read(reinterpret_cast<char *>(hdr), 40);
            if (ifs.gcount() != 40 || std::memcmp(hdr, kW64GuidRiff, 16) != 0 ||
                std::memcmp(hdr + 24u, kW64GuidWave, 16) != 0) {
                return false;
            }
            for (int iter = 0; iter < 256; ++iter) {
                std::streampos const chunk_pos = ifs.tellg();
                uint8_t chdr[24]{};
                ifs.read(reinterpret_cast<char *>(chdr), 24);
                if (ifs.gcount() != 24) return false;
                uint64_t const csz = rd_le64(chdr + 16u);
                if (csz < 24ULL) return false;
                uint64_t const body = csz - 24ULL;
                if (std::memcmp(chdr, kW64GuidFmt, 16) == 0) {
                    if (body < 16ULL) return false;
                    uint8_t fbuf[40]{};
                    size_t const want = static_cast<size_t>(std::min<uint64_t>(body, sizeof(fbuf)));
                    ifs.read(reinterpret_cast<char *>(fbuf), static_cast<std::streamsize>(want));
                    if (static_cast<size_t>(ifs.gcount()) < 16u) return false;
                    uint16_t ftag = rd_le16(fbuf);
                    uint16_t const ch = rd_le16(fbuf + 2u);
                    uint32_t const sr = rd_le32(fbuf + 4u);
                    uint16_t const bps = rd_le16(fbuf + 14u);
                    if (ftag == 0xFFFEu) {
                        if (want < 40u || static_cast<size_t>(ifs.gcount()) < 40u) return false;
                        ftag = rd_le16(fbuf + 24u);
                    }
                    if ((ftag != 1u && ftag != 3u) || ch == 0u || ch > 32u || sr == 0u) return false;
                    bool const is_flt = (ftag == 3u);
                    if (is_flt ? (bps != 32u && bps != 64u) : (bps != 8u && bps != 16u && bps != 24u && bps != 32u)) {
                        return false;
                    }
                    out.valid = true;
                    out.sample_rate = sr;
                    out.channels = ch;
                    out.bits_per_sample = bps;
                    out.is_float = is_flt;
                    return true;
                }
                uint64_t const pad = (8ULL - (csz & 7ULL)) & 7ULL;
                std::streamoff const chunk_off = static_cast<std::streamoff>(chunk_pos);
                if (chunk_off < 0 || csz > static_cast<uint64_t>(std::numeric_limits<std::streamoff>::max()) - pad ||
                    static_cast<uint64_t>(chunk_off) >
                        static_cast<uint64_t>(std::numeric_limits<std::streamoff>::max()) - (csz + pad)) {
                    return false;
                }
                ifs.seekg(chunk_off + static_cast<std::streamoff>(csz + pad), std::ios::beg);
                if (!ifs) return false;
            }
            return false;
        }

        if (fmt == AudioFormat::Aiff) {
            uint8_t hdr[12]{};
            ifs.read(reinterpret_cast<char *>(hdr), 12);
            if (ifs.gcount() != 12 || std::memcmp(hdr, "FORM", 4) != 0) return false;
            bool const is_aifc = (std::memcmp(hdr + 8u, "AIFC", 4) == 0);
            if (!is_aifc && std::memcmp(hdr + 8u, "AIFF", 4) != 0) return false;
            for (int iter = 0; iter < 256; ++iter) {
                uint8_t chdr[8]{};
                ifs.read(reinterpret_cast<char *>(chdr), 8);
                if (ifs.gcount() != 8) return false;
                uint32_t const csz = rd_be32(chdr + 4u);
                if (std::memcmp(chdr, "COMM", 4) == 0) {
                    if (csz < 18u) return false;
                    uint8_t body[22]{};
                    size_t const want = std::min<size_t>(csz, sizeof(body));
                    ifs.read(reinterpret_cast<char *>(body), static_cast<std::streamsize>(want));
                    if (static_cast<size_t>(ifs.gcount()) < 18u) return false;
                    uint16_t const ch = rd_be16(body);
                    uint16_t const bps = rd_be16(body + 6u);
                    double const fs = decode_apple_ext80(body + 8u);
                    if (ch == 0u || ch > 32u || fs < 1.0 || fs > 768000.0) return false;
                    uint32_t const sr = static_cast<uint32_t>(std::llround(fs));
                    std::string comp = "none";
                    if (is_aifc && want >= 22u && static_cast<size_t>(ifs.gcount()) >= 22u) {
                        comp = to_lower_ascii(std::string(reinterpret_cast<const char *>(body + 18u), 4u));
                    }
                    if (comp == "fl32" || comp == "fl64") {
                        out.valid = true;
                        out.sample_rate = sr;
                        out.channels = ch;
                        out.bits_per_sample = (comp == "fl64") ? 64u : 32u;
                        out.is_float = true;
                        return true;
                    }
                    if (comp != "none" && comp != "sowt" && comp != "twos") return false;
                    if (bps != 8u && bps != 16u && bps != 24u && bps != 32u) return false;
                    out.valid = true;
                    out.sample_rate = sr;
                    out.channels = ch;
                    out.bits_per_sample = bps;
                    out.is_float = false;
                    return true;
                }
                uint64_t const skip = static_cast<uint64_t>(csz) + static_cast<uint64_t>(csz & 1u);
                ifs.seekg(static_cast<std::streamoff>(skip), std::ios::cur);
                if (!ifs) return false;
            }
            return false;
        }

        if (fmt == AudioFormat::Caf) {
            uint8_t hdr[8]{};
            ifs.read(reinterpret_cast<char *>(hdr), 8);
            if (ifs.gcount() != 8 || std::memcmp(hdr, "caff", 4) != 0 || rd_be16(hdr + 4u) != 1u) return false;
            for (int iter = 0; iter < 256; ++iter) {
                uint8_t chdr[12]{};
                ifs.read(reinterpret_cast<char *>(chdr), 12);
                if (ifs.gcount() != 12) return false;
                int64_t const csz = static_cast<int64_t>(rd_be64(chdr + 4u));
                if (std::memcmp(chdr, "desc", 4) == 0) {
                    if (csz >= 0 && csz < 32) return false;
                    uint8_t body[32]{};
                    ifs.read(reinterpret_cast<char *>(body), 32);
                    if (ifs.gcount() != 32) return false;
                    double const fs = std::bit_cast<double>(rd_be64(body));
                    if (fs < 1.0 || fs > 768000.0) return false;
                    if (std::memcmp(body + 8u, "lpcm", 4) != 0) return false;
                    uint32_t const flags = rd_be32(body + 12u);
                    uint32_t const ch = rd_be32(body + 24u);
                    uint32_t const bpc = rd_be32(body + 28u);
                    bool const is_flt = (flags & 1u) != 0u;
                    if (ch == 0u || ch > 32u) return false;
                    if (is_flt ? (bpc != 32u && bpc != 64u) : (bpc != 8u && bpc != 16u && bpc != 24u && bpc != 32u)) {
                        return false;
                    }
                    out.valid = true;
                    out.sample_rate = static_cast<uint32_t>(std::llround(fs));
                    out.channels = static_cast<uint16_t>(ch);
                    out.bits_per_sample = static_cast<uint16_t>(bpc);
                    out.is_float = is_flt;
                    return true;
                }
                if (csz < 0) return false;
                ifs.seekg(static_cast<std::streamoff>(csz), std::ios::cur);
                if (!ifs) return false;
            }
            return false;
        }

        if (fmt == AudioFormat::Au) {
            uint8_t hdr[24]{};
            ifs.read(reinterpret_cast<char *>(hdr), 24);
            if (ifs.gcount() != 24 || std::memcmp(hdr, ".snd", 4) != 0) return false;
            uint32_t const doff = rd_be32(hdr + 4u);
            uint32_t const enc = rd_be32(hdr + 12u);
            uint32_t const sr = rd_be32(hdr + 16u);
            uint32_t const ch = rd_be32(hdr + 20u);
            if (doff < 24u || sr == 0u || ch == 0u || ch > 32u) return false;
            uint16_t bps = 0u;
            bool is_flt = false;
            if (enc == 2u) {
                bps = 8u;
            } else if (enc == 3u) {
                bps = 16u;
            } else if (enc == 4u) {
                bps = 24u;
            } else if (enc == 5u) {
                bps = 32u;
            } else if (enc == 6u) {
                bps = 32u;
                is_flt = true;
            } else if (enc == 7u) {
                bps = 64u;
                is_flt = true;
            } else {
                return false;
            }
            out.valid = true;
            out.sample_rate = sr;
            out.channels = static_cast<uint16_t>(ch);
            out.bits_per_sample = bps;
            out.is_float = is_flt;
            return true;
        }

        return false;
    }

} // namespace takio::detail

namespace takio {

    using namespace detail;

    bool aiff_header_fits_audio(const std::string &path) {
        std::ifstream ifs(path_from_utf8(path), std::ios::binary);
        ifs.seekg(12);
        uint64_t frames = 0;
        uint64_t frame = 0;
        uint64_t block = 0;
        std::optional<uint64_t> audio;
        for (;;) {
            uint8_t head[8]{};
            ifs.read(reinterpret_cast<char *>(head), 8);
            if (ifs.gcount() != 8) break;
            uint32_t const size = rd_be32(head + 4u);
            std::streamoff const next = static_cast<std::streamoff>(ifs.tellg()) + size + (size & 1u);
            uint8_t body[22]{};
            if (std::memcmp(head, "COMM", 4) == 0 && size >= 18u) {
                ifs.read(reinterpret_cast<char *>(body), std::min<std::streamsize>(size, 22));
                std::string const kind =
                    size < 22u ? "none" : to_lower_ascii(std::string(reinterpret_cast<const char *>(body + 18u), 4u));
                uint64_t const bytes = kind == "ulaw" || kind == "alaw" ? 1u
                                       : kind == "fl32"                 ? 4u
                                       : kind == "fl64"                 ? 8u
                                       : kind == "none" || kind == "twos" || kind == "sowt"
                                           ? (rd_be16(body + 6u) + 7u) / 8u
                                           : 0u;
                if (bytes == 0u) return true;
                frames = rd_be32(body + 2u);
                frame = rd_be16(body) * bytes;
            } else if (std::memcmp(head, "SSND", 4) == 0 && size >= 8u) {
                ifs.read(reinterpret_cast<char *>(body), 8);
                uint64_t const before = 8u + static_cast<uint64_t>(rd_be32(body));
                block = rd_be32(body + 4u);
                audio = size - std::min<uint64_t>(before, size);
            }
            ifs.clear();
            ifs.seekg(next);
        }
        if (frame == 0u || !audio || *audio / frame < frames) return false;
        // The last block of a file that is written in blocks can hold padding.
        return *audio - frames * frame < std::max(frame, block);
    }

} // namespace takio
