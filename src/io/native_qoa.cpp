// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
// QOA quantization, reciprocal, and dequantization lookup tables:
// Copyright (c) 2023 Dominic Szablewski (MIT License, https://qoaformat.org)
#include "audio_transcoder_internal.hpp"

namespace takio::detail {

    namespace {
        // =====================================================================
        // Native Pure-C++20 QOA ("Quite OK Audio" .qoa) Lossy Encoder & Decoder
        // Quantization, reciprocal, and dequantization lookup tables are defined
        // by the QOA format specification by Dominic Szablewski (MIT License,
        // https://qoaformat.org).
        // =====================================================================
        constexpr int kQoaQuantTab[17] = {7, 7, 7, 5, 5, 3, 3, 1, 0, 0, 2, 2, 4, 4, 6, 6, 6};
        constexpr int kQoaReciprocalTab[16] = {65536, 9363, 3121, 1457, 781, 475, 311, 216,
                                               156,   117,  90,   71,   57,  47,  39,  32};
        constexpr int kQoaDequantTab[16][8] = {{1, -1, 3, -3, 5, -5, 7, -7},
                                               {5, -5, 18, -18, 32, -32, 49, -49},
                                               {16, -16, 53, -53, 95, -95, 147, -147},
                                               {34, -34, 113, -113, 203, -203, 315, -315},
                                               {63, -63, 210, -210, 378, -378, 588, -588},
                                               {104, -104, 345, -345, 621, -621, 966, -966},
                                               {158, -158, 528, -528, 950, -950, 1477, -1477},
                                               {228, -228, 760, -760, 1368, -1368, 2128, -2128},
                                               {316, -316, 1053, -1053, 1895, -1895, 2947, -2947},
                                               {422, -422, 1405, -1405, 2529, -2529, 3934, -3934},
                                               {548, -548, 1828, -1828, 3290, -3290, 5117, -5117},
                                               {696, -696, 2320, -2320, 4176, -4176, 6496, -6496},
                                               {868, -868, 2893, -2893, 5207, -5207, 8099, -8099},
                                               {1064, -1064, 3548, -3548, 6386, -6386, 9933, -9933},
                                               {1286, -1286, 4288, -4288, 7718, -7718, 12005, -12005},
                                               {1536, -1536, 5120, -5120, 9216, -9216, 14336, -14336}};

        struct QoaLms {
            int history[4]{};
            int weights[4]{};
            int predict() const noexcept {
                int64_t p = 0;
                for (int i = 0; i < 4; ++i) {
                    p += static_cast<int64_t>(weights[i]) * static_cast<int64_t>(history[i]);
                }
                return static_cast<int>(std::clamp<int64_t>(p >> 13, -1000000LL, 1000000LL));
            }
            void update(int sample, int residual) noexcept {
                int const delta = residual >> 4;
                for (int i = 0; i < 4; ++i) {
                    int64_t const nw = static_cast<int64_t>(weights[i]) + ((history[i] < 0) ? -delta : delta);
                    weights[i] = static_cast<int>(std::clamp<int64_t>(nw, -2000000000LL, 2000000000LL));
                }
                history[0] = history[1];
                history[1] = history[2];
                history[2] = history[3];
                history[3] = sample;
            }
        };

    } // namespace

