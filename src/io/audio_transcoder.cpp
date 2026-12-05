// SPDX-License-Identifier: MIT
#include "tak_io/audio_transcoder.hpp"
#include "takx/version.hpp"
#include "tak_encoder/md5.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifdef _MSC_VER
#include <Windows.h>
#else
#include <windows.h>
#endif
#include <fcntl.h>
#include <io.h>
#else
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace takio {

    TempWavGuard::~TempWavGuard() noexcept {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove(path, ec);
            path.clear();
        }
    }

    namespace {

        // =====================================================================
        // Endian & String Helpers
        // =====================================================================
        std::string to_lower_ascii(std::string s) {
            for (char &c : s) {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            return s;
        }

        uint16_t rd_le16(const uint8_t *p) noexcept {
            return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
        }
        uint32_t rd_le24(const uint8_t *p) noexcept {
            return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16);
        }
        uint32_t rd_le32(const uint8_t *p) noexcept {
            return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                   (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
        }
        uint64_t rd_le64(const uint8_t *p) noexcept {
            return static_cast<uint64_t>(rd_le32(p)) | (static_cast<uint64_t>(rd_le32(p + 4u)) << 32);
        }

        uint16_t rd_be16(const uint8_t *p) noexcept {
            return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]);
        }
        uint32_t rd_be24(const uint8_t *p) noexcept {
            return (static_cast<uint32_t>(p[0]) << 16) | (static_cast<uint32_t>(p[1]) << 8) | static_cast<uint32_t>(p[2]);
        }
        uint32_t rd_be32(const uint8_t *p) noexcept {
            return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
                   (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
        }
        uint64_t rd_be64(const uint8_t *p) noexcept {
            return (static_cast<uint64_t>(rd_be32(p)) << 32) | static_cast<uint64_t>(rd_be32(p + 4u));
        }

        void wr_le16(uint8_t *p, uint16_t v) noexcept {
            p[0] = static_cast<uint8_t>(v & 0xFFu);
            p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        }
        void wr_le32(uint8_t *p, uint32_t v) noexcept {
            p[0] = static_cast<uint8_t>(v & 0xFFu);
            p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
            p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
            p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
        }
        void wr_le64(uint8_t *p, uint64_t v) noexcept {
            wr_le32(p, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
            wr_le32(p + 4u, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFULL));
        }

        void wr_be16(uint8_t *p, uint16_t v) noexcept {
            p[0] = static_cast<uint8_t>((v >> 8) & 0xFFu);
            p[1] = static_cast<uint8_t>(v & 0xFFu);
        }
        void wr_be32(uint8_t *p, uint32_t v) noexcept {
            p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
            p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
            p[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
            p[3] = static_cast<uint8_t>(v & 0xFFu);
        }
        void wr_be64(uint8_t *p, uint64_t v) noexcept {
            wr_be32(p, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFULL));
            wr_be32(p + 4u, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
        }

        void push_be16(std::vector<uint8_t> &v, uint16_t x) {
            uint8_t b[2]{};
            wr_be16(b, x);
            v.insert(v.end(), b, b + 2);
        }
        void push_be24(std::vector<uint8_t> &v, uint32_t x) {
            v.push_back(static_cast<uint8_t>((x >> 16) & 0xFFu));
            v.push_back(static_cast<uint8_t>((x >> 8) & 0xFFu));
            v.push_back(static_cast<uint8_t>(x & 0xFFu));
        }
        void push_be32(std::vector<uint8_t> &v, uint32_t x) {
            uint8_t b[4]{};
            wr_be32(b, x);
            v.insert(v.end(), b, b + 4);
        }
        void push_be64(std::vector<uint8_t> &v, uint64_t x) {
            uint8_t b[8]{};
            wr_be64(b, x);
            v.insert(v.end(), b, b + 8);
        }
        void push_le16(std::vector<uint8_t> &v, uint16_t x) {
            uint8_t b[2]{};
            wr_le16(b, x);
            v.insert(v.end(), b, b + 2);
        }
        void push_le32(std::vector<uint8_t> &v, uint32_t x) {
            uint8_t b[4]{};
            wr_le32(b, x);
            v.insert(v.end(), b, b + 4);
        }
        void push_le64(std::vector<uint8_t> &v, uint64_t x) {
            uint8_t b[8]{};
            wr_le64(b, x);
            v.insert(v.end(), b, b + 8);
        }

        int32_t sign_extend24(uint32_t u) noexcept {
            u &= 0xFFFFFFu;
            if ((u & 0x800000u) != 0u) u |= 0xFF000000u;
            return static_cast<int32_t>(u);
        }

        // IEEE-754 80-bit big-endian extended float (Apple AIFF COMM sampleRate).
        double decode_apple_ext80(const uint8_t b[10]) noexcept {
            uint16_t const se = rd_be16(b);
            uint64_t const mant = rd_be64(b + 2u);
            int const exp = static_cast<int>(se & 0x7FFFu);
            if (exp == 0 && mant == 0ULL) return 0.0;
            if (exp == 0x7FFF) return 0.0;
            double val = std::ldexp(static_cast<double>(mant), (exp - 16383) - 63);
            return ((se & 0x8000u) != 0u) ? -val : val;
        }

        void encode_apple_ext80(double val, uint8_t out[10]) noexcept {
            std::memset(out, 0, 10u);
            if (!(val > 0.0) && !(val < 0.0)) return;
            uint16_t sign = 0u;
            if (val < 0.0) {
                sign = 0x8000u;
                val = -val;
            }
            int e = 0;
            double const frac = std::frexp(val, &e); // val = frac * 2^e, frac in [0.5, 1.0)
            int const biased = 16383 + (e - 1);
            if (biased <= 0 || biased >= 0x7FFF) return;
            double const scaled = std::ldexp(frac, 64);
            uint64_t const mant = static_cast<uint64_t>(scaled);
            wr_be16(out, static_cast<uint16_t>(sign | static_cast<uint16_t>(biased)));
            wr_be64(out + 2u, mant);
        }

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
            uint8_t const aval = static_cast<uint8_t>((seg << 4) |
                                                      ((seg < 2) ? ((pcm >> 4) & 0x0F) : ((pcm >> (seg + 3)) & 0x0F)));
            return static_cast<uint8_t>(aval ^ mask);
        }

        constexpr int kImaIndexTable[16] = {
            -1, -1, -1, -1, 2, 4, 6, 8,
            -1, -1, -1, -1, 2, 4, 6, 8
        };
        constexpr int kImaStepTable[89] = {
            7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
            19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
            50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
            130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
            337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
            876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
            2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
            5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
            15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
        };

        int16_t ima_decode_nibble(uint8_t nib, int &pred, int &step_idx) noexcept {
            int const step = kImaStepTable[step_idx];
            int diff = step >> 3;
            if ((nib & 4u) != 0u) diff += step;
            if ((nib & 2u) != 0u) diff += (step >> 1);
            if ((nib & 1u) != 0u) diff += (step >> 2);
            if ((nib & 8u) != 0u) pred -= diff;
            else pred += diff;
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
            if (diff >= step) { nib |= 4u; diff -= step; vpdiff += step; }
            if (diff >= (step >> 1)) { nib |= 2u; diff -= (step >> 1); vpdiff += (step >> 1); }
            if (diff >= (step >> 2)) { nib |= 1u; vpdiff += (step >> 2); }
            if ((nib & 8u) != 0u) pred -= vpdiff;
            else pred += vpdiff;
            pred = std::clamp(pred, -32768, 32767);
            step_idx = std::clamp(step_idx + kImaIndexTable[nib], 0, 88);
            return nib;
        }

        // =====================================================================
        // Unified In-Memory / Chunked Audio Buffer Representation
        // =====================================================================
        enum class PcmKind : uint8_t {
            Int8 = 0,
            Int16 = 1,
            Int24 = 2,
            Int32 = 3,
            Float32 = 4,
            Float64 = 5
        };

        uint16_t pcm_kind_bits(PcmKind k) noexcept {
            if (k == PcmKind::Int8) return 8u;
            if (k == PcmKind::Int16) return 16u;
            if (k == PcmKind::Int24) return 24u;
            if (k == PcmKind::Int32 || k == PcmKind::Float32) return 32u;
            return 64u;
        }

        struct DecodedAudio {
            PcmKind kind = PcmKind::Int16;
            uint32_t sample_rate = 44100;
            uint16_t channels = 2;
            uint32_t channel_mask = 0;
            uint64_t num_frames = 0;
            // Interleaved little-endian canonical WAV-ready bytes:
            // Int8 is unsigned uint8_t [0..255] (WAV convention); Int16/24/32 signed LE; Float32/64 IEEE LE.
            std::vector<uint8_t> wav_pcm;
            std::map<std::string, std::string> tags;
        };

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
            if (a.kind == PcmKind::Int8) v = static_cast<int64_t>(p[0]) - 128LL;
            else if (a.kind == PcmKind::Int16) v = static_cast<int16_t>(rd_le16(p));
            else if (a.kind == PcmKind::Int24) v = sign_extend24(rd_le24(p));
            else v = static_cast<int32_t>(rd_le32(p));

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
            PcmKind const dst_k = (target_bits == 8) ? PcmKind::Int8
                                  : ((target_bits == 16) ? PcmKind::Int16
                                     : ((target_bits == 24) ? PcmKind::Int24 : PcmKind::Int32));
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
        // Canonical RIFF / RF64 WAV Reader & Writer (plus G.711 & ADPCM WAV!)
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
                static constexpr uint8_t kGuidPcm[16] = {
                    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                    0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
                static constexpr uint8_t kGuidFloat[16] = {
                    0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                    0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
                const uint8_t *g = is_flt ? kGuidFloat : kGuidPcm;
                h.insert(h.end(), g, g + 16);
            }
            p4("data");
            push_le32(h, rf64 ? 0xFFFFFFFFu : static_cast<uint32_t>(data_len));
            os.write(reinterpret_cast<const char *>(h.data()), static_cast<std::streamsize>(h.size()));
            if (!a.wav_pcm.empty()) {
                os.write(reinterpret_cast<const char *>(a.wav_pcm.data()),
                         static_cast<std::streamsize>(a.wav_pcm.size()));
                if ((data_len & 1ULL) != 0ULL) {
                    char const pad = 0;
                    os.write(&pad, 1);
                }
            }
            if (!os) throw std::runtime_error("Failed writing canonical WAV output");
        }

        void write_canonical_wav_file(const std::string &path, const DecodedAudio &a, bool force_rf64 = false) {
            std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
            if (!ofs) throw std::runtime_error("Cannot create WAV file: " + path);
            write_canonical_wav_stream(ofs, a, force_rf64);
        }

        DecodedAudio read_wav_bytes_any(const uint8_t *data, size_t size) {
            if (size < 12u || (std::memcmp(data, "RIFF", 4) != 0 && std::memcmp(data, "RF64", 4) != 0) ||
                std::memcmp(data + 8u, "WAVE", 4) != 0) {
                throw std::runtime_error("Invalid RIFF/RF64 WAVE header");
            }
            bool const is_rf64 = (std::memcmp(data, "RF64", 4) == 0);
            uint64_t ds64_data_sz = 0ULL;
            bool got_ds64 = false;
            bool got_fmt = false;
            uint16_t fmt_tag = 0, ch = 0, ba = 0, bps = 0;
            uint32_t sr = 0, ch_mask = 0;
            std::vector<uint8_t> fmt_extra;

            DecodedAudio out;
            size_t pos = 12u;
            while (pos + 8u <= size) {
                const uint8_t *cid = data + pos;
                uint32_t const csz32 = rd_le32(data + pos + 4u);
                pos += 8u;
                uint64_t csz = csz32;
                if (std::memcmp(cid, "data", 4) == 0) {
                    if (!got_fmt) throw std::runtime_error("WAV data chunk before fmt chunk");
                    if (is_rf64 && csz32 == 0xFFFFFFFFu && got_ds64) csz = ds64_data_sz;
                    else if (csz32 == 0xFFFFFFFFu || pos + csz > size) csz = size - pos;

                    const uint8_t *dptr = data + pos;
                    size_t const dlen = static_cast<size_t>(csz);
                    out.sample_rate = sr;
                    out.channels = ch;
                    out.channel_mask = ch_mask;

                    uint16_t eff_tag = fmt_tag;
                    if (fmt_tag == 0xFFFEu && fmt_extra.size() >= 22u) {
                        eff_tag = rd_le16(fmt_extra.data() + 6u);
                    }

                    if (eff_tag == 1u || eff_tag == 3u) {
                        if (eff_tag == 3u) {
                            out.kind = (bps == 64u) ? PcmKind::Float64 : PcmKind::Float32;
                        } else {
                            if (bps == 8u) out.kind = PcmKind::Int8;
                            else if (bps == 16u) out.kind = PcmKind::Int16;
                            else if (bps == 24u) out.kind = PcmKind::Int24;
                            else if (bps == 32u) out.kind = PcmKind::Int32;
                            else throw std::runtime_error("Unsupported WAV PCM bit depth");
                        }
                        if (ba == 0u) throw std::runtime_error("Invalid WAV block_align");
                        out.num_frames = dlen / ba;
                        out.wav_pcm.assign(dptr, dptr + static_cast<size_t>(out.num_frames) * ba);
                        return out;
                    }
                    if (eff_tag == 6u || eff_tag == 7u) {
                        // ITU-T G.711 A-law (6) or mu-law (7) -> 16-bit PCM!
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
                        // IMA / DVI ADPCM WAV -> 16-bit PCM!
                        if (ba < static_cast<uint16_t>(4u * ch) || ch == 0u) {
                            throw std::runtime_error("Invalid IMA-ADPCM WAV block_align");
                        }
                        out.kind = PcmKind::Int16;
                        size_t const n_blocks = dlen / ba;
                        std::vector<uint8_t> pcm16;
                        pcm16.reserve(dlen * 4u);
                        std::vector<int> pred(ch, 0);
                        std::vector<int> sidx(ch, 0);
                        for (size_t b = 0; b < n_blocks; ++b) {
                            const uint8_t *bp = dptr + b * ba;
                            for (uint16_t c = 0; c < ch; ++c) {
                                pred[c] = static_cast<int16_t>(rd_le16(bp + c * 4u));
                                sidx[c] = std::clamp<int>(bp[c * 4u + 2u], 0, 88);
                                push_le16(pcm16, static_cast<uint16_t>(static_cast<int16_t>(pred[c])));
                            }
                            size_t boff = static_cast<size_t>(4u * ch);
                            while (boff + static_cast<size_t>(4u * ch) <= ba) {
                                int16_t sub_s[8][32]{};
                                for (uint16_t c = 0; c < ch; ++c) {
                                    for (int k = 0; k < 4; ++k) {
                                        uint8_t const byte = bp[boff + c * 4u + static_cast<size_t>(k)];
                                        sub_s[k * 2][c] = ima_decode_nibble(byte & 0x0Fu, pred[c], sidx[c]);
                                        sub_s[k * 2 + 1][c] = ima_decode_nibble((byte >> 4) & 0x0Fu, pred[c], sidx[c]);
                                    }
                                }
                                for (int s = 0; s < 8; ++s) {
                                    for (uint16_t c = 0; c < ch; ++c) {
                                        push_le16(pcm16, static_cast<uint16_t>(sub_s[s][c]));
                                    }
                                }
                                boff += static_cast<size_t>(4u * ch);
                            }
                        }
                        out.num_frames = pcm16.size() / (static_cast<size_t>(ch) * 2u);
                        out.wav_pcm = std::move(pcm16);
                        return out;
                    }
                    if (eff_tag == 0x0002u) {
                        // Microsoft ADPCM (0x0002) -> 16-bit PCM!
                        if (ba < static_cast<uint16_t>(7u * ch) || ch == 0u || ch > 2u) {
                            throw std::runtime_error("Unsupported MS-ADPCM WAV layout");
                        }
                        static constexpr int kAdaptTable[16] = {
                            230, 230, 230, 230, 307, 409, 512, 614,
                            768, 614, 512, 409, 307, 230, 230, 230};
                        int coeff1[16] = {256, 512, 0, 192, 240, 460, 392};
                        int coeff2[16] = {0, -256, 0, 64, 0, -208, -232};
                        int num_coeff = 7;
                        if (fmt_extra.size() >= 4u) {
                            num_coeff = std::clamp<int>(rd_le16(fmt_extra.data() + 2u), 1, 16);
                            if (fmt_extra.size() >= static_cast<size_t>(4 + num_coeff * 4)) {
                                for (int k = 0; k < num_coeff; ++k) {
                                    coeff1[k] = static_cast<int16_t>(rd_le16(fmt_extra.data() + 4u + static_cast<size_t>(k * 4)));
                                    coeff2[k] = static_cast<int16_t>(rd_le16(fmt_extra.data() + 6u + static_cast<size_t>(k * 4)));
                                }
                            }
                        }
                        out.kind = PcmKind::Int16;
                        size_t const n_blocks = dlen / ba;
                        std::vector<uint8_t> pcm16;
                        pcm16.reserve(dlen * 4u);
                        for (size_t b = 0; b < n_blocks; ++b) {
                            const uint8_t *bp = dptr + b * ba;
                            int bpred[2]{}, delta[2]{}, s1[2]{}, s2[2]{};
                            size_t o = 0;
                            for (uint16_t c = 0; c < ch; ++c) bpred[c] = std::clamp<int>(bp[o++], 0, num_coeff - 1);
                            for (uint16_t c = 0; c < ch; ++c) { delta[c] = static_cast<int16_t>(rd_le16(bp + o)); o += 2u; }
                            for (uint16_t c = 0; c < ch; ++c) { s1[c] = static_cast<int16_t>(rd_le16(bp + o)); o += 2u; }
                            for (uint16_t c = 0; c < ch; ++c) { s2[c] = static_cast<int16_t>(rd_le16(bp + o)); o += 2u; }
                            for (uint16_t c = 0; c < ch; ++c) push_le16(pcm16, static_cast<uint16_t>(static_cast<int16_t>(s2[c])));
                            for (uint16_t c = 0; c < ch; ++c) push_le16(pcm16, static_cast<uint16_t>(static_cast<int16_t>(s1[c])));
                            uint16_t cur_c = 0;
                            for (; o < ba; ++o) {
                                uint8_t const byte = bp[o];
                                for (int shift : {4, 0}) {
                                    uint8_t const u4 = (byte >> shift) & 0x0Fu;
                                    int const snib = (u4 >= 8u) ? (static_cast<int>(u4) - 16) : static_cast<int>(u4);
                                    int pred = ((s1[cur_c] * coeff1[bpred[cur_c]]) + (s2[cur_c] * coeff2[bpred[cur_c]])) / 256;
                                    pred = std::clamp(pred + snib * delta[cur_c], -32768, 32767);
                                    s2[cur_c] = s1[cur_c];
                                    s1[cur_c] = pred;
                                    delta[cur_c] = std::max(16, (kAdaptTable[u4] * delta[cur_c]) / 256);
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

                if (pos + csz > size) break;
                if (std::memcmp(cid, "ds64", 4) == 0 && csz >= 28u) {
                    ds64_data_sz = rd_le64(data + pos + 8u);
                    got_ds64 = true;
                } else if (std::memcmp(cid, "fmt ", 4) == 0 && csz >= 16u) {
                    const uint8_t *f = data + pos;
                    fmt_tag = rd_le16(f);
                    ch = rd_le16(f + 2u);
                    sr = rd_le32(f + 4u);
                    ba = rd_le16(f + 12u);
                    bps = rd_le16(f + 14u);
                    if (csz > 18u) {
                        uint16_t const cb = rd_le16(f + 16u);
                        size_t const avail = std::min<size_t>(cb, static_cast<size_t>(csz - 18u));
                        fmt_extra.assign(f + 18u, f + 18u + avail);
                        if (fmt_tag == 0xFFFEu && avail >= 22u) {
                            ch_mask = rd_le32(fmt_extra.data() + 2u);
                        }
                    }
                    got_fmt = true;
                }
                pos += static_cast<size_t>(csz) + static_cast<size_t>(csz & 1ULL);
            }
            throw std::runtime_error("WAV file missing data chunk");
        }

        // Write G.711 (ulaw/alaw) or IMA-ADPCM WAV when --out-codec=ulaw|alaw|adpcm on .wav!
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
                p4("RIFF"); push_le32(h, rsz); p4("WAVE");
                p4("fmt "); push_le32(h, 18u);
                push_le16(h, tag);
                push_le16(h, a.channels);
                push_le32(h, a.sample_rate);
                push_le32(h, a.sample_rate * a.channels);
                push_le16(h, a.channels);
                push_le16(h, 8u);
                push_le16(h, 0u); // cbSize = 0
                p4("fact"); push_le32(h, 4u); push_le32(h, static_cast<uint32_t>(a.num_frames));
                p4("data"); push_le32(h, dsz);
                os.write(reinterpret_cast<const char *>(h.data()), static_cast<std::streamsize>(h.size()));
                if (!enc.empty()) {
                    os.write(reinterpret_cast<const char *>(enc.data()), static_cast<std::streamsize>(enc.size()));
                    if ((dsz & 1u) != 0u) { char const pad = 0; os.write(&pad, 1); }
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
                        wr_le16(bp + ch_i * 4u, static_cast<uint16_t>(s0));
                        bp[ch_i * 4u + 2u] = static_cast<uint8_t>(sidx[ch_i]);
                        bp[ch_i * 4u + 3u] = 0u;
                    }
                    ++pos;
                    for (int g = 0; g < 63; ++g) {
                        uint8_t *gp = bp + 4u * ch + static_cast<size_t>(g) * 4u * ch;
                        for (uint16_t ch_i = 0; ch_i < ch; ++ch_i) {
                            for (int k = 0; k < 4; ++k) {
                                uint64_t const f0 = pos + static_cast<uint64_t>(g * 8 + k * 2);
                                uint64_t const f1 = f0 + 1ULL;
                                int16_t const v0 = (f0 < a.num_frames) ? static_cast<int16_t>(read_int_sample(a, f0, ch_i, 16)) : 0;
                                int16_t const v1 = (f1 < a.num_frames) ? static_cast<int16_t>(read_int_sample(a, f1, ch_i, 16)) : 0;
                                uint8_t const n0 = ima_encode_sample(v0, pred[ch_i], sidx[ch_i]);
                                uint8_t const n1 = ima_encode_sample(v1, pred[ch_i], sidx[ch_i]);
                                gp[ch_i * 4u + static_cast<size_t>(k)] = static_cast<uint8_t>(n0 | (n1 << 4));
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
                p4("RIFF"); push_le32(h, rsz); p4("WAVE");
                p4("fmt "); push_le32(h, 20u);
                push_le16(h, 0x0011u);
                push_le16(h, ch);
                push_le32(h, a.sample_rate);
                push_le32(h, br);
                push_le16(h, ba);
                push_le16(h, 4u);
                push_le16(h, 2u);
                push_le16(h, spb);
                p4("fact"); push_le32(h, 4u); push_le32(h, static_cast<uint32_t>(a.num_frames));
                p4("data"); push_le32(h, dsz);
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
            if (size < 12u || std::memcmp(data, "FORM", 4) != 0 ||
                (std::memcmp(data + 8u, "AIFF", 4) != 0 && std::memcmp(data + 8u, "AIFC", 4) != 0)) {
                throw std::runtime_error("Invalid AIFF/AIFC header");
            }
            bool const is_aifc = (std::memcmp(data + 8u, "AIFC", 4) == 0);
            bool got_comm = false;
            uint16_t ch = 0, bps = 0;
            uint32_t n_frames = 0, sr = 44100;
            std::string comp = "NONE";
            const uint8_t *ssnd_ptr = nullptr;
            size_t ssnd_len = 0;

            size_t pos = 12u;
            while (pos + 8u <= size) {
                const uint8_t *cid = data + pos;
                uint32_t const csz = rd_be32(data + pos + 4u);
                pos += 8u;
                if (pos + csz > size) break;
                if (std::memcmp(cid, "COMM", 4) == 0 && csz >= 18u) {
                    ch = rd_be16(data + pos);
                    n_frames = rd_be32(data + pos + 2u);
                    bps = rd_be16(data + pos + 6u);
                    double const fs = decode_apple_ext80(data + pos + 8u);
                    sr = (fs >= 1.0 && fs <= 768000.0) ? static_cast<uint32_t>(std::llround(fs)) : 44100u;
                    if (is_aifc && csz >= 22u) {
                        comp.assign(reinterpret_cast<const char *>(data + pos + 18u), 4u);
                    }
                    got_comm = true;
                } else if (std::memcmp(cid, "SSND", 4) == 0 && csz >= 8u) {
                    uint32_t const offset = rd_be32(data + pos);
                    if (8u + offset <= csz) {
                        ssnd_ptr = data + pos + 8u + offset;
                        ssnd_len = static_cast<size_t>(csz - 8u - offset);
                    }
                }
                pos += static_cast<size_t>(csz) + static_cast<size_t>(csz & 1u);
            }
            if (!got_comm || ssnd_ptr == nullptr || ch == 0u) {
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
                out.num_frames = std::min<uint64_t>(n_frames, ssnd_len / (ch * sb));
                out.wav_pcm.resize(static_cast<size_t>(out.num_frames) * ch * sb);
                size_t const tot = static_cast<size_t>(out.num_frames) * ch;
                for (size_t i = 0; i < tot; ++i) {
                    if (f64) wr_le64(out.wav_pcm.data() + i * 8u, rd_be64(ssnd_ptr + i * 8u));
                    else wr_le32(out.wav_pcm.data() + i * 4u, rd_be32(ssnd_ptr + i * 4u));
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
            out.kind = (sb == 1u) ? PcmKind::Int8 : ((sb == 2u) ? PcmKind::Int16 : ((sb == 3u) ? PcmKind::Int24 : PcmKind::Int32));
            out.num_frames = std::min<uint64_t>(n_frames, ssnd_len / (ch * sb));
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
                    if (sb == 8u) wr_be64(ssnd_body.data() + i * 8u, rd_le64(a.wav_pcm.data() + i * 8u));
                    else wr_be32(ssnd_body.data() + i * 4u, rd_le32(a.wav_pcm.data() + i * 4u));
                }
            } else {
                size_t const sb = comm_bps / 8u;
                size_t const tot = static_cast<size_t>(a.num_frames) * a.channels;
                ssnd_body.resize(tot * sb);
                for (size_t i = 0; i < tot; ++i) {
                    const uint8_t *sp = a.wav_pcm.data() + i * sb;
                    uint8_t *dp = ssnd_body.data() + i * sb;
                    if (sb == 1u) dp[0] = static_cast<uint8_t>(sp[0] ^ 0x80u);
                    else for (size_t b = 0; b < sb; ++b) dp[b] = sp[sb - 1u - b];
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
            p4("FORM"); push_be32(hdr, form_sz); p4(aifc ? "AIFC" : "AIFF");
            if (aifc) {
                p4("FVER"); push_be32(hdr, 4u); push_be32(hdr, 0xA2805140u);
            }
            p4("COMM"); push_be32(hdr, static_cast<uint32_t>(comm.size()));
            hdr.insert(hdr.end(), comm.begin(), comm.end());
            p4("SSND"); push_be32(hdr, ssnd_sz);
            push_be32(hdr, 0u); // offset
            push_be32(hdr, 0u); // blockSize

            os.write(reinterpret_cast<const char *>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
            if (!ssnd_body.empty()) {
                os.write(reinterpret_cast<const char *>(ssnd_body.data()), static_cast<std::streamsize>(ssnd_body.size()));
                if ((ssnd_body.size() & 1u) != 0u) { char const pad = 0; os.write(&pad, 1); }
            }
            if (!os) throw std::runtime_error("Failed writing AIFF/AIFC stream");
        }

        // Sony Wave64 (.w64) GUIDs
        constexpr uint8_t kW64GuidRiff[16] = {'r','i','f','f', 0x2E,0x91, 0xCF,0x11, 0xA5,0xD6, 0x28,0xDB,0x04,0xC1,0x00,0x00};
        constexpr uint8_t kW64GuidWave[16] = {'w','a','v','e', 0xF3,0xAC, 0xD3,0x11, 0x8C,0xD1, 0x00,0xC0,0x4F,0x8E,0xDB,0x8A};
        constexpr uint8_t kW64GuidFmt [16] = {'f','m','t',' ', 0xF3,0xAC, 0xD3,0x11, 0x8C,0xD1, 0x00,0xC0,0x4F,0x8E,0xDB,0x8A};
        constexpr uint8_t kW64GuidData[16] = {'d','a','t','a', 0xF3,0xAC, 0xD3,0x11, 0x8C,0xD1, 0x00,0xC0,0x4F,0x8E,0xDB,0x8A};

        DecodedAudio decode_w64_bytes(const uint8_t *data, size_t size) {
            if (size < 40u || std::memcmp(data, kW64GuidRiff, 16) != 0 ||
                std::memcmp(data + 24u, kW64GuidWave, 16) != 0) {
                throw std::runtime_error("Invalid Sony Wave64 (.w64) header");
            }
            bool got_fmt = false;
            uint16_t fmt_tag = 0, ch = 0, ba = 0, bps = 0;
            uint32_t sr = 0, mask = 0;
            size_t pos = 40u;
            while (pos + 24u <= size) {
                const uint8_t *guid = data + pos;
                uint64_t const csz = rd_le64(data + pos + 16u);
                if (csz < 24ULL) break;
                uint64_t const body = csz - 24ULL;
                if (std::memcmp(guid, kW64GuidFmt, 16) == 0 && body >= 16ULL && pos + 24u + 16u <= size) {
                    const uint8_t *f = data + pos + 24u;
                    fmt_tag = rd_le16(f);
                    ch = rd_le16(f + 2u);
                    sr = rd_le32(f + 4u);
                    ba = rd_le16(f + 12u);
                    bps = rd_le16(f + 14u);
                    if (fmt_tag == 0xFFFEu && body >= 40ULL && pos + 24u + 40u <= size) {
                        mask = rd_le32(f + 20u);
                        fmt_tag = rd_le16(f + 24u);
                    }
                    got_fmt = true;
                } else if (std::memcmp(guid, kW64GuidData, 16) == 0) {
                    if (!got_fmt || ba == 0u) throw std::runtime_error("Wave64 data before fmt");
                    size_t const avail = std::min<size_t>(static_cast<size_t>(body), size - (pos + 24u));
                    DecodedAudio out;
                    out.sample_rate = sr;
                    out.channels = ch;
                    out.channel_mask = mask;
                    if (fmt_tag == 3u) out.kind = (bps == 64u) ? PcmKind::Float64 : PcmKind::Float32;
                    else out.kind = (bps == 8u) ? PcmKind::Int8 : ((bps == 16u) ? PcmKind::Int16 : ((bps == 24u) ? PcmKind::Int24 : PcmKind::Int32));
                    out.num_frames = avail / ba;
                    out.wav_pcm.assign(data + pos + 24u, data + pos + 24u + static_cast<size_t>(out.num_frames) * ba);
                    return out;
                }
                uint64_t const adv = (csz + 7ULL) & ~7ULL;
                if (pos + adv > size || adv == 0ULL) break;
                pos += static_cast<size_t>(adv);
            }
            throw std::runtime_error("Wave64 file missing data chunk");
        }

        void write_w64_stream(std::ostream &os, const DecodedAudio &a) {
            uint16_t const bps = pcm_kind_bits(a.kind);
            uint16_t const ba = static_cast<uint16_t>(a.channels * (bps / 8u));
            bool const is_flt = (a.kind == PcmKind::Float32 || a.kind == PcmKind::Float64);
            bool const ext = (a.channels > 2u || a.channel_mask != 0u);
            uint64_t const fmt_body = ext ? 40ULL : 16ULL;
            uint64_t const fmt_chunk = 24ULL + fmt_body; // 40 or 64 -> already 8-byte aligned!
            uint64_t const data_body = a.wav_pcm.size();
            uint64_t const data_chunk = 24ULL + data_body;
            uint64_t const data_pad = ((data_chunk + 7ULL) & ~7ULL) - data_chunk;
            uint64_t const riff_total = 40ULL + fmt_chunk + data_chunk; // FFmpeg w64 convention: exact unpadded end on final chunk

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
                static constexpr uint8_t kGuidPcm[16] = {
                    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                    0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
                static constexpr uint8_t kGuidFloat[16] = {
                    0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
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
            if (size < 8u || std::memcmp(data, "caff", 4) != 0 || rd_be16(data + 4u) != 1u) {
                throw std::runtime_error("Invalid Apple CAF header");
            }
            bool got_desc = false;
            uint32_t sr = 44100, flags = 0, bpp = 0, ch = 0, bpc = 0;
            std::string fmt_id;
            size_t pos = 8u;
            while (pos + 12u <= size) {
                const uint8_t *ctype = data + pos;
                int64_t const csz = static_cast<int64_t>(rd_be64(data + pos + 4u));
                pos += 12u;
                size_t const body = (csz < 0) ? (size - pos) : std::min<size_t>(static_cast<size_t>(csz), size - pos);
                if (std::memcmp(ctype, "desc", 4) == 0 && body >= 32u) {
                    double const fs = std::bit_cast<double>(rd_be64(data + pos));
                    sr = (fs >= 1.0 && fs <= 768000.0) ? static_cast<uint32_t>(std::llround(fs)) : 44100u;
                    fmt_id.assign(reinterpret_cast<const char *>(data + pos + 8u), 4u);
                    flags = rd_be32(data + pos + 12u);
                    bpp = rd_be32(data + pos + 16u);
                    ch = rd_be32(data + pos + 24u);
                    bpc = rd_be32(data + pos + 28u);
                    got_desc = true;
                } else if (std::memcmp(ctype, "data", 4) == 0 && body >= 4u) {
                    if (!got_desc || ch == 0u || ch > 32u) throw std::runtime_error("CAF data before valid desc");
                    const uint8_t *sp = data + pos + 4u;
                    size_t const dlen = body - 4u;
                    DecodedAudio out;
                    out.sample_rate = sr;
                    out.channels = static_cast<uint16_t>(ch);
                    if (fmt_id == "ulaw" || fmt_id == "alaw") {
                        bool const al = (fmt_id == "alaw");
                        out.kind = PcmKind::Int16;
                        out.num_frames = dlen / ch;
                        out.wav_pcm.resize(static_cast<size_t>(out.num_frames) * ch * 2u);
                        for (size_t i = 0; i < static_cast<size_t>(out.num_frames) * ch; ++i) {
                            wr_le16(out.wav_pcm.data() + i * 2u, static_cast<uint16_t>(al ? alaw_to_s16(sp[i]) : ulaw_to_s16(sp[i])));
                        }
                        return out;
                    }
                    if (fmt_id != "lpcm") throw std::runtime_error("Unsupported CAF codec: " + fmt_id);
                    bool const is_flt = (flags & 1u) != 0u;
                    bool const is_le = (flags & 2u) != 0u;
                    size_t const sb = bpc / 8u;
                    if (sb == 0u || bpp == 0u) throw std::runtime_error("Invalid CAF lpcm sample size");
                    out.kind = is_flt ? ((bpc == 64u) ? PcmKind::Float64 : PcmKind::Float32)
                                      : ((bpc == 8u) ? PcmKind::Int8 : ((bpc == 16u) ? PcmKind::Int16 : ((bpc == 24u) ? PcmKind::Int24 : PcmKind::Int32)));
                    out.num_frames = dlen / (ch * sb);
                    size_t const tot = static_cast<size_t>(out.num_frames) * ch;
                    out.wav_pcm.resize(tot * sb);
                    for (size_t i = 0; i < tot; ++i) {
                        const uint8_t *src = sp + i * sb;
                        uint8_t *dst = out.wav_pcm.data() + i * sb;
                        if (sb == 1u) dst[0] = static_cast<uint8_t>(src[0] ^ 0x80u); // CAF s8 -> WAV u8
                        else if (is_le) std::memcpy(dst, src, sb);
                        else for (size_t b = 0; b < sb; ++b) dst[b] = src[sb - 1u - b];
                    }
                    return out;
                }
                if (csz < 0) break;
                pos += body;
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
            p4("caff"); push_be16(h, 1u); push_be16(h, 0u);
            p4("desc"); push_be64(h, 32ULL);
            push_be64(h, std::bit_cast<uint64_t>(static_cast<double>(a.sample_rate)));
            p4(fid);
            push_be32(h, flags);
            push_be32(h, bpp);
            push_be32(h, 1u);
            push_be32(h, a.channels);
            push_be32(h, bpc);
            p4("data"); push_be64(h, 4ULL + body.size());
            push_be32(h, 0u); // mEditCount
            os.write(reinterpret_cast<const char *>(h.data()), static_cast<std::streamsize>(h.size()));
            if (!body.empty()) os.write(reinterpret_cast<const char *>(body.data()), static_cast<std::streamsize>(body.size()));
        }

        // Sun / NeXT AU (.au / .snd)
        DecodedAudio decode_au_bytes(const uint8_t *data, size_t size) {
            if (size < 24u || std::memcmp(data, ".snd", 4) != 0) throw std::runtime_error("Invalid Sun/NeXT AU header");
            uint32_t const doff = rd_be32(data + 4u);
            uint32_t const dsz = rd_be32(data + 8u);
            uint32_t const enc = rd_be32(data + 12u);
            uint32_t const sr = rd_be32(data + 16u);
            uint32_t const ch = rd_be32(data + 20u);
            if (doff < 24u || doff > size || ch == 0u || ch > 32u || sr == 0u) {
                throw std::runtime_error("Invalid AU header parameters");
            }
            size_t const avail = (dsz == 0xFFFFFFFFu) ? (size - doff) : std::min<size_t>(dsz, size - doff);
            const uint8_t *sp = data + doff;
            DecodedAudio out;
            out.sample_rate = sr;
            out.channels = static_cast<uint16_t>(ch);
            if (enc == 1u || enc == 27u) {
                bool const al = (enc == 27u);
                out.kind = PcmKind::Int16;
                out.num_frames = avail / ch;
                out.wav_pcm.resize(static_cast<size_t>(out.num_frames) * ch * 2u);
                for (size_t i = 0; i < static_cast<size_t>(out.num_frames) * ch; ++i) {
                    wr_le16(out.wav_pcm.data() + i * 2u, static_cast<uint16_t>(al ? alaw_to_s16(sp[i]) : ulaw_to_s16(sp[i])));
                }
                return out;
            }
            size_t sb = 0u;
            if (enc == 2u) { sb = 1u; out.kind = PcmKind::Int8; }
            else if (enc == 3u) { sb = 2u; out.kind = PcmKind::Int16; }
            else if (enc == 4u) { sb = 3u; out.kind = PcmKind::Int24; }
            else if (enc == 5u) { sb = 4u; out.kind = PcmKind::Int32; }
            else if (enc == 6u) { sb = 4u; out.kind = PcmKind::Float32; }
            else if (enc == 7u) { sb = 8u; out.kind = PcmKind::Float64; }
            else throw std::runtime_error("Unsupported AU encoding code");

            out.num_frames = avail / (ch * sb);
            size_t const tot = static_cast<size_t>(out.num_frames) * ch;
            out.wav_pcm.resize(tot * sb);
            for (size_t i = 0; i < tot; ++i) {
                const uint8_t *s = sp + i * sb;
                uint8_t *d = out.wav_pcm.data() + i * sb;
                if (sb == 1u) d[0] = static_cast<uint8_t>(s[0] ^ 0x80u);
                else for (size_t b = 0; b < sb; ++b) d[b] = s[sb - 1u - b];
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
                if (a.kind == PcmKind::Int8) enc = 2u;
                else if (a.kind == PcmKind::Int16) enc = 3u;
                else if (a.kind == PcmKind::Int24) enc = 4u;
                else if (a.kind == PcmKind::Int32) enc = 5u;
                else if (a.kind == PcmKind::Float32) enc = 6u;
                else enc = 7u;
                size_t const sb = pcm_kind_bits(a.kind) / 8u;
                size_t const tot = static_cast<size_t>(a.num_frames) * a.channels;
                body.resize(tot * sb);
                for (size_t i = 0; i < tot; ++i) {
                    const uint8_t *s = a.wav_pcm.data() + i * sb;
                    uint8_t *d = body.data() + i * sb;
                    if (sb == 1u) d[0] = static_cast<uint8_t>(s[0] ^ 0x80u);
                    else for (size_t b = 0; b < sb; ++b) d[b] = s[sb - 1u - b];
                }
            }
            uint8_t h[24]{};
            std::memcpy(h, ".snd", 4);
            wr_be32(h + 4u, 24u);
            wr_be32(h + 8u, body.size() > 0xFFFFFFFEULL ? 0xFFFFFFFFu : static_cast<uint32_t>(body.size()));
            wr_be32(h + 12u, enc);
            wr_be32(h + 16u, a.sample_rate);
            wr_be32(h + 20u, a.channels);
            os.write(reinterpret_cast<const char *>(h), 24);
            if (!body.empty()) os.write(reinterpret_cast<const char *>(body.data()), static_cast<std::streamsize>(body.size()));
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
                           : ((sb == 1u) ? PcmKind::Int8 : ((sb == 2u) ? PcmKind::Int16 : ((sb == 3u) ? PcmKind::Int24 : PcmKind::Int32)));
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
                if (!buf.empty()) os.write(reinterpret_cast<const char *>(buf.data()), static_cast<std::streamsize>(buf.size()));
                return;
            }
            if (!spec.valid) {
                if (!a.wav_pcm.empty()) {
                    os.write(reinterpret_cast<const char *>(a.wav_pcm.data()), static_cast<std::streamsize>(a.wav_pcm.size()));
                }
                return;
            }
            DecodedAudio conv = a;
            if (!spec.is_float && spec.bits_per_sample != pcm_kind_bits(a.kind)) {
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
                    if (!spec.big_endian) std::memcpy(d, tmp, sb);
                    else for (size_t b = 0; b < sb; ++b) d[b] = tmp[sb - 1u - b];
                }
            }
            if (!out.empty()) os.write(reinterpret_cast<const char *>(out.data()), static_cast<std::streamsize>(out.size()));
        }

        // =====================================================================
        // Native Pure-C++20 QOA ("Quite OK Audio" .qoa) Lossy Encoder & Decoder
        // =====================================================================
        constexpr int kQoaQuantTab[17] = {7, 7, 7, 5, 5, 3, 3, 1, 0, 0, 2, 2, 4, 4, 6, 6, 6};
        constexpr int kQoaReciprocalTab[16] = {
            65536, 9363, 3121, 1457, 781, 475, 311, 216, 156, 117, 90, 71, 57, 47, 39, 32
        };
        constexpr int kQoaDequantTab[16][8] = {
            {   1,    -1,    3,    -3,    5,    -5,     7,     -7},
            {   5,    -5,   18,   -18,   32,   -32,    49,    -49},
            {  16,   -16,   53,   -53,   95,   -95,   147,   -147},
            {  34,   -34,  113,  -113,  203,  -203,   315,   -315},
            {  63,   -63,  210,  -210,  378,  -378,   588,   -588},
            { 104,  -104,  345,  -345,  621,  -621,   966,   -966},
            { 158,  -158,  528,  -528,  950,  -950,  1477,  -1477},
            { 228,  -228,  760,  -760, 1368, -1368,  2128,  -2128},
            { 316,  -316, 1053, -1053, 1895, -1895,  2947,  -2947},
            { 422,  -422, 1405, -1405, 2529, -2529,  3934,  -3934},
            { 548,  -548, 1828, -1828, 3290, -3290,  5117,  -5117},
            { 696,  -696, 2320, -2320, 4176, -4176,  6496,  -6496},
            { 868,  -868, 2893, -2893, 5207, -5207,  8099,  -8099},
            {1064, -1064, 3548, -3548, 6386, -6386,  9933,  -9933},
            {1286, -1286, 4288, -4288, 7718, -7718, 12005, -12005},
            {1536, -1536, 5120, -5120, 9216, -9216, 14336, -14336}
        };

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

        DecodedAudio decode_qoa_bytes(const uint8_t *data, size_t size) {
            if (size < 16u || std::memcmp(data, "qoaf", 4) != 0) throw std::runtime_error("Invalid QOA header");
            uint32_t const total_samples = rd_be32(data + 4u);
            size_t pos = 8u;
            DecodedAudio out;
            out.kind = PcmKind::Int16;
            uint64_t decoded_frames = 0;

            while (pos + 8u <= size) {
                uint8_t const ch = data[pos];
                uint32_t const sr = rd_be24(data + pos + 1u);
                uint16_t const fsamples = rd_be16(data + pos + 4u);
                uint16_t const fsize = rd_be16(data + pos + 6u);
                if (ch == 0u || ch > 8u || sr == 0u || fsize < 8u + 16u * ch || pos + fsize > size) break;
                if (decoded_frames == 0ULL) {
                    out.channels = ch;
                    out.sample_rate = sr;
                    if (total_samples > 0u) out.wav_pcm.reserve(static_cast<size_t>(total_samples) * ch * 2u);
                } else if (ch != out.channels || sr != out.sample_rate) {
                    throw std::runtime_error("QOA stream changed channel count or sample rate mid-file");
                }
                size_t p = pos + 8u;
                std::array<QoaLms, 8> lms{};
                for (uint8_t c = 0; c < ch; ++c) {
                    for (int i = 0; i < 4; ++i) { lms[c].history[i] = static_cast<int16_t>(rd_be16(data + p)); p += 2u; }
                    for (int i = 0; i < 4; ++i) { lms[c].weights[i] = static_cast<int16_t>(rd_be16(data + p)); p += 2u; }
                }
                size_t const frame_base = out.wav_pcm.size();
                out.wav_pcm.resize(frame_base + static_cast<size_t>(fsamples) * ch * 2u, 0u);
                for (uint16_t s_off = 0; s_off < fsamples; s_off += 20u) {
                    uint16_t const slen = std::min<uint16_t>(20u, static_cast<uint16_t>(fsamples - s_off));
                    for (uint8_t c = 0; c < ch; ++c) {
                        if (p + 8u > pos + fsize) throw std::runtime_error("Truncated QOA slice");
                        uint64_t slice = rd_be64(data + p);
                        p += 8u;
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
                pos += fsize;
            }
            out.num_frames = decoded_frames;
            return out;
        }

        void write_qoa_stream(std::ostream &os, const DecodedAudio &a) {
            if (a.channels == 0u || a.channels > 8u || a.sample_rate > 0xFFFFFFu) {
                throw std::runtime_error("QOA supports 1..8 channels and sample rates up to 16777215 Hz");
            }
            uint8_t fh[8]{};
            std::memcpy(fh, "qoaf", 4);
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
                    for (int i = 0; i < 4; ++i) push_be16(fbuf, static_cast<uint16_t>(static_cast<int16_t>(lms[c].history[i])));
                    for (int i = 0; i < 4; ++i) push_be16(fbuf, static_cast<uint16_t>(static_cast<int16_t>(lms[c].weights[i])));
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
                                int const res = sample - pred;
                                int const scaled = (res * kQoaReciprocalTab[sf] + (res >= 0 ? 32768 : -32768)) >> 16;
                                int const clamped_s = std::clamp(scaled, -8, 8);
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


        // =====================================================================
        // Native Pure-C++20 RFC 9639 FLAC (.flac) Lossless Decoder & Encoder
        // =====================================================================
        uint8_t flac_crc8(const uint8_t *data, size_t len) noexcept {
            uint8_t crc = 0u;
            for (size_t i = 0; i < len; ++i) {
                crc ^= data[i];
                for (int b = 0; b < 8; ++b) {
                    crc = static_cast<uint8_t>((crc & 0x80u) != 0u ? ((crc << 1) ^ 0x07u) : (crc << 1));
                }
            }
            return crc;
        }

        uint16_t flac_crc16(const uint8_t *data, size_t len) noexcept {
            uint16_t crc = 0u;
            for (size_t i = 0; i < len; ++i) {
                crc ^= static_cast<uint16_t>(static_cast<uint16_t>(data[i]) << 8);
                for (int b = 0; b < 8; ++b) {
                    crc = static_cast<uint16_t>((crc & 0x8000u) != 0u ? ((crc << 1) ^ 0x8005u) : (crc << 1));
                }
            }
            return crc;
        }

        class FlacBitReader {
        public:
            FlacBitReader(const uint8_t *data, size_t size) noexcept
                : data_(data), size_(size) {}

            size_t byte_pos() const noexcept { return byte_pos_; }
            void reset_at_byte(size_t p) noexcept {
                byte_pos_ = p;
                bit_off_ = 0;
            }

            uint64_t read_uint(int bits) {
                if (bits <= 0) return 0ULL;
                uint64_t val = 0ULL;
                int rem = bits;
                while (rem > 0) {
                    if (byte_pos_ >= size_) throw std::runtime_error("Unexpected EOF in FLAC bitstream");
                    int const avail = 8 - bit_off_;
                    int const take = std::min(rem, avail);
                    uint8_t const cur = data_[byte_pos_];
                    uint8_t const shifted = static_cast<uint8_t>(cur >> (avail - take));
                    uint8_t const mask = static_cast<uint8_t>((take == 8) ? 0xFFu : ((1u << take) - 1u));
                    val = (val << take) | static_cast<uint64_t>(shifted & mask);
                    bit_off_ += take;
                    if (bit_off_ == 8) {
                        bit_off_ = 0;
                        ++byte_pos_;
                    }
                    rem -= take;
                }
                return val;
            }

            int64_t read_sint(int bits) {
                if (bits <= 0) return 0LL;
                uint64_t const u = read_uint(bits);
                if (bits >= 64) return static_cast<int64_t>(u);
                uint64_t const sign_bit = 1ULL << (bits - 1);
                if ((u & sign_bit) != 0ULL) {
                    uint64_t const mask = ~((1ULL << bits) - 1ULL);
                    return static_cast<int64_t>(u | mask);
                }
                return static_cast<int64_t>(u);
            }

            uint32_t read_unary_zeros() {
                uint32_t q = 0u;
                while (true) {
                    if (byte_pos_ >= size_) throw std::runtime_error("Unexpected EOF in FLAC unary rice code");
                    if (bit_off_ == 0 && data_[byte_pos_] == 0u) {
                        q += 8u;
                        ++byte_pos_;
                        continue;
                    }
                    uint8_t const b = static_cast<uint8_t>((data_[byte_pos_] >> (7 - bit_off_)) & 1u);
                    ++bit_off_;
                    if (bit_off_ == 8) {
                        bit_off_ = 0;
                        ++byte_pos_;
                    }
                    if (b == 1u) return q;
                    ++q;
                }
            }

            void align_to_byte() {
                if (bit_off_ != 0) {
                    uint64_t const pad = read_uint(8 - bit_off_);
                    (void)pad;
                }
            }

            uint64_t read_utf8_uint() {
                if (byte_pos_ >= size_ || bit_off_ != 0) throw std::runtime_error("Misaligned FLAC UTF-8 integer");
                uint8_t const b0 = data_[byte_pos_++];
                if ((b0 & 0x80u) == 0u) return b0;
                int n_cont = 0;
                uint64_t val = 0ULL;
                if ((b0 & 0xE0u) == 0xC0u) { n_cont = 1; val = b0 & 0x1Fu; }
                else if ((b0 & 0xF0u) == 0xE0u) { n_cont = 2; val = b0 & 0x0Fu; }
                else if ((b0 & 0xF8u) == 0xF0u) { n_cont = 3; val = b0 & 0x07u; }
                else if ((b0 & 0xFCu) == 0xF8u) { n_cont = 4; val = b0 & 0x03u; }
                else if ((b0 & 0xFEu) == 0xFCu) { n_cont = 5; val = b0 & 0x01u; }
                else if (b0 == 0xFEu) { n_cont = 6; val = 0ULL; }
                else throw std::runtime_error("Invalid FLAC UTF-8 frame/sample number");
                for (int i = 0; i < n_cont; ++i) {
                    if (byte_pos_ >= size_) throw std::runtime_error("Truncated FLAC UTF-8 integer");
                    uint8_t const bc = data_[byte_pos_++];
                    if ((bc & 0xC0u) != 0x80u) throw std::runtime_error("Invalid FLAC UTF-8 continuation byte");
                    val = (val << 6) | static_cast<uint64_t>(bc & 0x3Fu);
                }
                return val;
            }

        private:
            const uint8_t *data_ = nullptr;
            size_t size_ = 0;
            size_t byte_pos_ = 0;
            int bit_off_ = 0;
        };

        class FlacBitWriter {
        public:
            void reserve(size_t n) { buf_.reserve(n); }
            const std::vector<uint8_t> &bytes() const noexcept { return buf_; }
            size_t bit_size() const noexcept { return buf_.size() * 8u + static_cast<size_t>(bit_cnt_); }

            void write_uint(uint64_t v, int bits) {
                for (int i = bits - 1; i >= 0; --i) {
                    cur_ = static_cast<uint8_t>((cur_ << 1) | static_cast<uint8_t>((v >> i) & 1ULL));
                    ++bit_cnt_;
                    if (bit_cnt_ == 8) {
                        buf_.push_back(cur_);
                        cur_ = 0u;
                        bit_cnt_ = 0;
                    }
                }
            }

            void write_sint(int64_t v, int bits) {
                uint64_t const mask = (bits >= 64) ? ~0ULL : ((1ULL << bits) - 1ULL);
                write_uint(static_cast<uint64_t>(v) & mask, bits);
            }

            void write_unary_zeros(uint32_t q) {
                while (q >= 8u && bit_cnt_ == 0) {
                    buf_.push_back(0u);
                    q -= 8u;
                }
                while (q >= 16u) {
                    write_uint(0ULL, 16);
                    q -= 16u;
                }
                if (q > 0u) write_uint(0ULL, static_cast<int>(q));
                write_uint(1ULL, 1);
            }

            void align_zero() {
                if (bit_cnt_ != 0) {
                    write_uint(0ULL, 8 - bit_cnt_);
                }
            }

            void write_utf8_uint(uint64_t v) {
                align_zero();
                if (v < 0x80ULL) {
                    buf_.push_back(static_cast<uint8_t>(v));
                } else if (v < 0x800ULL) {
                    buf_.push_back(static_cast<uint8_t>(0xC0u | (v >> 6)));
                    buf_.push_back(static_cast<uint8_t>(0x80u | (v & 0x3Fu)));
                } else if (v < 0x10000ULL) {
                    buf_.push_back(static_cast<uint8_t>(0xE0u | (v >> 12)));
                    buf_.push_back(static_cast<uint8_t>(0x80u | ((v >> 6) & 0x3Fu)));
                    buf_.push_back(static_cast<uint8_t>(0x80u | (v & 0x3Fu)));
                } else if (v < 0x200000ULL) {
                    buf_.push_back(static_cast<uint8_t>(0xF0u | (v >> 18)));
                    for (int s = 12; s >= 0; s -= 6) buf_.push_back(static_cast<uint8_t>(0x80u | ((v >> s) & 0x3Fu)));
                } else if (v < 0x4000000ULL) {
                    buf_.push_back(static_cast<uint8_t>(0xF8u | (v >> 24)));
                    for (int s = 18; s >= 0; s -= 6) buf_.push_back(static_cast<uint8_t>(0x80u | ((v >> s) & 0x3Fu)));
                } else if (v < 0x80000000ULL) {
                    buf_.push_back(static_cast<uint8_t>(0xFCu | (v >> 30)));
                    for (int s = 24; s >= 0; s -= 6) buf_.push_back(static_cast<uint8_t>(0x80u | ((v >> s) & 0x3Fu)));
                } else {
                    buf_.push_back(0xFEu);
                    for (int s = 30; s >= 0; s -= 6) buf_.push_back(static_cast<uint8_t>(0x80u | ((v >> s) & 0x3Fu)));
                }
            }

        private:
            std::vector<uint8_t> buf_;
            uint8_t cur_ = 0u;
            int bit_cnt_ = 0;
        };

        void flac_decode_residuals(FlacBitReader &br, uint32_t block_size, int pred_order, std::vector<int64_t> &s) {
            uint64_t const method = br.read_uint(2);
            if (method > 1ULL) throw std::runtime_error("Reserved FLAC residual coding method");
            int const param_bits = (method == 0ULL) ? 4 : 5;
            uint64_t const escape_code = (method == 0ULL) ? 15ULL : 31ULL;
            int const part_order = static_cast<int>(br.read_uint(4));
            uint32_t const num_parts = 1u << part_order;
            if ((block_size % num_parts) != 0u || (block_size >> part_order) < static_cast<uint32_t>(pred_order)) {
                throw std::runtime_error("Invalid FLAC partition order for block size");
            }
            uint32_t const part_samples = block_size >> part_order;
            uint32_t idx = static_cast<uint32_t>(pred_order);
            for (uint32_t p = 0; p < num_parts; ++p) {
                uint32_t const n_res = (p == 0u) ? (part_samples - static_cast<uint32_t>(pred_order)) : part_samples;
                uint64_t const rice_p = br.read_uint(param_bits);
                if (rice_p == escape_code) {
                    int const raw_bps = static_cast<int>(br.read_uint(5));
                    if (raw_bps == 0) {
                        for (uint32_t i = 0; i < n_res; ++i) s[idx++] = 0LL;
                    } else {
                        for (uint32_t i = 0; i < n_res; ++i) s[idx++] = br.read_sint(raw_bps);
                    }
                } else {
                    int const rp = static_cast<int>(rice_p);
                    for (uint32_t i = 0; i < n_res; ++i) {
                        uint64_t const q = br.read_unary_zeros();
                        uint64_t const r = (rp > 0) ? br.read_uint(rp) : 0ULL;
                        uint64_t const u = (q << rp) | r;
                        int64_t const sign_m = -static_cast<int64_t>(u & 1ULL);
                        s[idx++] = static_cast<int64_t>(u >> 1) ^ sign_m;
                    }
                }
            }
        }

        void flac_decode_subframe(FlacBitReader &br, uint32_t block_size, int sub_bps, std::vector<int64_t> &s) {
            s.assign(block_size, 0LL);
            if (br.read_uint(1) != 0ULL) throw std::runtime_error("Non-zero FLAC subframe padding bit");
            int const stype = static_cast<int>(br.read_uint(6));
            int wasted = 0;
            if (br.read_uint(1) != 0ULL) {
                wasted = 1 + static_cast<int>(br.read_unary_zeros());
            }
            if (wasted >= sub_bps) throw std::runtime_error("Invalid FLAC wasted-bits count");
            int const eff_bps = sub_bps - wasted;

            if (stype == 0) {
                int64_t const cval = br.read_sint(eff_bps);
                std::fill(s.begin(), s.end(), cval);
            } else if (stype == 1) {
                for (uint32_t i = 0; i < block_size; ++i) {
                    s[i] = br.read_sint(eff_bps);
                }
            } else if (stype >= 8 && stype <= 12) {
                int const order = stype - 8;
                if (block_size < static_cast<uint32_t>(order)) throw std::runtime_error("FLAC FIXED order exceeds block size");
                for (int i = 0; i < order; ++i) s[static_cast<size_t>(i)] = br.read_sint(eff_bps);
                flac_decode_residuals(br, block_size, order, s);
                for (uint32_t i = static_cast<uint32_t>(order); i < block_size; ++i) {
                    int64_t pred = 0LL;
                    if (order == 1) pred = s[i - 1u];
                    else if (order == 2) pred = 2LL * s[i - 1u] - s[i - 2u];
                    else if (order == 3) pred = 3LL * s[i - 1u] - 3LL * s[i - 2u] + s[i - 3u];
                    else if (order == 4) pred = 4LL * s[i - 1u] - 6LL * s[i - 2u] + 4LL * s[i - 3u] - s[i - 4u];
                    s[i] += pred;
                }
            } else if (stype >= 32 && stype <= 63) {
                int const order = (stype & 31) + 1;
                if (block_size < static_cast<uint32_t>(order)) throw std::runtime_error("FLAC LPC order exceeds block size");
                for (int i = 0; i < order; ++i) s[static_cast<size_t>(i)] = br.read_sint(eff_bps);
                int const qlp_prec = static_cast<int>(br.read_uint(4)) + 1;
                if (qlp_prec == 16) throw std::runtime_error("Invalid FLAC QLP precision 0b1111");
                int const qlp_shift = static_cast<int>(br.read_sint(5));
                if (qlp_shift < 0 || qlp_shift > 31) throw std::runtime_error("Invalid negative FLAC QLP shift");
                int64_t coeffs[32]{};
                for (int i = 0; i < order; ++i) coeffs[i] = br.read_sint(qlp_prec);
                flac_decode_residuals(br, block_size, order, s);
                for (uint32_t i = static_cast<uint32_t>(order); i < block_size; ++i) {
                    int64_t sum = 0LL;
                    for (int k = 0; k < order; ++k) {
                        sum += coeffs[k] * s[i - 1u - static_cast<uint32_t>(k)];
                    }
                    s[i] += (sum >> qlp_shift);
                }
            } else {
                throw std::runtime_error("Reserved FLAC subframe type");
            }

            if (wasted > 0) {
                for (uint32_t i = 0; i < block_size; ++i) {
                    s[i] = static_cast<int64_t>(static_cast<uint64_t>(s[i]) << wasted);
                }
            }
        }

        DecodedAudio decode_flac_bytes(const uint8_t *data, size_t size) {
            size_t off = 0u;
            // Skip optional prepended ID3v2 header present in some wild FLAC files.
            if (size >= 10u && std::memcmp(data, "ID3", 3) == 0) {
                uint32_t const id3_sz = ((static_cast<uint32_t>(data[6] & 0x7Fu) << 21) |
                                         (static_cast<uint32_t>(data[7] & 0x7Fu) << 14) |
                                         (static_cast<uint32_t>(data[8] & 0x7Fu) << 7) |
                                         static_cast<uint32_t>(data[9] & 0x7Fu)) +
                                        10u + (((data[5] & 0x10u) != 0u) ? 10u : 0u);
                if (id3_sz < size) off = id3_sz;
            }
            if (off + 4u > size || std::memcmp(data + off, "fLaC", 4) != 0) {
                throw std::runtime_error("Invalid FLAC stream marker (expected fLaC)");
            }
            off += 4u;

            bool got_streaminfo = false;
            uint32_t si_sr = 0u;
            uint16_t si_ch = 0u, si_bps = 0u;
            uint64_t si_total_samples = 0ULL;
            std::array<uint8_t, 16> si_md5{};
            DecodedAudio out;

            bool is_last_meta = false;
            while (!is_last_meta) {
                if (off + 4u > size) throw std::runtime_error("Truncated FLAC metadata block header");
                uint8_t const mh = data[off];
                is_last_meta = ((mh & 0x80u) != 0u);
                uint8_t const btype = static_cast<uint8_t>(mh & 0x7Fu);
                if (btype == 127u) throw std::runtime_error("Invalid FLAC metadata block type 127");
                uint32_t const blen = rd_be24(data + off + 1u);
                off += 4u;
                if (off + blen > size) throw std::runtime_error("Truncated FLAC metadata block payload");

                if (btype == 0u) {
                    if (blen < 34u) throw std::runtime_error("Invalid FLAC STREAMINFO length");
                    uint64_t const x = rd_be64(data + off + 10u);
                    si_sr = static_cast<uint32_t>((x >> 44) & 0xFFFFFULL);
                    si_ch = static_cast<uint16_t>(((x >> 41) & 0x7ULL) + 1ULL);
                    si_bps = static_cast<uint16_t>(((x >> 36) & 0x1FULL) + 1ULL);
                    si_total_samples = x & 0xFFFFFFFFFULL;
                    std::memcpy(si_md5.data(), data + off + 18u, 16u);
                    got_streaminfo = true;
                } else if (btype == 4u && blen >= 8u) {
                    const uint8_t *vp = data + off;
                    uint32_t const vlen = rd_le32(vp);
                    if (4ULL + vlen + 4ULL <= blen) {
                        size_t cp = 4u + static_cast<size_t>(vlen);
                        uint32_t const ncomm = rd_le32(vp + cp);
                        cp += 4u;
                        for (uint32_t ci = 0; ci < ncomm && cp + 4u <= blen; ++ci) {
                            uint32_t const clen = rd_le32(vp + cp);
                            cp += 4u;
                            if (cp + clen > blen) break;
                            std::string kv(reinterpret_cast<const char *>(vp + cp), clen);
                            cp += clen;
                            size_t const eq = kv.find('=');
                            if (eq != std::string::npos && eq > 0u) {
                                out.tags[kv.substr(0u, eq)] = kv.substr(eq + 1u);
                            }
                        }
                    }
                }
                off += blen;
            }
            if (!got_streaminfo || si_sr == 0u || si_ch == 0u || si_bps < 4u || si_bps > 32u) {
                throw std::runtime_error("Missing or invalid FLAC STREAMINFO");
            }

            uint16_t const md5_bytes = static_cast<uint16_t>((si_bps + 7u) / 8u);
            uint16_t const wav_bytes = (si_bps <= 8u) ? 1u : ((si_bps <= 16u) ? 2u : ((si_bps <= 24u) ? 3u : 4u));
            int const wav_shift = static_cast<int>(wav_bytes * 8u) - static_cast<int>(si_bps);
            out.sample_rate = si_sr;
            out.channels = si_ch;
            out.kind = (wav_bytes == 1u) ? PcmKind::Int8
                       : ((wav_bytes == 2u) ? PcmKind::Int16 : ((wav_bytes == 3u) ? PcmKind::Int24 : PcmKind::Int32));
            if (si_total_samples > 0ULL) {
                out.wav_pcm.reserve(static_cast<size_t>(si_total_samples) * si_ch * wav_bytes);
            }

            takenc::MD5 md5;
            std::vector<uint8_t> md5_frame_buf;
            std::vector<std::vector<int64_t>> ch_buf(si_ch);

            FlacBitReader br(data, size);
            br.reset_at_byte(off);
            uint64_t total_decoded = 0ULL;

            while (br.byte_pos() < size) {
                // Skip any trailing zero padding or APE/ID3 tags at EOF if present
                size_t const frame_start = br.byte_pos();
                if (frame_start + 6u > size) break;
                if (data[frame_start] != 0xFFu || (data[frame_start + 1u] & 0xFCu) != 0xF8u) {
                    if (total_decoded > 0ULL && (si_total_samples == 0ULL || total_decoded >= si_total_samples)) break;
                    throw std::runtime_error("Lost FLAC frame sync");
                }
                uint8_t const b2 = data[frame_start + 2u];
                uint8_t const b3 = data[frame_start + 3u];
                uint8_t const bs_code = static_cast<uint8_t>((b2 >> 4) & 0x0Fu);
                uint8_t const sr_code = static_cast<uint8_t>(b2 & 0x0Fu);
                uint8_t const ch_assign = static_cast<uint8_t>((b3 >> 4) & 0x0Fu);
                uint8_t const bps_code = static_cast<uint8_t>((b3 >> 1) & 0x07u);
                if (bs_code == 0u || sr_code == 15u || ch_assign > 10u || (b3 & 1u) != 0u) {
                    throw std::runtime_error("Invalid FLAC frame header fields");
                }

                uint16_t const f_ch = (ch_assign < 8u) ? static_cast<uint16_t>(ch_assign + 1u) : 2u;
                if (f_ch != si_ch) throw std::runtime_error("FLAC frame channel count mismatch");

                uint16_t f_bps = si_bps;
                if (bps_code == 1u) f_bps = 8u;
                else if (bps_code == 2u) f_bps = 12u;
                else if (bps_code == 4u) f_bps = 16u;
                else if (bps_code == 5u) f_bps = 20u;
                else if (bps_code == 6u) f_bps = 24u;
                else if (bps_code == 7u) f_bps = 32u;
                else if (bps_code != 0u) throw std::runtime_error("Reserved FLAC sample size code");

                br.reset_at_byte(frame_start + 4u);
                (void)br.read_utf8_uint();

                uint32_t block_size = 0u;
                if (bs_code == 1u) block_size = 192u;
                else if (bs_code >= 2u && bs_code <= 5u) block_size = 576u << (bs_code - 2u);
                else if (bs_code == 6u) block_size = static_cast<uint32_t>(br.read_uint(8)) + 1u;
                else if (bs_code == 7u) block_size = static_cast<uint32_t>(br.read_uint(16)) + 1u;
                else block_size = 256u << (bs_code - 8u);

                if (sr_code == 12u) (void)br.read_uint(8);
                else if (sr_code == 13u || sr_code == 14u) (void)br.read_uint(16);

                size_t const hdr_len = br.byte_pos() - frame_start;
                uint8_t const expected_crc8 = static_cast<uint8_t>(br.read_uint(8));
                if (flac_crc8(data + frame_start, hdr_len) != expected_crc8) {
                    throw std::runtime_error("FLAC frame header CRC-8 mismatch");
                }

                for (uint16_t c = 0; c < f_ch; ++c) {
                    int sub_bps = static_cast<int>(f_bps);
                    if ((ch_assign == 8u && c == 1u) || (ch_assign == 9u && c == 0u) || (ch_assign == 10u && c == 1u)) {
                        ++sub_bps;
                    }
                    flac_decode_subframe(br, block_size, sub_bps, ch_buf[c]);
                }

                br.align_to_byte();
                size_t const body_end = br.byte_pos();
                uint16_t const expected_crc16 = static_cast<uint16_t>(br.read_uint(16));
                if (flac_crc16(data + frame_start, body_end - frame_start) != expected_crc16) {
                    throw std::runtime_error("FLAC frame footer CRC-16 mismatch");
                }

                if (ch_assign == 8u) {
                    for (uint32_t i = 0; i < block_size; ++i) ch_buf[1][i] = ch_buf[0][i] - ch_buf[1][i];
                } else if (ch_assign == 9u) {
                    for (uint32_t i = 0; i < block_size; ++i) ch_buf[0][i] = ch_buf[1][i] + ch_buf[0][i];
                } else if (ch_assign == 10u) {
                    for (uint32_t i = 0; i < block_size; ++i) {
                        int64_t const side = ch_buf[1][i];
                        int64_t const mid = (ch_buf[0][i] << 1) | (side & 1LL);
                        ch_buf[0][i] = (mid + side) >> 1;
                        ch_buf[1][i] = (mid - side) >> 1;
                    }
                }

                md5_frame_buf.resize(static_cast<size_t>(block_size) * f_ch * md5_bytes);
                size_t const wav_base = out.wav_pcm.size();
                out.wav_pcm.resize(wav_base + static_cast<size_t>(block_size) * f_ch * wav_bytes);
                uint8_t *mp = md5_frame_buf.data();
                uint8_t *wp = out.wav_pcm.data() + wav_base;

                for (uint32_t i = 0; i < block_size; ++i) {
                    for (uint16_t c = 0; c < f_ch; ++c) {
                        int64_t const s = ch_buf[c][i];
                        uint32_t const mu = static_cast<uint32_t>(s);
                        for (uint16_t b = 0; b < md5_bytes; ++b) {
                            *mp++ = static_cast<uint8_t>((mu >> (b * 8u)) & 0xFFu);
                        }
                        int64_t const ws = (wav_shift > 0) ? (s << wav_shift) : s;
                        if (wav_bytes == 1u) {
                            *wp++ = static_cast<uint8_t>(ws + 128LL);
                        } else if (wav_bytes == 2u) {
                            wr_le16(wp, static_cast<uint16_t>(static_cast<int16_t>(ws)));
                            wp += 2;
                        } else if (wav_bytes == 3u) {
                            uint32_t const wu = static_cast<uint32_t>(ws);
                            wp[0] = static_cast<uint8_t>(wu & 0xFFu);
                            wp[1] = static_cast<uint8_t>((wu >> 8) & 0xFFu);
                            wp[2] = static_cast<uint8_t>((wu >> 16) & 0xFFu);
                            wp += 3;
                        } else {
                            wr_le32(wp, static_cast<uint32_t>(ws));
                            wp += 4;
                        }
                    }
                }
                md5.update(md5_frame_buf.data(), md5_frame_buf.size());
                total_decoded += block_size;
            }

            md5.finalize();
            bool md5_nonzero = false;
            for (uint8_t b : si_md5) {
                if (b != 0u) { md5_nonzero = true; break; }
            }
            if (md5_nonzero && md5.digest() != si_md5) {
                throw std::runtime_error("FLAC STREAMINFO MD5 verification failed");
            }
            out.num_frames = total_decoded;
            return out;
        }

        void flac_encode_rice_partitioned(FlacBitWriter &bw,
                                          const int64_t *res,
                                          uint32_t block_size,
                                          int pred_order,
                                          int max_porder) {
            int best_po = 0;
            int best_method = 0;
            uint64_t best_bits = UINT64_MAX;
            std::vector<int> best_params;

            for (int po = 0; po <= max_porder; ++po) {
                uint32_t const nparts = 1u << po;
                if ((block_size % nparts) != 0u) continue;
                uint32_t const psamp = block_size >> po;
                if (psamp <= static_cast<uint32_t>(pred_order)) break;

                std::vector<int> params(nparts, 0);
                int need_method = 0;
                uint64_t tot_bits = 6ULL;
                uint32_t r_off = 0u;
                bool ok = true;

                for (uint32_t p = 0; p < nparts; ++p) {
                    uint32_t const cnt = (p == 0u) ? (psamp - static_cast<uint32_t>(pred_order)) : psamp;
                    uint64_t sum_u = 0ULL;
                    uint64_t max_u = 0ULL;
                    for (uint32_t i = 0; i < cnt; ++i) {
                        int64_t const v = res[r_off + i];
                        uint64_t const u = (v >= 0LL) ? (static_cast<uint64_t>(v) << 1)
                                                      : ((static_cast<uint64_t>(-(v + 1LL)) << 1) | 1ULL);
                        sum_u += u;
                        if (u > max_u) max_u = u;
                    }
                    int k = 0;
                    if (cnt > 0u && sum_u > cnt) {
                        uint64_t const mean = sum_u / cnt;
                        k = std::clamp(63 - std::countl_zero(mean | 1ULL), 0, 30);
                    }
                    // Check k-1, k, k+1 cleanly against quotient overflow
                    int best_k = k;
                    uint64_t best_pbits = UINT64_MAX;
                    for (int cand = std::max(0, k - 1); cand <= std::min(30, k + 2); ++cand) {
                        if ((max_u >> cand) > 32768ULL) continue;
                        uint64_t pbits = 0ULL;
                        for (uint32_t i = 0; i < cnt; ++i) {
                            int64_t const v = res[r_off + i];
                            uint64_t const u = (v >= 0LL) ? (static_cast<uint64_t>(v) << 1)
                                                          : ((static_cast<uint64_t>(-(v + 1LL)) << 1) | 1ULL);
                            pbits += (u >> cand) + 1ULL + static_cast<uint64_t>(cand);
                        }
                        if (pbits < best_pbits) {
                            best_pbits = pbits;
                            best_k = cand;
                        }
                    }
                    if (best_pbits == UINT64_MAX) { ok = false; break; }
                    if (best_k >= 15) need_method = 1;
                    params[p] = best_k;
                    tot_bits += best_pbits;
                    r_off += cnt;
                }
                if (!ok) continue;
                tot_bits += static_cast<uint64_t>(nparts) * (need_method == 0 ? 4ULL : 5ULL);
                if (tot_bits < best_bits) {
                    best_bits = tot_bits;
                    best_po = po;
                    best_method = need_method;
                    best_params = std::move(params);
                }
            }

            if (best_bits == UINT64_MAX) {
                // Escape partition fallback (method 1, order 0, escape 31, raw 31-bit or 0-bit)
                bw.write_uint(1ULL, 2);
                bw.write_uint(0ULL, 4);
                bw.write_uint(31ULL, 5);
                uint32_t const cnt = block_size - static_cast<uint32_t>(pred_order);
                int need_b = 0;
                for (uint32_t i = 0; i < cnt; ++i) {
                    int64_t const v = res[i];
                    uint64_t const mag = (v < 0LL) ? static_cast<uint64_t>(~v) : static_cast<uint64_t>(v);
                    int const b = (mag == 0ULL) ? 1 : (65 - std::countl_zero(mag));
                    if (b > need_b) need_b = b;
                }
                need_b = std::min(need_b, 31);
                bw.write_uint(static_cast<uint64_t>(need_b), 5);
                for (uint32_t i = 0; i < cnt; ++i) bw.write_sint(res[i], need_b);
                return;
            }

            int const pbits = (best_method == 0) ? 4 : 5;
            bw.write_uint(static_cast<uint64_t>(best_method), 2);
            bw.write_uint(static_cast<uint64_t>(best_po), 4);
            uint32_t const nparts = 1u << best_po;
            uint32_t const psamp = block_size >> best_po;
            uint32_t r_off = 0u;
            for (uint32_t p = 0; p < nparts; ++p) {
                uint32_t const cnt = (p == 0u) ? (psamp - static_cast<uint32_t>(pred_order)) : psamp;
                int const rp = best_params[p];
                bw.write_uint(static_cast<uint64_t>(rp), pbits);
                uint64_t const rmask = (rp > 0) ? ((1ULL << rp) - 1ULL) : 0ULL;
                for (uint32_t i = 0; i < cnt; ++i) {
                    int64_t const v = res[r_off + i];
                    uint64_t const u = (v >= 0LL) ? (static_cast<uint64_t>(v) << 1)
                                                  : ((static_cast<uint64_t>(-(v + 1LL)) << 1) | 1ULL);
                    bw.write_unary_zeros(static_cast<uint32_t>(u >> rp));
                    if (rp > 0) bw.write_uint(u & rmask, rp);
                }
                r_off += cnt;
            }
        }

        FlacBitWriter flac_encode_best_subframe(const std::vector<int64_t> &raw_s, int sub_bps, int preset) {
            uint32_t const n = static_cast<uint32_t>(raw_s.size());
            bool all_eq = true;
            for (uint32_t i = 1; i < n; ++i) {
                if (raw_s[i] != raw_s[0]) { all_eq = false; break; }
            }
            if (all_eq) {
                FlacBitWriter bw;
                bw.write_uint(0ULL, 1);
                bw.write_uint(0ULL, 6); // CONSTANT
                bw.write_uint(0ULL, 1);
                bw.write_sint(raw_s[0], sub_bps);
                return bw;
            }

            uint64_t or_all = 0ULL;
            for (uint32_t i = 0; i < n; ++i) or_all |= static_cast<uint64_t>(raw_s[i]);
            int wasted = 0;
            if (or_all != 0ULL) {
                wasted = std::min(std::countr_zero(or_all), sub_bps - 2);
            }
            int const eff_bps = sub_bps - wasted;
            std::vector<int64_t> s(n);
            for (uint32_t i = 0; i < n; ++i) s[i] = raw_s[i] >> wasted;

            auto write_sub_hdr = [&](FlacBitWriter &bw, int stype_code) {
                bw.write_uint(0ULL, 1);
                bw.write_uint(static_cast<uint64_t>(stype_code), 6);
                if (wasted > 0) {
                    bw.write_uint(1ULL, 1);
                    bw.write_unary_zeros(static_cast<uint32_t>(wasted - 1));
                } else {
                    bw.write_uint(0ULL, 1);
                }
            };

            // Verbatim upper bound
            FlacBitWriter best_bw;
            write_sub_hdr(best_bw, 1);
            for (uint32_t i = 0; i < n; ++i) best_bw.write_sint(s[i], eff_bps);

            int const max_po = (preset >= 3) ? 6 : ((preset >= 1) ? 5 : 3);
            std::vector<int64_t> res(n);

            // Evaluate FIXED orders 0..4
            int best_fixed_ord = 0;
            uint64_t best_fixed_l1 = UINT64_MAX;
            for (int ord = 0; ord <= 4 && n > static_cast<uint32_t>(ord); ++ord) {
                uint64_t l1 = 0ULL;
                bool ovf = false;
                for (uint32_t i = static_cast<uint32_t>(ord); i < n; ++i) {
                    int64_t pred = 0LL;
                    if (ord == 1) pred = s[i - 1u];
                    else if (ord == 2) pred = 2LL * s[i - 1u] - s[i - 2u];
                    else if (ord == 3) pred = 3LL * s[i - 1u] - 3LL * s[i - 2u] + s[i - 3u];
                    else if (ord == 4) pred = 4LL * s[i - 1u] - 6LL * s[i - 2u] + 4LL * s[i - 3u] - s[i - 4u];
                    int64_t const r = s[i] - pred;
                    uint64_t const a = (r < 0LL) ? static_cast<uint64_t>(-r) : static_cast<uint64_t>(r);
                    if (a >= (1ULL << 31)) { ovf = true; break; }
                    l1 += a;
                }
                if (!ovf && l1 < best_fixed_l1) {
                    best_fixed_l1 = l1;
                    best_fixed_ord = ord;
                }
            }
            if (best_fixed_l1 != UINT64_MAX) {
                int const ord = best_fixed_ord;
                uint32_t const cnt = n - static_cast<uint32_t>(ord);
                for (uint32_t i = 0; i < cnt; ++i) {
                    uint32_t const idx = i + static_cast<uint32_t>(ord);
                    int64_t pred = 0LL;
                    if (ord == 1) pred = s[idx - 1u];
                    else if (ord == 2) pred = 2LL * s[idx - 1u] - s[idx - 2u];
                    else if (ord == 3) pred = 3LL * s[idx - 1u] - 3LL * s[idx - 2u] + s[idx - 3u];
                    else if (ord == 4) pred = 4LL * s[idx - 1u] - 6LL * s[idx - 2u] + 4LL * s[idx - 3u] - s[idx - 4u];
                    res[i] = s[idx] - pred;
                }
                FlacBitWriter fbw;
                write_sub_hdr(fbw, 8 + ord);
                for (int i = 0; i < ord; ++i) fbw.write_sint(s[static_cast<size_t>(i)], eff_bps);
                flac_encode_rice_partitioned(fbw, res.data(), n, ord, max_po);
                if (fbw.bit_size() < best_bw.bit_size()) best_bw = std::move(fbw);
            }

            // Evaluate Autocorrelation Levinson-Durbin QLP LPC (order 8 and 12) when preset >= 1
            if (preset >= 1 && n >= 64u) {
                constexpr int kMaxOrd = 12;
                int const max_lpc = (preset >= 3) ? 12 : 8;
                double r_ac[kMaxOrd + 1]{};
                for (int lag = 0; lag <= max_lpc; ++lag) {
                    double acc = 0.0;
                    for (uint32_t i = static_cast<uint32_t>(lag); i < n; ++i) {
                        acc += static_cast<double>(s[i]) * static_cast<double>(s[i - static_cast<uint32_t>(lag)]);
                    }
                    r_ac[lag] = acc;
                }
                if (r_ac[0] > 1.0) {
                    double lpc[kMaxOrd + 1][kMaxOrd + 1]{};
                    double err = r_ac[0];
                    bool lpc_ok = true;
                    for (int m = 1; m <= max_lpc; ++m) {
                        double num = r_ac[m];
                        for (int j = 1; j < m; ++j) num -= lpc[m - 1][j] * r_ac[m - j];
                        double const k_ref = num / err;
                        if (!std::isfinite(k_ref) || std::abs(k_ref) >= 0.999999) { lpc_ok = false; break; }
                        lpc[m][m] = k_ref;
                        for (int j = 1; j < m; ++j) lpc[m][j] = lpc[m - 1][j] - k_ref * lpc[m - 1][m - j];
                        err *= (1.0 - k_ref * k_ref);
                        if (err <= 1e-9) break;
                    }
                    int const cand_orders[2] = {8, 12};
                    int const n_cand = (preset >= 3) ? 2 : 1;
                    for (int ci = 0; ci < n_cand && lpc_ok; ++ci) {
                        int const ord = cand_orders[ci];
                        double max_c = 0.0;
                        for (int k = 1; k <= ord; ++k) max_c = std::max(max_c, std::abs(lpc[ord][k]));
                        if (max_c < 1e-6) continue;
                        constexpr int kQlpPrec = 12;
                        int qlp_shift = 10;
                        while (qlp_shift > 0 && max_c * static_cast<double>(1 << qlp_shift) >= 2047.0) --qlp_shift;
                        int64_t qcoeff[12]{};
                        for (int k = 0; k < ord; ++k) {
                            long long const q = std::llround(lpc[ord][k + 1] * static_cast<double>(1 << qlp_shift));
                            qcoeff[k] = std::clamp<int64_t>(q, -2048LL, 2047LL);
                        }
                        bool ovf = false;
                        uint32_t const cnt = n - static_cast<uint32_t>(ord);
                        for (uint32_t i = 0; i < cnt; ++i) {
                            uint32_t const idx = i + static_cast<uint32_t>(ord);
                            int64_t sum = 0LL;
                            for (int k = 0; k < ord; ++k) sum += qcoeff[k] * s[idx - 1u - static_cast<uint32_t>(k)];
                            int64_t const rv = s[idx] - (sum >> qlp_shift);
                            uint64_t const a = (rv < 0LL) ? static_cast<uint64_t>(-rv) : static_cast<uint64_t>(rv);
                            if (a >= (1ULL << 31)) { ovf = true; break; }
                            res[i] = rv;
                        }
                        if (ovf) continue;
                        FlacBitWriter lbw;
                        write_sub_hdr(lbw, 32 + (ord - 1));
                        for (int i = 0; i < ord; ++i) lbw.write_sint(s[static_cast<size_t>(i)], eff_bps);
                        lbw.write_uint(static_cast<uint64_t>(kQlpPrec - 1), 4);
                        lbw.write_sint(qlp_shift, 5);
                        for (int k = 0; k < ord; ++k) lbw.write_sint(qcoeff[k], kQlpPrec);
                        flac_encode_rice_partitioned(lbw, res.data(), n, ord, max_po);
                        if (lbw.bit_size() < best_bw.bit_size()) best_bw = std::move(lbw);
                    }
                }
            }
            return best_bw;
        }

        void write_flac_stream(std::ostream &os,
                               const DecodedAudio &src_a,
                               int preset,
                               const std::map<std::string, std::string> &tags) {
            if (src_a.channels == 0u || src_a.channels > 8u || src_a.sample_rate == 0u || src_a.sample_rate > 655350u) {
                throw std::runtime_error("FLAC supports 1..8 channels and sample rates up to 655350 Hz");
            }
            DecodedAudio a_holder;
            const DecodedAudio *ap = &src_a;
            if (src_a.kind == PcmKind::Float32 || src_a.kind == PcmKind::Float64) {
                a_holder = src_a;
                convert_pcm_bits_in_place(a_holder, 24);
                ap = &a_holder;
            }
            const DecodedAudio &a = *ap;
            uint16_t const bps = pcm_kind_bits(a.kind);
            uint16_t const sb = bps / 8u;

            // Precompute STREAMINFO 128-bit MD5 over signed LE PCM bytes so even piped stdout gets valid MD5!
            takenc::MD5 md5;
            if (bps == 8u) {
                std::vector<uint8_t> s8(a.wav_pcm.size());
                for (size_t i = 0; i < s8.size(); ++i) s8[i] = static_cast<uint8_t>(a.wav_pcm[i] ^ 0x80u);
                if (!s8.empty()) md5.update(s8.data(), s8.size());
            } else if (!a.wav_pcm.empty()) {
                md5.update(a.wav_pcm.data(), a.wav_pcm.size());
            }
            md5.finalize();
            auto const md5_dig = md5.digest();

            constexpr uint32_t kBlockSize = 4096u;
            uint16_t const min_bs = (a.num_frames > 0ULL && a.num_frames < kBlockSize)
                                        ? static_cast<uint16_t>(a.num_frames)
                                        : static_cast<uint16_t>(kBlockSize);
            uint16_t const max_bs = static_cast<uint16_t>(kBlockSize);

            std::vector<uint8_t> hdr;
            hdr.reserve(512u);
            hdr.insert(hdr.end(), {'f', 'L', 'a', 'C'});

            // Metadata Block 0: STREAMINFO (34 bytes)
            bool const has_vc = !tags.empty();
            hdr.push_back(has_vc ? 0x00u : 0x80u);
            push_be24(hdr, 34u);
            push_be16(hdr, min_bs);
            push_be16(hdr, max_bs);
            push_be24(hdr, 0u);
            push_be24(hdr, 0u);
            uint64_t const si_x = (static_cast<uint64_t>(a.sample_rate & 0xFFFFFu) << 44) |
                                  (static_cast<uint64_t>((a.channels - 1u) & 0x7u) << 41) |
                                  (static_cast<uint64_t>((bps - 1u) & 0x1Fu) << 36) |
                                  (a.num_frames & 0xFFFFFFFFFULL);
            push_be64(hdr, si_x);
            hdr.insert(hdr.end(), md5_dig.begin(), md5_dig.end());

            // Metadata Block 4: VORBIS_COMMENT (little-endian lengths!)
            if (has_vc) {
                std::vector<uint8_t> vc;
                const char *vendor = "takc";
                push_le32(vc, 4u);
                vc.insert(vc.end(), vendor, vendor + 4);
                uint32_t valid_cnt = 0u;
                for (const auto &[k, v] : tags) {
                    if (!k.empty() && k.find('=') == std::string::npos) ++valid_cnt;
                }
                push_le32(vc, valid_cnt);
                for (const auto &[k, v] : tags) {
                    if (k.empty() || k.find('=') != std::string::npos) continue;
                    std::string const entry = k + "=" + v;
                    push_le32(vc, static_cast<uint32_t>(entry.size()));
                    vc.insert(vc.end(), entry.begin(), entry.end());
                }
                hdr.push_back(0x84u); // is_last=1, type=4
                push_be24(hdr, static_cast<uint32_t>(vc.size()));
                hdr.insert(hdr.end(), vc.begin(), vc.end());
            }
            os.write(reinterpret_cast<const char *>(hdr.data()), static_cast<std::streamsize>(hdr.size()));

            uint8_t sr_code = 0u;
            if (a.sample_rate == 88200u) sr_code = 1u;
            else if (a.sample_rate == 176400u) sr_code = 2u;
            else if (a.sample_rate == 192000u) sr_code = 3u;
            else if (a.sample_rate == 8000u) sr_code = 4u;
            else if (a.sample_rate == 16000u) sr_code = 5u;
            else if (a.sample_rate == 22050u) sr_code = 6u;
            else if (a.sample_rate == 24000u) sr_code = 7u;
            else if (a.sample_rate == 32000u) sr_code = 8u;
            else if (a.sample_rate == 44100u) sr_code = 9u;
            else if (a.sample_rate == 48000u) sr_code = 10u;
            else if (a.sample_rate == 96000u) sr_code = 11u;

            uint8_t bps_code = 0u;
            if (bps == 8u) bps_code = 1u;
            else if (bps == 16u) bps_code = 4u;
            else if (bps == 24u) bps_code = 6u;
            // For 32-bit, bps_code = 0 (use STREAMINFO) maximizes compatibility across FLAC decoders.

            std::vector<std::vector<int64_t>> ch_s(a.channels);
            uint64_t pos = 0ULL;
            uint64_t frame_num = 0ULL;
            while (pos < a.num_frames || (a.num_frames == 0ULL && frame_num == 0ULL)) {
                uint32_t const n = static_cast<uint32_t>(std::min<uint64_t>(kBlockSize, a.num_frames - pos));
                if (n == 0u) break;
                for (uint16_t c = 0; c < a.channels; ++c) {
                    ch_s[c].resize(n);
                    for (uint32_t i = 0; i < n; ++i) {
                        size_t const idx = (static_cast<size_t>(pos + i) * a.channels + c) * sb;
                        const uint8_t *p = a.wav_pcm.data() + idx;
                        if (bps == 8u) ch_s[c][i] = static_cast<int64_t>(p[0]) - 128LL;
                        else if (bps == 16u) ch_s[c][i] = static_cast<int16_t>(rd_le16(p));
                        else if (bps == 24u) ch_s[c][i] = sign_extend24(rd_le24(p));
                        else ch_s[c][i] = static_cast<int32_t>(rd_le32(p));
                    }
                }

                uint8_t ch_assign = static_cast<uint8_t>(a.channels - 1u);
                std::vector<FlacBitWriter> best_subs(a.channels);
                if (a.channels == 2u) {
                    FlacBitWriter sub_l = flac_encode_best_subframe(ch_s[0], bps, preset);
                    FlacBitWriter sub_r = flac_encode_best_subframe(ch_s[1], bps, preset);
                    size_t best_bits = sub_l.bit_size() + sub_r.bit_size();
                    ch_assign = 1u;

                    std::vector<int64_t> mid(n), side(n);
                    for (uint32_t i = 0; i < n; ++i) {
                        side[i] = ch_s[0][i] - ch_s[1][i];
                        mid[i] = (ch_s[0][i] + ch_s[1][i]) >> 1;
                    }
                    FlacBitWriter sub_s = flac_encode_best_subframe(side, bps + 1, preset);
                    FlacBitWriter sub_m = flac_encode_best_subframe(mid, bps, preset);

                    size_t const ms_bits = sub_m.bit_size() + sub_s.bit_size();
                    size_t const ls_bits = sub_l.bit_size() + sub_s.bit_size();
                    size_t const sr_bits = sub_s.bit_size() + sub_r.bit_size();

                    best_subs[0] = std::move(sub_l);
                    best_subs[1] = std::move(sub_r);
                    if (ms_bits < best_bits && ms_bits <= ls_bits && ms_bits <= sr_bits) {
                        ch_assign = 10u;
                        best_subs[0] = std::move(sub_m);
                        best_subs[1] = std::move(sub_s);
                    } else if (ls_bits < best_bits && ls_bits <= sr_bits) {
                        ch_assign = 8u;
                        best_subs[1] = std::move(sub_s);
                    } else if (sr_bits < best_bits) {
                        ch_assign = 9u;
                        best_subs[0] = std::move(sub_s);
                    }
                } else {
                    for (uint16_t c = 0; c < a.channels; ++c) {
                        best_subs[c] = flac_encode_best_subframe(ch_s[c], bps, preset);
                    }
                }

                uint8_t const bs_code = (n == 4096u) ? 12u : 7u;
                FlacBitWriter fbw;
                fbw.reserve(n * a.channels * sb + 64u);
                fbw.write_uint(0xFFF8ULL, 16); // sync + fixed blocking strategy (0)
                fbw.write_uint(bs_code, 4);
                fbw.write_uint(sr_code, 4);
                fbw.write_uint(ch_assign, 4);
                fbw.write_uint(bps_code, 3);
                fbw.write_uint(0ULL, 1);
                fbw.write_utf8_uint(frame_num);
                if (bs_code == 7u) fbw.write_uint(n - 1u, 16);
                uint8_t const crc8 = flac_crc8(fbw.bytes().data(), fbw.bytes().size());
                fbw.write_uint(crc8, 8);

                // Concatenate bit-packed subframes
                for (uint16_t c = 0; c < a.channels; ++c) {
                    const auto &sb_bytes = best_subs[c].bytes();
                    size_t const total_b = best_subs[c].bit_size();
                    size_t const full_bytes = sb_bytes.size();
                    for (size_t bi = 0; bi < full_bytes; ++bi) fbw.write_uint(sb_bytes[bi], 8);
                    size_t const rem_b = total_b - full_bytes * 8u;
                    if (rem_b > 0u) {
                        // Extract unwritten tail bits via copy + align
                        FlacBitWriter tail = best_subs[c];
                        tail.align_zero();
                        uint8_t const last_byte = tail.bytes().back();
                        fbw.write_uint(static_cast<uint64_t>(last_byte >> (8u - rem_b)), static_cast<int>(rem_b));
                    }
                }
                fbw.align_zero();
                uint16_t const crc16 = flac_crc16(fbw.bytes().data(), fbw.bytes().size());
                fbw.write_uint(crc16, 16);

                os.write(reinterpret_cast<const char *>(fbw.bytes().data()),
                         static_cast<std::streamsize>(fbw.bytes().size()));
                pos += n;
                ++frame_num;
            }
            if (!os) throw std::runtime_error("Failed writing FLAC stream");
        }

        // =====================================================================
        // File / Stream Helpers & Safe Subprocess FFmpeg / FFprobe Bridge
        // =====================================================================
        std::vector<uint8_t> slurp_file_or_stdin(const std::string &path) {
            std::vector<uint8_t> buf;
            if (path == "-") {
#ifdef _WIN32
                (void)_setmode(_fileno(stdin), _O_BINARY);
#endif
                char chunk[65536];
                while (std::cin.read(chunk, sizeof(chunk)) || std::cin.gcount() > 0) {
                    auto const n = static_cast<size_t>(std::cin.gcount());
                    buf.insert(buf.end(), reinterpret_cast<const uint8_t *>(chunk),
                               reinterpret_cast<const uint8_t *>(chunk) + n);
                    if (!std::cin) break;
                }
                return buf;
            }
            std::ifstream ifs(path, std::ios::binary | std::ios::ate);
            if (!ifs) throw std::runtime_error("Cannot open input audio file: " + path);
            auto const end_pos = ifs.tellg();
            if (end_pos > 0) {
                buf.resize(static_cast<size_t>(end_pos));
                ifs.seekg(0, std::ios::beg);
                ifs.read(reinterpret_cast<char *>(buf.data()), static_cast<std::streamsize>(buf.size()));
                buf.resize(static_cast<size_t>(ifs.gcount()));
            }
            return buf;
        }

        void stream_file_to_stdout(const std::string &path) {
#ifdef _WIN32
            (void)_setmode(_fileno(stdout), _O_BINARY);
#endif
            std::ifstream ifs(path, std::ios::binary);
            if (!ifs) throw std::runtime_error("Cannot open temporary output file for stdout streaming");
            char chunk[65536];
            while (ifs.read(chunk, sizeof(chunk)) || ifs.gcount() > 0) {
                std::cout.write(chunk, ifs.gcount());
                if (!std::cout) throw std::runtime_error("Failed writing encoded audio to stdout");
                if (!ifs) break;
            }
            std::cout.flush();
        }

        struct ProcResult {
            int exit_code = -1;
            bool spawn_failed = false;
            std::string output;
        };

#ifdef _WIN32
        struct WinHandleGuard {
            HANDLE h = nullptr;
            explicit WinHandleGuard(HANDLE handle) noexcept : h(handle) {}
            WinHandleGuard(const WinHandleGuard &) = delete;
            WinHandleGuard &operator=(const WinHandleGuard &) = delete;
            ~WinHandleGuard() noexcept {
                if (h != nullptr && h != INVALID_HANDLE_VALUE) {
                    CloseHandle(h);
                    h = nullptr;
                }
            }
        };

        std::wstring widen_arg_utf8_or_acp(const std::string &s) {
            if (s.empty()) return std::wstring();
            int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
            UINT cp = CP_UTF8;
            DWORD flags = MB_ERR_INVALID_CHARS;
            if (n <= 0) {
                cp = CP_ACP;
                flags = 0;
                n = MultiByteToWideChar(cp, flags, s.data(), static_cast<int>(s.size()), nullptr, 0);
            }
            if (n <= 0) return std::wstring(s.begin(), s.end());
            std::wstring w(static_cast<size_t>(n), L'\0');
            MultiByteToWideChar(cp, flags, s.data(), static_cast<int>(s.size()), w.data(), n);
            return w;
        }

        void append_win32_quoted_arg(std::wstring &cmd, const std::wstring &arg) {
            if (!cmd.empty()) cmd.push_back(L' ');
            if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
                cmd.append(arg);
                return;
            }
            cmd.push_back(L'"');
            for (size_t i = 0;; ++i) {
                size_t num_bs = 0u;
                while (i < arg.size() && arg[i] == L'\\') {
                    ++i;
                    ++num_bs;
                }
                if (i == arg.size()) {
                    cmd.append(num_bs * 2u, L'\\');
                    break;
                }
                if (arg[i] == L'"') {
                    cmd.append(num_bs * 2u + 1u, L'\\');
                    cmd.push_back(L'"');
                } else {
                    cmd.append(num_bs, L'\\');
                    cmd.push_back(arg[i]);
                }
            }
            cmd.push_back(L'"');
        }

        ProcResult run_process_capture(const std::vector<std::string> &args) {
            ProcResult res;
            if (args.empty()) return res;
            std::wstring cmd;
            for (const auto &a : args) append_win32_quoted_arg(cmd, widen_arg_utf8_or_acp(a));

            SECURITY_ATTRIBUTES sa{};
            sa.nLength = sizeof(sa);
            sa.bInheritHandle = TRUE;
            HANDLE rd_raw = nullptr, wr_raw = nullptr;
            if (!CreatePipe(&rd_raw, &wr_raw, &sa, 0)) {
                res.spawn_failed = true;
                return res;
            }
            WinHandleGuard rd_pipe(rd_raw);
            WinHandleGuard wr_pipe(wr_raw);
            SetHandleInformation(rd_pipe.h, HANDLE_FLAG_INHERIT, 0);

            WinHandleGuard nul_in(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                              &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));

            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESTDHANDLES;
            si.hStdInput = (nul_in.h != INVALID_HANDLE_VALUE) ? nul_in.h : GetStdHandle(STD_INPUT_HANDLE);
            si.hStdOutput = wr_pipe.h;
            si.hStdError = wr_pipe.h;

            PROCESS_INFORMATION pi{};
            std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
            cmd_buf.push_back(L'\0');

            BOOL const ok = CreateProcessW(nullptr, cmd_buf.data(), nullptr, nullptr, TRUE,
                                           CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
            // Close child write end in parent immediately so ReadFile reaches EOF when child exits.
            CloseHandle(wr_pipe.h);
            wr_pipe.h = nullptr;

            if (!ok) {
                res.spawn_failed = true;
                return res;
            }
            WinHandleGuard proc_h(pi.hProcess);
            WinHandleGuard th_h(pi.hThread);

            char buf[4096];
            DWORD nread = 0;
            while (ReadFile(rd_pipe.h, buf, sizeof(buf), &nread, nullptr) && nread > 0) {
                res.output.append(buf, static_cast<size_t>(nread));
            }
            WaitForSingleObject(proc_h.h, INFINITE);
            DWORD code = 1;
            if (GetExitCodeProcess(proc_h.h, &code)) {
                res.exit_code = static_cast<int>(code);
            }
            return res;
        }
#else
        ProcResult run_process_capture(const std::vector<std::string> &args) {
            ProcResult res;
            if (args.empty()) return res;
            int pipefd[2]{-1, -1};
            if (pipe(pipefd) != 0) {
                res.spawn_failed = true;
                return res;
            }
            pid_t const pid = fork();
            if (pid < 0) {
                close(pipefd[0]);
                close(pipefd[1]);
                res.spawn_failed = true;
                return res;
            }
            if (pid == 0) {
                close(pipefd[0]);
                dup2(pipefd[1], STDOUT_FILENO);
                dup2(pipefd[1], STDERR_FILENO);
                close(pipefd[1]);
                std::vector<char *> argv_ptrs;
                argv_ptrs.reserve(args.size() + 1u);
                for (const auto &s : args) argv_ptrs.push_back(const_cast<char *>(s.c_str()));
                argv_ptrs.push_back(nullptr);
                execvp(argv_ptrs[0], argv_ptrs.data());
                _exit(127);
            }
            close(pipefd[1]);
            char buf[4096];
            ssize_t n = 0;
            while ((n = read(pipefd[0], buf, sizeof(buf))) > 0) {
                res.output.append(buf, static_cast<size_t>(n));
            }
            close(pipefd[0]);
            int status = 0;
            if (waitpid(pid, &status, 0) >= 0) {
                if (WIFEXITED(status)) {
                    res.exit_code = WEXITSTATUS(status);
                    if (res.exit_code == 127) res.spawn_failed = true;
                } else {
                    res.exit_code = 128;
                }
            }
            return res;
        }
#endif

        struct ProbedAudioInfo {
            bool ok = false;
            std::string codec_name;
            std::string sample_fmt;
            int bits_per_raw_sample = 0;
            int sample_rate = 0;
            int channels = 0;
            std::map<std::string, std::string> tags;
        };

        ProbedAudioInfo probe_with_ffprobe(const std::string &path) {
            ProbedAudioInfo info;
            std::vector<std::string> args = {
                "ffprobe", "-v", "error", "-select_streams", "a:0",
                "-show_entries", "stream=codec_name,sample_fmt,bits_per_raw_sample,sample_rate,channels",
                "-show_entries", "format_tags:stream_tags",
                "-of", "default=noprint_wrappers=1",
                path
            };
            ProcResult const r = run_process_capture(args);
            if (r.spawn_failed || r.exit_code != 0) return info;
            info.ok = true;
            std::istringstream iss(r.output);
            std::string line;
            while (std::getline(iss, line)) {
                while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
                size_t const eq = line.find('=');
                if (eq == std::string::npos) continue;
                std::string const k = line.substr(0u, eq);
                std::string const v = line.substr(eq + 1u);
                if (k == "codec_name") info.codec_name = to_lower_ascii(v);
                else if (k == "sample_fmt") info.sample_fmt = to_lower_ascii(v);
                else if (k == "bits_per_raw_sample" && v != "N/A" && !v.empty()) {
                    info.bits_per_raw_sample = std::atoi(v.c_str());
                } else if (k == "sample_rate" && v != "N/A" && !v.empty()) {
                    info.sample_rate = std::atoi(v.c_str());
                } else if (k == "channels" && v != "N/A" && !v.empty()) {
                    info.channels = std::atoi(v.c_str());
                } else if (k.rfind("TAG:", 0u) == 0u && k.size() > 4u) {
                    std::string const tk = k.substr(4u);
                    // Ignore internal container bookkeeping pseudo-tags
                    std::string const tkl = to_lower_ascii(tk);
                    if (tkl != "encoder" && tkl != "compatible_brands" && tkl != "major_brand" && tkl != "minor_version") {
                        info.tags[tk] = v;
                    }
                }
            }
            return info;
        }

        bool is_lossy_codec_name(const std::string &cn) {
            return cn == "mp3" || cn == "mp2" || cn == "mp1" || cn == "opus" || cn == "vorbis" ||
                   cn == "aac" || cn == "ac3" || cn == "eac3" || cn == "wmav1" || cn == "wmav2" ||
                   cn == "wmapro" || cn.rfind("mpc", 0u) == 0u || cn.rfind("amr", 0u) == 0u ||
                   cn == "qoa" || cn == "pcm_mulaw" || cn == "pcm_alaw" || cn.rfind("adpcm_", 0u) == 0u;
        }

        void ffmpeg_decode_to_wav(const std::string &input_path,
                                  AudioFormat in_fmt,
                                  const TranscodeOptions &opts,
                                  const std::string &wav_out_path,
                                  std::map<std::string, std::string> &tags_out) {
            TempWavGuard stdin_tmp;
            std::string eff_in = input_path;
            if (input_path == "-") {
                auto const bytes = slurp_file_or_stdin("-");
                std::string ext = default_extension_for_format(in_fmt);
                if (ext.empty()) ext = ".bin";
                stdin_tmp.path = make_unique_temp_path("_stdin" + ext);
                std::ofstream ofs(stdin_tmp.path, std::ios::binary | std::ios::trunc);
                if (!ofs) throw std::runtime_error("Cannot stage stdin audio to temporary file");
                if (!bytes.empty()) {
                    ofs.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
                }
                ofs.close();
                eff_in = stdin_tmp.path;
            }

            ProbedAudioInfo const pr = probe_with_ffprobe(eff_in);
            if (opts.copy_tags) {
                for (const auto &[k, v] : pr.tags) tags_out[k] = v;
            }

            std::string pcm_codec = "pcm_s24le";
            if (opts.target_pcm_bits != 0) {
                if (opts.target_pcm_bits == 8) pcm_codec = "pcm_u8";
                else if (opts.target_pcm_bits == 16) pcm_codec = "pcm_s16le";
                else if (opts.target_pcm_bits == 24) pcm_codec = "pcm_s24le";
                else if (opts.target_pcm_bits == 32) pcm_codec = "pcm_s32le";
                else throw std::runtime_error("Invalid --pcm-bits value (expected 8, 16, 24, or 32)");
            } else {
                bool const src_lossy = is_lossy_format(in_fmt) || (pr.ok && is_lossy_codec_name(pr.codec_name));
                if (src_lossy && pr.codec_name != "alac") {
                    // Lossy MDCT/CELT decoders synthesize floating-point samples with no intrinsic integer width;
                    // 24-bit integer PCM preserves 144 dB dynamic range across both TAK 2.3.3 and TAK-X.
                    pcm_codec = "pcm_s24le";
                } else if (pr.ok) {
                    std::string const &sf = pr.sample_fmt;
                    int const rb = pr.bits_per_raw_sample;
                    if (sf == "flt" || sf == "fltp") {
                        if (opts.target_is_tak233 && !opts.target_is_lossy_tak) {
                            throw std::runtime_error(
                                "Input is 32-bit IEEE float, but TAK 2.3.3 lossless requires 8/16/24-bit integer PCM; "
                                "use -x (.takx) for bit-exact Float32 lossless, or pass --pcm-bits=24 or -lossy");
                        }
                        pcm_codec = "pcm_f32le";
                    } else if (sf == "dbl" || sf == "dblp") {
                        if (opts.target_is_tak233) {
                            if (opts.target_is_lossy_tak) {
                                pcm_codec = "pcm_f32le";
                            } else {
                                throw std::runtime_error(
                                    "Input is 64-bit IEEE float, but TAK 2.3.3 lossless requires 8/16/24-bit integer PCM; "
                                    "use -x (.takx) for bit-exact Float64 lossless, or pass --pcm-bits=24");
                            }
                        } else {
                            pcm_codec = "pcm_f64le";
                        }
                    } else if (sf == "u8" || sf == "u8p" || rb == 8) {
                        pcm_codec = "pcm_u8";
                    } else if (sf == "s16" || sf == "s16p" || rb == 16) {
                        pcm_codec = "pcm_s16le";
                    } else if (rb == 24 || (rb > 16 && rb < 24)) {
                        pcm_codec = "pcm_s24le";
                    } else if (sf == "s32" || sf == "s32p" || rb == 32) {
                        pcm_codec = "pcm_s32le";
                    }
                }
            }

            std::vector<std::string> args = {
                "ffmpeg", "-nostdin", "-y", "-hide_banner", "-loglevel", "error"
            };
            if (!opts.in_format_hint.empty() && in_fmt != AudioFormat::M4a && in_fmt != AudioFormat::Alac) {
                std::string const fl = to_lower_ascii(opts.in_format_hint);
                if (fl == "wv") args.insert(args.end(), {"-f", "wv"});
                else if (fl == "tta") args.insert(args.end(), {"-f", "tta"});
                else if (fl == "ape") args.insert(args.end(), {"-f", "ape"});
                else if (fl == "mp3") args.insert(args.end(), {"-f", "mp3"});
                else if (fl == "ogg" || fl == "vorbis" || fl == "opus") args.insert(args.end(), {"-f", "ogg"});
                else if (fl == "aac") args.insert(args.end(), {"-f", "aac"});
                else if (fl == "ac3") args.insert(args.end(), {"-f", "ac3"});
                else if (fl == "eac3") args.insert(args.end(), {"-f", "eac3"});
            }
            args.insert(args.end(), {
                "-i", eff_in,
                "-vn", "-sn", "-dn",
                "-map_metadata", "-1",
                "-bitexact",
                "-rf64", "auto",
                "-c:a", pcm_codec,
                "-f", "wav",
                wav_out_path
            });

            ProcResult const r = run_process_capture(args);
            if (r.spawn_failed) {
                throw std::runtime_error(
                    "FFmpeg executable not found on PATH (required for " + format_display_name(in_fmt) + " decoding)");
            }
            if (r.exit_code != 0) {
                throw std::runtime_error("FFmpeg failed decoding '" + input_path + "': " + r.output);
            }

            // FFmpeg codecs like WavPack store 24-bit audio inside s32p with 8 zero LSBs and report
            // bits_per_raw_sample=32. Detect exact 24-in-32 padding and losslessly restore Int24!
            if (pcm_codec == "pcm_s32le" && opts.target_pcm_bits == 0) {
                bool const check_24_in_32 =
                    (pr.codec_name == "wavpack") || (opts.target_is_tak233 && !opts.target_is_lossy_tak);
                if (check_24_in_32) {
                    auto const wbytes = slurp_file_or_stdin(wav_out_path);
                    DecodedAudio dec = read_wav_bytes_any(wbytes.data(), wbytes.size());
                    if (dec.kind == PcmKind::Int32 && !dec.wav_pcm.empty()) {
                        bool all_low8_zero = true;
                        for (size_t i = 0; i < dec.wav_pcm.size(); i += 4u) {
                            if (dec.wav_pcm[i] != 0u) {
                                all_low8_zero = false;
                                break;
                            }
                        }
                        if (all_low8_zero) {
                            size_t const nsamp = dec.wav_pcm.size() / 4u;
                            std::vector<uint8_t> p24(nsamp * 3u);
                            for (size_t i = 0; i < nsamp; ++i) {
                                p24[i * 3u + 0u] = dec.wav_pcm[i * 4u + 1u];
                                p24[i * 3u + 1u] = dec.wav_pcm[i * 4u + 2u];
                                p24[i * 3u + 2u] = dec.wav_pcm[i * 4u + 3u];
                            }
                            dec.kind = PcmKind::Int24;
                            dec.wav_pcm = std::move(p24);
                            write_canonical_wav_file(wav_out_path, dec);
                        } else if (opts.target_is_tak233 && !opts.target_is_lossy_tak) {
                            throw std::runtime_error(
                                "Input is 32-bit integer lossless, but TAK 2.3.3 lossless supports up to 24-bit PCM; "
                                "use -x (.takx) for bit-exact 32-bit lossless, or pass --pcm-bits=24 or -lossy");
                        }
                    }
                }
            }
        }

        void ffmpeg_encode_from_wav(const std::string &wav_in_path,
                                    const std::string &output_path,
                                    AudioFormat out_fmt,
                                    const TranscodeOptions &opts,
                                    const std::map<std::string, std::string> &tags) {
            std::string muxer;
            std::string codec = to_lower_ascii(opts.out_codec);
            bool const want_aac_in_m4a = (out_fmt == AudioFormat::M4a) &&
                                         (codec == "aac" || !opts.bitrate.empty() || opts.vbr_quality >= 0);

            switch (out_fmt) {
                case AudioFormat::Flac:
                    muxer = "flac";
                    if (codec.empty()) codec = "flac";
                    break;
                case AudioFormat::WavPack:
                    muxer = "wv";
                    if (codec.empty()) codec = "wavpack";
                    break;
                case AudioFormat::Alac:
                    muxer = "ipod";
                    if (codec.empty() || codec == "alac") codec = "alac";
                    break;
                case AudioFormat::M4a:
                    muxer = "ipod";
                    if (codec.empty()) codec = want_aac_in_m4a ? "aac" : "alac";
                    break;
                case AudioFormat::Tta:
                    muxer = "tta";
                    if (codec.empty()) codec = "tta";
                    break;
                case AudioFormat::Ape:
                    throw std::runtime_error(
                        "Monkey's Audio (.ape) encoding is not supported by FFmpeg (decoding .ape -> .tak/.takx IS supported)");
                case AudioFormat::Mp3:
                    muxer = "mp3";
                    if (codec.empty() || codec == "mp3") codec = "libmp3lame";
                    break;
                case AudioFormat::Opus:
                    muxer = "opus";
                    if (codec.empty() || codec == "opus") codec = "libopus";
                    break;
                case AudioFormat::Vorbis:
                    muxer = "ogg";
                    if (codec.empty() || codec == "vorbis") codec = "libvorbis";
                    else if (codec == "flac") codec = "flac";
                    else if (codec == "opus") codec = "libopus";
                    break;
                case AudioFormat::Aac:
                    muxer = "adts";
                    if (codec.empty()) codec = "aac";
                    break;
                case AudioFormat::Ac3:
                    muxer = "ac3";
                    if (codec.empty()) codec = "ac3";
                    break;
                case AudioFormat::Eac3:
                    muxer = "eac3";
                    if (codec.empty()) codec = "eac3";
                    break;
                case AudioFormat::Mp2:
                    muxer = "mp2";
                    if (codec.empty()) codec = "mp2";
                    break;
                case AudioFormat::Wma:
                    muxer = "asf";
                    if (codec.empty() || codec == "wma") codec = "wmav2";
                    break;
                case AudioFormat::Wav:
                    muxer = "wav";
                    if (codec.empty()) codec = "pcm_s16le";
                    break;
                case AudioFormat::Rf64:
                    muxer = "wav";
                    if (codec.empty()) codec = "pcm_s24le";
                    break;
                case AudioFormat::Wave64:
                    muxer = "w64";
                    if (codec.empty()) codec = "pcm_s24le";
                    break;
                case AudioFormat::Aiff:
                    muxer = "aiff";
                    if (codec.empty()) codec = "pcm_s24be";
                    break;
                case AudioFormat::Caf:
                    muxer = "caf";
                    if (codec.empty()) codec = "pcm_s24be";
                    break;
                case AudioFormat::Au:
                    muxer = "au";
                    if (codec.empty()) codec = "pcm_s16be";
                    break;
                default:
                    if (codec.empty()) {
                        throw std::runtime_error("Unsupported output audio format for FFmpeg backend");
                    }
                    break;
            }

            // Probe source WAV to clamp sample rate / bit depth if target codec requires it
            ProbedAudioInfo const wpr = probe_with_ffprobe(wav_in_path);

            TempWavGuard stdout_tmp;
            std::string eff_out = output_path;
            if (output_path == "-") {
                std::string ext = default_extension_for_format(out_fmt);
                if (ext.empty()) ext = ".out";
                stdout_tmp.path = make_unique_temp_path("_stdout" + ext);
                eff_out = stdout_tmp.path;
            }

            std::vector<std::string> args = {
                "ffmpeg", "-nostdin", "-y", "-hide_banner", "-loglevel", "error",
                "-i", wav_in_path,
                "-vn", "-sn", "-dn",
                "-c:a", codec
            };

            if (codec == "flac") {
                int const cl = (opts.preset <= 0) ? 1 : ((opts.preset == 1) ? 4 : ((opts.preset == 2) ? 5 : ((opts.preset == 3) ? 8 : 12)));
                args.insert(args.end(), {"-compression_level", std::to_string(cl)});
            } else if (codec == "wavpack") {
                int const cl = (opts.preset <= 0) ? 0 : ((opts.preset == 1) ? 1 : ((opts.preset == 2) ? 2 : ((opts.preset == 3) ? 4 : 6)));
                args.insert(args.end(), {"-compression_level", std::to_string(cl)});
                if (wpr.ok && wpr.sample_fmt == "dbl") {
                    args.insert(args.end(), {"-sample_fmt", "fltp"});
                }
            } else if (codec == "alac") {
                // FFmpeg ALAC supports s16p (16-bit) and s32p (24-bit)
                if (wpr.ok && (wpr.sample_fmt == "u8" || wpr.bits_per_raw_sample == 8)) {
                    args.insert(args.end(), {"-sample_fmt", "s16p"});
                } else if (wpr.ok && (wpr.sample_fmt == "flt" || wpr.sample_fmt == "dbl" || wpr.bits_per_raw_sample == 32)) {
                    args.insert(args.end(), {"-sample_fmt", "s32p", "-bits_per_raw_sample", "24"});
                }
            } else if (codec == "libmp3lame") {
                if (!opts.bitrate.empty()) {
                    args.insert(args.end(), {"-b:a", opts.bitrate});
                } else if (opts.vbr_quality >= 0) {
                    args.insert(args.end(), {"-q:a", std::to_string(std::clamp(opts.vbr_quality, 0, 9))});
                } else {
                    args.insert(args.end(), {"-q:a", "2"}); // LAME -V2 (~190 kbps transparent VBR)
                }
            } else if (codec == "libopus" || codec == "opus") {
                args.insert(args.end(), {"-b:a", opts.bitrate.empty() ? "128k" : opts.bitrate});
            } else if (codec == "libvorbis" || codec == "vorbis") {
                if (!opts.bitrate.empty()) {
                    args.insert(args.end(), {"-b:a", opts.bitrate});
                } else {
                    int const qv = (opts.vbr_quality >= 0) ? std::clamp(opts.vbr_quality, 0, 10) : 6;
                    args.insert(args.end(), {"-q:a", std::to_string(qv)});
                }
            } else if (codec == "aac") {
                if (!opts.bitrate.empty()) {
                    args.insert(args.end(), {"-b:a", opts.bitrate});
                } else {
                    args.insert(args.end(), {"-b:a", "192k"});
                }
            } else if (codec == "ac3" || codec == "eac3") {
                args.insert(args.end(), {"-b:a", opts.bitrate.empty() ? "384k" : opts.bitrate});
                if (wpr.ok && wpr.sample_rate > 48000) {
                    args.insert(args.end(), {"-ar", "48000"});
                }
            } else if (codec == "mp2") {
                args.insert(args.end(), {"-b:a", opts.bitrate.empty() ? "256k" : opts.bitrate});
                if (wpr.ok && wpr.sample_rate > 48000) {
                    args.insert(args.end(), {"-ar", "48000"});
                }
            } else if (codec == "wmav2" || codec == "wmav1") {
                args.insert(args.end(), {"-b:a", opts.bitrate.empty() ? "192k" : opts.bitrate});
            } else if (!opts.bitrate.empty()) {
                args.insert(args.end(), {"-b:a", opts.bitrate});
            }

            if (opts.target_pcm_bits != 0 && (out_fmt == AudioFormat::WavPack || out_fmt == AudioFormat::Flac ||
                                               out_fmt == AudioFormat::Tta || out_fmt == AudioFormat::Alac ||
                                               (out_fmt == AudioFormat::M4a && codec == "alac"))) {
                if (opts.target_pcm_bits == 16) {
                    args.insert(args.end(), {"-sample_fmt", (codec == "wavpack" || codec == "alac") ? "s16p" : "s16"});
                }
            }

            if (opts.copy_tags) {
                for (const auto &[k, v] : tags) {
                    if (!k.empty()) {
                        args.insert(args.end(), {"-metadata", k + "=" + v});
                    }
                }
            }
            if (!muxer.empty()) {
                args.insert(args.end(), {"-f", muxer});
            }
            args.push_back(eff_out);

            ProcResult const r = run_process_capture(args);
            if (r.spawn_failed) {
                throw std::runtime_error(
                    "FFmpeg executable not found on PATH (required for " + format_display_name(out_fmt) + " encoding)");
            }
            if (r.exit_code != 0) {
                throw std::runtime_error("FFmpeg failed encoding '" + output_path + "': " + r.output);
            }
            if (output_path == "-") {
                stream_file_to_stdout(stdout_tmp.path);
            }
        }

        bool is_native_readable_format(AudioFormat f) noexcept {
            switch (f) {
                case AudioFormat::Wav:
                case AudioFormat::Rf64:
                case AudioFormat::Wave64:
                case AudioFormat::Aiff:
                case AudioFormat::Caf:
                case AudioFormat::Au:
                case AudioFormat::Raw:
                case AudioFormat::Ulaw:
                case AudioFormat::Alaw:
                case AudioFormat::Qoa:
                case AudioFormat::Flac:
                    return true;
                default:
                    return false;
            }
        }

        bool is_native_writable_format(AudioFormat f, const std::string &out_codec) noexcept {
            std::string const oc = to_lower_ascii(out_codec);
            switch (f) {
                case AudioFormat::Wav:
                case AudioFormat::Rf64:
                    return oc.empty() || oc == "pcm" || oc == "ulaw" || oc == "mulaw" || oc == "alaw" ||
                           oc == "adpcm" || oc == "ima_adpcm";
                case AudioFormat::Wave64:
                    return oc.empty() || oc == "pcm";
                case AudioFormat::Aiff:
                case AudioFormat::Caf:
                case AudioFormat::Au:
                    return oc.empty() || oc == "pcm" || oc == "ulaw" || oc == "mulaw" || oc == "alaw" ||
                           oc == "sowt" || oc == "twos" || oc == "fl32" || oc == "fl64";
                case AudioFormat::Raw:
                case AudioFormat::Ulaw:
                case AudioFormat::Alaw:
                case AudioFormat::Qoa:
                    return true;
                case AudioFormat::Flac:
                    return oc.empty() || oc == "flac";
                default:
                    return false;
            }
        }

    } // namespace

    // =========================================================================
    // Public takio:: Multi-Format Discovery & Transcoding Implementation
    // =========================================================================
    bool parse_raw_spec(const std::string &spec, RawAudioSpec &out, std::string &err) {
        out = RawAudioSpec{};
        size_t const c1 = spec.find(':');
        size_t const c2 = (c1 != std::string::npos) ? spec.find(':', c1 + 1u) : std::string::npos;
        if (c1 == std::string::npos || c2 == std::string::npos) {
            err = "Expected --raw=<sample_rate>:<channels>:<format> (e.g. 44100:2:s16le or 48000:2:f32le)";
            return false;
        }
        int const sr = std::atoi(spec.substr(0u, c1).c_str());
        int const ch = std::atoi(spec.substr(c1 + 1u, c2 - c1 - 1u).c_str());
        std::string const fm = to_lower_ascii(spec.substr(c2 + 1u));
        if (sr < 100 || sr > 768000 || ch < 1 || ch > 64) {
            err = "Invalid raw sample_rate (100..768000) or channel count (1..64)";
            return false;
        }
        out.sample_rate = static_cast<uint32_t>(sr);
        out.channels = static_cast<uint16_t>(ch);
        if (fm == "u8") { out.bits_per_sample = 8; out.is_unsigned = true; }
        else if (fm == "s8") { out.bits_per_sample = 8; out.is_unsigned = false; }
        else if (fm == "s16le" || fm == "s16") { out.bits_per_sample = 16; }
        else if (fm == "s16be") { out.bits_per_sample = 16; out.big_endian = true; }
        else if (fm == "u16le") { out.bits_per_sample = 16; out.is_unsigned = true; }
        else if (fm == "u16be") { out.bits_per_sample = 16; out.is_unsigned = true; out.big_endian = true; }
        else if (fm == "s24le" || fm == "s24") { out.bits_per_sample = 24; }
        else if (fm == "s24be") { out.bits_per_sample = 24; out.big_endian = true; }
        else if (fm == "s32le" || fm == "s32") { out.bits_per_sample = 32; }
        else if (fm == "s32be") { out.bits_per_sample = 32; out.big_endian = true; }
        else if (fm == "f32le" || fm == "f32") { out.bits_per_sample = 32; out.is_float = true; }
        else if (fm == "f32be") { out.bits_per_sample = 32; out.is_float = true; out.big_endian = true; }
        else if (fm == "f64le" || fm == "f64") { out.bits_per_sample = 64; out.is_float = true; }
        else if (fm == "f64be") { out.bits_per_sample = 64; out.is_float = true; out.big_endian = true; }
        else if (fm == "ulaw" || fm == "mulaw") { out.bits_per_sample = 8; out.is_ulaw = true; }
        else if (fm == "alaw") { out.bits_per_sample = 8; out.is_alaw = true; }
        else {
            err = "Unknown raw sample format '" + fm + "' (expected u8, s8, s16le/be, s24le/be, s32le/be, f32le/be, f64le/be, ulaw, alaw)";
            return false;
        }
        out.valid = true;
        return true;
    }

    AudioFormat parse_format_name(const std::string &name) {
        std::string s = to_lower_ascii(name);
        if (!s.empty() && s.front() == '.') s.erase(s.begin());
        if (s == "wav" || s == "wave") return AudioFormat::Wav;
        if (s == "rf64") return AudioFormat::Rf64;
        if (s == "w64" || s == "wave64") return AudioFormat::Wave64;
        if (s == "aif" || s == "aiff" || s == "aifc") return AudioFormat::Aiff;
        if (s == "caf") return AudioFormat::Caf;
        if (s == "au" || s == "snd") return AudioFormat::Au;
        if (s == "raw" || s == "pcm") return AudioFormat::Raw;
        if (s == "flac") return AudioFormat::Flac;
        if (s == "wv" || s == "wavpack") return AudioFormat::WavPack;
        if (s == "alac") return AudioFormat::Alac;
        if (s == "m4a" || s == "mp4") return AudioFormat::M4a;
        if (s == "ape" || s == "mac") return AudioFormat::Ape;
        if (s == "tta") return AudioFormat::Tta;
        if (s == "qoa") return AudioFormat::Qoa;
        if (s == "mp3") return AudioFormat::Mp3;
        if (s == "opus") return AudioFormat::Opus;
        if (s == "ogg" || s == "oga" || s == "vorbis") return AudioFormat::Vorbis;
        if (s == "aac") return AudioFormat::Aac;
        if (s == "ac3") return AudioFormat::Ac3;
        if (s == "eac3" || s == "ec3") return AudioFormat::Eac3;
        if (s == "mp2") return AudioFormat::Mp2;
        if (s == "wma" || s == "asf") return AudioFormat::Wma;
        if (s == "ulaw" || s == "mulaw" || s == "ul") return AudioFormat::Ulaw;
        if (s == "alaw" || s == "al") return AudioFormat::Alaw;
        if (s == "tak") return AudioFormat::Tak;
        if (s == "takx") return AudioFormat::Takx;
        if (s == "shn" || s == "mlp" || s == "thd" || s == "truehd" || s == "mpc" ||
            s == "amr" || s == "webm" || s == "mka" || s == "dsf" || s == "dff") {
            return AudioFormat::OtherFFmpeg;
        }
        return AudioFormat::Unknown;
    }

    AudioFormat detect_format_from_path(const std::string &path) {
        if (path.empty() || path == "-") return AudioFormat::Unknown;
        size_t const dot = path.find_last_of('.');
        size_t const sep = path.find_last_of("/\\");
        if (dot == std::string::npos || (sep != std::string::npos && dot < sep)) {
            return AudioFormat::Unknown;
        }
        return parse_format_name(path.substr(dot + 1u));
    }

    AudioFormat detect_format_from_magic(const uint8_t *bytes, size_t len) {
        if (bytes == nullptr || len < 4u) return AudioFormat::Unknown;
        if (std::memcmp(bytes, "tBaK", 4) == 0) return AudioFormat::Tak;
        if (std::memcmp(bytes, "TKX2", 4) == 0 || std::memcmp(bytes, "TKX1", 4) == 0) return AudioFormat::Takx;
        if (len >= 12u && std::memcmp(bytes, "RIFF", 4) == 0 && std::memcmp(bytes + 8u, "WAVE", 4) == 0) return AudioFormat::Wav;
        if (len >= 12u && std::memcmp(bytes, "RF64", 4) == 0 && std::memcmp(bytes + 8u, "WAVE", 4) == 0) return AudioFormat::Rf64;
        if (len >= 16u && std::memcmp(bytes, "riff\x2E\x91\xCF\x11\xA5\xD6\x28\xDB\x04\xC1\x00\x00", 16) == 0) return AudioFormat::Wave64;
        if (len >= 12u && std::memcmp(bytes, "FORM", 4) == 0 &&
            (std::memcmp(bytes + 8u, "AIFF", 4) == 0 || std::memcmp(bytes + 8u, "AIFC", 4) == 0)) return AudioFormat::Aiff;
        if (std::memcmp(bytes, "caff", 4) == 0) return AudioFormat::Caf;
        if (std::memcmp(bytes, ".snd", 4) == 0) return AudioFormat::Au;
        if (std::memcmp(bytes, "fLaC", 4) == 0) return AudioFormat::Flac;
        if (std::memcmp(bytes, "qoaf", 4) == 0) return AudioFormat::Qoa;
        if (std::memcmp(bytes, "wvpk", 4) == 0) return AudioFormat::WavPack;
        if (std::memcmp(bytes, "MAC ", 4) == 0) return AudioFormat::Ape;
        if (std::memcmp(bytes, "TTA1", 4) == 0) return AudioFormat::Tta;
        if (len >= 12u && std::memcmp(bytes + 4u, "ftyp", 4) == 0) return AudioFormat::M4a;
        if (std::memcmp(bytes, "OggS", 4) == 0) {
            if (len >= 36u && std::memcmp(bytes + 28u, "OpusHead", 8) == 0) return AudioFormat::Opus;
            return AudioFormat::Vorbis;
        }
        if (std::memcmp(bytes, "ID3", 3) == 0) {
            // Check whether an ID3v2 header precedes a fLaC marker
            if (len >= 10u) {
                uint32_t const sz = ((static_cast<uint32_t>(bytes[6] & 0x7Fu) << 21) |
                                     (static_cast<uint32_t>(bytes[7] & 0x7Fu) << 14) |
                                     (static_cast<uint32_t>(bytes[8] & 0x7Fu) << 7) |
                                     static_cast<uint32_t>(bytes[9] & 0x7Fu)) + 10u;
                if (sz + 4u <= len && std::memcmp(bytes + sz, "fLaC", 4) == 0) return AudioFormat::Flac;
            }
            return AudioFormat::Mp3;
        }
        if (bytes[0] == 0xFFu && (bytes[1] & 0xF6u) == 0xF0u) return AudioFormat::Aac;
        if (bytes[0] == 0xFFu && (bytes[1] & 0xE0u) == 0xE0u) return AudioFormat::Mp3;
        if (bytes[0] == 0x0Bu && bytes[1] == 0x77u) return AudioFormat::Ac3;
        static constexpr uint8_t kAsfGuid[8] = {0x30, 0x26, 0xB2, 0x75, 0x8E, 0x66, 0xCF, 0x11};
        if (len >= 8u && std::memcmp(bytes, kAsfGuid, 8) == 0) return AudioFormat::Wma;
        return AudioFormat::Unknown;
    }

    std::string default_extension_for_format(AudioFormat fmt) {
        switch (fmt) {
            case AudioFormat::Wav: return ".wav";
            case AudioFormat::Rf64: return ".rf64";
            case AudioFormat::Wave64: return ".w64";
            case AudioFormat::Aiff: return ".aiff";
            case AudioFormat::Caf: return ".caf";
            case AudioFormat::Au: return ".au";
            case AudioFormat::Raw: return ".raw";
            case AudioFormat::Flac: return ".flac";
            case AudioFormat::WavPack: return ".wv";
            case AudioFormat::Alac: return ".m4a";
            case AudioFormat::M4a: return ".m4a";
            case AudioFormat::Ape: return ".ape";
            case AudioFormat::Tta: return ".tta";
            case AudioFormat::Qoa: return ".qoa";
            case AudioFormat::Mp3: return ".mp3";
            case AudioFormat::Opus: return ".opus";
            case AudioFormat::Vorbis: return ".ogg";
            case AudioFormat::Aac: return ".aac";
            case AudioFormat::Ac3: return ".ac3";
            case AudioFormat::Eac3: return ".eac3";
            case AudioFormat::Mp2: return ".mp2";
            case AudioFormat::Wma: return ".wma";
            case AudioFormat::Ulaw: return ".ulaw";
            case AudioFormat::Alaw: return ".alaw";
            case AudioFormat::Tak: return ".tak";
            case AudioFormat::Takx: return ".takx";
            default: return "";
        }
    }

    std::string format_display_name(AudioFormat fmt) {
        switch (fmt) {
            case AudioFormat::Wav: return "WAV";
            case AudioFormat::Rf64: return "RF64";
            case AudioFormat::Wave64: return "Sony Wave64";
            case AudioFormat::Aiff: return "Apple AIFF/AIFC";
            case AudioFormat::Caf: return "Apple CAF";
            case AudioFormat::Au: return "Sun/NeXT AU";
            case AudioFormat::Raw: return "Raw PCM/Float";
            case AudioFormat::Flac: return "FLAC";
            case AudioFormat::WavPack: return "WavPack";
            case AudioFormat::Alac: return "Apple Lossless (ALAC)";
            case AudioFormat::M4a: return "M4A (ALAC/AAC)";
            case AudioFormat::Ape: return "Monkey's Audio (APE)";
            case AudioFormat::Tta: return "True Audio (TTA)";
            case AudioFormat::Qoa: return "Quite OK Audio (QOA)";
            case AudioFormat::Mp3: return "MP3";
            case AudioFormat::Opus: return "Opus";
            case AudioFormat::Vorbis: return "Ogg Vorbis";
            case AudioFormat::Aac: return "AAC";
            case AudioFormat::Ac3: return "Dolby AC-3";
            case AudioFormat::Eac3: return "Dolby E-AC-3";
            case AudioFormat::Mp2: return "MP2";
            case AudioFormat::Wma: return "Windows Media Audio";
            case AudioFormat::Ulaw: return "ITU-T G.711 mu-law";
            case AudioFormat::Alaw: return "ITU-T G.711 A-law";
            case AudioFormat::Tak: return "TAK 2.3.3";
            case AudioFormat::Takx: return "TAK-X " TAKX_FORMAT_VERSION_STRING;
            case AudioFormat::OtherFFmpeg: return "FFmpeg Audio";
            case AudioFormat::Unknown: return "Unknown";
        }
        return "Unknown";
    }

    bool is_lossy_format(AudioFormat fmt, const std::string &out_codec) {
        std::string const oc = to_lower_ascii(out_codec);
        if (oc == "ulaw" || oc == "mulaw" || oc == "alaw" || oc == "adpcm" || oc == "ima_adpcm" ||
            oc == "aac" || oc == "mp3" || oc == "libmp3lame" || oc == "opus" || oc == "libopus" ||
            oc == "vorbis" || oc == "libvorbis" || oc == "ac3" || oc == "eac3" || oc == "mp2" || oc == "wmav2") {
            return true;
        }
        switch (fmt) {
            case AudioFormat::Qoa:
            case AudioFormat::Mp3:
            case AudioFormat::Opus:
            case AudioFormat::Vorbis:
            case AudioFormat::Aac:
            case AudioFormat::Ac3:
            case AudioFormat::Eac3:
            case AudioFormat::Mp2:
            case AudioFormat::Wma:
            case AudioFormat::Ulaw:
            case AudioFormat::Alaw:
                return true;
            default:
                return false;
        }
    }

    bool is_standard_uncompressed_wav_file(const std::string &path) {
        if (path.empty() || path == "-") return false;
        AudioFormat const ext_fmt = detect_format_from_path(path);
        if (ext_fmt != AudioFormat::Wav && ext_fmt != AudioFormat::Rf64) return false;

        std::ifstream ifs(path, std::ios::binary);
        if (!ifs) return true; // Let standard WavReader emit its canonical file-open error
        uint8_t buf[256]{};
        ifs.read(reinterpret_cast<char *>(buf), sizeof(buf));
        auto const got = static_cast<size_t>(ifs.gcount());
        if (got < 12u) return true; // Let standard WavReader handle short/corrupt .wav files

        if ((std::memcmp(buf, "RIFF", 4) != 0 && std::memcmp(buf, "RF64", 4) != 0) ||
            std::memcmp(buf + 8u, "WAVE", 4) != 0) {
            AudioFormat const mfmt = detect_format_from_magic(buf, got);
            if (mfmt != AudioFormat::Unknown && mfmt != AudioFormat::Wav && mfmt != AudioFormat::Rf64) {
                return false; // Misnamed foreign audio file (e.g. FLAC named .wav)
            }
            return true;
        }

        size_t pos = 12u;
        while (pos + 8u <= got) {
            uint32_t const csz = rd_le32(buf + pos + 4u);
            if (std::memcmp(buf + pos, "fmt ", 4) == 0 && pos + 10u <= got) {
                uint16_t const ftag = rd_le16(buf + pos + 8u);
                if (ftag == 1u || ftag == 3u) return true;
                if (ftag == 0xFFFEu && csz >= 40u && pos + 8u + 40u <= got) {
                    uint16_t const sub_tag = rd_le16(buf + pos + 8u + 24u);
                    return (sub_tag == 1u || sub_tag == 3u);
                }
                return false; // Compressed WAV (G.711 mu-law/A-law, IMA/MS-ADPCM, MP3-in-WAV, etc.)
            }
            pos += 8u + static_cast<size_t>(csz) + static_cast<size_t>(csz & 1u);
        }
        return true;
    }

    std::string make_unique_temp_path(const std::string &suffix) {
        static std::atomic<uint64_t> s_seq{0};
        uint64_t const seq = s_seq.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
        auto const ticks = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
#ifdef _WIN32
        uint64_t const pid = static_cast<uint64_t>(GetCurrentProcessId());
#else
        uint64_t const pid = static_cast<uint64_t>(getpid());
#endif
        std::error_code ec;
        std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
        if (ec || dir.empty()) dir = std::filesystem::current_path(ec);
        std::string const fname = "takc_tmp_" + std::to_string(pid) + "_" +
                                  std::to_string(ticks) + "_" + std::to_string(seq) + suffix;
        return (dir / fname).string();
    }

    void print_supported_formats(std::ostream &os) {
        os << "Supported Multi-Format Audio Codecs & Containers in takc:\n\n"
           << "  Native TAK Formats (Built-in, Lossless + Psychoacoustic Lossy/Hybrid):\n"
           << "    tak              Original TAK 2.3.3 (.tak / .takc)        [Read / Write / Cross-Transcode]\n"
           << "    takx             TAK-X " << takx::kFormatVersionString << " (.takx / .takxc)            [Read / Write / Cross-Transcode]\n\n"
           << "  Uncompressed & Broadcast PCM/Float Containers (100% Built-in C++20, Zero Dependencies):\n"
           << "    wav, rf64        RIFF WAVE & EBU RF64 (>4 GiB)            [Read / Write: Int8..32, Float32/64]\n"
           << "    w64              Sony Wave64 (>4 GiB)                     [Read / Write: Int8..32, Float32/64]\n"
           << "    aiff, aifc       Apple AIFF & AIFF-C (NONE/sowt/fl32/64)  [Read / Write: Int8..32, Float32/64]\n"
           << "    caf              Apple Core Audio Format (lpcm)           [Read / Write: Int8..32, Float32/64]\n"
           << "    au, snd          Sun / NeXT AU                            [Read / Write: Int8..32, Float32/64]\n"
           << "    raw, pcm         Headerless Raw (--raw=SR:CH:FMT)         [Read / Write: u8..f64le/be]\n\n"
           << "  Lossless Audio Codecs:\n"
           << "    flac             Free Lossless Audio Codec (RFC 9639)     [Read / Write: Built-in Native + FFmpeg]\n"
           << "    wv               WavPack (8/16/24/32-bit + Float32)       [Read / Write: FFmpeg bridge]\n"
           << "    alac, m4a        Apple Lossless (ALAC in .m4a)            [Read / Write: FFmpeg bridge]\n"
           << "    tta              True Audio (TTA)                         [Read / Write: FFmpeg bridge]\n"
           << "    ape              Monkey's Audio (.ape)                    [Read -> TAK/TAKX: FFmpeg bridge]\n"
           << "    shn, mlp, thd    Shorten / Meridian Lossless / TrueHD     [Read -> TAK/TAKX: FFmpeg bridge]\n\n"
           << "  Lossy Audio Codecs:\n"
           << "    qoa              Quite OK Audio (LMS 3.2 bits/sample)     [Read / Write: Built-in Native C++20]\n"
           << "    ulaw, alaw       ITU-T G.711 mu-law / A-law (raw/WAV/AU)  [Read / Write: Built-in Native C++20]\n"
           << "    adpcm            IMA-ADPCM (R/W) & MS-ADPCM (R) in WAV    [Read / Write: Built-in Native C++20]\n"
           << "    mp3              MPEG-1/2 Layer III (LAME VBR/CBR)        [Read / Write: FFmpeg bridge]\n"
           << "    opus             Opus Interactive / Music (.opus)         [Read / Write: FFmpeg bridge]\n"
           << "    ogg, vorbis      Ogg Vorbis (.ogg)                        [Read / Write: FFmpeg bridge]\n"
           << "    aac, m4a         AAC (ADTS .aac or .m4a -oc=aac)          [Read / Write: FFmpeg bridge]\n"
           << "    ac3, eac3        Dolby Digital AC-3 / E-AC-3              [Read / Write: FFmpeg bridge]\n"
           << "    mp2, wma         MPEG Layer II (.mp2) / Windows Media     [Read / Write: FFmpeg bridge]\n";
    }

    int print_foreign_file_info(const std::string &input_path, AudioFormat in_fmt, std::ostream &os) {
        try {
            if (input_path == "-") {
                std::cerr << "Error: -fi on non-TAK formats requires a seekable file path.\n";
                return 1;
            }
            std::error_code ec;
            uint64_t const fsize = std::filesystem::file_size(input_path, ec);
            if (ec) {
                std::cerr << "Error: cannot open file: " << input_path << "\n";
                return 1;
            }
            if (is_native_readable_format(in_fmt) && in_fmt != AudioFormat::Raw &&
                in_fmt != AudioFormat::Ulaw && in_fmt != AudioFormat::Alaw) {
                auto const bytes = slurp_file_or_stdin(input_path);
                DecodedAudio dec;
                if (in_fmt == AudioFormat::Wav || in_fmt == AudioFormat::Rf64) {
                    dec = read_wav_bytes_any(bytes.data(), bytes.size());
                } else if (in_fmt == AudioFormat::Wave64) {
                    dec = decode_w64_bytes(bytes.data(), bytes.size());
                } else if (in_fmt == AudioFormat::Aiff) {
                    dec = decode_aiff_bytes(bytes.data(), bytes.size());
                } else if (in_fmt == AudioFormat::Caf) {
                    dec = decode_caf_bytes(bytes.data(), bytes.size());
                } else if (in_fmt == AudioFormat::Au) {
                    dec = decode_au_bytes(bytes.data(), bytes.size());
                } else if (in_fmt == AudioFormat::Qoa) {
                    dec = decode_qoa_bytes(bytes.data(), bytes.size());
                } else if (in_fmt == AudioFormat::Flac) {
                    dec = decode_flac_bytes(bytes.data(), bytes.size());
                }
                double const dur = dec.sample_rate > 0u
                                       ? static_cast<double>(dec.num_frames) / static_cast<double>(dec.sample_rate)
                                       : 0.0;
                const char *kind_s = (dec.kind == PcmKind::Float64) ? "64-bit IEEE float"
                                     : (dec.kind == PcmKind::Float32) ? "32-bit IEEE float"
                                     : (dec.kind == PcmKind::Int32) ? "32-bit integer PCM"
                                     : (dec.kind == PcmKind::Int24) ? "24-bit integer PCM"
                                     : (dec.kind == PcmKind::Int16) ? "16-bit integer PCM"
                                     : "8-bit integer PCM";
                os << "Format:               " << format_display_name(in_fmt) << " (native inspector)\n"
                   << "Sample format:        " << kind_s << "\n"
                   << "Audio:                " << dec.sample_rate << " Hz, " << dec.channels << " ch, "
                   << pcm_kind_bits(dec.kind) << "-bit\n"
                   << "Samples:              " << dec.num_frames << " (" << std::fixed << std::setprecision(3)
                   << dur << " s)\n"
                   << "File size:            " << fsize << " bytes\n";
                if (!dec.tags.empty()) {
                    os << "Tags:                 " << dec.tags.size() << " item(s)\n";
                    for (const auto &[k, v] : dec.tags) os << "  " << k << " = " << v << "\n";
                }
                return 0;
            }
            ProbedAudioInfo const pr = probe_with_ffprobe(input_path);
            if (!pr.ok) {
                std::cerr << "Error: unable to inspect '" << input_path << "' (ffprobe unavailable or unsupported format).\n";
                return 1;
            }
            os << "Format:               " << format_display_name(in_fmt) << " (codec: " << pr.codec_name << ")\n"
               << "Audio:                " << pr.sample_rate << " Hz, " << pr.channels << " ch";
            if (pr.bits_per_raw_sample > 0) os << ", " << pr.bits_per_raw_sample << "-bit";
            else if (!pr.sample_fmt.empty()) os << " (" << pr.sample_fmt << ")";
            os << "\nFile size:            " << fsize << " bytes\n";
            if (!pr.tags.empty()) {
                os << "Tags:                 " << pr.tags.size() << " item(s)\n";
                for (const auto &[k, v] : pr.tags) os << "  " << k << " = " << v << "\n";
            }
            return 0;
        } catch (const std::exception &e) {
            std::cerr << "Error: " << e.what() << "\n";
            return 1;
        }
    }

    void decode_foreign_to_wav(const std::string &input_path,
                               const TranscodeOptions &opts,
                               TempWavGuard &temp_wav_out,
                               std::string &effective_wav_path_out,
                               bool &is_original_wav_out,
                               std::map<std::string, std::string> &extracted_tags_out) {
        extracted_tags_out.clear();
        is_original_wav_out = false;

        if (input_path != "-" && opts.in_format_hint.empty() && !opts.raw_spec.valid &&
            opts.target_pcm_bits == 0 && is_standard_uncompressed_wav_file(input_path)) {
            effective_wav_path_out = input_path;
            is_original_wav_out = true;
            return;
        }

        AudioFormat in_fmt = opts.in_format_hint.empty()
                                 ? detect_format_from_path(input_path)
                                 : parse_format_name(opts.in_format_hint);
        if (opts.raw_spec.valid && in_fmt == AudioFormat::Unknown) {
            in_fmt = AudioFormat::Raw;
        }

        temp_wav_out.path = make_unique_temp_path("_in.wav");
        effective_wav_path_out = temp_wav_out.path;

        // Peek magic bytes if format is unknown or input is stdin
        std::vector<uint8_t> preloaded;
        bool have_preloaded = false;
        if (in_fmt == AudioFormat::Unknown || input_path == "-" ||
            (opts.backend != BackendPref::FFmpeg && is_native_readable_format(in_fmt))) {
            if (input_path == "-" || in_fmt == AudioFormat::Unknown) {
                preloaded = slurp_file_or_stdin(input_path);
                have_preloaded = true;
                if (in_fmt == AudioFormat::Unknown) {
                    in_fmt = detect_format_from_magic(preloaded.data(), preloaded.size());
                }
            }
        }

        bool use_native = false;
        if (in_fmt == AudioFormat::Raw || in_fmt == AudioFormat::Ulaw || in_fmt == AudioFormat::Alaw ||
            in_fmt == AudioFormat::Qoa) {
            use_native = true;
        } else if (opts.backend == BackendPref::Native) {
            if (!is_native_readable_format(in_fmt)) {
                throw std::runtime_error(
                    "Format '" + format_display_name(in_fmt) + "' requires FFmpeg backend (remove --backend=native)");
            }
            use_native = true;
        } else if (opts.backend == BackendPref::Auto && is_native_readable_format(in_fmt)) {
            use_native = true;
        }

        if (use_native) {
            if (!have_preloaded) {
                preloaded = slurp_file_or_stdin(input_path);
            }
            // Check if a misnamed .wav/.flac is actually a Tier-2 format (e.g. MP3-in-WAV)
            DecodedAudio dec;
            bool fallback_ffmpeg = false;
            bool const can_fallback_ffmpeg =
                (opts.backend == BackendPref::Auto && in_fmt != AudioFormat::Raw &&
                 in_fmt != AudioFormat::Qoa && input_path != "-");
            auto run_native_decode = [&]() {
                switch (in_fmt) {
                    case AudioFormat::Wav:
                    case AudioFormat::Rf64:
                        dec = read_wav_bytes_any(preloaded.data(), preloaded.size());
                        break;
                    case AudioFormat::Wave64:
                        dec = decode_w64_bytes(preloaded.data(), preloaded.size());
                        break;
                    case AudioFormat::Aiff:
                        dec = decode_aiff_bytes(preloaded.data(), preloaded.size());
                        break;
                    case AudioFormat::Caf:
                        dec = decode_caf_bytes(preloaded.data(), preloaded.size());
                        break;
                    case AudioFormat::Au:
                        dec = decode_au_bytes(preloaded.data(), preloaded.size());
                        break;
                    case AudioFormat::Raw:
                    case AudioFormat::Ulaw:
                    case AudioFormat::Alaw: {
                        RawAudioSpec rspec = opts.raw_spec;
                        if (in_fmt == AudioFormat::Ulaw) { rspec.valid = true; rspec.is_ulaw = true; rspec.bits_per_sample = 8; }
                        if (in_fmt == AudioFormat::Alaw) { rspec.valid = true; rspec.is_alaw = true; rspec.bits_per_sample = 8; }
                        dec = decode_raw_bytes(preloaded.data(), preloaded.size(), rspec);
                        break;
                    }
                    case AudioFormat::Qoa:
                        dec = decode_qoa_bytes(preloaded.data(), preloaded.size());
                        break;
                    case AudioFormat::Flac:
                        dec = decode_flac_bytes(preloaded.data(), preloaded.size());
                        break;
                    default:
                        fallback_ffmpeg = true;
                        break;
                }
            };
            if (can_fallback_ffmpeg) {
                try {
                    run_native_decode();
                } catch (const std::exception &) {
                    fallback_ffmpeg = true;
                }
            } else {
                run_native_decode();
            }

            if (!fallback_ffmpeg) {
                if (opts.copy_tags) extracted_tags_out = dec.tags;
                if (opts.target_pcm_bits != 0) {
                    convert_pcm_bits_in_place(dec, opts.target_pcm_bits);
                } else if (opts.target_is_tak233) {
                    if (!opts.target_is_lossy_tak &&
                        (dec.kind == PcmKind::Int32 || dec.kind == PcmKind::Float32 || dec.kind == PcmKind::Float64)) {
                        throw std::runtime_error(
                            "Input sample format is 32/64-bit, while TAK 2.3.3 lossless supports 8/16/24-bit integer PCM; "
                            "use -x (.takx) for bit-exact 32/64-bit lossless, or specify --pcm-bits=24 or -lossy");
                    }
                    if (opts.target_is_lossy_tak && dec.kind == PcmKind::Float64) {
                        // Convert Float64 -> Float32 for TAK 2.3.3 -lossy reader
                        std::vector<uint8_t> f32(static_cast<size_t>(dec.num_frames) * dec.channels * 4u);
                        for (size_t i = 0; i < static_cast<size_t>(dec.num_frames) * dec.channels; ++i) {
                            double const d = std::bit_cast<double>(rd_le64(dec.wav_pcm.data() + i * 8u));
                            float const f = std::isfinite(d) ? static_cast<float>(d) : 0.0f;
                            wr_le32(f32.data() + i * 4u, std::bit_cast<uint32_t>(f));
                        }
                        dec.kind = PcmKind::Float32;
                        dec.wav_pcm = std::move(f32);
                    }
                }
                write_canonical_wav_file(temp_wav_out.path, dec);
                return;
            }
        }

        if (have_preloaded && input_path == "-") {
            TempWavGuard stg;
            std::string ext = default_extension_for_format(in_fmt);
            if (ext.empty()) ext = ".bin";
            stg.path = make_unique_temp_path("_stdin_pre" + ext);
            {
                std::ofstream ofs(stg.path, std::ios::binary | std::ios::trunc);
                if (!ofs) throw std::runtime_error("Cannot stage preloaded stdin stream");
                if (!preloaded.empty()) {
                    ofs.write(reinterpret_cast<const char *>(preloaded.data()),
                              static_cast<std::streamsize>(preloaded.size()));
                }
            }
            ffmpeg_decode_to_wav(stg.path, in_fmt, opts, temp_wav_out.path, extracted_tags_out);
            return;
        }

        ffmpeg_decode_to_wav(input_path, in_fmt, opts, temp_wav_out.path, extracted_tags_out);
    }

    void encode_wav_to_foreign(const std::string &wav_in_path,
                               const std::string &output_path,
                               AudioFormat out_fmt,
                               const TranscodeOptions &opts,
                               const std::map<std::string, std::string> &tags) {
        if (out_fmt == AudioFormat::Unknown) {
            out_fmt = opts.out_format_hint.empty()
                          ? detect_format_from_path(output_path)
                          : parse_format_name(opts.out_format_hint);
        }
        if (out_fmt == AudioFormat::Unknown && !opts.out_codec.empty()) {
            out_fmt = parse_format_name(opts.out_codec);
        }
        if (out_fmt == AudioFormat::Unknown) {
            throw std::runtime_error("Cannot determine output audio format for '" + output_path +
                                     "' (specify an extension or -f=<format>)");
        }

        bool use_native = false;
        if (out_fmt == AudioFormat::Raw || out_fmt == AudioFormat::Ulaw || out_fmt == AudioFormat::Alaw ||
            out_fmt == AudioFormat::Qoa) {
            use_native = true;
        } else if (opts.backend == BackendPref::Native) {
            if (!is_native_writable_format(out_fmt, opts.out_codec)) {
                throw std::runtime_error(
                    "Output format '" + format_display_name(out_fmt) + "' with codec '" + opts.out_codec +
                    "' requires FFmpeg backend (remove --backend=native)");
            }
            use_native = true;
        } else if (opts.backend == BackendPref::Auto && is_native_writable_format(out_fmt, opts.out_codec)) {
            use_native = true;
        }

        if (use_native) {
            auto const wav_bytes = slurp_file_or_stdin(wav_in_path);
            DecodedAudio dec = read_wav_bytes_any(wav_bytes.data(), wav_bytes.size());
            if (opts.target_pcm_bits != 0) {
                convert_pcm_bits_in_place(dec, opts.target_pcm_bits);
            }

            auto write_to_stream = [&](std::ostream &os) {
                switch (out_fmt) {
                    case AudioFormat::Wav:
                    case AudioFormat::Rf64: {
                        std::string const oc = to_lower_ascii(opts.out_codec);
                        if (oc.empty() || oc == "pcm") {
                            write_canonical_wav_stream(os, dec, out_fmt == AudioFormat::Rf64);
                        } else {
                            write_compressed_wav_stream(os, dec, oc);
                        }
                        break;
                    }
                    case AudioFormat::Wave64:
                        write_w64_stream(os, dec);
                        break;
                    case AudioFormat::Aiff: {
                        std::string const lpath = to_lower_ascii(output_path);
                        bool const force_aifc = (lpath.size() >= 5u && lpath.substr(lpath.size() - 5u) == ".aifc") ||
                                                to_lower_ascii(opts.out_format_hint) == "aifc";
                        write_aiff_stream(os, dec, opts.out_codec, force_aifc);
                        break;
                    }
                    case AudioFormat::Caf:
                        write_caf_stream(os, dec, opts.out_codec);
                        break;
                    case AudioFormat::Au:
                        write_au_stream(os, dec, opts.out_codec);
                        break;
                    case AudioFormat::Raw:
                    case AudioFormat::Ulaw:
                    case AudioFormat::Alaw:
                        write_raw_stream(os, dec, opts.raw_spec, out_fmt);
                        break;
                    case AudioFormat::Qoa:
                        write_qoa_stream(os, dec);
                        break;
                    case AudioFormat::Flac:
                        write_flac_stream(os, dec, opts.preset, opts.copy_tags ? tags : std::map<std::string, std::string>{});
                        break;
                    default:
                        throw std::runtime_error("Internal error: unhandled native output format");
                }
            };

            if (output_path == "-") {
#ifdef _WIN32
                (void)_setmode(_fileno(stdout), _O_BINARY);
#endif
                write_to_stream(std::cout);
                std::cout.flush();
            } else {
                std::ofstream ofs(output_path, std::ios::binary | std::ios::trunc);
                if (!ofs) throw std::runtime_error("Cannot create output audio file: " + output_path);
                write_to_stream(ofs);
            }
            return;
        }

        // If target_pcm_bits was requested for an FFmpeg-encoded format, pre-convert temp WAV cleanly
        TempWavGuard conv_tmp;
        std::string eff_wav = wav_in_path;
        if (opts.target_pcm_bits != 0) {
            auto const wav_bytes = slurp_file_or_stdin(wav_in_path);
            DecodedAudio dec = read_wav_bytes_any(wav_bytes.data(), wav_bytes.size());
            convert_pcm_bits_in_place(dec, opts.target_pcm_bits);
            conv_tmp.path = make_unique_temp_path("_conv.wav");
            write_canonical_wav_file(conv_tmp.path, dec);
            eff_wav = conv_tmp.path;
        }
        ffmpeg_encode_from_wav(eff_wav, output_path, out_fmt, opts, tags);
    }

} // namespace takio