    DecodedAudio decode_qoa_bytes(const uint8_t *data, size_t size) {
        takx::ByteReader br(data, size);
        if (!br.has(16u) || !br.match_bytes("qoaf", 4u)) throw std::runtime_error("Invalid QOA header");
        br.skip(4u, "Invalid QOA header");
        uint32_t const total_samples = br.read_u32_be("Invalid QOA header");
        DecodedAudio out;
        out.kind = PcmKind::Int16;
        uint64_t decoded_frames = 0;

        while (br.has(8u) && (total_samples == 0u || decoded_frames < total_samples)) {
            uint8_t const ch = br.read_u8("Truncated QOA frame header");
            uint32_t const sr = br.read_u24_be("Truncated QOA frame header");
            uint16_t const fsamples = br.read_u16_be("Truncated QOA frame header");
            uint16_t const fsize = br.read_u16_be("Truncated QOA frame header");
            size_t const min_fsize = 8u + 16u * static_cast<size_t>(ch);
            if (ch == 0u || ch > 8u || sr == 0u || fsamples == 0u || fsamples > 5120u ||
                static_cast<size_t>(fsize) < min_fsize || static_cast<size_t>(fsize - 8u) > br.remaining()) {
                throw std::runtime_error("Invalid or truncated QOA frame");
            }
            if (decoded_frames == 0ULL) {
                out.channels = ch;
                out.sample_rate = sr;
                if (total_samples > 0u) {
                    constexpr uint64_t kMaxInitialReserve = 64ULL * 1024ULL * 1024ULL;
                    uint64_t const input_cap = (static_cast<uint64_t>(size) <= kMaxInitialReserve / 16ULL)
                                                   ? (static_cast<uint64_t>(size) * 16ULL)
                                                   : kMaxInitialReserve;
                    uint64_t const frame_bytes = static_cast<uint64_t>(ch) * 2ULL;
                    uint64_t const wanted = (static_cast<uint64_t>(total_samples) <= input_cap / frame_bytes)
                                                ? (static_cast<uint64_t>(total_samples) * frame_bytes)
                                                : input_cap;
                    out.wav_pcm.reserve(static_cast<size_t>(wanted));
                }
            } else if (ch != out.channels || sr != out.sample_rate) {
                throw std::runtime_error("QOA stream changed channel count or sample rate mid-file");
            }
            auto fbody = br.read_span(static_cast<size_t>(fsize) - 8u, "Truncated QOA frame body");
            takx::ByteReader fr(fbody);
            std::array<QoaLms, 8> lms{};
            for (uint8_t c = 0; c < ch; ++c) {
                for (int i = 0; i < 4; ++i) {
                    lms[c].history[i] = static_cast<int16_t>(fr.read_u16_be("Truncated QOA LMS state"));
                }
                for (int i = 0; i < 4; ++i) {
                    lms[c].weights[i] = static_cast<int16_t>(fr.read_u16_be("Truncated QOA LMS state"));
                }
            }
            size_t const frame_base = out.wav_pcm.size();
            out.wav_pcm.resize(frame_base + static_cast<size_t>(fsamples) * ch * 2u, 0u);
            for (uint16_t s_off = 0; s_off < fsamples; s_off += 20u) {
                uint16_t const slen = std::min<uint16_t>(20u, static_cast<uint16_t>(fsamples - s_off));
                for (uint8_t c = 0; c < ch; ++c) {
                    uint64_t slice = fr.read_u64_be("Truncated QOA slice");
                    int const sf = static_cast<int>((slice >> 60) & 0x0Fu);
                    slice <<= 4;
                    for (uint16_t si = 0; si < slen; ++si) {
                        int const qr = static_cast<int>((slice >> 61) & 0x07u);
                        slice <<= 3;
                        int const r = kQoaDequantTab[sf][qr];
                        int const pred = lms[c].predict();
                        int const clamped = std::clamp(pred + r, -32768, 32767);
                        lms[c].update(clamped, r);
                        size_t const widx = frame_base + (static_cast<size_t>(s_off + si) * ch + c) * 2u;
                        wr_le16(out.wav_pcm.data() + widx, static_cast<uint16_t>(static_cast<int16_t>(clamped)));
                    }
                }
            }
            decoded_frames += fsamples;
        }
        if (decoded_frames == 0ULL) throw std::runtime_error("QOA stream contains no valid audio frames");
        out.num_frames = decoded_frames;
        return out;
    }

    void write_qoa_stream(std::ostream &os, const DecodedAudio &a) {
        if (a.channels == 0u || a.channels > 8u || a.sample_rate > 0xFFFFFFu) {
            throw std::runtime_error("QOA supports 1..8 channels and sample rates up to 16777215 Hz");
        }
        uint8_t fh[8]{'q', 'o', 'a', 'f', 0, 0, 0, 0};
        wr_be32(fh + 4u, static_cast<uint32_t>(std::min<uint64_t>(a.num_frames, 0xFFFFFFFFULL)));
        os.write(reinterpret_cast<const char *>(fh), 8);

        std::array<QoaLms, 8> lms{};
        for (uint16_t c = 0; c < a.channels; ++c) {
            lms[c].weights[0] = 0;
            lms[c].weights[1] = 0;
            lms[c].weights[2] = -(1 << 13);
            lms[c].weights[3] = (1 << 14);
        }
        std::array<int, 8> prev_sf{};
        uint64_t pos = 0;
        while (pos < a.num_frames) {
            uint16_t const fsamples = static_cast<uint16_t>(std::min<uint64_t>(5120ULL, a.num_frames - pos));
            uint16_t const nslices_per_ch = static_cast<uint16_t>((fsamples + 19u) / 20u);
            uint16_t const fsize = static_cast<uint16_t>(8u + 16u * a.channels + 8u * nslices_per_ch * a.channels);

            std::vector<uint8_t> fbuf;
            fbuf.reserve(fsize);
            fbuf.push_back(static_cast<uint8_t>(a.channels));
            push_be24(fbuf, a.sample_rate);
            push_be16(fbuf, fsamples);
            push_be16(fbuf, fsize);
            for (uint16_t c = 0; c < a.channels; ++c) {
                for (int i = 0; i < 4; ++i)
                    push_be16(fbuf, static_cast<uint16_t>(static_cast<int16_t>(lms[c].history[i])));
                for (int i = 0; i < 4; ++i)
                    push_be16(fbuf, static_cast<uint16_t>(static_cast<int16_t>(lms[c].weights[i])));
            }

            for (uint16_t s_off = 0; s_off < fsamples; s_off += 20u) {
                uint16_t const slen = std::min<uint16_t>(20u, static_cast<uint16_t>(fsamples - s_off));
                for (uint16_t c = 0; c < a.channels; ++c) {
                    uint64_t best_err = UINT64_MAX;
                    uint64_t best_slice = 0ULL;
                    QoaLms best_lms{};
                    int best_sf = 0;
                    int slice_pcm[20]{};
                    for (uint16_t si = 0; si < slen; ++si) {
                        slice_pcm[si] = read_int_sample(a, pos + s_off + si, c, 16);
                    }
                    for (int sfi = 0; sfi < 16; ++sfi) {
                        int const sf = (sfi + prev_sf[c]) & 15;
                        QoaLms cur_lms = lms[c];
                        uint64_t slice = static_cast<uint64_t>(sf);
                        uint64_t err = 0ULL;
                        for (uint16_t si = 0; si < slen; ++si) {
                            int const sample = slice_pcm[si];
                            int const pred = cur_lms.predict();
                            int64_t const res64 = static_cast<int64_t>(sample) - static_cast<int64_t>(pred);
                            int64_t const scaled = (res64 * static_cast<int64_t>(kQoaReciprocalTab[sf]) +
                                                    (res64 >= 0 ? 32768LL : -32768LL)) >>
                                                   16;
                            int const clamped_s = static_cast<int>(std::clamp<int64_t>(scaled, -8LL, 8LL));
                            int const qr = kQoaQuantTab[clamped_s + 8];
                            int const deq = kQoaDequantTab[sf][qr];
                            int const recon = std::clamp(pred + deq, -32768, 32767);
                            int64_t const d = static_cast<int64_t>(sample - recon);
                            err += static_cast<uint64_t>(d * d);
                            if (err >= best_err) break;
                            cur_lms.update(recon, deq);
                            slice = (slice << 3) | static_cast<uint64_t>(qr);
                        }
                        if (err < best_err) {
                            best_err = err;
                            best_slice = slice << ((20u - slen) * 3u);
                            best_lms = cur_lms;
                            best_sf = sf;
                            if (err == 0ULL) break;
                        }
                    }
                    lms[c] = best_lms;
                    prev_sf[c] = best_sf;
                    push_be64(fbuf, best_slice);
                }
            }
            os.write(reinterpret_cast<const char *>(fbuf.data()), static_cast<std::streamsize>(fbuf.size()));
            pos += fsamples;
        }
        if (!os) throw std::runtime_error("Failed writing QOA stream");
    }

} // namespace takio::detail
