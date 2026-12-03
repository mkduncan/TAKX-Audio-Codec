// SPDX-License-Identifier: MIT
#include "takx/takx_codec.hpp"
#include "takx/takx_rans.hpp"
#include "tak_decoder/simd_dot.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <utility>
#include <vector>

namespace takx::detail {

    namespace {

        constexpr int kMaxLpcOrder = 252;
        constexpr int kMaxPitchLag = 2048;
        constexpr int kMinPitchLag = 32;
        constexpr int kMaxSparseTaps = 8;
        constexpr int kMaxSparseLag = 512;
        constexpr int kMaxDecorrDelay = 12;
        constexpr int kMaxDecorrTaps = 15;
        constexpr int kNlmsTaps = 64;
        constexpr int64_t kSampleSafetyLimit = (1LL << 42);

        // =====================================================================
        // Slice-by-8 IEEE CRC-32 Tables (~6x faster than byte-at-a-time CRC-32)
        // =====================================================================
        const std::array<std::array<uint32_t, 256>, 8> kCrc32Slice = []() {
            std::array<std::array<uint32_t, 256>, 8> tab{};
            for (uint32_t i = 0; i < 256u; ++i) {
                uint32_t c = i;
                for (int b = 0; b < 8; ++b) {
                    c = ((c & 1u) != 0u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
                }
                tab[0][i] = c;
            }
            for (size_t s = 1; s < 8u; ++s) {
                for (uint32_t i = 0; i < 256u; ++i) {
                    uint32_t const prev = tab[s - 1u][i];
                    tab[s][i] = tab[0][prev & 0xFFu] ^ (prev >> 8);
                }
            }
            return tab;
        }();

        uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len) noexcept {
            size_t i = 0;
            for (; i + 8u <= len; i += 8u) {
                uint64_t const w = takdecomp::load_le64(data + i) ^ static_cast<uint64_t>(crc);
                crc = kCrc32Slice[7][(w >> 0) & 0xFFu] ^
                      kCrc32Slice[6][(w >> 8) & 0xFFu] ^
                      kCrc32Slice[5][(w >> 16) & 0xFFu] ^
                      kCrc32Slice[4][(w >> 24) & 0xFFu] ^
                      kCrc32Slice[3][(w >> 32) & 0xFFu] ^
                      kCrc32Slice[2][(w >> 40) & 0xFFu] ^
                      kCrc32Slice[1][(w >> 48) & 0xFFu] ^
                      kCrc32Slice[0][(w >> 56) & 0xFFu];
            }
            for (; i < len; ++i) {
                crc = kCrc32Slice[0][(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
            }
            return crc;
        }

        inline uint16_t read_u16_le(const uint8_t *p) noexcept {
            return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
        }

        inline int16_t read_i16_le(const uint8_t *p) noexcept {
            return static_cast<int16_t>(read_u16_le(p));
        }

        inline void push_i16_le(std::vector<uint8_t> &out, int16_t v) {
            rans::push_u16_le(out, static_cast<uint16_t>(v));
        }

        inline int req_signed_bits(int32_t v) noexcept {
            if (v == 0) return 0;
            if (v == -1) return 2;
            uint32_t const mag = static_cast<uint32_t>(v < 0 ? ~v : v);
            return std::max(2, static_cast<int>(std::bit_width(mag)) + 1);
        }

        // =====================================================================
        // 3-Tier Companded PARCOR Reflection Coefficient Quantization & Levinson
        // =====================================================================
        // grid_mode 0: Compact studio grid (1/64 on m>=4, 1/2048 near +-1 on m<2; ~4 bits/tap!)
        // grid_mode 1: Balanced studio grid (1/128..1/256 on m>=2, 1/4096 near +-1 on m<2)
        // grid_mode 2: Ultra-fine hi-res grid (Q11/Q10.4 on m>=2, 1/8192 near +-1 on m<2)
        // grid_mode 3: Ultra-compact high-order grid (1/32 on m>=4, ~3.2 bits/tap for 192..252 taps!)
        inline int32_t parcor_code_limit(int m, uint8_t grid_mode) noexcept {
            if (grid_mode == 3u) {
                if (m < 2) return 511;
                if (m < 4) return 63;
                return 31;
            }
            if (grid_mode == 0u) {
                if (m < 2) return 511;
                if (m < 4) return 127;
                return 63;
            }
            if (grid_mode == 1u) {
                if (m < 2) return 1023;
                if (m < 8) return 255;
                return 127;
            }
            if (m < 2) return 2047;
            if (m < 32) return 2047;
            return 1365;
        }

        inline int32_t dequant_parcor_q15(int m, int32_t q, uint8_t grid_mode) noexcept {
            int32_t const a = (q < 0) ? -q : q;
            int32_t mag = 0;
            if (grid_mode == 3u) {
                if (m < 2) {
                    int32_t const ac = std::min<int32_t>(a, 511);
                    if (ac <= 256) mag = ac * 96;
                    else if (ac <= 384) mag = 24576 + (ac - 256) * 48;
                    else mag = 30720 + (ac - 384) * 16;
                } else if (m < 4) {
                    mag = std::min<int32_t>(a, 63) * 512;
                } else {
                    mag = std::min<int32_t>(a, 31) * 1024;
                }
            } else if (grid_mode == 0u) {
                if (m < 2) {
                    int32_t const ac = std::min<int32_t>(a, 511);
                    if (ac <= 256) mag = ac * 96;
                    else if (ac <= 384) mag = 24576 + (ac - 256) * 48;
                    else mag = 30720 + (ac - 384) * 16;
                } else if (m < 4) {
                    mag = std::min<int32_t>(a, 127) * 256;
                } else {
                    mag = std::min<int32_t>(a, 63) * 512;
                }
            } else if (grid_mode == 1u) {
                if (m < 2) {
                    int32_t const ac = std::min<int32_t>(a, 1023);
                    if (ac <= 512) mag = ac * 48;
                    else if (ac <= 768) mag = 24576 + (ac - 512) * 24;
                    else mag = 30720 + (ac - 768) * 8;
                } else if (m < 8) {
                    mag = std::min<int32_t>(a, 255) * 128;
                } else {
                    mag = std::min<int32_t>(a, 127) * 256;
                }
            } else {
                if (m < 2) {
                    int32_t const ac = std::min<int32_t>(a, 2047);
                    if (ac <= 1024) mag = ac * 24;
                    else if (ac <= 1536) mag = 24576 + (ac - 1024) * 12;
                    else mag = 30720 + (ac - 1536) * 4;
                } else if (m < 8) {
                    int32_t const ac = std::min<int32_t>(a, 2047);
                    if (ac <= 1536) mag = ac * 18;
                    else mag = 27648 + (ac - 1536) * 10;
                } else if (m < 32) {
                    mag = std::min<int32_t>(a, 2047) * 16;
                } else {
                    mag = std::min<int32_t>(a, 1365) * 24;
                }
            }
            mag = std::min<int32_t>(mag, 32764);
            return (q < 0) ? -mag : mag;
        }

        inline int32_t quant_parcor_code(int m, double k, uint8_t grid_mode) noexcept {
            double const kc = std::clamp(k, -0.99985, 0.99985);
            double const target = std::abs(kc) * 32768.0;
            int32_t a = 0;
            if (grid_mode == 3u) {
                if (m < 2) {
                    if (target <= 24576.0) a = static_cast<int32_t>(std::llround(target / 96.0));
                    else if (target <= 30720.0) a = 256 + static_cast<int32_t>(std::llround((target - 24576.0) / 48.0));
                    else a = 384 + static_cast<int32_t>(std::llround((target - 30720.0) / 16.0));
                    a = std::clamp<int32_t>(a, 0, 511);
                } else if (m < 4) {
                    a = std::clamp<int32_t>(static_cast<int32_t>(std::llround(target / 512.0)), 0, 63);
                } else {
                    a = std::clamp<int32_t>(static_cast<int32_t>(std::llround(target / 1024.0)), 0, 31);
                }
            } else if (grid_mode == 0u) {
                if (m < 2) {
                    if (target <= 24576.0) a = static_cast<int32_t>(std::llround(target / 96.0));
                    else if (target <= 30720.0) a = 256 + static_cast<int32_t>(std::llround((target - 24576.0) / 48.0));
                    else a = 384 + static_cast<int32_t>(std::llround((target - 30720.0) / 16.0));
                    a = std::clamp<int32_t>(a, 0, 511);
                } else if (m < 4) {
                    a = std::clamp<int32_t>(static_cast<int32_t>(std::llround(target / 256.0)), 0, 127);
                } else {
                    a = std::clamp<int32_t>(static_cast<int32_t>(std::llround(target / 512.0)), 0, 63);
                }
            } else if (grid_mode == 1u) {
                if (m < 2) {
                    if (target <= 24576.0) a = static_cast<int32_t>(std::llround(target / 48.0));
                    else if (target <= 30720.0) a = 512 + static_cast<int32_t>(std::llround((target - 24576.0) / 24.0));
                    else a = 768 + static_cast<int32_t>(std::llround((target - 30720.0) / 8.0));
                    a = std::clamp<int32_t>(a, 0, 1023);
                } else if (m < 8) {
                    a = std::clamp<int32_t>(static_cast<int32_t>(std::llround(target / 128.0)), 0, 255);
                } else {
                    a = std::clamp<int32_t>(static_cast<int32_t>(std::llround(target / 256.0)), 0, 127);
                }
            } else {
                if (m < 2) {
                    if (target <= 24576.0) a = static_cast<int32_t>(std::llround(target / 24.0));
                    else if (target <= 30720.0) a = 1024 + static_cast<int32_t>(std::llround((target - 24576.0) / 12.0));
                    else a = 1536 + static_cast<int32_t>(std::llround((target - 30720.0) / 4.0));
                    a = std::clamp<int32_t>(a, 0, 2047);
                } else if (m < 8) {
                    if (target <= 27648.0) a = static_cast<int32_t>(std::llround(target / 18.0));
                    else a = 1536 + static_cast<int32_t>(std::llround((target - 27648.0) / 10.0));
                    a = std::clamp<int32_t>(a, 0, 2047);
                } else if (m < 32) {
                    a = std::clamp<int32_t>(static_cast<int32_t>(std::llround(target / 16.0)), 0, 2047);
                } else {
                    a = std::clamp<int32_t>(static_cast<int32_t>(std::llround(target / 24.0)), 0, 1365);
                }
            }
            return (kc < 0.0) ? -a : a;
        }

        // Packs PARCOR integer codes q[0..P-1] in 4-tap bit-width groups (0 = 4 zero taps; 3-bit hdr when limit <= 127!).
        void pack_parcor_codes(const std::vector<int32_t> &q, uint8_t grid_mode, std::vector<uint8_t> &out) {
            int P = static_cast<int>(q.size());
            while (P > 0 && q[static_cast<size_t>(P - 1)] == 0) --P;
            out.push_back(static_cast<uint8_t>(P));
            if (P == 0) return;

            rans::FastBitWriter bw;
            bw.reserve_bytes(static_cast<size_t>(P));
            for (int g = 0; g < P; g += 4) {
                int const cnt = std::min(4, P - g);
                bool const small_hdr = (parcor_code_limit(g, grid_mode) <= 127);
                int const hdr_bits = small_hdr ? 3 : 4;
                int const max_w = small_hdr ? 8 : 12;
                int max_bw = 0;
                for (int j = 0; j < cnt; ++j) {
                    max_bw = std::max(max_bw, req_signed_bits(q[static_cast<size_t>(g + j)]));
                }
                if (max_bw == 0) {
                    bw.write_bits(0u, hdr_bits);
                } else {
                    int const w = std::clamp(max_bw, 2, max_w);
                    bw.write_bits(static_cast<uint64_t>(w - 1), hdr_bits);
                    uint32_t const mask = (1u << w) - 1u;
                    for (int j = 0; j < cnt; ++j) {
                        uint32_t const uv = static_cast<uint32_t>(q[static_cast<size_t>(g + j)]) & mask;
                        bw.write_bits(uv, w);
                    }
                }
            }
            bw.flush();
            size_t const nbytes = bw.data().size();
            if (nbytes < 128u) {
                out.push_back(static_cast<uint8_t>(nbytes));
            } else {
                out.push_back(static_cast<uint8_t>(0x80u | (nbytes & 0x7Fu)));
                out.push_back(static_cast<uint8_t>(nbytes >> 7));
            }
            out.insert(out.end(), bw.data().begin(), bw.data().end());
        }

        size_t unpack_parcor_codes(std::span<const uint8_t> data, size_t off, uint8_t grid_mode,
                                   std::vector<int32_t> &q_out) {
            if (off >= data.size()) throw std::runtime_error("TAK-X truncated LPC order");
            int const P = static_cast<int>(data[off++]);
            if (P > kMaxLpcOrder) throw std::runtime_error("TAK-X invalid LPC order");
            q_out.assign(static_cast<size_t>(P), 0);
            if (P == 0) return off;

            if (off >= data.size()) throw std::runtime_error("TAK-X truncated PARCOR byte length");
            size_t nbytes = data[off++];
            if ((nbytes & 0x80u) != 0u) {
                if (off >= data.size()) throw std::runtime_error("TAK-X truncated PARCOR byte length hi");
                nbytes = (nbytes & 0x7Fu) | (static_cast<size_t>(data[off++]) << 7);
            }
            if (nbytes > 1024u || off + nbytes > data.size()) throw std::runtime_error("TAK-X truncated PARCOR payload");

            rans::FastBitReader br(data.subspan(off, nbytes));
            for (int g = 0; g < P; g += 4) {
                int const cnt = std::min(4, P - g);
                bool const small_hdr = (parcor_code_limit(g, grid_mode) <= 127);
                int const hdr_bits = small_hdr ? 3 : 4;
                uint32_t const max_code = small_hdr ? 7u : 11u;
                uint32_t const code = static_cast<uint32_t>(br.read_bits(hdr_bits));
                if (code == 0u) continue;
                if (code > max_code) throw std::runtime_error("TAK-X invalid PARCOR group bit-width");
                int const w = static_cast<int>(code + 1u);
                uint32_t const sign_bit = 1u << (w - 1);
                for (int j = 0; j < cnt; ++j) {
                    uint32_t const raw = static_cast<uint32_t>(br.read_bits(w));
                    int32_t const val = static_cast<int32_t>((raw ^ sign_bit) - sign_bit);
                    int32_t const lim = parcor_code_limit(g + j, grid_mode);
                    if (val < -lim || val > lim) throw std::runtime_error("TAK-X PARCOR code out of range");
                    q_out[static_cast<size_t>(g + j)] = val;
                }
            }
            return off + nbytes;
        }

        int estimate_parcor_pack_bits(const std::vector<int32_t> &q, uint8_t grid_mode) noexcept {
            int P = static_cast<int>(q.size());
            while (P > 0 && q[static_cast<size_t>(P - 1)] == 0) --P;
            if (P == 0) return 8;
            int payload_bits = 0;
            for (int g = 0; g < P; g += 4) {
                int const cnt = std::min(4, P - g);
                bool const small_hdr = (parcor_code_limit(g, grid_mode) <= 127);
                int const hdr_bits = small_hdr ? 3 : 4;
                int const max_w = small_hdr ? 8 : 12;
                int max_bw = 0;
                for (int j = 0; j < cnt; ++j) max_bw = std::max(max_bw, req_signed_bits(q[static_cast<size_t>(g + j)]));
                payload_bits += hdr_bits + ((max_bw == 0) ? 0 : cnt * std::clamp(max_bw, 2, max_w));
            }
            int const nbytes = (payload_bits + 7) / 8;
            return (1 + (nbytes >= 128 ? 2 : 1) + nbytes) * 8;
        }

        struct ExpandedLpc {
            int order = 0;
            bool fits_i16 = true;
            int64_t sum_abs = 0;
            int64_t max_abs = 0;
            alignas(32) std::array<int16_t, kMaxLpcOrder> c_rev16{};
            alignas(32) std::array<int32_t, kMaxLpcOrder> c_rev32{};
            // Progressive predictors for gi = 1 .. order-1 when pos == 0 (zero warmup loss!).
            // Stored only when need_progressive == true.
            std::vector<std::array<int32_t, kMaxLpcOrder>> prog_rev;
        };

        // Exact 64-bit integer Levinson-Durbin expansion (Q15 K_m -> Q20 internal -> Q13 direct taps).
        void expand_parcor_levinson(const std::vector<int32_t> &q, uint8_t grid_mode,
                                    bool need_progressive, ExpandedLpc &out) {
            int P = static_cast<int>(q.size());
            while (P > 0 && q[static_cast<size_t>(P - 1)] == 0) --P;
            out.order = P;
            out.fits_i16 = true;
            out.sum_abs = 0;
            out.max_abs = 0;
            out.prog_rev.clear();
            if (P == 0) return;

            if (need_progressive && P > 1) {
                out.prog_rev.resize(static_cast<size_t>(P));
            }

            std::array<int64_t, kMaxLpcOrder> a{}; // Q20
            for (int m = 0; m < P; ++m) {
                int64_t const Km = static_cast<int64_t>(dequant_parcor_q15(m, q[static_cast<size_t>(m)], grid_mode));
                int const half_m = m / 2;
                for (int j = 0; j < half_m; ++j) {
                    int64_t const aj = a[static_cast<size_t>(j)];
                    int64_t const am = a[static_cast<size_t>(m - 1 - j)];
                    a[static_cast<size_t>(j)] = aj + ((Km * am + 16384LL) >> 15);
                    a[static_cast<size_t>(m - 1 - j)] = am + ((Km * aj + 16384LL) >> 15);
                }
                if ((m & 1) != 0) {
                    int const mid = m / 2;
                    int64_t const amid = a[static_cast<size_t>(mid)];
                    a[static_cast<size_t>(mid)] = amid + ((Km * amid + 16384LL) >> 15);
                }
                a[static_cast<size_t>(m)] = Km << 5; // Q15 -> Q20

                int const ord = m + 1;
                if (need_progressive && ord < P) {
                    auto &pr = out.prog_rev[static_cast<size_t>(ord)];
                    for (int j = 0; j < ord; ++j) {
                        int64_t const tap = -((a[static_cast<size_t>(j)] + 64LL) >> 7); // Q20 -> Q13
                        pr[static_cast<size_t>(ord - 1 - j)] =
                            static_cast<int32_t>(std::clamp<int64_t>(tap, -16777215LL, 16777215LL));
                    }
                }
            }

            int64_t sum_abs = 0;
            int64_t max_abs = 0;
            for (int j = 0; j < P; ++j) {
                int64_t const tap = -((a[static_cast<size_t>(j)] + 64LL) >> 7); // Q20 -> Q13 (scale = 8192)
                int32_t const c32 = static_cast<int32_t>(std::clamp<int64_t>(tap, -16777215LL, 16777215LL));
                out.c_rev32[static_cast<size_t>(P - 1 - j)] = c32;
                int64_t const ab = std::abs(static_cast<int64_t>(c32));
                sum_abs += ab;
                max_abs = std::max(max_abs, ab);
            }
            out.sum_abs = sum_abs;
            out.max_abs = max_abs;
            if (max_abs <= 32767LL) {
                out.fits_i16 = true;
                for (int j = 0; j < P; ++j) {
                    out.c_rev16[static_cast<size_t>(j)] = static_cast<int16_t>(out.c_rev32[static_cast<size_t>(j)]);
                }
            } else {
                out.fits_i16 = false;
            }
        }

        // =====================================================================
        // SIMD-Accelerated Forward & Inverse Dense Q13 LPC Kernels (with dshift)
        // =====================================================================
#if TAK_X86_SIMD
#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void lpc_fwd_i16_avx2(const int16_t *hist_x16, const int64_t *raw_x, int count,
                              const int16_t *c_rev16, int P, int dshift, int64_t *e_out) {
            int i = 0;
            for (; i + 3 < count; i += 4) {
                const int16_t *r0 = hist_x16 + i;
                __m256i a0 = _mm256_setzero_si256();
                __m256i a1 = _mm256_setzero_si256();
                __m256i a2 = _mm256_setzero_si256();
                __m256i a3 = _mm256_setzero_si256();
                int j = 0;
                for (; j + 15 < P; j += 16) {
                    __m256i const vf = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(c_rev16 + j));
                    a0 = _mm256_add_epi32(a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j)), vf));
                    a1 = _mm256_add_epi32(a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 1 + j)), vf));
                    a2 = _mm256_add_epi32(a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 2 + j)), vf));
                    a3 = _mm256_add_epi32(a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 3 + j)), vf));
                }
                __m128i s0 = _mm_add_epi32(_mm256_castsi256_si128(a0), _mm256_extracti128_si256(a0, 1));
                __m128i s1 = _mm_add_epi32(_mm256_castsi256_si128(a1), _mm256_extracti128_si256(a1, 1));
                __m128i s2 = _mm_add_epi32(_mm256_castsi256_si128(a2), _mm256_extracti128_si256(a2, 1));
                __m128i s3 = _mm_add_epi32(_mm256_castsi256_si128(a3), _mm256_extracti128_si256(a3, 1));
                for (; j + 7 < P; j += 8) {
                    __m128i const vf = _mm_loadu_si128(reinterpret_cast<const __m128i *>(c_rev16 + j));
                    s0 = _mm_add_epi32(s0, _mm_madd_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i *>(r0 + j)), vf));
                    s1 = _mm_add_epi32(s1, _mm_madd_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i *>(r0 + 1 + j)), vf));
                    s2 = _mm_add_epi32(s2, _mm_madd_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i *>(r0 + 2 + j)), vf));
                    s3 = _mm_add_epi32(s3, _mm_madd_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i *>(r0 + 3 + j)), vf));
                }
                int32_t v0 = 4096 + static_cast<int32_t>(takdecomp::simd::hsum_epi32_128(s0));
                int32_t v1 = 4096 + static_cast<int32_t>(takdecomp::simd::hsum_epi32_128(s1));
                int32_t v2 = 4096 + static_cast<int32_t>(takdecomp::simd::hsum_epi32_128(s2));
                int32_t v3 = 4096 + static_cast<int32_t>(takdecomp::simd::hsum_epi32_128(s3));
                for (; j < P; ++j) {
                    int32_t const cf = c_rev16[j];
                    v0 += cf * static_cast<int32_t>(r0[j]);
                    v1 += cf * static_cast<int32_t>(r0[1 + j]);
                    v2 += cf * static_cast<int32_t>(r0[2 + j]);
                    v3 += cf * static_cast<int32_t>(r0[3 + j]);
                }
                int const rshift = 13 - dshift;
                e_out[i + 0] = raw_x[i + 0] - static_cast<int64_t>(v0 >> rshift);
                e_out[i + 1] = raw_x[i + 1] - static_cast<int64_t>(v1 >> rshift);
                e_out[i + 2] = raw_x[i + 2] - static_cast<int64_t>(v2 >> rshift);
                e_out[i + 3] = raw_x[i + 3] - static_cast<int64_t>(v3 >> rshift);
            }
            int const rshift = 13 - dshift;
            for (; i < count; ++i) {
                const int16_t *r0 = hist_x16 + i;
                int32_t v = 4096;
                for (int j = 0; j < P; ++j) v += static_cast<int32_t>(c_rev16[j]) * static_cast<int32_t>(r0[j]);
                e_out[i] = raw_x[i] - static_cast<int64_t>(v >> rshift);
            }
        }

#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        bool lpc_inv_i16_avx2(int64_t *full_dst, int start_gi, int end_gi,
                              const ExpandedLpc &lpc, int dshift) {
            int const P = lpc.order;
            const int16_t *c_rev16 = lpc.c_rev16.data();
            if (lpc.sum_abs <= 0) return false;
            int64_t const safe_reg_lim = std::min<int64_t>(32767LL, 2140000000LL / lpc.sum_abs);
            if (safe_reg_lim < 64LL) return false;

            std::vector<int16_t> hist(static_cast<size_t>(P + (end_gi - start_gi)));
            for (int j = 0; j < P; ++j) {
                int64_t const hv = full_dst[start_gi - P + j] >> dshift;
                if (hv < -safe_reg_lim || hv > safe_reg_lim) return false;
                hist[static_cast<size_t>(j)] = static_cast<int16_t>(hv);
            }
            int const count = end_gi - start_gi;
            if (P >= 16) {
                int const prefix_len = P - 16;
                __m128i const f_tail0 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(c_rev16 + prefix_len));
                __m128i const f_tail1 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(c_rev16 + prefix_len + 8));
                __m128i t0 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(hist.data() + prefix_len));
                __m128i t1 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(hist.data() + prefix_len + 8));

                for (int i = 0; i < count; ++i) {
                    __m128i s128 = _mm_add_epi32(_mm_madd_epi16(t0, f_tail0), _mm_madd_epi16(t1, f_tail1));
                    int j = 0;
                    const int16_t *rptr = hist.data() + i;
                    if (prefix_len >= 16) {
                        __m256i acc0 = _mm256_setzero_si256();
                        __m256i acc1 = _mm256_setzero_si256();
                        for (; j + 31 < prefix_len; j += 32) {
                            __m256i const va0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rptr + j));
                            __m256i const vb0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(c_rev16 + j));
                            __m256i const va1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rptr + j + 16));
                            __m256i const vb1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(c_rev16 + j + 16));
                            acc0 = _mm256_add_epi32(acc0, _mm256_madd_epi16(va0, vb0));
                            acc1 = _mm256_add_epi32(acc1, _mm256_madd_epi16(va1, vb1));
                        }
                        acc0 = _mm256_add_epi32(acc0, acc1);
                        for (; j + 15 < prefix_len; j += 16) {
                            __m256i const va = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rptr + j));
                            __m256i const vb = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(c_rev16 + j));
                            acc0 = _mm256_add_epi32(acc0, _mm256_madd_epi16(va, vb));
                        }
                        s128 = _mm_add_epi32(s128, _mm_add_epi32(_mm256_castsi256_si128(acc0),
                                                                 _mm256_extracti128_si256(acc0, 1)));
                    }
                    for (; j + 7 < prefix_len; j += 8) {
                        __m128i const va = _mm_loadu_si128(reinterpret_cast<const __m128i *>(rptr + j));
                        __m128i const vb = _mm_loadu_si128(reinterpret_cast<const __m128i *>(c_rev16 + j));
                        s128 = _mm_add_epi32(s128, _mm_madd_epi16(va, vb));
                    }
                    int32_t v = 4096 + static_cast<int32_t>(takdecomp::simd::hsum_epi32_128(s128));
                    for (; j < prefix_len; ++j) {
                        v += static_cast<int32_t>(rptr[j]) * static_cast<int32_t>(c_rev16[j]);
                    }
                    int const rshift = 13 - dshift;
                    int64_t const pred = static_cast<int64_t>(v >> rshift);
                    int64_t const sample = full_dst[start_gi + i] + pred;
                    if (std::abs(sample) > kSampleSafetyLimit) throw std::runtime_error("TAK-X dense LPC IIR overflow");
                    int64_t const s_sh = sample >> dshift;
                    if (s_sh < -safe_reg_lim || s_sh > safe_reg_lim) {
                        full_dst[start_gi + i] = sample;
                        for (int rem = i + 1; rem < count; ++rem) {
                            int const gi = start_gi + rem;
                            int64_t sum = 4096LL;
                            const int64_t *xp = full_dst + (gi - P);
                            for (int m = 0; m < P; ++m) sum += static_cast<int64_t>(c_rev16[m]) * (xp[m] >> dshift);
                            int64_t const sv = full_dst[gi] + (sum >> rshift);
                            if (std::abs(sv) > kSampleSafetyLimit) throw std::runtime_error("TAK-X dense LPC IIR overflow");
                            full_dst[gi] = sv;
                        }
                        return true;
                    }
                    int16_t const s16 = static_cast<int16_t>(s_sh);
                    full_dst[start_gi + i] = sample;
                    if (prefix_len > 0) hist[static_cast<size_t>(P + i)] = s16;
                    t0 = _mm_alignr_epi8(t1, t0, 2);
                    t1 = _mm_insert_epi16(_mm_srli_si128(t1, 2), s16, 7);
                }
                return true;
            }
            return false;
        }

#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        bool lpc_inv_i32_avx2(int64_t *full_dst, int start_gi, int end_gi,
                              const ExpandedLpc &lpc, int dshift) {
            int const P = lpc.order;
            if (P < 8) return false;
            const int32_t *cr = lpc.c_rev32.data();
            int const count = end_gi - start_gi;
            std::vector<int32_t> hist(static_cast<size_t>(P + count));
            for (int j = 0; j < P; ++j) {
                int64_t const hv = full_dst[start_gi - P + j] >> dshift;
                if (hv < -2147483647LL || hv > 2147483647LL) return false;
                hist[static_cast<size_t>(j)] = static_cast<int32_t>(hv);
            }
            int const rshift = 13 - dshift;
            for (int i = 0; i < count; ++i) {
                const int32_t *rptr = hist.data() + i;
                __m256i acc0 = _mm256_setzero_si256();
                __m256i acc1 = _mm256_setzero_si256();
                int j = 0;
                for (; j + 7 < P; j += 8) {
                    __m256i const vx = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rptr + j));
                    __m256i const vc = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(cr + j));
                    acc0 = _mm256_add_epi64(acc0, _mm256_mul_epi32(vx, vc));
                    acc1 = _mm256_add_epi64(acc1, _mm256_mul_epi32(_mm256_srli_epi64(vx, 32),
                                                                   _mm256_srli_epi64(vc, 32)));
                }
                __m256i const s256 = _mm256_add_epi64(acc0, acc1);
                __m128i const s128 = _mm_add_epi64(_mm256_castsi256_si128(s256), _mm256_extracti128_si256(s256, 1));
                alignas(16) int64_t sum_lanes[2];
                _mm_store_si128(reinterpret_cast<__m128i *>(sum_lanes), s128);
                int64_t sum = 4096LL + sum_lanes[0] + sum_lanes[1];
                for (; j < P; ++j) {
                    sum += static_cast<int64_t>(cr[j]) * static_cast<int64_t>(rptr[j]);
                }
                int64_t const sample = full_dst[start_gi + i] + (sum >> rshift);
                if (std::abs(sample) > kSampleSafetyLimit) throw std::runtime_error("TAK-X dense LPC IIR overflow");
                full_dst[start_gi + i] = sample;
                int64_t const s_sh = sample >> dshift;
                if (s_sh < -2147483647LL || s_sh > 2147483647LL) {
                    for (int rem = i + 1; rem < count; ++rem) {
                        int const gi = start_gi + rem;
                        int64_t s64 = 4096LL;
                        const int64_t *xp = full_dst + (gi - P);
                        for (int m = 0; m < P; ++m) s64 += static_cast<int64_t>(cr[m]) * (xp[m] >> dshift);
                        int64_t const sv = full_dst[gi] + (s64 >> rshift);
                        if (std::abs(sv) > kSampleSafetyLimit) throw std::runtime_error("TAK-X dense LPC IIR overflow");
                        full_dst[gi] = sv;
                    }
                    return true;
                }
                hist[static_cast<size_t>(P + i)] = static_cast<int32_t>(s_sh);
            }
            return true;
        }
#endif

        bool apply_expanded_lpc_fwd_at(const int64_t *full_x, int pos, int sf_len,
                                       const ExpandedLpc &lpc, int dshift, int64_t *e1_out) {
            int const P = lpc.order;
            if (sf_len <= 0) return true;
            if (P == 0) {
                std::memcpy(e1_out, full_x + pos, static_cast<size_t>(sf_len) * sizeof(int64_t));
                return true;
            }

            int const rshift = 13 - dshift;
            int k = 0;
            if (pos < P) {
                int const warm_end = std::min(sf_len, P - pos);
                for (; k < warm_end; ++k) {
                    int const gi = pos + k;
                    int64_t r = 0;
                    if (gi == 0) {
                        r = full_x[0];
                    } else if (static_cast<size_t>(gi) < lpc.prog_rev.size()) {
                        int64_t sum = 4096LL;
                        const auto &pr = lpc.prog_rev[static_cast<size_t>(gi)];
                        for (int j = 0; j < gi; ++j) {
                            sum += static_cast<int64_t>(pr[static_cast<size_t>(j)]) * (full_x[j] >> dshift);
                        }
                        r = full_x[gi] - (sum >> rshift);
                    } else {
                        r = full_x[gi] - full_x[gi - 1];
                    }
                    if (std::abs(r) > (1LL << 38)) return false;
                    e1_out[k] = r;
                }
            }

            int const steady_cnt = sf_len - k;
            if (steady_cnt <= 0) return true;
            int const steady_gi = pos + k;

#if TAK_X86_SIMD
            if (lpc.fits_i16 && lpc.sum_abs > 0 && takdecomp::simd::cpu_supports_avx2()) {
                int64_t max_ab = 0;
                for (int idx = steady_gi - P; idx < pos + sf_len; ++idx) {
                    max_ab = std::max(max_ab, std::abs(full_x[idx] >> dshift));
                }
                if (max_ab <= 32767LL && max_ab * lpc.sum_abs <= 2140000000LL) {
                    std::vector<int16_t> x16(static_cast<size_t>(P + steady_cnt));
                    for (int idx = 0; idx < P + steady_cnt; ++idx) {
                        x16[static_cast<size_t>(idx)] = static_cast<int16_t>(full_x[steady_gi - P + idx] >> dshift);
                    }
                    lpc_fwd_i16_avx2(x16.data(), full_x + steady_gi, steady_cnt, lpc.c_rev16.data(), P, dshift, e1_out + k);
                    return true;
                }
            }
#endif
            const int32_t *cr = lpc.c_rev32.data();
            for (; k < sf_len; ++k) {
                int const gi = pos + k;
                int64_t sum = 4096LL;
                const int64_t *xp = full_x + (gi - P);
                for (int j = 0; j < P; ++j) {
                    sum += static_cast<int64_t>(cr[j]) * (xp[j] >> dshift);
                }
                int64_t const pred = sum >> rshift;
                int64_t const r = full_x[gi] - pred;
                if (std::abs(r) > (1LL << 38)) return false;
                e1_out[k] = r;
            }
            return true;
        }

        // =====================================================================
        // Closed-Loop Quantized Burg + IRLS + Windowed Levinson Estimators
        // =====================================================================
        void compute_closed_loop_burg(const int64_t *x, int len, int max_order, uint8_t grid_mode,
                                      const double *weights, std::vector<int32_t> &q_out,
                                      std::vector<double> &E_by_order,
                                      std::vector<double> *guide_err_out = nullptr) {
            q_out.assign(static_cast<size_t>(max_order), 0);
            E_by_order.assign(static_cast<size_t>(max_order + 1), 1e30);
            if (len < 4 || max_order <= 0) return;

            std::vector<double> f(static_cast<size_t>(len));
            std::vector<double> b_cur(static_cast<size_t>(len));
            std::vector<double> b_next(static_cast<size_t>(len));
            double E0 = 0.0;
            for (int i = 0; i < len; ++i) {
                double const v = static_cast<double>(x[i]);
                f[static_cast<size_t>(i)] = v;
                b_cur[static_cast<size_t>(i)] = v;
                E0 += v * v;
            }
            if (E0 <= 1e-12) return;
            E_by_order[0] = E0 / static_cast<double>(len);

            int const snap_m = std::min(max_order - 1, 15);
            for (int m = 0; m < max_order; ++m) {
                int const start = m + 1;
                int const n = len - start;
                if (n <= 2) break;
                double num = 0.0, den = 0.0;
                takdecomp::simd::burg_dot_d_simd(f.data() + start, b_cur.data() + m,
                                                 weights != nullptr ? (weights + start) : nullptr,
                                                 n, num, den);
                if (den <= 1e-18 || !std::isfinite(den)) break;
                double k = std::clamp(-2.0 * num / den, -0.99985, 0.99985);
                if (!std::isfinite(k)) break;

                int32_t const qc = quant_parcor_code(m, k, grid_mode);
                q_out[static_cast<size_t>(m)] = qc;
                double const k_q = std::clamp(static_cast<double>(dequant_parcor_q15(m, qc, grid_mode)) / 32768.0,
                                              -0.9995, 0.9995);

                double const f_sq = takdecomp::simd::burg_update_d_simd(
                    f.data() + start, b_cur.data() + m, b_next.data() + start, n, k_q);
                b_cur.swap(b_next);
                if (guide_err_out != nullptr && m == snap_m) {
                    *guide_err_out = f;
                }
                double const cur_e = std::max(1e-12, f_sq / static_cast<double>(n));
                E_by_order[static_cast<size_t>(m + 1)] = cur_e;
                if (cur_e <= 1e-12) break;
            }
        }

        // Autocorrelation + Levinson-Durbin producing PARCOR reflection coefficients.
        // win_mode: 0 = Unwindowed Yule-Walker, 1 = Tukey(0.2), 2 = Hann.
        void compute_windowed_parcor(const int64_t *x, int len, int max_order, int win_mode,
                                     uint8_t grid_mode, std::vector<int32_t> &q_out) {
            q_out.assign(static_cast<size_t>(max_order), 0);
            if (len < 8 || max_order <= 0) return;

            std::vector<double> w(static_cast<size_t>(len));
            constexpr double kPi = 3.14159265358979323846;
            if (win_mode == 0) {
                for (int i = 0; i < len; ++i) w[static_cast<size_t>(i)] = static_cast<double>(x[i]);
            } else if (win_mode == 2) {
                double const inv_n = 2.0 * kPi / static_cast<double>(len - 1);
                for (int i = 0; i < len; ++i) {
                    w[static_cast<size_t>(i)] = static_cast<double>(x[i]) * (0.5 - 0.5 * std::cos(inv_n * static_cast<double>(i)));
                }
            } else {
                int const edge = std::max(2, len / 10);
                double const inv_e = kPi / static_cast<double>(edge);
                for (int i = 0; i < len; ++i) {
                    double tap = 1.0;
                    if (i < edge) tap = 0.5 * (1.0 - std::cos(inv_e * static_cast<double>(i)));
                    else if (i >= len - edge) tap = 0.5 * (1.0 - std::cos(inv_e * static_cast<double>(len - 1 - i)));
                    w[static_cast<size_t>(i)] = static_cast<double>(x[i]) * tap;
                }
            }

            std::vector<double> r(static_cast<size_t>(max_order + 1), 0.0);
            takdecomp::simd::autocorr_range_d_simd(w.data(), len, r.data(), 0, max_order);
            if (r[0] <= 1e-12) return;
            r[0] *= 1.000001;

            std::vector<double> a(static_cast<size_t>(max_order + 1), 0.0);
            std::vector<double> a_prev(static_cast<size_t>(max_order + 1), 0.0);
            double E = r[0];
            for (int m = 1; m <= max_order; ++m) {
                double acc = r[static_cast<size_t>(m)];
                for (int j = 1; j < m; ++j) acc += a_prev[static_cast<size_t>(j)] * r[static_cast<size_t>(m - j)];
                if (E <= 1e-18) break;
                double const k = -acc / E;
                if (!std::isfinite(k) || std::abs(k) >= 0.99985) break;
                q_out[static_cast<size_t>(m - 1)] = quant_parcor_code(m - 1, k, grid_mode);
                a[static_cast<size_t>(m)] = k;
                for (int j = 1; j < m; ++j) {
                    a[static_cast<size_t>(j)] = a_prev[static_cast<size_t>(j)] + k * a_prev[static_cast<size_t>(m - j)];
                }
                a_prev = a;
                E *= (1.0 - k * k);
                if (E <= 1e-12) break;
            }
        }

        // Small dense symmetric linear solver.
        bool solve_linear_system(std::vector<double> A, std::vector<double> b, int n, std::vector<double> &x) {
            x.assign(static_cast<size_t>(n), 0.0);
            if (n <= 0) return true;
            for (int col = 0; col < n; ++col) {
                int piv = col;
                double max_v = std::abs(A[static_cast<size_t>(col * n + col)]);
                for (int r = col + 1; r < n; ++r) {
                    double const v = std::abs(A[static_cast<size_t>(r * n + col)]);
                    if (v > max_v) {
                        max_v = v;
                        piv = r;
                    }
                }
                if (!std::isfinite(max_v) || max_v < 1e-12) return false;
                if (piv != col) {
                    for (int j = col; j < n; ++j) {
                        std::swap(A[static_cast<size_t>(col * n + j)], A[static_cast<size_t>(piv * n + j)]);
                    }
                    std::swap(b[static_cast<size_t>(col)], b[static_cast<size_t>(piv)]);
                }
                double const inv_d = 1.0 / A[static_cast<size_t>(col * n + col)];
                for (int r = col + 1; r < n; ++r) {
                    double const f = A[static_cast<size_t>(r * n + col)] * inv_d;
                    if (f == 0.0) continue;
                    for (int j = col + 1; j < n; ++j) {
                        A[static_cast<size_t>(r * n + j)] -= f * A[static_cast<size_t>(col * n + j)];
                    }
                    b[static_cast<size_t>(r)] -= f * b[static_cast<size_t>(col)];
                }
            }
            for (int r = n - 1; r >= 0; --r) {
                double s = b[static_cast<size_t>(r)];
                for (int j = r + 1; j < n; ++j) {
                    s -= A[static_cast<size_t>(r * n + j)] * x[static_cast<size_t>(j)];
                }
                double const d = A[static_cast<size_t>(r * n + r)];
                if (!std::isfinite(d) || std::abs(d) < 1e-12) return false;
                double const val = s / d;
                if (!std::isfinite(val)) return false;
                x[static_cast<size_t>(r)] = val;
            }
            return true;
        }

        // Coordinate-descent PARCOR polish (leading + dominant tail taps) + RD 4-tap group-width squeezing!
        void polish_parcor_codes(const int64_t *full_x, int pos, int sf_len,
                                 std::vector<int32_t> &q, uint8_t grid_mode, int dshift,
                                 int max_polish_taps, int passes, bool use_ggd_cost,
                                 std::vector<int64_t> &best_e1, double &best_rd, double tap_weight) {
            int const P = static_cast<int>(q.size());
            if (P == 0 || sf_len < 64) return;

            auto res_cost_bits = [&](const int64_t *r) -> double {
                return use_ggd_cost
                           ? (static_cast<double>(rans::quick_ggd_bytes(r, sf_len)) * 8.0)
                           : rans::estimate_residual_bits(r, sf_len);
            };

            std::vector<int64_t> tmp_e1(static_cast<size_t>(sf_len));
            ExpandedLpc exp_lpc;
            double const dsh_hdr_bits = (dshift > 0) ? 8.0 : 0.0;

            if (max_polish_taps > 0 && passes > 0) {
                int const k_lim = std::min(P, max_polish_taps);
                std::vector<int> tap_order;
                tap_order.reserve(static_cast<size_t>(P));
                for (int m = 0; m < k_lim; ++m) tap_order.push_back(m);
                if (k_lim < P) {
                    std::vector<std::pair<int32_t, int>> tail;
                    for (int m = k_lim; m < P; ++m) {
                        int32_t const mag = std::abs(q[static_cast<size_t>(m)]);
                        if (mag > 0) tail.push_back({mag, m});
                    }
                    std::sort(tail.begin(), tail.end(),
                              [](const auto &a, const auto &b) { return a.first > b.first; });
                    int const take = std::min<int>(24, static_cast<int>(tail.size()));
                    for (int k = 0; k < take; ++k) tap_order.push_back(tail[static_cast<size_t>(k)].second);
                }

                for (int pass = 0; pass < passes; ++pass) {
                    bool improved = false;
                    for (int m : tap_order) {
                        int32_t const orig = q[static_cast<size_t>(m)];
                        int32_t const lim = parcor_code_limit(m, grid_mode);
                        for (int32_t delta : {-1, 1}) {
                            int32_t const nv = orig + delta;
                            if (nv < -lim || nv > lim) continue;
                            q[static_cast<size_t>(m)] = nv;
                            expand_parcor_levinson(q, grid_mode, pos == 0, exp_lpc);
                            if (!apply_expanded_lpc_fwd_at(full_x, pos, sf_len, exp_lpc, dshift, tmp_e1.data())) {
                                q[static_cast<size_t>(m)] = orig;
                                continue;
                            }
                            double const cand_rd =
                                res_cost_bits(tmp_e1.data()) +
                                static_cast<double>(estimate_parcor_pack_bits(q, grid_mode)) + dsh_hdr_bits +
                                tap_weight * static_cast<double>(exp_lpc.order);
                            if (cand_rd + 0.5 < best_rd) {
                                best_rd = cand_rd;
                                best_e1 = tmp_e1;
                                improved = true;
                                break;
                            }
                            q[static_cast<size_t>(m)] = orig;
                        }
                    }
                    if (!improved) break;
                }
            }

            for (int g = 4; g < P; g += 4) {
                int const cnt = std::min(4, P - g);
                int max_bw = 0;
                int32_t saved[4]{};
                for (int j = 0; j < cnt; ++j) {
                    saved[j] = q[static_cast<size_t>(g + j)];
                    max_bw = std::max(max_bw, req_signed_bits(saved[j]));
                }
                if (max_bw == 0) continue;
                int const target_bw = (max_bw <= 2) ? 0 : (max_bw - 1);
                bool touched = false;
                for (int j = 0; j < cnt; ++j) {
                    int32_t clamped = 0;
                    if (target_bw >= 2) {
                        int32_t const lo = -(1 << (target_bw - 1));
                        int32_t const hi = (1 << (target_bw - 1)) - 1;
                        clamped = std::clamp(saved[j], lo, hi);
                    }
                    if (clamped != saved[j]) {
                        q[static_cast<size_t>(g + j)] = clamped;
                        touched = true;
                    }
                }
                if (!touched) continue;
                expand_parcor_levinson(q, grid_mode, pos == 0, exp_lpc);
                if (!apply_expanded_lpc_fwd_at(full_x, pos, sf_len, exp_lpc, dshift, tmp_e1.data())) {
                    for (int j = 0; j < cnt; ++j) q[static_cast<size_t>(g + j)] = saved[j];
                    continue;
                }
                double const cand_rd =
                    res_cost_bits(tmp_e1.data()) +
                    static_cast<double>(estimate_parcor_pack_bits(q, grid_mode)) + dsh_hdr_bits +
                    tap_weight * static_cast<double>(exp_lpc.order);
                if (cand_rd < best_rd) {
                    best_rd = cand_rd;
                    best_e1 = tmp_e1;
                } else {
                    for (int j = 0; j < cnt; ++j) q[static_cast<size_t>(g + j)] = saved[j];
                }
            }
        }

        // =====================================================================
        // Stage 2 (LTP Pitch) & Stage 3 (OMP Sparse Long-Lag LPC)
        // =====================================================================
        struct PitchParams {
            bool active = false;
            uint16_t lag = 0;
            std::array<int16_t, 3> taps{0, 0, 0};
        };

        bool fit_ltp_pitch(const std::vector<int64_t> &e1, int preset, PitchParams &out_p,
                           std::vector<int64_t> &e2) {
            out_p = {};
            int const len = static_cast<int>(e1.size());
            int const max_lag = std::min(kMaxPitchLag, len - 32);
            if (max_lag < kMinPitchLag) return false;

            std::vector<float> yf(static_cast<size_t>(len));
            std::vector<double> pref_e(static_cast<size_t>(len + 1), 0.0);
            for (int i = 0; i < len; ++i) {
                float const v = static_cast<float>(e1[static_cast<size_t>(i)]);
                yf[static_cast<size_t>(i)] = v;
                pref_e[static_cast<size_t>(i + 1)] = pref_e[static_cast<size_t>(i)] + static_cast<double>(v) * static_cast<double>(v);
            }
            if (pref_e[static_cast<size_t>(len)] <= 1e-6) return false;

            int const lag_step = (preset >= 3) ? 2 : 4;
            int const sample_step = 4;
            std::array<std::pair<double, int>, 5> top_lags{{{-1.0, 0}, {-1.0, 0}, {-1.0, 0}, {-1.0, 0}, {-1.0, 0}}};

            const float *yp = yf.data();
            for (int lag = kMinPitchLag; lag <= max_lag; lag += lag_step) {
                float num_f = 0.0f;
                for (int i = lag + 1; i < len; i += sample_step) {
                    num_f += yp[i] * yp[i - lag];
                }
                double const ea = pref_e[static_cast<size_t>(len)] - pref_e[static_cast<size_t>(lag + 1)];
                double const eb = pref_e[static_cast<size_t>(len - lag)] - pref_e[1];
                double const denom = std::sqrt(std::max(0.0, ea * eb));
                if (denom <= 1e-9) continue;
                double const score = (static_cast<double>(std::abs(num_f)) * static_cast<double>(sample_step)) / denom;
                if (score > top_lags[4].first) {
                    top_lags[4] = {score, lag};
                    for (int k = 4; k > 0 && top_lags[static_cast<size_t>(k)].first > top_lags[static_cast<size_t>(k - 1)].first; --k) {
                        std::swap(top_lags[static_cast<size_t>(k)], top_lags[static_cast<size_t>(k - 1)]);
                    }
                }
            }

            if (top_lags[0].first < 0.08) return false;

            int best_lag = top_lags[0].second;
            double best_score = 0.0;
            for (const auto &cand : top_lags) {
                if (cand.second < kMinPitchLag) continue;
                int const lo = std::max(kMinPitchLag, cand.second - lag_step);
                int const hi = std::min(max_lag, cand.second + lag_step);
                for (int lag = lo; lag <= hi; ++lag) {
                    double num = 0.0;
                    const float *a = yp + lag + 1;
                    const float *b = yp + 1;
                    int const cnt = len - lag - 1;
                    for (int i = 0; i < cnt; ++i) num += static_cast<double>(a[i] * b[i]);
                    double const ea = pref_e[static_cast<size_t>(len)] - pref_e[static_cast<size_t>(lag + 1)];
                    double const eb = pref_e[static_cast<size_t>(len - lag)] - pref_e[1];
                    double const denom = std::sqrt(std::max(0.0, ea * eb));
                    if (denom <= 1e-9) continue;
                    double const sc = std::abs(num) / denom;
                    if (sc > best_score) {
                        best_score = sc;
                        best_lag = lag;
                    }
                }
            }

            if (best_score < 0.12) return false;

            std::vector<double> G(9, 0.0);
            std::vector<double> rhs(3, 0.0);
            for (int i = best_lag + 1; i < len; ++i) {
                double const y = static_cast<double>(e1[static_cast<size_t>(i)]);
                double const v[3] = {
                    static_cast<double>(e1[static_cast<size_t>(i - best_lag + 1)]),
                    static_cast<double>(e1[static_cast<size_t>(i - best_lag)]),
                    static_cast<double>(e1[static_cast<size_t>(i - best_lag - 1)]),
                };
                for (int r = 0; r < 3; ++r) {
                    rhs[static_cast<size_t>(r)] += y * v[r];
                    for (int c = 0; c < 3; ++c) G[static_cast<size_t>(r * 3 + c)] += v[r] * v[c];
                }
            }
            double const ridge = 1e-4 * (G[0] + G[4] + G[8] + 1.0);
            G[0] += ridge;
            G[4] += ridge;
            G[8] += ridge;

            std::vector<double> sol;
            if (!solve_linear_system(G, rhs, 3, sol)) return false;

            std::array<int16_t, 3> qt{};
            bool any_nonzero = false;
            for (int j = 0; j < 3; ++j) {
                long long const q = std::llround(sol[static_cast<size_t>(j)] * 1024.0);
                qt[static_cast<size_t>(j)] = static_cast<int16_t>(std::clamp(q, -2048LL, 2048LL));
                if (qt[static_cast<size_t>(j)] != 0) any_nonzero = true;
            }
            if (!any_nonzero) return false;

            e2.resize(static_cast<size_t>(len));
            for (int i = 0; i <= best_lag; ++i) e2[static_cast<size_t>(i)] = e1[static_cast<size_t>(i)];
            int64_t const p0 = qt[0], p1 = qt[1], p2 = qt[2];
            for (int i = best_lag + 1; i < len; ++i) {
                int64_t const pred = (p0 * e1[static_cast<size_t>(i - best_lag + 1)] +
                                      p1 * e1[static_cast<size_t>(i - best_lag)] +
                                      p2 * e1[static_cast<size_t>(i - best_lag - 1)] + 512LL) >> 10;
                int64_t const r = e1[static_cast<size_t>(i)] - pred;
                if (std::abs(r) > (1LL << 38)) return false;
                e2[static_cast<size_t>(i)] = r;
            }

            out_p.active = true;
            out_p.lag = static_cast<uint16_t>(best_lag);
            out_p.taps = qt;
            return true;
        }

        struct SparseParams {
            std::vector<uint16_t> lags;
            std::vector<int16_t> taps;
        };

        bool fit_sparse_lpc(const std::vector<int64_t> &e2, int min_lag, int max_k,
                            const PitchParams &ltp, SparseParams &out_s, std::vector<int64_t> &e3) {
            out_s = {};
            int const len = static_cast<int>(e2.size());
            int const start_lag = std::max(8, min_lag);
            int const max_lag = std::min(kMaxSparseLag, len / 2);
            if (max_k <= 0 || max_lag <= start_lag + 4 || len < 256) return false;

            std::vector<double> y(static_cast<size_t>(len));
            std::vector<float> yf(static_cast<size_t>(len));
            std::vector<double> pref_e(static_cast<size_t>(len + 1), 0.0);
            for (int i = 0; i < len; ++i) {
                double const v = static_cast<double>(e2[static_cast<size_t>(i)]);
                y[static_cast<size_t>(i)] = v;
                yf[static_cast<size_t>(i)] = static_cast<float>(v);
                pref_e[static_cast<size_t>(i + 1)] = pref_e[static_cast<size_t>(i)] + v * v;
            }
            double const E0 = pref_e[static_cast<size_t>(len)];
            if (E0 <= 1e-6) return false;

            int const pre_step = (len > 2048) ? 4 : 2;
            std::vector<std::pair<double, int>> lag_scores;
            lag_scores.reserve(static_cast<size_t>(max_lag - start_lag + 1));
            const float *yp = yf.data();
            for (int d = start_lag; d <= max_lag; ++d) {
                if (ltp.active && std::abs(d - static_cast<int>(ltp.lag)) <= 2) continue;
                float num = 0.0f;
                for (int i = d; i < len; i += pre_step) num += yp[i] * yp[i - d];
                double const ed = pref_e[static_cast<size_t>(len - d)];
                if (ed <= 1e-9) continue;
                lag_scores.push_back({(static_cast<double>(num) * static_cast<double>(num)) / ed, d});
            }
            if (lag_scores.empty()) return false;
            size_t const keep_n = std::min<size_t>(24u, lag_scores.size());
            std::partial_sort(lag_scores.begin(), lag_scores.begin() + static_cast<std::ptrdiff_t>(keep_n),
                              lag_scores.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
            lag_scores.resize(keep_n);

            std::vector<double> cur_res = y;
            std::vector<int> chosen_lags;
            std::vector<double> chosen_w;
            double cur_E = E0;
            int const scan_step = (len > 4096) ? 2 : 1;

            for (int k = 0; k < max_k; ++k) {
                int best_d = -1;
                double best_corr = 0.0;
                for (const auto &ls : lag_scores) {
                    int const d = ls.second;
                    bool dup = false;
                    for (int const ex : chosen_lags) {
                        if (ex == d) {
                            dup = true;
                            break;
                        }
                    }
                    if (dup) continue;
                    double num = 0.0;
                    for (int i = d; i < len; i += scan_step) num += cur_res[static_cast<size_t>(i)] * y[static_cast<size_t>(i - d)];
                    double const ed = pref_e[static_cast<size_t>(len - d)] / static_cast<double>(scan_step);
                    if (ed <= 1e-9) continue;
                    double const c = (num * num) / ed;
                    if (c > best_corr) {
                        best_corr = c;
                        best_d = d;
                    }
                }
                if (best_d < 0) break;
                if ((best_corr * static_cast<double>(scan_step)) / (cur_E + 1e-9) < 0.008) break;

                chosen_lags.push_back(best_d);
                int const K = static_cast<int>(chosen_lags.size());
                std::vector<double> G(static_cast<size_t>(K * K), 0.0);
                std::vector<double> rhs(static_cast<size_t>(K), 0.0);
                int const i0 = *std::max_element(chosen_lags.begin(), chosen_lags.end());
                for (int i = i0; i < len; ++i) {
                    double const yi = y[static_cast<size_t>(i)];
                    for (int r = 0; r < K; ++r) {
                        double const vr = y[static_cast<size_t>(i - chosen_lags[static_cast<size_t>(r)])];
                        rhs[static_cast<size_t>(r)] += yi * vr;
                        for (int c = r; c < K; ++c) {
                            G[static_cast<size_t>(r * K + c)] += vr * y[static_cast<size_t>(i - chosen_lags[static_cast<size_t>(c)])];
                        }
                    }
                }
                double trace = 0.0;
                for (int r = 0; r < K; ++r) {
                    for (int c = 0; c < r; ++c) G[static_cast<size_t>(r * K + c)] = G[static_cast<size_t>(c * K + r)];
                    trace += G[static_cast<size_t>(r * K + r)];
                }
                double const ridge = 1e-4 * (trace / static_cast<double>(K) + 1.0);
                for (int r = 0; r < K; ++r) G[static_cast<size_t>(r * K + r)] += ridge;

                std::vector<double> w;
                if (!solve_linear_system(G, rhs, K, w)) {
                    chosen_lags.pop_back();
                    break;
                }
                chosen_w = std::move(w);

                double next_E = 0.0;
                for (int i = 0; i < len; ++i) {
                    double pred = 0.0;
                    for (int r = 0; r < K; ++r) {
                        int const d = chosen_lags[static_cast<size_t>(r)];
                        if (i >= d) pred += chosen_w[static_cast<size_t>(r)] * y[static_cast<size_t>(i - d)];
                    }
                    double const err = y[static_cast<size_t>(i)] - pred;
                    cur_res[static_cast<size_t>(i)] = err;
                    next_E += err * err;
                }
                cur_E = next_E;
            }

            if (chosen_lags.empty()) return false;
            for (size_t k = 0; k < chosen_lags.size(); ++k) {
                long long const q = std::llround(chosen_w[k] * 1024.0);
                int16_t const qt = static_cast<int16_t>(std::clamp(q, -2048LL, 2048LL));
                if (qt != 0) {
                    out_s.lags.push_back(static_cast<uint16_t>(chosen_lags[k]));
                    out_s.taps.push_back(qt);
                }
            }
            if (out_s.lags.empty()) return false;

            int const K = static_cast<int>(out_s.lags.size());
            e3.resize(static_cast<size_t>(len));
            for (int i = 0; i < len; ++i) {
                int64_t sum = 512LL;
                for (int k = 0; k < K; ++k) {
                    int const d = static_cast<int>(out_s.lags[static_cast<size_t>(k)]);
                    if (i >= d) sum += static_cast<int64_t>(out_s.taps[static_cast<size_t>(k)]) * e2[static_cast<size_t>(i - d)];
                }
                int64_t const r = e2[static_cast<size_t>(i)] - (sum >> 10);
                if (std::abs(r) > (1LL << 38)) return false;
                e3[static_cast<size_t>(i)] = r;
            }
            return true;
        }

        // =====================================================================
        // Stage 4: Bit-Exact 64-Tap Integer Backward-Adaptive NLMS
        // =====================================================================
        // Uses Q12 int16_t weights w[64] clamped to [-1900, +1900] and int16_t regressors
        // x_reg[64] clamped to [-16383, +16383]. 64 * 1900 * 16383 < INT32_MAX, and
        // weight updates use exact VPMULHRSW rounding ((x * g + 16384) >> 15) so AVX2
        // and scalar C++ produce 100% bit-for-bit identical output on every CPU/OS!
        inline int16_t clamp_reg16(int64_t v, int shift) noexcept {
            int64_t const sv = v >> shift;
            return static_cast<int16_t>(std::clamp<int64_t>(sv, -16383LL, 16383LL));
        }

        inline int64_t nlms_mu_num(uint8_t mode) noexcept {
            // mode 1 = slow/stationary (64t), mode 2 = fast/transient (64t), mode 3 = 48t temporal + 16t cross-ch
            if (mode == 1u) return 640LL;
            if (mode == 2u) return 1664LL;
            return 1152LL;
        }

#if TAK_X86_SIMD
#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void run_nlms_avx2(bool is_encode, const int64_t *in_sig, int64_t *out_sig, int len,
                           uint8_t mode, int nlms_shift, const int64_t *parent_e) {
            alignas(32) int16_t x_reg[kNlmsTaps]{};
            __m256i w0 = _mm256_setzero_si256();
            __m256i w1 = _mm256_setzero_si256();
            __m256i w2 = _mm256_setzero_si256();
            __m256i w3 = _mm256_setzero_si256();
            __m256i const vmin_w = _mm256_set1_epi16(-1900);
            __m256i const vmax_w = _mm256_set1_epi16(1900);
            int64_t const mu = nlms_mu_num(mode);
            bool const use_cross = (mode == 3u && parent_e != nullptr);
            int const temp_taps = use_cross ? 48 : 64;

            std::vector<int16_t> par16;
            if (use_cross) {
                par16.resize(static_cast<size_t>(len));
                for (int i = 0; i < len; ++i) par16[static_cast<size_t>(i)] = clamp_reg16(parent_e[i], nlms_shift);
            }

            std::vector<int16_t> hist(static_cast<size_t>(temp_taps + len), 0);

            for (int i = 0; i < len; ++i) {
                std::memcpy(x_reg, hist.data() + i, static_cast<size_t>(temp_taps) * sizeof(int16_t));
                if (use_cross) {
                    for (int k = 0; k < 16; ++k) {
                        int const pidx = std::clamp(i - 8 + k, 0, len - 1);
                        x_reg[48 + k] = par16[static_cast<size_t>(pidx)];
                    }
                }

                __m256i const x0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(x_reg));
                __m256i const x1 = _mm256_load_si256(reinterpret_cast<const __m256i *>(x_reg + 16));
                __m256i const x2 = _mm256_load_si256(reinterpret_cast<const __m256i *>(x_reg + 32));
                __m256i const x3 = _mm256_load_si256(reinterpret_cast<const __m256i *>(x_reg + 48));

                __m256i const p01 = _mm256_add_epi32(_mm256_madd_epi16(w0, x0), _mm256_madd_epi16(w1, x1));
                __m256i const p23 = _mm256_add_epi32(_mm256_madd_epi16(w2, x2), _mm256_madd_epi16(w3, x3));
                __m256i const p32 = _mm256_add_epi32(p01, p23);
                __m128i const p128 = _mm_add_epi32(_mm256_castsi256_si128(p32), _mm256_extracti128_si256(p32, 1));
                int32_t const sum32 = 2048 + static_cast<int32_t>(takdecomp::simd::hsum_epi32_128(p128));
                int64_t const pred = static_cast<int64_t>(static_cast<uint64_t>(static_cast<int64_t>(sum32 >> 12)) << nlms_shift);

                int64_t e_val = 0;
                int64_t r_val = 0;
                if (is_encode) {
                    e_val = in_sig[i];
                    r_val = e_val - pred;
                    out_sig[i] = r_val;
                } else {
                    r_val = in_sig[i];
                    e_val = r_val + pred;
                    if (std::abs(e_val) > kSampleSafetyLimit) throw std::runtime_error("TAK-X NLMS IIR overflow");
                    out_sig[i] = e_val;
                }

                if (r_val != 0) {
                    __m256i const e01 = _mm256_add_epi32(_mm256_madd_epi16(x0, x0), _mm256_madd_epi16(x1, x1));
                    __m256i const e23 = _mm256_add_epi32(_mm256_madd_epi16(x2, x2), _mm256_madd_epi16(x3, x3));
                    __m128i const es01 = _mm_add_epi32(_mm256_castsi256_si128(e01), _mm256_extracti128_si256(e01, 1));
                    __m128i const es23 = _mm_add_epi32(_mm256_castsi256_si128(e23), _mm256_extracti128_si256(e23, 1));
                    uint64_t const E = static_cast<uint64_t>(takdecomp::simd::hsum_epi32_128(es01)) +
                                       static_cast<uint64_t>(takdecomp::simd::hsum_epi32_128(es23));
                    uint64_t const denom = (E >> 8) + 256ULL;
                    int64_t const r_sh = std::clamp<int64_t>(r_val >> nlms_shift, -(1LL << 30), (1LL << 30));
                    int64_t const raw_g = (r_sh * mu) / static_cast<int64_t>(denom);
                    int16_t const g = static_cast<int16_t>(std::clamp<int64_t>(raw_g, -16384LL, 16384LL));
                    if (g != 0) {
                        __m256i const vg = _mm256_set1_epi16(g);
                        w0 = _mm256_min_epi16(_mm256_max_epi16(_mm256_adds_epi16(w0, _mm256_mulhrs_epi16(x0, vg)), vmin_w), vmax_w);
                        w1 = _mm256_min_epi16(_mm256_max_epi16(_mm256_adds_epi16(w1, _mm256_mulhrs_epi16(x1, vg)), vmin_w), vmax_w);
                        w2 = _mm256_min_epi16(_mm256_max_epi16(_mm256_adds_epi16(w2, _mm256_mulhrs_epi16(x2, vg)), vmin_w), vmax_w);
                        w3 = _mm256_min_epi16(_mm256_max_epi16(_mm256_adds_epi16(w3, _mm256_mulhrs_epi16(x3, vg)), vmin_w), vmax_w);
                    }
                }

                hist[static_cast<size_t>(temp_taps + i)] = clamp_reg16(e_val, nlms_shift);
            }
        }
#endif

        void run_nlms_scalar(bool is_encode, const int64_t *in_sig, int64_t *out_sig, int len,
                             uint8_t mode, int nlms_shift, const int64_t *parent_e) {
            std::array<int16_t, kNlmsTaps> w{};
            std::array<int16_t, kNlmsTaps> x_reg{};
            int64_t const mu = nlms_mu_num(mode);
            bool const use_cross = (mode == 3u && parent_e != nullptr);
            int const temp_taps = use_cross ? 48 : 64;

            std::vector<int16_t> par16;
            if (use_cross) {
                par16.resize(static_cast<size_t>(len));
                for (int i = 0; i < len; ++i) par16[static_cast<size_t>(i)] = clamp_reg16(parent_e[i], nlms_shift);
            }
            std::vector<int16_t> hist(static_cast<size_t>(temp_taps + len), 0);

            for (int i = 0; i < len; ++i) {
                std::memcpy(x_reg.data(), hist.data() + i, static_cast<size_t>(temp_taps) * sizeof(int16_t));
                if (use_cross) {
                    for (int k = 0; k < 16; ++k) {
                        int const pidx = std::clamp(i - 8 + k, 0, len - 1);
                        x_reg[static_cast<size_t>(48 + k)] = par16[static_cast<size_t>(pidx)];
                    }
                }

                int32_t sum32 = 2048;
                for (int j = 0; j < kNlmsTaps; ++j) {
                    sum32 += static_cast<int32_t>(w[static_cast<size_t>(j)]) *
                             static_cast<int32_t>(x_reg[static_cast<size_t>(j)]);
                }
                int64_t const pred = static_cast<int64_t>(static_cast<uint64_t>(static_cast<int64_t>(sum32 >> 12)) << nlms_shift);

                int64_t e_val = 0;
                int64_t r_val = 0;
                if (is_encode) {
                    e_val = in_sig[i];
                    r_val = e_val - pred;
                    out_sig[i] = r_val;
                } else {
                    r_val = in_sig[i];
                    e_val = r_val + pred;
                    if (std::abs(e_val) > kSampleSafetyLimit) throw std::runtime_error("TAK-X NLMS IIR overflow");
                    out_sig[i] = e_val;
                }

                if (r_val != 0) {
                    uint64_t E = 0;
                    for (int j = 0; j < kNlmsTaps; ++j) {
                        int32_t const xv = x_reg[static_cast<size_t>(j)];
                        E += static_cast<uint64_t>(static_cast<uint32_t>(xv * xv));
                    }
                    uint64_t const denom = (E >> 8) + 256ULL;
                    int64_t const r_sh = std::clamp<int64_t>(r_val >> nlms_shift, -(1LL << 30), (1LL << 30));
                    int64_t const raw_g = (r_sh * mu) / static_cast<int64_t>(denom);
                    int16_t const g = static_cast<int16_t>(std::clamp<int64_t>(raw_g, -16384LL, 16384LL));
                    if (g != 0) {
                        for (int j = 0; j < kNlmsTaps; ++j) {
                            int16_t const dw = static_cast<int16_t>(
                                (static_cast<int32_t>(x_reg[static_cast<size_t>(j)]) * static_cast<int32_t>(g) + 16384) >> 15);
                            w[static_cast<size_t>(j)] = static_cast<int16_t>(
                                std::clamp<int32_t>(static_cast<int32_t>(w[static_cast<size_t>(j)]) + static_cast<int32_t>(dw),
                                                    -1900, 1900));
                        }
                    }
                }

                hist[static_cast<size_t>(temp_taps + i)] = clamp_reg16(e_val, nlms_shift);
            }
        }

        void run_nlms(bool is_encode, const int64_t *in_sig, int64_t *out_sig, int len,
                      uint8_t mode, int nlms_shift, const int64_t *parent_e) {
#if TAK_X86_SIMD
            if (takdecomp::simd::cpu_supports_avx2()) {
                run_nlms_avx2(is_encode, in_sig, out_sig, len, mode, nlms_shift, parent_e);
                return;
            }
#endif
            run_nlms_scalar(is_encode, in_sig, out_sig, len, mode, nlms_shift, parent_e);
        }

        // =====================================================================
        // Per-Subframe Predictor Fitting & Inversion
        // =====================================================================
        struct SubframeModel {
            std::vector<uint8_t> hdr_bytes;
            double est_rd_bits = 0.0;
            int total_taps = 0;
            bool used_pitch = false;
            bool used_sparse = false;
        };

        SubframeModel fit_subframe_model(const int64_t *full_x, int pos, int len,
                                         const TakxConfig &cfg, int64_t *res_out,
                                         bool fast_screen = false) {
            SubframeModel out;
            const int64_t *x = full_x + pos;
            int const preset = std::clamp(cfg.preset, 0, 4);
            double const lambda = std::max(0.0, cfg.decode_complexity_lambda);
            double const tap_weight = lambda * (static_cast<double>(len) / 1024.0);

            std::vector<int> cand_orders;
            if (fast_screen) {
                if (preset >= 3) {
                    cand_orders = {0, 4, 8, 16, 32, 64, 96, 128, 160};
                } else if (preset == 2) {
                    cand_orders = {0, 4, 8, 16, 32, 64, 96, 128};
                } else {
                    cand_orders = {0, 4, 8, 16, 32};
                }
            } else if (preset == 0) {
                cand_orders = {0, 4, 8, 12, 16};
            } else if (preset == 1) {
                cand_orders = {0, 4, 8, 12, 16, 24, 32};
            } else if (preset == 2) {
                cand_orders = {0, 4, 8, 12, 16, 24, 32, 48, 64, 96, 128};
            } else if (preset == 3) {
                cand_orders = {0, 4, 8, 12, 16, 24, 32, 48, 64, 96, 128, 160, 192};
            } else {
                cand_orders = {0, 4, 8, 12, 16, 20, 24, 32, 40, 48, 64, 80, 96, 128, 160, 192, 224};
                if (cfg.max_compression) cand_orders.push_back(252);
            }

            int max_order = std::min(kMaxLpcOrder, std::max(0, (len >= 256) ? (len / 4) : (len / 3)));
            if (pos > 0) {
                max_order = std::min(kMaxLpcOrder, std::min(pos + len / 4, std::max(len / 3, 24)));
                if (len < 128) max_order = std::min(max_order, len / 2);
            }
            if (cfg.max_decode_taps > 0) {
                max_order = std::min(max_order, cfg.max_decode_taps);
            }

            std::vector<int> orders;
            for (int o : cand_orders) {
                if (o > max_order) continue;
                if (o > 64 && len < 7 * o) continue;
                orders.push_back(o);
            }
            if (orders.empty()) orders.push_back(0);
            if (max_order >= 1 && std::find(orders.begin(), orders.end(), 1) == orders.end()) {
                orders.insert(orders.begin() + 1, 1);
            }
            if (max_order >= 2 && std::find(orders.begin(), orders.end(), 2) == orders.end()) {
                orders.insert(orders.begin() + 2, 2);
            }

            int const top_order = *std::max_element(orders.begin(), orders.end());

            // Use up to min(pos, top_order) causal lookback samples for zero-edge-bias Burg estimation!
            int const lookback = std::min(pos, top_order);
            const int64_t *est_x = full_x + (pos - lookback);
            int const est_len = len + lookback;

            struct ParcorFamily {
                uint8_t grid = 0u;
                std::vector<int32_t> q;
            };
            std::vector<ParcorFamily> families;

            if (top_order > 0 && est_len >= 8) {
                if (fast_screen) {
                    ParcorFamily tuk3{3u, {}};
                    compute_windowed_parcor(est_x, est_len, top_order, 1, 3u, tuk3.q);
                    families.push_back(std::move(tuk3));

                    ParcorFamily burg0{0u, {}};
                    std::vector<double> E_b0;
                    compute_closed_loop_burg(est_x, est_len, std::min(top_order, 32), 0u, nullptr, burg0.q, E_b0, nullptr);
                    families.push_back(std::move(burg0));
                } else if (preset == 0) {
                    ParcorFamily pf{0u, {}};
                    compute_windowed_parcor(est_x, est_len, top_order, 0, 0u, pf.q);
                    families.push_back(std::move(pf));
                } else {
                    std::vector<double> E_b0, E_b1, E_b2;
                    std::vector<double> guide_err;
                    ParcorFamily burg0{0u, {}};
                    compute_closed_loop_burg(est_x, est_len, top_order, 0u, nullptr, burg0.q, E_b0,
                                             preset >= 2 ? &guide_err : nullptr);
                    families.push_back(std::move(burg0));

                    ParcorFamily burg2{2u, {}};
                    compute_closed_loop_burg(est_x, est_len, top_order, 2u, nullptr, burg2.q, E_b2, nullptr);
                    families.push_back(std::move(burg2));

                    if (preset >= 2) {
                        ParcorFamily burg3{3u, {}};
                        std::vector<double> E_b3;
                        compute_closed_loop_burg(est_x, est_len, top_order, 3u, nullptr, burg3.q, E_b3, nullptr);
                        families.push_back(std::move(burg3));

                        ParcorFamily burg1{1u, {}};
                        compute_closed_loop_burg(est_x, est_len, top_order, 1u, nullptr, burg1.q, E_b1, nullptr);
                        families.push_back(std::move(burg1));

                        ParcorFamily yw0{0u, {}};
                        compute_windowed_parcor(est_x, est_len, top_order, 0, 0u, yw0.q);
                        families.push_back(std::move(yw0));

                        ParcorFamily yw3{3u, {}};
                        compute_windowed_parcor(est_x, est_len, top_order, 0, 3u, yw3.q);
                        families.push_back(std::move(yw3));

                        ParcorFamily tuk0{0u, {}};
                        compute_windowed_parcor(est_x, est_len, top_order, 1, 0u, tuk0.q);
                        families.push_back(std::move(tuk0));

                        // IRLS L1-weighted closed-loop Burg across ultra-compact, compact & medium grids!
                        if (static_cast<int>(guide_err.size()) == est_len && est_len >= 48) {
                            double sum_abs = 0.0;
                            for (int i = 16; i < est_len; ++i) sum_abs += std::abs(guide_err[static_cast<size_t>(i)]);
                            double const ma = sum_abs / static_cast<double>(std::max(1, est_len - 16));
                            if (ma > 1e-6) {
                                double const eps = 0.25 * ma;
                                std::vector<double> wts(static_cast<size_t>(est_len), 1.0);
                                for (int i = 0; i < est_len; ++i) {
                                    wts[static_cast<size_t>(i)] = 1.0 / (eps + std::abs(guide_err[static_cast<size_t>(i)]));
                                }
                                ParcorFamily irls0{0u, {}};
                                std::vector<double> E_i0;
                                compute_closed_loop_burg(est_x, est_len, top_order, 0u, wts.data(), irls0.q, E_i0, nullptr);
                                families.push_back(std::move(irls0));

                                ParcorFamily irls3{3u, {}};
                                std::vector<double> E_i3;
                                compute_closed_loop_burg(est_x, est_len, top_order, 3u, wts.data(), irls3.q, E_i3, nullptr);
                                families.push_back(std::move(irls3));

                                if (preset >= 3) {
                                    ParcorFamily irls1{1u, {}};
                                    std::vector<double> E_i1;
                                    compute_closed_loop_burg(est_x, est_len, top_order, 1u, wts.data(), irls1.q, E_i1, nullptr);
                                    families.push_back(std::move(irls1));
                                }
                            }
                        }
                    }
                    if (preset >= 3 && est_len >= 256) {
                        ParcorFamily hann1{1u, {}};
                        compute_windowed_parcor(est_x, est_len, top_order, 2, 1u, hann1.q);
                        families.push_back(std::move(hann1));

                        ParcorFamily tuk2{2u, {}};
                        compute_windowed_parcor(est_x, est_len, top_order, 1, 2u, tuk2.q);
                        families.push_back(std::move(tuk2));
                    }
                }
            }

            bool const use_ggd_cost = false;
            auto sf_res_bits = [&](const int64_t *r) -> double {
                return rans::estimate_residual_bits(r, len);
            };

            std::vector<int32_t> best_q;
            uint8_t best_grid = 0u;
            int best_dshift = 0;
            std::vector<int64_t> best_e1(static_cast<size_t>(len));
            std::memcpy(best_e1.data(), x, static_cast<size_t>(len) * sizeof(int64_t));
            double best_j = sf_res_bits(best_e1.data()) + 8.0;

            std::vector<int64_t> tmp_e1(static_cast<size_t>(len));
            ExpandedLpc exp_lpc;

            auto try_parcor = [&](const std::vector<int32_t> &cand_q, uint8_t grid, int dsh) {
                expand_parcor_levinson(cand_q, grid, pos == 0, exp_lpc);
                if (!apply_expanded_lpc_fwd_at(full_x, pos, len, exp_lpc, dsh, tmp_e1.data())) return;
                double const hdr_bits = static_cast<double>(estimate_parcor_pack_bits(cand_q, grid)) +
                                        (dsh > 0 ? 8.0 : 0.0);
                double const j = sf_res_bits(tmp_e1.data()) +
                                 hdr_bits + tap_weight * static_cast<double>(exp_lpc.order);
                if (j < best_j) {
                    best_j = j;
                    best_q = cand_q;
                    best_grid = grid;
                    best_dshift = dsh;
                    best_e1 = tmp_e1;
                }
            };

            if (max_order >= 1) {
                try_parcor({quant_parcor_code(0, -0.9998, 2u)}, 2u, 0);
            }

            for (int o : orders) {
                if (o <= 0) continue;
                for (const auto &fam : families) {
                    if (static_cast<int>(fam.q.size()) >= o) {
                        std::vector<int32_t> sub_q(fam.q.begin(), fam.q.begin() + o);
                        try_parcor(sub_q, fam.grid, 0);
                    }
                }
            }

            // Regressor de-dithering & 24-bit AVX2 scaling search (dshift in 1..12):
            // Strips uncorrelated TPDF dither / ADC thermal LSBs while preserving 1-LSB interpolation!
            if (preset >= 2 && static_cast<int>(best_q.size()) >= 12) {
                int64_t peak = 0;
                for (int i = 0; i < est_len; ++i) peak = std::max(peak, std::abs(est_x[i]));
                if (peak >= 1024LL) {
                    std::vector<int32_t> seed_q = best_q;
                    uint8_t const seed_grid = best_grid;
                    std::vector<int> cand_dsh = fast_screen ? std::vector<int>{1, 2} : std::vector<int>{1, 2, 3, 4};
                    if (peak > 32767LL) {
                        int const hi_dsh = std::clamp(
                            static_cast<int>(std::bit_width(static_cast<uint64_t>(peak))) - 14, 1, 12);
                        if (std::find(cand_dsh.begin(), cand_dsh.end(), hi_dsh) == cand_dsh.end()) {
                            cand_dsh.push_back(hi_dsh);
                        }
                        if (!fast_screen && hi_dsh + 1 <= 12 &&
                            std::find(cand_dsh.begin(), cand_dsh.end(), hi_dsh + 1) == cand_dsh.end()) {
                            cand_dsh.push_back(hi_dsh + 1);
                        }
                    }
                    for (int dsh : cand_dsh) {
                        if ((peak >> dsh) < 256LL) continue;
                        try_parcor(seed_q, seed_grid, dsh);
                    }
                    if (!fast_screen && best_dshift > 0) {
                        int const win_ord = static_cast<int>(best_q.size());
                        std::vector<int64_t> sh_x(static_cast<size_t>(est_len));
                        for (int i = 0; i < est_len; ++i) sh_x[static_cast<size_t>(i)] = est_x[i] >> best_dshift;
                        std::vector<int32_t> q_yw3;
                        compute_windowed_parcor(sh_x.data(), est_len, win_ord, 0, 3u, q_yw3);
                        try_parcor(q_yw3, 3u, best_dshift);
                        for (uint8_t gm : {uint8_t{0u}, uint8_t{3u}}) {
                            std::vector<int32_t> q_sh;
                            std::vector<double> E_sh;
                            compute_closed_loop_burg(sh_x.data(), est_len, win_ord, gm, nullptr, q_sh, E_sh, nullptr);
                            try_parcor(q_sh, gm, best_dshift);
                        }
                    }
                }
            }

            // Coordinate-descent PARCOR polish + RD 4-tap group-width squeezing on winning filter!
            if (!fast_screen && preset >= 1 && !best_q.empty()) {
                int const pol_taps = (preset == 1) ? 0 : ((preset == 2) ? 12 : ((preset == 3) ? 24 : (cfg.max_compression ? 48 : 32)));
                int const pol_passes = (preset >= 4) ? 2 : (preset >= 2 ? 1 : 0);
                polish_parcor_codes(full_x, pos, len, best_q, best_grid, best_dshift, pol_taps, pol_passes,
                                    use_ggd_cost, best_e1, best_j, tap_weight);
            }

            expand_parcor_levinson(best_q, best_grid, false, exp_lpc);
            int used_taps = exp_lpc.order;
            std::vector<int64_t> cur_res = std::move(best_e1);
            double cur_res_bits = rans::estimate_residual_bits(cur_res.data(), len);

            // Stage 2: Long-Range Fractional-Delay Pitch Predictor (LTP, 3 taps).
            PitchParams ltp;
            if (!fast_screen && cfg.enable_pitch && preset >= 1 && len >= 160 &&
                (cfg.max_decode_taps == 0 || used_taps + 3 <= cfg.max_decode_taps)) {
                PitchParams cand_ltp;
                std::vector<int64_t> e2;
                if (fit_ltp_pitch(cur_res, preset, cand_ltp, e2)) {
                    double const e2_bits = rans::estimate_residual_bits(e2.data(), len);
                    double const ltp_overhead = 64.0 + tap_weight * 3.0;
                    if (e2_bits + ltp_overhead < cur_res_bits - 8.0) {
                        ltp = cand_ltp;
                        cur_res = std::move(e2);
                        cur_res_bits = e2_bits;
                        used_taps += 3;
                    }
                }
            }

            // Stage 3: Greedy OMP Sparse Long-Lag LPC Augmentation (K <= 8 taps).
            SparseParams sparse;
            int max_sparse_k = (!fast_screen && preset >= 4) ? 8 : ((!fast_screen && preset == 3) ? 6 : ((!fast_screen && preset == 2) ? 4 : 0));
            if (cfg.max_decode_taps > 0) {
                max_sparse_k = std::min(max_sparse_k, std::max(0, cfg.max_decode_taps - used_taps));
            }
            if (cfg.enable_sparse && max_sparse_k > 0 && len >= 384) {
                SparseParams cand_sp;
                std::vector<int64_t> e3;
                int const min_sp_lag = std::max(8, used_taps + 1);
                if (fit_sparse_lpc(cur_res, min_sp_lag, max_sparse_k, ltp, cand_sp, e3)) {
                    double const e3_bits = rans::estimate_residual_bits(e3.data(), len);
                    int const k_sp = static_cast<int>(cand_sp.lags.size());
                    double const sp_overhead = static_cast<double>(8 + k_sp * 32) + tap_weight * static_cast<double>(k_sp);
                    if (e3_bits + sp_overhead < cur_res_bits - 8.0) {
                        sparse = std::move(cand_sp);
                        cur_res = std::move(e3);
                        cur_res_bits = e3_bits;
                        used_taps += k_sp;
                    }
                }
            }

            std::memcpy(res_out, cur_res.data(), static_cast<size_t>(len) * sizeof(int64_t));

            uint8_t sf_flags = best_grid & 0x03u;
            if (best_dshift > 0) sf_flags |= 0x04u;
            if (ltp.active) sf_flags |= 0x08u;
            if (!sparse.lags.empty()) sf_flags |= 0x10u;

            out.hdr_bytes.reserve(32u + best_q.size());
            out.hdr_bytes.push_back(sf_flags);
            if (best_dshift > 0) out.hdr_bytes.push_back(static_cast<uint8_t>(best_dshift));
            pack_parcor_codes(best_q, best_grid, out.hdr_bytes);
            if (ltp.active) {
                rans::push_u16_le(out.hdr_bytes, ltp.lag);
                for (int16_t const t : ltp.taps) push_i16_le(out.hdr_bytes, t);
            }
            if (!sparse.lags.empty()) {
                out.hdr_bytes.push_back(static_cast<uint8_t>(sparse.lags.size()));
                for (size_t k = 0; k < sparse.lags.size(); ++k) {
                    rans::push_u16_le(out.hdr_bytes, sparse.lags[k]);
                    push_i16_le(out.hdr_bytes, sparse.taps[k]);
                }
            }

            out.total_taps = used_taps;
            out.used_pitch = ltp.active;
            out.used_sparse = !sparse.lags.empty();
            out.est_rd_bits = cur_res_bits + static_cast<double>(out.hdr_bytes.size()) * 8.0 +
                              tap_weight * static_cast<double>(used_taps);
            return out;
        }

        struct DecodedSubframeParams {
            uint8_t grid_mode = 0u;
            int dshift = 0;
            bool has_ltp = false;
            bool has_sparse = false;
            ExpandedLpc lpc;
            uint16_t pitch_lag = 0;
            std::array<int64_t, 3> pitch_taps{};
            int k_sparse = 0;
            std::array<uint16_t, kMaxSparseTaps> sp_lags{};
            std::array<int64_t, kMaxSparseTaps> sp_taps{};
        };

        size_t parse_subframe_params(std::span<const uint8_t> data, size_t off, int pos, int len,
                                     DecodedSubframeParams &p) {
            if (off >= data.size()) throw std::runtime_error("TAK-X truncated subframe header");
            uint8_t const sf_flags = data[off++];
            p.grid_mode = sf_flags & 0x03u;
            bool const has_dsh = (sf_flags & 0x04u) != 0u;
            p.has_ltp = (sf_flags & 0x08u) != 0u;
            p.has_sparse = (sf_flags & 0x10u) != 0u;
            if ((sf_flags & 0xE0u) != 0u) throw std::runtime_error("TAK-X invalid subframe reserved flags");
            if (has_dsh) {
                if (off >= data.size()) throw std::runtime_error("TAK-X truncated subframe dshift");
                p.dshift = static_cast<int>(data[off++]);
                if (p.dshift <= 0 || p.dshift > 12) throw std::runtime_error("TAK-X invalid subframe dshift");
            } else {
                p.dshift = 0;
            }

            std::vector<int32_t> q_codes;
            off = unpack_parcor_codes(data, off, p.grid_mode, q_codes);
            if (static_cast<int>(q_codes.size()) > pos + len) {
                throw std::runtime_error("TAK-X LPC order exceeds available subframe samples");
            }
            expand_parcor_levinson(q_codes, p.grid_mode, pos == 0, p.lpc);

            if (p.has_ltp) {
                if (off + 8u > data.size()) throw std::runtime_error("TAK-X truncated LTP header");
                p.pitch_lag = read_u16_le(data.data() + off);
                off += 2u;
                if (p.pitch_lag < kMinPitchLag || p.pitch_lag > kMaxPitchLag || static_cast<int>(p.pitch_lag) + 1 >= len) {
                    throw std::runtime_error("TAK-X invalid LTP pitch lag");
                }
                for (int j = 0; j < 3; ++j) {
                    p.pitch_taps[static_cast<size_t>(j)] = static_cast<int64_t>(read_i16_le(data.data() + off));
                    off += 2u;
                }
            }

            if (p.has_sparse) {
                if (off >= data.size()) throw std::runtime_error("TAK-X truncated sparse count");
                p.k_sparse = static_cast<int>(data[off++]);
                if (p.k_sparse <= 0 || p.k_sparse > kMaxSparseTaps) {
                    throw std::runtime_error("TAK-X invalid sparse tap count");
                }
                if (off + static_cast<size_t>(p.k_sparse) * 4u > data.size()) {
                    throw std::runtime_error("TAK-X truncated sparse taps");
                }
                for (int k = 0; k < p.k_sparse; ++k) {
                    p.sp_lags[static_cast<size_t>(k)] = read_u16_le(data.data() + off);
                    p.sp_taps[static_cast<size_t>(k)] = static_cast<int64_t>(read_i16_le(data.data() + off + 2u));
                    off += 4u;
                    if (p.sp_lags[static_cast<size_t>(k)] == 0 || p.sp_lags[static_cast<size_t>(k)] > kMaxSparseLag) {
                        throw std::runtime_error("TAK-X invalid sparse lag");
                    }
                }
            }
            return off;
        }

        void invert_subframe_predictor(int64_t *full_dst, int pos, int len, const DecodedSubframeParams &p) {
            int64_t *sf = full_dst + pos;

            if (p.has_sparse) {
                for (int i = 0; i < len; ++i) {
                    int64_t sum = 512LL;
                    for (int k = 0; k < p.k_sparse; ++k) {
                        int const d = static_cast<int>(p.sp_lags[static_cast<size_t>(k)]);
                        if (i >= d) sum += p.sp_taps[static_cast<size_t>(k)] * sf[i - d];
                    }
                    int64_t const v = sf[i] + (sum >> 10);
                    if (std::abs(v) > kSampleSafetyLimit) throw std::runtime_error("TAK-X sparse IIR overflow");
                    sf[i] = v;
                }
            }

            if (p.has_ltp) {
                int const lag = static_cast<int>(p.pitch_lag);
                int64_t const p0 = p.pitch_taps[0], p1 = p.pitch_taps[1], p2 = p.pitch_taps[2];
                for (int i = lag + 1; i < len; ++i) {
                    int64_t const pred = (p0 * sf[i - lag + 1] +
                                          p1 * sf[i - lag] +
                                          p2 * sf[i - lag - 1] + 512LL) >> 10;
                    int64_t const v = sf[i] + pred;
                    if (std::abs(v) > kSampleSafetyLimit) throw std::runtime_error("TAK-X LTP IIR overflow");
                    sf[i] = v;
                }
            }

            int const P = p.lpc.order;
            int const dshift = p.dshift;
            int const rshift = 13 - dshift;
            if (P > 0) {
                int k = 0;
                if (pos < P) {
                    int const warm_end = std::min(len, P - pos);
                    for (; k < warm_end; ++k) {
                        int const gi = pos + k;
                        int64_t v = full_dst[gi];
                        if (gi == 0) {
                            // exact sample 0
                        } else if (static_cast<size_t>(gi) < p.lpc.prog_rev.size()) {
                            int64_t sum = 4096LL;
                            const auto &pr = p.lpc.prog_rev[static_cast<size_t>(gi)];
                            for (int j = 0; j < gi; ++j) {
                                sum += static_cast<int64_t>(pr[static_cast<size_t>(j)]) * (full_dst[j] >> dshift);
                            }
                            v += (sum >> rshift);
                        } else {
                            v += full_dst[gi - 1];
                        }
                        if (std::abs(v) > kSampleSafetyLimit) throw std::runtime_error("TAK-X progressive LPC IIR overflow");
                        full_dst[gi] = v;
                    }
                }

                int const start_gi = pos + k;
                int const end_gi = pos + len;
                if (start_gi < end_gi) {
#if TAK_X86_SIMD
                    if (takdecomp::simd::cpu_supports_avx2()) {
                        if (p.lpc.fits_i16 && P >= 16 && lpc_inv_i16_avx2(full_dst, start_gi, end_gi, p.lpc, dshift)) {
                            return;
                        }
                        if (P >= 8 && lpc_inv_i32_avx2(full_dst, start_gi, end_gi, p.lpc, dshift)) {
                            return;
                        }
                    }
#endif
                    const int32_t *cr = p.lpc.c_rev32.data();
                    for (int gi = start_gi; gi < end_gi; ++gi) {
                        int64_t sum = 4096LL;
                        const int64_t *xp = full_dst + (gi - P);
                        for (int j = 0; j < P; ++j) {
                            sum += static_cast<int64_t>(cr[j]) * (xp[j] >> dshift);
                        }
                        int64_t const pred = sum >> rshift;
                        int64_t const v = full_dst[gi] + pred;
                        if (std::abs(v) > kSampleSafetyLimit) throw std::runtime_error("TAK-X dense LPC IIR overflow");
                        full_dst[gi] = v;
                    }
                }
            }
        }

        // Prefix-autocorrelation O(M^2) Dynamic Programming Variable-Boundary Subframe Splitter.
        // Returns up to 3 distinct candidate segmentations ({n_samples}, coarse 2..3-split, fine split)
        // from a single unpenalized DP table!
        std::vector<std::vector<int>> dp_choose_subframe_candidates(const int64_t *x, int n_samples, int max_sf) {
            if (max_sf <= 1 || n_samples < 512) return {{n_samples}};

            int const atom = (n_samples >= 4096) ? 256 : 128;
            int const M = std::min(64, n_samples / atom);
            if (M < 2) return {{n_samples}};

            std::vector<int> bounds(static_cast<size_t>(M + 1));
            for (int a = 0; a < M; ++a) bounds[static_cast<size_t>(a)] = a * atom;
            bounds[static_cast<size_t>(M)] = n_samples;

            constexpr int kDpOrd = 24;
            std::vector<std::array<double, kDpOrd + 1>> pref_r(static_cast<size_t>(M + 1));
            pref_r[0].fill(0.0);

            for (int a = 0; a < M; ++a) {
                pref_r[static_cast<size_t>(a + 1)] = pref_r[static_cast<size_t>(a)];
                int const s0 = bounds[static_cast<size_t>(a)];
                int const s1 = bounds[static_cast<size_t>(a + 1)];
                for (int lag = 0; lag <= kDpOrd; ++lag) {
                    double acc = 0.0;
                    int const i0 = std::max(s0, lag);
                    for (int i = i0; i < s1; ++i) {
                        acc += static_cast<double>(x[i]) * static_cast<double>(x[i - lag]);
                    }
                    pref_r[static_cast<size_t>(a + 1)][static_cast<size_t>(lag)] += acc;
                }
            }

            auto interval_cost = [&](int a, int b) -> double {
                int const len = bounds[static_cast<size_t>(b)] - bounds[static_cast<size_t>(a)];
                std::array<double, kDpOrd + 1> r{};
                for (int lag = 0; lag <= kDpOrd; ++lag) {
                    r[static_cast<size_t>(lag)] =
                        pref_r[static_cast<size_t>(b)][static_cast<size_t>(lag)] -
                        pref_r[static_cast<size_t>(a)][static_cast<size_t>(lag)];
                }
                if (r[0] <= 1e-6) return 8.0;
                r[0] *= 1.00001;
                double E = r[0];
                std::array<double, kDpOrd + 1> ar{}, ar_prev{};
                for (int m = 1; m <= kDpOrd; ++m) {
                    double acc = r[static_cast<size_t>(m)];
                    for (int j = 1; j < m; ++j) acc += ar_prev[static_cast<size_t>(j)] * r[static_cast<size_t>(m - j)];
                    if (E <= 1e-12) break;
                    double const k = -acc / E;
                    if (!std::isfinite(k) || std::abs(k) >= 0.9995) break;
                    ar[static_cast<size_t>(m)] = k;
                    for (int j = 1; j < m; ++j) ar[static_cast<size_t>(j)] = ar_prev[static_cast<size_t>(j)] + k * ar_prev[static_cast<size_t>(m - j)];
                    ar_prev = ar;
                    E *= (1.0 - k * k);
                }
                double const var = std::max(0.25, E / static_cast<double>(len));
                double const bps = std::max(0.5, 0.5 * std::log2(var) + 2.05);
                return static_cast<double>(len) * bps;
            };

            std::vector<double> cost_mat(static_cast<size_t>(M * (M + 1)), 1e30);
            for (int a = 0; a < M; ++a) {
                for (int b = a + 1; b <= M; ++b) {
                    cost_mat[static_cast<size_t>(a * (M + 1) + b)] = interval_cost(a, b);
                }
            }

            int const Kmax = std::min(max_sf, M);
            std::vector<std::vector<double>> dp(static_cast<size_t>(Kmax + 1),
                                                std::vector<double>(static_cast<size_t>(M + 1), 1e30));
            std::vector<std::vector<int>> par(static_cast<size_t>(Kmax + 1),
                                              std::vector<int>(static_cast<size_t>(M + 1), 0));

            for (int b = 1; b <= M; ++b) {
                dp[1][static_cast<size_t>(b)] = cost_mat[static_cast<size_t>(b)];
            }
            for (int k = 2; k <= Kmax; ++k) {
                for (int b = k; b <= M; ++b) {
                    double best_v = 1e30;
                    int best_a = k - 1;
                    for (int a = k - 1; a < b; ++a) {
                        double const cand = dp[static_cast<size_t>(k - 1)][static_cast<size_t>(a)] +
                                            cost_mat[static_cast<size_t>(a * (M + 1) + b)];
                        if (cand < best_v) {
                            best_v = cand;
                            best_a = a;
                        }
                    }
                    dp[static_cast<size_t>(k)][static_cast<size_t>(b)] = best_v;
                    par[static_cast<size_t>(k)][static_cast<size_t>(b)] = best_a;
                }
            }

            auto extract_k = [&](int target_k) {
                std::vector<int> lens;
                int cur_b = M;
                for (int k = target_k; k >= 1; --k) {
                    int const a = (k == 1) ? 0 : par[static_cast<size_t>(k)][static_cast<size_t>(cur_b)];
                    lens.push_back(bounds[static_cast<size_t>(cur_b)] - bounds[static_cast<size_t>(a)]);
                    cur_b = a;
                }
                std::reverse(lens.begin(), lens.end());
                return lens;
            };

            // Realistic high-order PARCOR header + length overhead is ~320 bits (~40 bytes) per split!
            constexpr double kRealisticPenalty = 320.0;
            int best_k = 1;
            double best_total = dp[1][static_cast<size_t>(M)];
            for (int k = 2; k <= Kmax; ++k) {
                double const v = dp[static_cast<size_t>(k)][static_cast<size_t>(M)] +
                                 static_cast<double>(k - 1) * kRealisticPenalty;
                if (v < best_total) {
                    best_total = v;
                    best_k = k;
                }
            }

            std::vector<std::vector<int>> out;
            auto add_unique = [&](std::vector<int> v) {
                if (std::find(out.begin(), out.end(), v) == out.end()) out.push_back(std::move(v));
            };

            add_unique(extract_k(best_k));
            add_unique({n_samples});

            // Also offer best coarse 2..3 split when either 1-subframe or >=4-subframe won!
            int best_coarse_k = 1;
            double best_coarse_v = dp[1][static_cast<size_t>(M)];
            for (int k = 2; k <= std::min(3, Kmax); ++k) {
                double const v = dp[static_cast<size_t>(k)][static_cast<size_t>(M)] +
                                 static_cast<double>(k - 1) * 200.0;
                if (v < best_coarse_v) {
                    best_coarse_v = v;
                    best_coarse_k = k;
                }
            }
            if (best_coarse_k >= 2) {
                add_unique(extract_k(best_coarse_k));
            }
            return out;
        }

        // SIMD-accelerated order-16 Burg segmented L1 channel bit estimator.
        double quick_channel_cost(const int64_t *x, int len) {
            if (len < 32) return rans::estimate_residual_bits(x, len);
            std::vector<double> f(static_cast<size_t>(len));
            std::vector<double> b_cur(static_cast<size_t>(len));
            std::vector<double> b_next(static_cast<size_t>(len));
            double E = 0.0;
            for (int i = 0; i < len; ++i) {
                double const v = static_cast<double>(x[i]);
                f[static_cast<size_t>(i)] = v;
                b_cur[static_cast<size_t>(i)] = v;
                E += v * v;
            }
            if (E <= 1e-12) return 8.0;
            int const order = std::min(16, len / 4);
            for (int m = 0; m < order; ++m) {
                int const start = m + 1;
                int const n = len - start;
                double num = 0.0, den = 0.0;
                takdecomp::simd::burg_dot_d_simd(f.data() + start, b_cur.data() + m, nullptr, n, num, den);
                if (den <= 1e-18) break;
                double const k = std::clamp(-2.0 * num / den, -0.9999, 0.9999);
                (void)takdecomp::simd::burg_update_d_simd(f.data() + start, b_cur.data() + m, b_next.data() + start, n, k);
                b_cur.swap(b_next);
            }
            constexpr int kSeg = 64;
            double bits = 48.0;
            for (int s0 = order; s0 < len; s0 += kSeg) {
                int const s1 = std::min(len, s0 + kSeg);
                double sum_abs = 0.0;
                for (int i = s0; i < s1; ++i) sum_abs += std::abs(f[static_cast<size_t>(i)]);
                double const ma = sum_abs / static_cast<double>(s1 - s0);
                double const bps = (ma < 0.25) ? (ma * 4.4 + 0.12) : (std::log2(ma + 0.32) + 2.40);
                bits += static_cast<double>(s1 - s0) * bps;
            }
            return bits;
        }

        // =====================================================================
        // Multichannel & 3-Step Reversible Stereo FIR Lifting Decorrelation
        // =====================================================================
        struct DecorrEdge {
            uint8_t parent = 0;
            uint8_t child = 0;
            int8_t delay = 0;
            uint8_t n_taps = 0; // 0 = direct diff, or 1, 3, 5, 9, 15
            std::array<int16_t, kMaxDecorrTaps> taps{};
        };

        void apply_edge_sub(const std::vector<int64_t> &parent, std::vector<int64_t> &child, const DecorrEdge &e) {
            int const n = static_cast<int>(child.size());
            if (e.n_taps == 0) {
                for (int i = 0; i < n; ++i) {
                    int64_t const v = child[static_cast<size_t>(i)] - parent[static_cast<size_t>(i)];
                    if (std::abs(v) > kSampleSafetyLimit) throw std::runtime_error("TAK-X decorr sub overflow");
                    child[static_cast<size_t>(i)] = v;
                }
                return;
            }
            int const half_w = static_cast<int>(e.n_taps) / 2;
            int const d = static_cast<int>(e.delay);
            for (int i = 0; i < n; ++i) {
                int64_t sum = 4096LL;
                for (int t = 0; t < static_cast<int>(e.n_taps); ++t) {
                    int const idx = i - d + (t - half_w);
                    if (idx >= 0 && idx < n) {
                        sum += static_cast<int64_t>(e.taps[static_cast<size_t>(t)]) * parent[static_cast<size_t>(idx)];
                    }
                }
                int64_t const v = child[static_cast<size_t>(i)] - (sum >> 13);
                if (std::abs(v) > kSampleSafetyLimit) throw std::runtime_error("TAK-X decorr FIR sub overflow");
                child[static_cast<size_t>(i)] = v;
            }
        }

        void apply_edge_add(const std::vector<int64_t> &parent, std::vector<int64_t> &child, const DecorrEdge &e) {
            int const n = static_cast<int>(child.size());
            if (e.n_taps == 0) {
                for (int i = 0; i < n; ++i) {
                    int64_t const v = child[static_cast<size_t>(i)] + parent[static_cast<size_t>(i)];
                    if (std::abs(v) > kSampleSafetyLimit) throw std::runtime_error("TAK-X decorr add overflow");
                    child[static_cast<size_t>(i)] = v;
                }
                return;
            }
            int const half_w = static_cast<int>(e.n_taps) / 2;
            int const d = static_cast<int>(e.delay);
            for (int i = 0; i < n; ++i) {
                int64_t sum = 4096LL;
                for (int t = 0; t < static_cast<int>(e.n_taps); ++t) {
                    int const idx = i - d + (t - half_w);
                    if (idx >= 0 && idx < n) {
                        sum += static_cast<int64_t>(e.taps[static_cast<size_t>(t)]) * parent[static_cast<size_t>(idx)];
                    }
                }
                int64_t const v = child[static_cast<size_t>(i)] + (sum >> 13);
                if (std::abs(v) > kSampleSafetyLimit) throw std::runtime_error("TAK-X decorr FIR add overflow");
                child[static_cast<size_t>(i)] = v;
            }
        }

        // Fits an optimal IRLS pre-whitened Q13 cross-channel FIR predicting `child` from `parent`.
        bool fit_cross_channel_fir(const std::vector<int64_t> &parent, const std::vector<int64_t> &child,
                                   int max_delay, int n_taps, DecorrEdge &edge_out,
                                   std::vector<int64_t> &residual_out, bool add_sign = false) {
            int const n = static_cast<int>(child.size());
            if (n < 64 || n_taps < 1 || n_taps > kMaxDecorrTaps) return false;

            // Compute shared order-10 Burg whitening filter on parent.
            std::vector<int32_t> wq;
            std::vector<double> wE;
            compute_closed_loop_burg(parent.data(), n, 10, 1u, nullptr, wq, wE, nullptr);
            ExpandedLpc wlpc;
            expand_parcor_levinson(wq, 1u, false, wlpc);
            int const hp = wlpc.order;

            std::vector<double> pw(static_cast<size_t>(n), 0.0);
            std::vector<double> cw(static_cast<size_t>(n), 0.0);
            if (hp > 0) {
                for (int i = hp; i < n; ++i) {
                    double sp = 0.0, sc = 0.0;
                    for (int j = 0; j < hp; ++j) {
                        double const c = static_cast<double>(wlpc.c_rev32[static_cast<size_t>(hp - 1 - j)]) / 8192.0;
                        sp += c * static_cast<double>(parent[static_cast<size_t>(i - 1 - j)]);
                        sc += c * static_cast<double>(child[static_cast<size_t>(i - 1 - j)]);
                    }
                    pw[static_cast<size_t>(i)] = static_cast<double>(parent[static_cast<size_t>(i)]) - sp;
                    cw[static_cast<size_t>(i)] = static_cast<double>(child[static_cast<size_t>(i)]) - sc;
                }
            } else {
                for (int i = 0; i < n; ++i) {
                    pw[static_cast<size_t>(i)] = static_cast<double>(parent[static_cast<size_t>(i)]);
                    cw[static_cast<size_t>(i)] = static_cast<double>(child[static_cast<size_t>(i)]);
                }
            }

            int const step = (n > 4096) ? 2 : 1;
            int best_d = 0;
            double best_score = 0.0;

            for (int d = -max_delay; d <= max_delay; ++d) {
                double num = 0.0, ep = 0.0, ec = 0.0;
                int const lo = std::max(hp, d + hp);
                int const hi = std::min(n, n + d);
                for (int i = lo; i < hi; i += step) {
                    double const p = pw[static_cast<size_t>(i - d)];
                    double const c = cw[static_cast<size_t>(i)];
                    num += p * c;
                    ep += p * p;
                    ec += c * c;
                }
                double const denom = std::sqrt(ep * ec);
                if (denom <= 1e-9) continue;
                double const sc = std::abs(num) / denom;
                if (sc > best_score) {
                    best_score = sc;
                    best_d = d;
                }
            }
            if (best_score < 0.05) return false;

            int const half_w = n_taps / 2;
            int const lo = std::max(hp, best_d + half_w + hp);
            int const hi = std::min(n, n + best_d - half_w);
            if (hi - lo < 32) return false;

            std::vector<double> G(static_cast<size_t>(n_taps * n_taps), 0.0);
            std::vector<double> rhs(static_cast<size_t>(n_taps), 0.0);
            int const mat_step = (n > 6144 && n_taps >= 9) ? 2 : 1;
            double const sign_mul = add_sign ? -1.0 : 1.0;

            for (int i = lo; i < hi; i += mat_step) {
                double const y = sign_mul * cw[static_cast<size_t>(i)];
                double v[kMaxDecorrTaps]{};
                for (int t = 0; t < n_taps; ++t) v[t] = pw[static_cast<size_t>(i - best_d + (t - half_w))];
                for (int r = 0; r < n_taps; ++r) {
                    rhs[static_cast<size_t>(r)] += y * v[r];
                    for (int c = r; c < n_taps; ++c) G[static_cast<size_t>(r * n_taps + c)] += v[r] * v[c];
                }
            }
            double trace = 0.0;
            for (int r = 0; r < n_taps; ++r) {
                for (int c = 0; c < r; ++c) G[static_cast<size_t>(r * n_taps + c)] = G[static_cast<size_t>(c * n_taps + r)];
                trace += G[static_cast<size_t>(r * n_taps + r)];
            }
            double const ridge = 2e-4 * (trace / static_cast<double>(n_taps) + 1.0);
            for (int r = 0; r < n_taps; ++r) G[static_cast<size_t>(r * n_taps + r)] += ridge;

            std::vector<double> sol;
            if (!solve_linear_system(G, rhs, n_taps, sol)) return false;

            // 1-step IRLS L1 refinement.
            {
                std::vector<double> err(static_cast<size_t>(hi - lo), 0.0);
                double sum_abs = 0.0;
                int cnt_e = 0;
                for (int i = lo; i < hi; i += mat_step) {
                    double pred = 0.0;
                    for (int t = 0; t < n_taps; ++t) pred += sol[static_cast<size_t>(t)] * pw[static_cast<size_t>(i - best_d + (t - half_w))];
                    double const e = std::abs(sign_mul * cw[static_cast<size_t>(i)] - pred);
                    err[static_cast<size_t>(i - lo)] = e;
                    sum_abs += e;
                    cnt_e++;
                }
                double const eps = std::max(1.0, 0.25 * (sum_abs / static_cast<double>(std::max(1, cnt_e))));
                std::vector<double> Gw(static_cast<size_t>(n_taps * n_taps), 0.0);
                std::vector<double> rw(static_cast<size_t>(n_taps), 0.0);
                for (int i = lo; i < hi; i += mat_step) {
                    double const wi = 1.0 / (eps + err[static_cast<size_t>(i - lo)]);
                    double const wy = wi * sign_mul * cw[static_cast<size_t>(i)];
                    double v[kMaxDecorrTaps]{};
                    for (int t = 0; t < n_taps; ++t) v[t] = pw[static_cast<size_t>(i - best_d + (t - half_w))];
                    for (int r = 0; r < n_taps; ++r) {
                        double const wvr = wi * v[r];
                        rw[static_cast<size_t>(r)] += wy * v[r];
                        for (int c = r; c < n_taps; ++c) Gw[static_cast<size_t>(r * n_taps + c)] += wvr * v[c];
                    }
                }
                double tr_w = 0.0;
                for (int r = 0; r < n_taps; ++r) {
                    for (int c = 0; c < r; ++c) Gw[static_cast<size_t>(r * n_taps + c)] = Gw[static_cast<size_t>(c * n_taps + r)];
                    tr_w += Gw[static_cast<size_t>(r * n_taps + r)];
                }
                double const rw_ridge = 2e-4 * (tr_w / static_cast<double>(n_taps) + 1.0);
                for (int r = 0; r < n_taps; ++r) Gw[static_cast<size_t>(r * n_taps + r)] += rw_ridge;
                std::vector<double> sol_w;
                if (solve_linear_system(Gw, rw, n_taps, sol_w)) sol = std::move(sol_w);
            }

            edge_out.delay = static_cast<int8_t>(best_d);
            edge_out.n_taps = static_cast<uint8_t>(n_taps);
            edge_out.taps.fill(0);
            bool any_nz = false;
            for (int t = 0; t < n_taps; ++t) {
                long long const q = std::llround(sol[static_cast<size_t>(t)] * 8192.0);
                edge_out.taps[static_cast<size_t>(t)] = static_cast<int16_t>(std::clamp(q, -32767LL, 32767LL));
                if (edge_out.taps[static_cast<size_t>(t)] != 0) any_nz = true;
            }
            if (!any_nz) return false;

            residual_out = child;
            if (add_sign) {
                apply_edge_add(parent, residual_out, edge_out);
            } else {
                apply_edge_sub(parent, residual_out, edge_out);
            }
            for (int64_t const v : residual_out) {
                if (std::abs(v) > (1LL << 38)) return false;
            }
            return true;
        }

        // Deterministic topological channel order & parent mapping shared by Encoder and Decoder.
        void compute_channel_topology(int channels, uint8_t decorr_type,
                                      const std::vector<DecorrEdge> &edges,
                                      std::vector<int> &ch_order,
                                      std::vector<int> &parent_of) {
            ch_order.clear();
            ch_order.reserve(static_cast<size_t>(channels));
            parent_of.assign(static_cast<size_t>(channels), -1);

            if (decorr_type == 1u) {
                // [0]=L, [1]=R-L -> 0 is root, 1 depends on 0
                parent_of[1] = 0;
                ch_order = {0, 1};
            } else if (decorr_type == 2u) {
                // [0]=L-R, [1]=R -> 1 is root, 0 depends on 1!
                parent_of[0] = 1;
                ch_order = {1, 0};
            } else if (decorr_type == 3u || decorr_type == 6u || decorr_type == 7u) {
                // [0]=M, [1]=S -> 0 is root, 1 depends on 0
                parent_of[1] = 0;
                ch_order = {0, 1};
            } else if (decorr_type == 4u || decorr_type == 5u) {
                std::vector<bool> is_child(static_cast<size_t>(channels), false);
                for (const auto &e : edges) {
                    is_child[e.child] = true;
                    parent_of[e.child] = static_cast<int>(e.parent);
                }
                for (int ch = 0; ch < channels; ++ch) {
                    if (!is_child[static_cast<size_t>(ch)]) ch_order.push_back(ch);
                }
                for (const auto &e : edges) {
                    ch_order.push_back(static_cast<int>(e.child));
                }
            } else {
                for (int ch = 0; ch < channels; ++ch) ch_order.push_back(ch);
            }
        }

        uint8_t count_trailing_zeros_channel(const std::vector<int64_t> &ch, bool &all_zero) {
            uint64_t mask = 0;
            for (int64_t const v : ch) mask |= static_cast<uint64_t>(v);
            if (mask == 0ULL) {
                all_zero = true;
                return 0;
            }
            all_zero = false;
            return static_cast<uint8_t>(std::min<int>(31, std::countr_zero(mask)));
        }

        // Encodes (or fast-screens when screen_bytes_out != nullptr) a candidate decorrelated frame topology.
        std::vector<uint8_t> encode_candidate_topology(
            uint8_t common_wb,
            uint8_t frame_diff,
            uint8_t decorr_type,
            const std::vector<DecorrEdge> &edges,
            std::vector<std::vector<int64_t>> work,
            int n_samples,
            const TakxConfig &cfg,
            double decorr_macs,
            bool used_delay_fir,
            FrameStats &stats_out,
            size_t *screen_bytes_out = nullptr) {
            bool const fast_screen = (screen_bytes_out != nullptr);
            int const channels = static_cast<int>(work.size());
            int const preset = std::clamp(cfg.preset, 0, 4);
            int const max_dp_sf = (preset == 0) ? 1 : ((preset == 1) ? 4 : ((preset == 2) ? 6 : 8));

            std::vector<int> ch_order, parent_of;
            compute_channel_topology(channels, decorr_type, edges, ch_order, parent_of);

            struct ChannelPlan {
                bool all_zero = false;
                uint8_t extra_wb = 0;
                bool pre_diff = false;
                uint8_t nlms_mode = 0;
                uint8_t nlms_shift = 0;
                std::vector<int> sf_lens;
                std::vector<uint8_t> sf_headers;
                std::vector<int64_t> lpc_residuals;
                std::vector<int64_t> final_residuals;
                double macs = 0.0;
                uint32_t pitch_cnt = 0;
                uint32_t sparse_cnt = 0;
            };

            std::vector<ChannelPlan> plans(static_cast<size_t>(channels));

            // 1. Fit temporal predictors per channel in topological order.
            for (int ch : ch_order) {
                auto &pl = plans[static_cast<size_t>(ch)];
                auto &vec = work[static_cast<size_t>(ch)];
                pl.extra_wb = count_trailing_zeros_channel(vec, pl.all_zero);
                if (pl.all_zero) continue;
                if (pl.extra_wb > 0) {
                    for (int i = 0; i < n_samples; ++i) vec[static_cast<size_t>(i)] >>= pl.extra_wb;
                }

                std::vector<int64_t> diff_vec;
                bool try_diff = (!fast_screen && preset >= 1 && n_samples >= 64 && frame_diff <= 1u);
                if (try_diff) {
                    diff_vec.resize(static_cast<size_t>(n_samples));
                    diff_vec[0] = vec[0];
                    bool safe = true;
                    for (int i = 1; i < n_samples; ++i) {
                        int64_t const d = vec[static_cast<size_t>(i)] - vec[static_cast<size_t>(i - 1)];
                        if (std::abs(d) > (1LL << 38)) {
                            safe = false;
                            break;
                        }
                        diff_vec[static_cast<size_t>(i)] = d;
                    }
                    if (!safe) try_diff = false;
                }

                double best_ch_cost = std::numeric_limits<double>::infinity();
                auto eval_channel_variant = [&](const std::vector<int64_t> &sig, bool is_diff,
                                                const std::vector<int> &sf_lens, bool screen_mode,
                                                double *cost_out = nullptr) {
                    std::vector<int64_t> res_buf(static_cast<size_t>(n_samples));
                    std::vector<uint8_t> hdr_buf;
                    double sum_hdr_pen = static_cast<double>(sf_lens.size() > 1 ? (1 + 2 * (sf_lens.size() - 1)) : 0) * 8.0;
                    double sum_macs = 0.0;
                    uint32_t sum_p = 0, sum_s = 0;
                    int pos = 0;
                    for (int sf_len : sf_lens) {
                        SubframeModel m = fit_subframe_model(sig.data(), pos, sf_len, cfg, res_buf.data() + pos, screen_mode);
                        hdr_buf.insert(hdr_buf.end(), m.hdr_bytes.begin(), m.hdr_bytes.end());
                        sum_hdr_pen += static_cast<double>(m.hdr_bytes.size()) * 8.0 +
                                       std::max(0.0, cfg.decode_complexity_lambda) *
                                           static_cast<double>(m.total_taps) * (static_cast<double>(sf_len) / 1024.0);
                        sum_macs += static_cast<double>(m.total_taps) * (static_cast<double>(sf_len) / static_cast<double>(n_samples));
                        if (m.used_pitch) sum_p++;
                        if (m.used_sparse) sum_s++;
                        pos += sf_len;
                    }
                    double const res_bits =
                        (!screen_mode && preset >= 2)
                            ? (static_cast<double>(rans::quick_ggd_bytes(res_buf.data(), n_samples)) * 8.0)
                            : rans::estimate_residual_bits(res_buf.data(), n_samples);
                    double const total_c = res_bits + sum_hdr_pen;
                    if (cost_out != nullptr) *cost_out = total_c;
                    if (!screen_mode || fast_screen) {
                        if (total_c < best_ch_cost) {
                            best_ch_cost = total_c;
                            pl.pre_diff = is_diff;
                            pl.sf_lens = sf_lens;
                            pl.sf_headers = std::move(hdr_buf);
                            pl.lpc_residuals = std::move(res_buf);
                            pl.macs = sum_macs;
                            pl.pitch_cnt = sum_p;
                            pl.sparse_cnt = sum_s;
                        }
                    }
                };

                struct ChCandSpec {
                    const std::vector<int64_t> *sig = nullptr;
                    bool is_diff = false;
                    std::vector<int> sf_lens;
                    double sc_cost = 0.0;
                };
                std::vector<ChCandSpec> ch_specs;
                auto raw_splits = dp_choose_subframe_candidates(vec.data(), n_samples, max_dp_sf);
                if (preset <= 1) {
                    ch_specs.push_back({&vec, false, std::move(raw_splits[0]), 0.0});
                } else {
                    for (auto &sp : raw_splits) {
                        ch_specs.push_back({&vec, false, std::move(sp), 0.0});
                        if (fast_screen && ch_specs.size() >= 2u) break;
                    }
                }
                if (try_diff) {
                    auto diff_splits = dp_choose_subframe_candidates(diff_vec.data(), n_samples, max_dp_sf);
                    if (preset <= 1) {
                        ch_specs.push_back({&diff_vec, true, std::move(diff_splits[0]), 0.0});
                    } else {
                        for (auto &sp : diff_splits) {
                            ch_specs.push_back({&diff_vec, true, std::move(sp), 0.0});
                        }
                    }
                }

                if (fast_screen) {
                    for (const auto &cs : ch_specs) {
                        eval_channel_variant(*cs.sig, cs.is_diff, cs.sf_lens, true);
                    }
                } else if (ch_specs.size() == 1u) {
                    eval_channel_variant(*ch_specs[0].sig, ch_specs[0].is_diff, ch_specs[0].sf_lens, false);
                } else {
                    for (auto &cs : ch_specs) {
                        eval_channel_variant(*cs.sig, cs.is_diff, cs.sf_lens, true, &cs.sc_cost);
                    }
                    std::sort(ch_specs.begin(), ch_specs.end(),
                              [](const ChCandSpec &a, const ChCandSpec &b) { return a.sc_cost < b.sc_cost; });
                    int const n_deep = (preset >= 4 && cfg.max_compression) ? std::min<int>(2, static_cast<int>(ch_specs.size())) : 1;
                    for (int k = 0; k < n_deep; ++k) {
                        eval_channel_variant(*ch_specs[static_cast<size_t>(k)].sig,
                                             ch_specs[static_cast<size_t>(k)].is_diff,
                                             ch_specs[static_cast<size_t>(k)].sf_lens, false);
                    }
                }
            }

            if (fast_screen) {
                size_t est_bytes = 3u; // hdr0 + decorr_type + post_fir_flag
                if (decorr_type == 4u || decorr_type == 5u || decorr_type == 6u || decorr_type == 7u) {
                    est_bytes += 1u;
                    for (const auto &e : edges) est_bytes += 4u + static_cast<size_t>(e.n_taps) * 2u;
                }
                double sum_macs = decorr_macs;
                for (int ch : ch_order) {
                    const auto &pl = plans[static_cast<size_t>(ch)];
                    if (pl.all_zero) {
                        est_bytes += 1u;
                        continue;
                    }
                    est_bytes += 2u + (pl.sf_lens.size() > 1u ? (1u + (pl.sf_lens.size() - 1u) * 2u) : 0u);
                    est_bytes += pl.sf_headers.size() + 4u;
                    est_bytes += static_cast<size_t>((rans::estimate_residual_bits(pl.lpc_residuals.data(), n_samples) + 7.0) / 8.0);
                    sum_macs += pl.macs / static_cast<double>(channels);
                }
                if (cfg.decode_complexity_lambda > 0.0) {
                    est_bytes += static_cast<size_t>(std::llround(
                        cfg.decode_complexity_lambda * sum_macs * (static_cast<double>(n_samples) / 8192.0)));
                }
                *screen_bytes_out = est_bytes;
                return {};
            }

            // 2. Optional Post-LPC Residual Cross-Channel Delay-FIR (monotonic exact-byte gated!).
            bool has_post_fir = false;
            DecorrEdge post_edge;
            if (channels == 2 && preset >= 2 && n_samples >= 128 &&
                !plans[0].all_zero && !plans[1].all_zero &&
                (cfg.max_decode_taps == 0 || cfg.max_decode_taps >= 16)) {
                int const p_ch = ch_order[0];
                int const c_ch = ch_order[1];
                int const post_taps = (preset >= 3) ? 15 : 9;
                int const max_d = (preset >= 3) ? kMaxDecorrDelay : 8;
                size_t const base_bytes = rans::quick_ggd_bytes(plans[static_cast<size_t>(c_ch)].lpc_residuals.data(), n_samples);
                size_t const fir_hdr_bytes = static_cast<size_t>(4 + post_taps * 2) +
                                             static_cast<size_t>(std::llround(
                                                 std::max(0.0, cfg.decode_complexity_lambda) *
                                                 static_cast<double>(post_taps) * (static_cast<double>(n_samples) / 8192.0)));
                DecorrEdge cand_e;
                cand_e.parent = static_cast<uint8_t>(p_ch);
                cand_e.child = static_cast<uint8_t>(c_ch);
                std::vector<int64_t> cand_r;
                if (fit_cross_channel_fir(plans[static_cast<size_t>(p_ch)].lpc_residuals,
                                          plans[static_cast<size_t>(c_ch)].lpc_residuals,
                                          max_d, post_taps, cand_e, cand_r, false)) {
                    size_t const new_bytes = rans::quick_ggd_bytes(cand_r.data(), n_samples);
                    if (new_bytes + fir_hdr_bytes + 2u < base_bytes) {
                        has_post_fir = true;
                        post_edge = cand_e;
                        plans[static_cast<size_t>(c_ch)].lpc_residuals = std::move(cand_r);
                        used_delay_fir = true;
                        decorr_macs += static_cast<double>(post_edge.n_taps) / 2.0;
                    }
                }
            }

            // 3. Stage 4: Per-Channel Monotonic Exact-Byte Gated 64-Tap Integer NLMS!
            uint32_t nlms_ch_cnt = 0;
            for (int ch : ch_order) {
                auto &pl = plans[static_cast<size_t>(ch)];
                if (pl.all_zero) continue;
                pl.final_residuals = pl.lpc_residuals;

                bool const can_nlms = cfg.enable_nlms && preset >= 1 && n_samples >= 128 &&
                                      (cfg.max_decode_taps == 0 ||
                                       static_cast<int>(pl.macs) + kNlmsTaps <= cfg.max_decode_taps);
                if (!can_nlms) continue;

                int64_t max_ab = 0;
                int const p_ch = parent_of[static_cast<size_t>(ch)];
                bool const has_par = (p_ch >= 0 && !plans[static_cast<size_t>(p_ch)].all_zero);
                for (int i = 0; i < n_samples; ++i) {
                    max_ab = std::max(max_ab, std::abs(pl.lpc_residuals[static_cast<size_t>(i)]));
                    if (has_par) {
                        max_ab = std::max(max_ab, std::abs(plans[static_cast<size_t>(p_ch)].lpc_residuals[static_cast<size_t>(i)]));
                    }
                }
                int nsh = 0;
                while (nsh < 24 && (max_ab >> nsh) > 12000LL) ++nsh;

                double best_nlms_bits = rans::estimate_residual_bits(pl.lpc_residuals.data(), n_samples);
                double const nlms_pen = 8.0 + std::max(0.0, cfg.decode_complexity_lambda) *
                                                  static_cast<double>(kNlmsTaps) * (static_cast<double>(n_samples) / 1024.0);

                std::vector<uint8_t> cand_modes = {1u};
                if (preset >= 2) cand_modes.push_back(2u);
                if (has_par && preset >= 2) cand_modes.push_back(3u);

                const int64_t *par_ptr = has_par ? plans[static_cast<size_t>(p_ch)].lpc_residuals.data() : nullptr;
                std::vector<int64_t> cand_out(static_cast<size_t>(n_samples));

                for (uint8_t nm : cand_modes) {
                    run_nlms(true, pl.lpc_residuals.data(), cand_out.data(), n_samples, nm, nsh, par_ptr);
                    double const cb = rans::estimate_residual_bits(cand_out.data(), n_samples) + nlms_pen;
                    if (cb + 8.0 < best_nlms_bits) {
                        best_nlms_bits = cb;
                        pl.nlms_mode = nm;
                        pl.nlms_shift = static_cast<uint8_t>(nsh);
                        pl.final_residuals = cand_out;
                    }
                }
                if (pl.nlms_mode != 0u && preset >= 2 && cfg.decode_complexity_lambda <= 0.0) {
                    // Verify monotonic exact-byte improvement so NLMS never regresses a single byte!
                    size_t const b_before = rans::quick_ggd_bytes(pl.lpc_residuals.data(), n_samples);
                    size_t const b_after = rans::quick_ggd_bytes(pl.final_residuals.data(), n_samples);
                    if (b_after + 1u >= b_before) {
                        pl.nlms_mode = 0u;
                        pl.nlms_shift = 0u;
                        pl.final_residuals = pl.lpc_residuals;
                    }
                }
                if (pl.nlms_mode != 0u) {
                    pl.macs += static_cast<double>(kNlmsTaps);
                    nlms_ch_cnt++;
                }
            }

            // 4. Serialize frame header, decorrelation, post-LPC FIR, and channels in topological order!
            std::vector<uint8_t> out;
            out.reserve(static_cast<size_t>(channels * n_samples));
            uint8_t const hdr0 = static_cast<uint8_t>((common_wb & 0x1Fu) | ((frame_diff & 0x03u) << 5));
            out.push_back(hdr0);
            out.push_back(decorr_type);
            if (decorr_type == 4u || decorr_type == 5u || decorr_type == 6u || decorr_type == 7u) {
                out.push_back(static_cast<uint8_t>(edges.size()));
                for (const auto &e : edges) {
                    out.push_back(e.parent);
                    out.push_back(e.child);
                    out.push_back(static_cast<uint8_t>(e.delay));
                    out.push_back(e.n_taps);
                    for (int t = 0; t < static_cast<int>(e.n_taps); ++t) {
                        push_i16_le(out, e.taps[static_cast<size_t>(t)]);
                    }
                }
            }
            out.push_back(has_post_fir ? 1u : 0u);
            if (has_post_fir) {
                out.push_back(post_edge.parent);
                out.push_back(post_edge.child);
                out.push_back(static_cast<uint8_t>(post_edge.delay));
                out.push_back(post_edge.n_taps);
                for (int t = 0; t < static_cast<int>(post_edge.n_taps); ++t) {
                    push_i16_le(out, post_edge.taps[static_cast<size_t>(t)]);
                }
            }

            double total_macs = decorr_macs;
            uint32_t pitch_sf_cnt = 0;
            uint32_t sparse_sf_cnt = 0;

            for (int ch : ch_order) {
                const auto &pl = plans[static_cast<size_t>(ch)];
                if (pl.all_zero) {
                    out.push_back(0x01u);
                    continue;
                }
                bool const multi = (pl.sf_lens.size() > 1u);
                uint8_t const ch_hdr = static_cast<uint8_t>(
                    ((pl.extra_wb & 0x1Fu) << 1) |
                    (pl.pre_diff ? 0x40u : 0u) |
                    (multi ? 0x80u : 0u));
                out.push_back(ch_hdr);
                uint8_t const nlms_hdr = static_cast<uint8_t>((pl.nlms_mode & 0x03u) | ((pl.nlms_shift & 0x1Fu) << 2));
                out.push_back(nlms_hdr);

                if (multi) {
                    out.push_back(static_cast<uint8_t>(pl.sf_lens.size()));
                    for (size_t i = 0; i + 1u < pl.sf_lens.size(); ++i) {
                        rans::push_u16_le(out, static_cast<uint16_t>(pl.sf_lens[i]));
                    }
                }
                out.insert(out.end(), pl.sf_headers.begin(), pl.sf_headers.end());

                int const p_ch = parent_of[static_cast<size_t>(ch)];
                const int64_t *par_final =
                    (p_ch >= 0 && !plans[static_cast<size_t>(p_ch)].all_zero)
                        ? plans[static_cast<size_t>(p_ch)].final_residuals.data()
                        : nullptr;
                std::vector<uint8_t> res_bytes =
                    rans::encode_residuals(pl.final_residuals.data(), n_samples, preset, par_final);
                rans::push_u32_le(out, static_cast<uint32_t>(res_bytes.size()));
                out.insert(out.end(), res_bytes.begin(), res_bytes.end());

                total_macs += pl.macs / static_cast<double>(channels);
                pitch_sf_cnt += pl.pitch_cnt;
                sparse_sf_cnt += pl.sparse_cnt;
            }

            stats_out.decode_macs = total_macs;
            stats_out.pitch_subframes = pitch_sf_cnt;
            stats_out.sparse_subframes = sparse_sf_cnt;
            stats_out.nlms_channels = nlms_ch_cnt;
            stats_out.used_delay_fir = used_delay_fir;
            return out;
        }

    } // namespace

    uint32_t crc32_ieee(const uint8_t *data, size_t len) noexcept {
        return crc32_update(0xFFFFFFFFu, data, len) ^ 0xFFFFFFFFu;
    }

    uint32_t crc32_chunk(uint8_t type, uint64_t payload_len, const uint8_t *payload) noexcept {
        std::array<uint8_t, 9> hdr{};
        hdr[0] = type;
        for (int i = 0; i < 8; ++i) hdr[static_cast<size_t>(1 + i)] = static_cast<uint8_t>((payload_len >> (8 * i)) & 0xFFu);
        uint32_t crc = crc32_update(0xFFFFFFFFu, hdr.data(), hdr.size());
        crc = crc32_update(crc, payload, static_cast<size_t>(payload_len));
        return crc ^ 0xFFFFFFFFu;
    }

    std::vector<uint8_t> encode_int_frame(const std::vector<std::vector<int64_t>> &planar,
                                          int n_samples, const TakxConfig &cfg,
                                          FrameStats *stats_out) {
        int const channels = static_cast<int>(planar.size());
        if (channels <= 0 || channels > 32 || n_samples <= 0) {
            throw std::runtime_error("TAK-X invalid frame dimensions");
        }
        int const preset = std::clamp(cfg.preset, 0, 4);

        uint64_t global_or = 0ULL;
        for (int ch = 0; ch < channels; ++ch) {
            for (int i = 0; i < n_samples; ++i) {
                global_or |= static_cast<uint64_t>(planar[static_cast<size_t>(ch)][static_cast<size_t>(i)]);
            }
        }
        uint8_t const common_wb = (global_or == 0ULL)
                                      ? 0u
                                      : static_cast<uint8_t>(std::min<int>(31, std::countr_zero(global_or)));

        std::vector<std::vector<int64_t>> base_work(static_cast<size_t>(channels),
                                                    std::vector<int64_t>(static_cast<size_t>(n_samples)));
        for (int ch = 0; ch < channels; ++ch) {
            for (int i = 0; i < n_samples; ++i) {
                base_work[static_cast<size_t>(ch)][static_cast<size_t>(i)] =
                    planar[static_cast<size_t>(ch)][static_cast<size_t>(i)] >> common_wb;
            }
        }

        auto apply_frame_diff_fwd = [&](uint8_t fd, std::vector<std::vector<int64_t>> &w_out) -> bool {
            w_out = base_work;
            for (uint8_t p = 0; p < fd; ++p) {
                for (int ch = 0; ch < channels; ++ch) {
                    auto &v = w_out[static_cast<size_t>(ch)];
                    for (int i = n_samples - 1; i >= 1; --i) {
                        int64_t const d = v[static_cast<size_t>(i)] - v[static_cast<size_t>(i - 1)];
                        if (std::abs(d) > (1LL << 38)) return false;
                        v[static_cast<size_t>(i)] = d;
                    }
                }
            }
            return true;
        };

        if (channels == 2 && n_samples >= 16) {
            struct StereoCand {
                double est_cost = 0.0;
                size_t screen_bytes = 0;
                uint8_t frame_diff = 0;
                uint8_t decorr_type = 0;
                std::vector<DecorrEdge> edges;
                std::vector<std::vector<int64_t>> work;
                double decorr_macs = 0.0;
                bool used_fir = false;
            };

            std::vector<uint8_t> fd_list = {0u};
            if (preset >= 1 && n_samples >= 64) fd_list.push_back(1u);
            if (preset >= 2 && n_samples >= 128) fd_list.push_back(2u);

            int const per_fd_keep = (preset == 0) ? 1 : ((preset == 1) ? 2 : ((preset <= 3) ? 3 : (cfg.max_compression ? 4 : 3)));
            int const max_per_mode = (preset >= 4 && cfg.max_compression) ? 2 : 1;

            std::vector<StereoCand> top_cands;
            for (uint8_t fd : fd_list) {
                std::vector<std::vector<int64_t>> fd_work;
                if (!apply_frame_diff_fwd(fd, fd_work)) continue;

                std::vector<StereoCand> cands;
                const auto &L = fd_work[0];
                const auto &R = fd_work[1];
                double const cL = quick_channel_cost(L.data(), n_samples);
                double const cR = quick_channel_cost(R.data(), n_samples);

                // Mode 0: Independent
                cands.push_back({cL + cR, 0u, fd, 0u, {}, fd_work, 0.0, false});

                // Mode 1: L, R - L
                std::vector<int64_t> diff_rl(static_cast<size_t>(n_samples));
                for (int i = 0; i < n_samples; ++i) diff_rl[static_cast<size_t>(i)] = R[static_cast<size_t>(i)] - L[static_cast<size_t>(i)];
                double const c_rl = quick_channel_cost(diff_rl.data(), n_samples);
                cands.push_back({cL + c_rl, 0u, fd, 1u, {}, {L, diff_rl}, 0.0, false});

                // Mode 2: L - R, R
                std::vector<int64_t> diff_lr(static_cast<size_t>(n_samples));
                for (int i = 0; i < n_samples; ++i) diff_lr[static_cast<size_t>(i)] = L[static_cast<size_t>(i)] - R[static_cast<size_t>(i)];
                double const c_lr = quick_channel_cost(diff_lr.data(), n_samples);
                cands.push_back({c_lr + cR, 0u, fd, 2u, {}, {diff_lr, R}, 0.0, false});

                // Mode 3: Standard M-S Lifting (S = L - R, M = R + (S >> 1))
                std::vector<int64_t> M(static_cast<size_t>(n_samples));
                for (int i = 0; i < n_samples; ++i) M[static_cast<size_t>(i)] = R[static_cast<size_t>(i)] + (diff_lr[static_cast<size_t>(i)] >> 1);
                double const cM = quick_channel_cost(M.data(), n_samples);
                cands.push_back({cM + c_lr, 0u, fd, 3u, {}, {M, diff_lr}, 0.0, false});

                // Modes 4, 5, 6, and 7 (Q13 Delay-FIR, 3-Step Lifting & Piecewise Sub-Block M-S+FIR!)
                if (preset >= 1 && (cfg.max_decode_taps == 0 || cfg.max_decode_taps >= 6)) {
                    int const max_d = (preset >= 3) ? kMaxDecorrDelay : ((preset == 2) ? 8 : 4);
                    std::vector<int> tap_list = (preset == 1) ? std::vector<int>{1, 5}
                                                              : ((preset == 2) ? std::vector<int>{1, 5, 9}
                                                                               : std::vector<int>{1, 5, 9, 15});
                    std::vector<std::vector<int64_t>> ms_pair = {M, diff_lr};

                    for (int fir_taps : tap_list) {
                        if (cfg.max_decode_taps > 0 && fir_taps > cfg.max_decode_taps / 2) continue;
                        int const eff_d = (fir_taps == 1) ? std::min(max_d, 2) : max_d;
                        double const fir_pen = static_cast<double>(32 + fir_taps * 16) +
                                               std::max(0.0, cfg.decode_complexity_lambda) *
                                                   static_cast<double>(fir_taps) * (static_cast<double>(n_samples) / 1024.0);

                        // Mode 4: Direct L->R or R->L FIR
                        for (int dir = 0; dir < 2; ++dir) {
                            uint8_t const p = static_cast<uint8_t>(dir);
                            uint8_t const c = static_cast<uint8_t>(1 - dir);
                            DecorrEdge e;
                            e.parent = p;
                            e.child = c;
                            std::vector<int64_t> res_c;
                            if (fit_cross_channel_fir(fd_work[p], fd_work[c], eff_d, fir_taps, e, res_c, false)) {
                                double const c_res = quick_channel_cost(res_c.data(), n_samples);
                                std::vector<std::vector<int64_t>> w = fd_work;
                                w[c] = std::move(res_c);
                                cands.push_back({(p == 0 ? cL : cR) + c_res + fir_pen, 0u, fd,
                                                 4u, {e}, std::move(w), static_cast<double>(fir_taps) / 2.0, true});
                            }
                        }

                        // Mode 5: M-S Lifting + M->S or S->M FIR
                        for (int dir = 0; dir < 2; ++dir) {
                            uint8_t const p = static_cast<uint8_t>(dir);
                            uint8_t const c = static_cast<uint8_t>(1 - dir);
                            DecorrEdge e;
                            e.parent = p;
                            e.child = c;
                            std::vector<int64_t> res_c;
                            if (fit_cross_channel_fir(ms_pair[p], ms_pair[c], eff_d, fir_taps, e, res_c, false)) {
                                double const c_res = quick_channel_cost(res_c.data(), n_samples);
                                std::vector<std::vector<int64_t>> w = ms_pair;
                                w[c] = std::move(res_c);
                                cands.push_back({(p == 0 ? cM : c_lr) + c_res + fir_pen, 0u, fd,
                                                 5u, {e}, std::move(w), static_cast<double>(fir_taps) / 2.0, true});
                            }
                        }
                    }

                    // Mode 6: 3-Step Generalized Reversible Stereo Lifting
                    if (preset >= 2) {
                        auto try_lifting = [&](int t1, int t2, int t3, int md) {
                            if (cfg.max_decode_taps > 0 && (t1 + t2 + t3) > cfg.max_decode_taps) return;
                            DecorrEdge e1, e2, e3;
                            e1.parent = 1;
                            e1.child = 0;
                            std::vector<int64_t> S1;
                            if (!fit_cross_channel_fir(R, L, md, t1, e1, S1, false)) return;
                            e2.parent = 1;
                            e2.child = 0;
                            std::vector<int64_t> M2;
                            if (!fit_cross_channel_fir(S1, R, md / 2, t2, e2, M2, true)) return;
                            e3.parent = 0;
                            e3.child = 1;
                            std::vector<int64_t> S3;
                            if (!fit_cross_channel_fir(M2, S1, md, t3, e3, S3, false)) {
                                e3.delay = 0;
                                e3.n_taps = 1;
                                e3.taps.fill(0);
                                S3 = S1;
                            }
                            double const tot_taps = static_cast<double>(t1 + t2 + e3.n_taps);
                            double const pen3 = 96.0 + tot_taps * 16.0 +
                                                std::max(0.0, cfg.decode_complexity_lambda) *
                                                    (tot_taps / 2.0) * (static_cast<double>(n_samples) / 1024.0);
                            double const c_m2 = quick_channel_cost(M2.data(), n_samples);
                            double const c_s3 = quick_channel_cost(S3.data(), n_samples);
                            cands.push_back({c_m2 + c_s3 + pen3, 0u, fd, 6u, {e1, e2, e3},
                                             {std::move(M2), std::move(S3)}, tot_taps / 2.0, true});
                        };
                        try_lifting(1, 1, 1, 1);
                        int const t_wide = (preset >= 3) ? 9 : 5;
                        try_lifting(t_wide, 5, t_wide, max_d);

                        // Mode 7: Piecewise Time-Varying Sub-Block M-S + Q13 Cross-FIR
                        if (n_samples >= 2048 && (cfg.max_decode_taps == 0 || cfg.max_decode_taps >= 8)) {
                            int const B = (n_samples >= 6144) ? 4 : 2;
                            int const blen = (n_samples + B - 1) / B;
                            std::vector<int64_t> S_pw = diff_lr;
                            std::vector<DecorrEdge> pw_edges(static_cast<size_t>(B));
                            bool any_pw = false;
                            double pw_macs = 0.0;
                            double pw_hdr_bits = 16.0;
                            for (int b = 0; b < B; ++b) {
                                int const s0 = b * blen;
                                int const s1 = std::min(n_samples, s0 + blen);
                                int const sl = s1 - s0;
                                DecorrEdge best_eb{};
                                best_eb.parent = 0;
                                best_eb.child = 1;
                                best_eb.n_taps = 0;
                                double best_bc = quick_channel_cost(diff_lr.data() + s0, sl) + 32.0;
                                std::vector<int64_t> best_seg;

                                std::vector<int64_t> sub_M(M.begin() + s0, M.begin() + s1);
                                std::vector<int64_t> sub_S(diff_lr.begin() + s0, diff_lr.begin() + s1);
                                for (int btaps : {1, 5}) {
                                    int const bd = (btaps == 1) ? 2 : std::min(max_d, 6);
                                    DecorrEdge eb{};
                                    eb.parent = 0;
                                    eb.child = 1;
                                    std::vector<int64_t> dummy_res;
                                    if (!fit_cross_channel_fir(sub_M, sub_S, bd, btaps, eb, dummy_res, false)) continue;
                                    std::vector<int64_t> seg(static_cast<size_t>(sl));
                                    int const hw = btaps / 2;
                                    int const d = static_cast<int>(eb.delay);
                                    bool safe = true;
                                    for (int i = s0; i < s1; ++i) {
                                        int64_t sum = 4096LL;
                                        for (int t = 0; t < btaps; ++t) {
                                            int const idx = i - d + (t - hw);
                                            if (idx >= 0 && idx < n_samples) {
                                                sum += static_cast<int64_t>(eb.taps[static_cast<size_t>(t)]) * M[static_cast<size_t>(idx)];
                                            }
                                        }
                                        int64_t const v = diff_lr[static_cast<size_t>(i)] - (sum >> 13);
                                        if (std::abs(v) > (1LL << 38)) {
                                            safe = false;
                                            break;
                                        }
                                        seg[static_cast<size_t>(i - s0)] = v;
                                    }
                                    if (!safe) continue;
                                    double const pen = static_cast<double>(32 + btaps * 16) +
                                                       std::max(0.0, cfg.decode_complexity_lambda) *
                                                           (static_cast<double>(btaps) / 2.0) * (static_cast<double>(sl) / 1024.0);
                                    double const sc = quick_channel_cost(seg.data(), sl) + pen;
                                    if (sc + 8.0 < best_bc) {
                                        best_bc = sc;
                                        best_eb = eb;
                                        best_seg = std::move(seg);
                                    }
                                }
                                pw_edges[static_cast<size_t>(b)] = best_eb;
                                pw_hdr_bits += static_cast<double>(32 + best_eb.n_taps * 16);
                                if (best_eb.n_taps > 0) {
                                    any_pw = true;
                                    std::memcpy(S_pw.data() + s0, best_seg.data(), static_cast<size_t>(sl) * sizeof(int64_t));
                                    pw_macs += (static_cast<double>(best_eb.n_taps) * static_cast<double>(sl)) /
                                               (2.0 * static_cast<double>(n_samples));
                                }
                            }
                            if (any_pw) {
                                double const c_spw = quick_channel_cost(S_pw.data(), n_samples);
                                cands.push_back({cM + c_spw + pw_hdr_bits, 0u, fd, 7u, std::move(pw_edges),
                                                 {M, std::move(S_pw)}, pw_macs, true});
                            }
                        }
                    }
                }

                std::sort(cands.begin(), cands.end(),
                          [](const StereoCand &a, const StereoCand &b) { return a.est_cost < b.est_cost; });

                // Guarantee stereo mode-family diversity: never let multi-tap FIR estimates
                // crowd out the best simple 0-FIR mode (e.g. Mode 3 M-S) or 1-tap Givens/delay mode!
                std::vector<bool> taken(cands.size(), false);
                int kept = 0;
                auto take_idx = [&](size_t idx) {
                    if (!taken[idx] && kept < per_fd_keep) {
                        taken[idx] = true;
                        top_cands.push_back(std::move(cands[idx]));
                        ++kept;
                    }
                };
                if (!cands.empty()) take_idx(0);
                if (preset >= 2) {
                    for (size_t idx = 0; idx < cands.size(); ++idx) {
                        if (cands[idx].decorr_type <= 3u) { take_idx(idx); break; }
                    }
                    for (size_t idx = 0; idx < cands.size(); ++idx) {
                        if (!taken[idx] && cands[idx].decorr_type >= 4u && cands[idx].decorr_type <= 6u) {
                            bool all_1tap = !cands[idx].edges.empty();
                            for (const auto &e : cands[idx].edges) if (e.n_taps > 1u) all_1tap = false;
                            if (all_1tap) { take_idx(idx); break; }
                        }
                    }
                }
                std::array<int, 8> mode_cnt{};
                for (size_t idx = 0; idx < cands.size() && kept < per_fd_keep; ++idx) {
                    if (taken[idx]) continue;
                    if (cands[idx].decorr_type < 8u && mode_cnt[cands[idx].decorr_type] < max_per_mode) {
                        mode_cnt[cands[idx].decorr_type]++;
                        take_idx(idx);
                    }
                }
            }

            if (top_cands.size() > 1u) {
                for (auto &sc : top_cands) {
                    FrameStats dummy_st{};
                    (void)encode_candidate_topology(common_wb, sc.frame_diff, sc.decorr_type, sc.edges,
                                                    sc.work, n_samples, cfg, sc.decorr_macs, sc.used_fir,
                                                    dummy_st, &sc.screen_bytes);
                }
                std::sort(top_cands.begin(), top_cands.end(),
                          [](const StereoCand &a, const StereoCand &b) { return a.screen_bytes < b.screen_bytes; });
            }

            int const n_finalists =
                (preset <= 1) ? 1
                              : ((preset == 2) ? (cfg.extra_search ? 2 : 1) : 2);
            std::vector<size_t> final_indices;
            for (size_t i = 0; i < top_cands.size() && static_cast<int>(final_indices.size()) < n_finalists; ++i) {
                final_indices.push_back(i);
            }
            if (preset >= 3 && !top_cands.empty()) {
                bool has_simple = false;
                for (size_t idx : final_indices) {
                    if (top_cands[idx].decorr_type <= 3u) has_simple = true;
                }
                if (!has_simple) {
                    for (size_t i = final_indices.size(); i < top_cands.size(); ++i) {
                        if (top_cands[i].decorr_type <= 3u &&
                            top_cands[i].screen_bytes <= top_cands[0].screen_bytes + (top_cands[0].screen_bytes / 100u) + 32u) {
                            final_indices.push_back(i);
                            break;
                        }
                    }
                }
            }

            std::vector<uint8_t> best_bytes;
            FrameStats best_stats{};
            for (size_t idx : final_indices) {
                auto &sc = top_cands[idx];
                FrameStats st{};
                std::vector<uint8_t> cand_bytes = encode_candidate_topology(
                    common_wb, sc.frame_diff, sc.decorr_type, sc.edges, std::move(sc.work),
                    n_samples, cfg, sc.decorr_macs, sc.used_fir, st, nullptr);
                if (best_bytes.empty() || cand_bytes.size() < best_bytes.size()) {
                    best_bytes = std::move(cand_bytes);
                    best_stats = st;
                }
            }
            if (stats_out != nullptr) *stats_out = best_stats;
            return best_bytes;
        }

        // Mono or 3..32-channel Directed Spanning Forest path (with pre-decorrelation frame_diff search).
        struct NdCand {
            size_t screen_bytes = 0;
            uint8_t frame_diff = 0u;
            uint8_t decorr_type = 0u;
            std::vector<DecorrEdge> forest_edges;
            std::vector<std::vector<int64_t>> work;
            bool used_delay_fir = false;
            double decorr_macs = 0.0;
        };

        auto build_nd_cand = [&](uint8_t fd, NdCand &out_c) -> bool {
            out_c = {};
            out_c.frame_diff = fd;
            if (!apply_frame_diff_fwd(fd, out_c.work)) return false;

            if (channels >= 3 && n_samples >= 32) {
                std::vector<double> base_cost(static_cast<size_t>(channels));
                for (int ch = 0; ch < channels; ++ch) {
                    base_cost[static_cast<size_t>(ch)] = quick_channel_cost(out_c.work[static_cast<size_t>(ch)].data(), n_samples);
                }

                int const max_d = (preset >= 2) ? 6 : 2;
                int const fir_taps = (preset >= 3) ? 5 : ((preset == 2) ? 3 : 1);

                struct CandEdge {
                    double gain = 0.0;
                    DecorrEdge edge;
                };
                std::vector<CandEdge> candidates;
                for (int u = 0; u < channels; ++u) {
                    for (int v = 0; v < channels; ++v) {
                        if (u == v) continue;
                        std::vector<int64_t> diff(static_cast<size_t>(n_samples));
                        for (int i = 0; i < n_samples; ++i) {
                            diff[static_cast<size_t>(i)] = out_c.work[static_cast<size_t>(v)][static_cast<size_t>(i)] -
                                                           out_c.work[static_cast<size_t>(u)][static_cast<size_t>(i)];
                        }
                        double const c_diff = quick_channel_cost(diff.data(), n_samples);
                        double best_g = base_cost[static_cast<size_t>(v)] - c_diff - 32.0;
                        DecorrEdge best_e;
                        best_e.parent = static_cast<uint8_t>(u);
                        best_e.child = static_cast<uint8_t>(v);
                        best_e.n_taps = 0;

                        if (preset >= 1) {
                            DecorrEdge fe;
                            fe.parent = static_cast<uint8_t>(u);
                            fe.child = static_cast<uint8_t>(v);
                            std::vector<int64_t> fres;
                            if (fit_cross_channel_fir(out_c.work[static_cast<size_t>(u)], out_c.work[static_cast<size_t>(v)],
                                                      max_d, fir_taps, fe, fres, false)) {
                                double const c_f = quick_channel_cost(fres.data(), n_samples);
                                double const g_f = base_cost[static_cast<size_t>(v)] - c_f - 80.0;
                                if (g_f > best_g) {
                                    best_g = g_f;
                                    best_e = fe;
                                }
                            }
                        }
                        if (best_g > 64.0) candidates.push_back({best_g, best_e});
                    }
                }

                std::sort(candidates.begin(), candidates.end(),
                          [](const CandEdge &a, const CandEdge &b) { return a.gain > b.gain; });

                std::vector<int> parent_of(static_cast<size_t>(channels), -1);
                std::vector<DecorrEdge> chosen_edges;
                auto creates_cycle = [&](int p, int c) {
                    int cur = p;
                    while (cur >= 0) {
                        if (cur == c) return true;
                        cur = parent_of[static_cast<size_t>(cur)];
                    }
                    return false;
                };
                for (const auto &ce : candidates) {
                    int const p = ce.edge.parent;
                    int const c = ce.edge.child;
                    if (parent_of[static_cast<size_t>(c)] != -1) continue;
                    if (creates_cycle(p, c)) continue;
                    parent_of[static_cast<size_t>(c)] = p;
                    chosen_edges.push_back(ce.edge);
                }

                if (!chosen_edges.empty()) {
                    std::vector<int> depth(static_cast<size_t>(channels), 0);
                    for (int ch = 0; ch < channels; ++ch) {
                        int cur = ch, d = 0;
                        while (parent_of[static_cast<size_t>(cur)] != -1) {
                            cur = parent_of[static_cast<size_t>(cur)];
                            d++;
                        }
                        depth[static_cast<size_t>(ch)] = d;
                    }
                    std::sort(chosen_edges.begin(), chosen_edges.end(),
                              [&](const DecorrEdge &a, const DecorrEdge &b) {
                                  return depth[a.child] < depth[b.child];
                              });
                    for (auto it = chosen_edges.rbegin(); it != chosen_edges.rend(); ++it) {
                        apply_edge_sub(out_c.work[it->parent], out_c.work[it->child], *it);
                        if (it->n_taps > 0) {
                            out_c.used_delay_fir = true;
                            out_c.decorr_macs += static_cast<double>(it->n_taps) / static_cast<double>(channels);
                        }
                    }
                    out_c.decorr_type = 4u;
                    out_c.forest_edges = std::move(chosen_edges);
                }
            }
            return true;
        };

        std::vector<uint8_t> nd_fds = {0u};
        if (preset >= 2 && n_samples >= 64) nd_fds.push_back(1u);
        if (channels == 1 && preset >= 3 && n_samples >= 128) nd_fds.push_back(2u);

        std::vector<NdCand> nd_cands;
        for (uint8_t fd : nd_fds) {
            NdCand nc;
            if (build_nd_cand(fd, nc)) nd_cands.push_back(std::move(nc));
        }
        if (nd_cands.size() > 1u) {
            for (auto &nc : nd_cands) {
                FrameStats dummy_st{};
                (void)encode_candidate_topology(common_wb, nc.frame_diff, nc.decorr_type, nc.forest_edges,
                                                nc.work, n_samples, cfg, nc.decorr_macs, nc.used_delay_fir,
                                                dummy_st, &nc.screen_bytes);
            }
            std::sort(nd_cands.begin(), nd_cands.end(),
                      [](const NdCand &a, const NdCand &b) { return a.screen_bytes < b.screen_bytes; });
        }

        int const nd_eval = (preset >= 4 && cfg.max_compression) ? std::min<int>(2, static_cast<int>(nd_cands.size())) : 1;
        std::vector<uint8_t> best_bytes;
        FrameStats best_stats{};
        for (int i = 0; i < nd_eval; ++i) {
            auto &nc = nd_cands[static_cast<size_t>(i)];
            FrameStats st{};
            auto cb = encode_candidate_topology(common_wb, nc.frame_diff, nc.decorr_type, nc.forest_edges,
                                                std::move(nc.work), n_samples, cfg,
                                                nc.decorr_macs, nc.used_delay_fir, st, nullptr);
            if (best_bytes.empty() || cb.size() < best_bytes.size()) {
                best_bytes = std::move(cb);
                best_stats = st;
            }
        }
        if (stats_out != nullptr) *stats_out = best_stats;
        return best_bytes;
    }

    void decode_int_frame(std::span<const uint8_t> payload, int channels, int n_samples,
                          std::vector<std::vector<int64_t>> &planar_out) {
        if (channels <= 0 || channels > 32 || n_samples <= 0) {
            throw std::runtime_error("TAK-X invalid decode frame dimensions");
        }
        if (payload.size() < 3u) throw std::runtime_error("TAK-X truncated frame header");

        size_t off = 0;
        uint8_t const hdr0 = payload[off++];
        if ((hdr0 & 0x80u) != 0u) throw std::runtime_error("TAK-X invalid frame header reserved bit");
        uint8_t const common_wb = hdr0 & 0x1Fu;
        uint8_t const frame_diff = (hdr0 >> 5) & 0x03u;
        if (frame_diff > 2u) throw std::runtime_error("TAK-X invalid frame_diff order");
        uint8_t const decorr_type = payload[off++];
        if (decorr_type > 7u) throw std::runtime_error("TAK-X unknown decorrelation type");
        if (channels != 2 && (decorr_type == 1u || decorr_type == 2u || decorr_type == 3u ||
                              decorr_type == 5u || decorr_type == 6u || decorr_type == 7u)) {
            throw std::runtime_error("TAK-X stereo decorrelation on non-stereo stream");
        }

        auto read_edge = [&](DecorrEdge &e) {
            if (off + 4u > payload.size()) throw std::runtime_error("TAK-X truncated decorrelation edge");
            e.parent = payload[off++];
            e.child = payload[off++];
            e.delay = static_cast<int8_t>(payload[off++]);
            e.n_taps = payload[off++];
            if (e.parent >= channels || e.child >= channels || e.parent == e.child) {
                throw std::runtime_error("TAK-X invalid decorrelation edge topology");
            }
            if (e.delay < -kMaxDecorrDelay || e.delay > kMaxDecorrDelay) {
                throw std::runtime_error("TAK-X invalid decorrelation delay");
            }
            if (e.n_taps != 0 && e.n_taps != 1 && e.n_taps != 3 &&
                e.n_taps != 5 && e.n_taps != 9 && e.n_taps != 15) {
                throw std::runtime_error("TAK-X invalid decorrelation tap count");
            }
            if (off + static_cast<size_t>(e.n_taps) * 2u > payload.size()) {
                throw std::runtime_error("TAK-X truncated decorrelation taps");
            }
            for (int t = 0; t < static_cast<int>(e.n_taps); ++t) {
                e.taps[static_cast<size_t>(t)] = read_i16_le(payload.data() + off);
                off += 2u;
            }
        };

        std::vector<DecorrEdge> forest_edges;
        if (decorr_type == 4u || decorr_type == 5u || decorr_type == 6u || decorr_type == 7u) {
            if (off >= payload.size()) throw std::runtime_error("TAK-X truncated edge count");
            int const n_edges = static_cast<int>(payload[off++]);
            if (decorr_type == 6u) {
                if (n_edges != 3) throw std::runtime_error("TAK-X mode 6 requires 3 lifting edges");
                forest_edges.resize(3);
                for (int i = 0; i < 3; ++i) read_edge(forest_edges[static_cast<size_t>(i)]);
            } else if (decorr_type == 7u) {
                if (n_edges < 2 || n_edges > 8) throw std::runtime_error("TAK-X mode 7 invalid sub-block count");
                forest_edges.resize(static_cast<size_t>(n_edges));
                for (int i = 0; i < n_edges; ++i) {
                    read_edge(forest_edges[static_cast<size_t>(i)]);
                    if (forest_edges[static_cast<size_t>(i)].parent != 0u ||
                        forest_edges[static_cast<size_t>(i)].child != 1u) {
                        throw std::runtime_error("TAK-X mode 7 invalid sub-block edge direction");
                    }
                }
            } else {
                if (n_edges >= channels || (decorr_type == 5u && n_edges != 1)) {
                    throw std::runtime_error("TAK-X invalid forest edge count");
                }
                std::vector<int> parent_check(static_cast<size_t>(channels), -1);
                forest_edges.reserve(static_cast<size_t>(n_edges));
                for (int i = 0; i < n_edges; ++i) {
                    DecorrEdge e;
                    read_edge(e);
                    if (parent_check[e.child] != -1) throw std::runtime_error("TAK-X duplicate forest edge child");
                    int cur = e.parent;
                    while (cur >= 0) {
                        if (cur == static_cast<int>(e.child)) throw std::runtime_error("TAK-X cycle in forest edges");
                        cur = parent_check[static_cast<size_t>(cur)];
                    }
                    parent_check[e.child] = e.parent;
                    forest_edges.push_back(e);
                }
            }
        }

        if (off >= payload.size()) throw std::runtime_error("TAK-X truncated post-FIR flag");
        uint8_t const post_fir_flag = payload[off++];
        if (post_fir_flag > 1u) throw std::runtime_error("TAK-X invalid post-FIR flag");
        DecorrEdge post_edge;
        if (post_fir_flag == 1u) {
            read_edge(post_edge);
        }

        std::vector<int> ch_order, parent_of;
        compute_channel_topology(channels, decorr_type, forest_edges, ch_order, parent_of);

        // Verify topological order validity against crafted forest ordering!
        {
            std::vector<bool> seen(static_cast<size_t>(channels), false);
            for (int ch : ch_order) {
                if (ch < 0 || ch >= channels || seen[static_cast<size_t>(ch)]) {
                    throw std::runtime_error("TAK-X invalid channel topological order");
                }
                int const p = parent_of[static_cast<size_t>(ch)];
                if (p >= 0 && !seen[static_cast<size_t>(p)]) {
                    throw std::runtime_error("TAK-X non-topological forest edge ordering");
                }
                seen[static_cast<size_t>(ch)] = true;
            }
        }

        struct DecodedChannelMeta {
            bool all_zero = false;
            uint8_t extra_wb = 0;
            bool pre_diff = false;
            uint8_t nlms_mode = 0;
            uint8_t nlms_shift = 0;
            std::vector<int> sf_lens;
            std::vector<DecodedSubframeParams> sf_params;
        };
        std::vector<DecodedChannelMeta> ch_meta(static_cast<size_t>(channels));

        planar_out.resize(static_cast<size_t>(channels));
        for (int ch = 0; ch < channels; ++ch) {
            planar_out[static_cast<size_t>(ch)].assign(static_cast<size_t>(n_samples), 0);
        }

        // Decode entropy streams in topological order (so parent final_residuals are ready for child!).
        for (int ch : ch_order) {
            auto &dst = planar_out[static_cast<size_t>(ch)];
            auto &cm = ch_meta[static_cast<size_t>(ch)];

            if (off >= payload.size()) throw std::runtime_error("TAK-X truncated channel header");
            uint8_t const ch_hdr = payload[off++];
            if ((ch_hdr & 0x01u) != 0u) {
                cm.all_zero = true;
                continue;
            }
            cm.extra_wb = (ch_hdr >> 1) & 0x1Fu;
            cm.pre_diff = (ch_hdr & 0x40u) != 0u;
            bool const multi = (ch_hdr & 0x80u) != 0u;

            if (off >= payload.size()) throw std::runtime_error("TAK-X truncated NLMS header");
            uint8_t const nlms_hdr = payload[off++];
            if ((nlms_hdr & 0x80u) != 0u) throw std::runtime_error("TAK-X invalid NLMS reserved bit");
            cm.nlms_mode = nlms_hdr & 0x03u;
            cm.nlms_shift = (nlms_hdr >> 2) & 0x1Fu;
            if (cm.nlms_shift > 24u) throw std::runtime_error("TAK-X invalid NLMS shift");

            if (!multi) {
                cm.sf_lens = {n_samples};
            } else {
                if (off >= payload.size()) throw std::runtime_error("TAK-X truncated subframe count");
                int const n_sf = static_cast<int>(payload[off++]);
                if (n_sf < 2 || n_sf > 8) throw std::runtime_error("TAK-X invalid subframe count");
                if (off + static_cast<size_t>(n_sf - 1) * 2u > payload.size()) {
                    throw std::runtime_error("TAK-X truncated subframe lengths");
                }
                int sum = 0;
                cm.sf_lens.resize(static_cast<size_t>(n_sf));
                for (int i = 0; i < n_sf - 1; ++i) {
                    int const sl = static_cast<int>(read_u16_le(payload.data() + off));
                    off += 2u;
                    if (sl <= 0 || sum + sl >= n_samples) {
                        throw std::runtime_error("TAK-X invalid subframe length");
                    }
                    cm.sf_lens[static_cast<size_t>(i)] = sl;
                    sum += sl;
                }
                cm.sf_lens[static_cast<size_t>(n_sf - 1)] = n_samples - sum;
            }

            cm.sf_params.resize(cm.sf_lens.size());
            int pos = 0;
            for (size_t sf = 0; sf < cm.sf_lens.size(); ++sf) {
                off = parse_subframe_params(payload, off, pos, cm.sf_lens[sf], cm.sf_params[sf]);
                pos += cm.sf_lens[sf];
            }

            if (off + 4u > payload.size()) throw std::runtime_error("TAK-X truncated channel residual length");
            uint32_t const res_len = rans::read_u32_le(payload.data() + off);
            off += 4u;
            if (off + res_len > payload.size()) throw std::runtime_error("TAK-X truncated channel residual payload");

            int const p_ch = parent_of[static_cast<size_t>(ch)];
            const int64_t *par_final =
                (p_ch >= 0 && !ch_meta[static_cast<size_t>(p_ch)].all_zero)
                    ? planar_out[static_cast<size_t>(p_ch)].data()
                    : nullptr;
            rans::decode_residuals(payload.subspan(off, res_len), dst.data(), n_samples, par_final);
            off += res_len;

            for (int i = 0; i < n_samples; ++i) {
                if (std::abs(dst[static_cast<size_t>(i)]) > kSampleSafetyLimit) {
                    throw std::runtime_error("TAK-X decoded residual overflow");
                }
            }
        }

        // Invert Stage 4 (NLMS) in topological order so parent's pre-NLMS lpc_residuals feed child's mode-3 NLMS!
        for (int ch : ch_order) {
            const auto &cm = ch_meta[static_cast<size_t>(ch)];
            if (cm.all_zero || cm.nlms_mode == 0u) continue;
            int const p_ch = parent_of[static_cast<size_t>(ch)];
            const int64_t *par_lpc =
                (p_ch >= 0 && !ch_meta[static_cast<size_t>(p_ch)].all_zero)
                    ? planar_out[static_cast<size_t>(p_ch)].data()
                    : nullptr;
            if (cm.nlms_mode == 3u && par_lpc == nullptr) {
                throw std::runtime_error("TAK-X cross-channel NLMS missing parent channel");
            }
            std::vector<int64_t> inv_buf(static_cast<size_t>(n_samples));
            run_nlms(false, planar_out[static_cast<size_t>(ch)].data(), inv_buf.data(),
                     n_samples, cm.nlms_mode, static_cast<int>(cm.nlms_shift), par_lpc);
            planar_out[static_cast<size_t>(ch)] = std::move(inv_buf);
        }

        // Invert Post-LPC residual cross-channel FIR.
        if (post_fir_flag == 1u) {
            apply_edge_add(planar_out[post_edge.parent], planar_out[post_edge.child], post_edge);
        }

        // Invert per-channel temporal subframes, optional 1st-order pre-diff, and extra wasted bits.
        for (int ch = 0; ch < channels; ++ch) {
            const auto &cm = ch_meta[static_cast<size_t>(ch)];
            if (cm.all_zero) continue;
            auto &dst = planar_out[static_cast<size_t>(ch)];

            int pos = 0;
            for (size_t sf = 0; sf < cm.sf_lens.size(); ++sf) {
                invert_subframe_predictor(dst.data(), pos, cm.sf_lens[sf], cm.sf_params[sf]);
                pos += cm.sf_lens[sf];
            }

            if (cm.pre_diff) {
                for (int i = 1; i < n_samples; ++i) {
                    int64_t const v = dst[static_cast<size_t>(i - 1)] + dst[static_cast<size_t>(i)];
                    if (std::abs(v) > kSampleSafetyLimit) throw std::runtime_error("TAK-X pre-diff prefix sum overflow");
                    dst[static_cast<size_t>(i)] = v;
                }
            }

            if (cm.extra_wb > 0) {
                for (int i = 0; i < n_samples; ++i) {
                    int64_t const v = dst[static_cast<size_t>(i)];
                    if (std::abs(v) > (kSampleSafetyLimit >> cm.extra_wb)) {
                        throw std::runtime_error("TAK-X extra wasted-bit shift overflow");
                    }
                    dst[static_cast<size_t>(i)] = static_cast<int64_t>(static_cast<uint64_t>(v) << cm.extra_wb);
                }
            }
        }

        // Invert multichannel decorrelation.
        if (decorr_type == 1u) {
            for (int i = 0; i < n_samples; ++i) {
                int64_t const v = planar_out[1][static_cast<size_t>(i)] + planar_out[0][static_cast<size_t>(i)];
                if (std::abs(v) > kSampleSafetyLimit) throw std::runtime_error("TAK-X stereo decorr overflow");
                planar_out[1][static_cast<size_t>(i)] = v;
            }
        } else if (decorr_type == 2u) {
            for (int i = 0; i < n_samples; ++i) {
                int64_t const v = planar_out[0][static_cast<size_t>(i)] + planar_out[1][static_cast<size_t>(i)];
                if (std::abs(v) > kSampleSafetyLimit) throw std::runtime_error("TAK-X stereo decorr overflow");
                planar_out[0][static_cast<size_t>(i)] = v;
            }
        } else if (decorr_type == 3u) {
            for (int i = 0; i < n_samples; ++i) {
                int64_t const M = planar_out[0][static_cast<size_t>(i)];
                int64_t const S = planar_out[1][static_cast<size_t>(i)];
                int64_t const R = M - (S >> 1);
                int64_t const L = R + S;
                if (std::abs(L) > kSampleSafetyLimit || std::abs(R) > kSampleSafetyLimit) {
                    throw std::runtime_error("TAK-X M-S decorr overflow");
                }
                planar_out[0][static_cast<size_t>(i)] = L;
                planar_out[1][static_cast<size_t>(i)] = R;
            }
        } else if (decorr_type == 4u) {
            for (const auto &e : forest_edges) {
                apply_edge_add(planar_out[e.parent], planar_out[e.child], e);
            }
        } else if (decorr_type == 5u) {
            for (const auto &e : forest_edges) {
                apply_edge_add(planar_out[e.parent], planar_out[e.child], e);
            }
            for (int i = 0; i < n_samples; ++i) {
                int64_t const M = planar_out[0][static_cast<size_t>(i)];
                int64_t const S = planar_out[1][static_cast<size_t>(i)];
                int64_t const R = M - (S >> 1);
                int64_t const L = R + S;
                if (std::abs(L) > kSampleSafetyLimit || std::abs(R) > kSampleSafetyLimit) {
                    throw std::runtime_error("TAK-X M-S FIR decorr overflow");
                }
                planar_out[0][static_cast<size_t>(i)] = L;
                planar_out[1][static_cast<size_t>(i)] = R;
            }
        } else if (decorr_type == 6u) {
            // Invert 3-step generalized reversible lifting:
            // Forward: S1 = L - P1(R), M2 = R + U2(S1), S3 = S1 - P3(M2); [0]=M2, [1]=S3.
            std::vector<int64_t> M2 = std::move(planar_out[0]);
            std::vector<int64_t> S1 = std::move(planar_out[1]);
            apply_edge_add(M2, S1, forest_edges[2]); // S1 = S3 + P3(M2)
            std::vector<int64_t> R = std::move(M2);
            apply_edge_sub(S1, R, forest_edges[1]);  // R  = M2 - U2(S1)
            std::vector<int64_t> L = std::move(S1);
            apply_edge_add(R, L, forest_edges[0]);   // L  = S1 + P1(R)
            planar_out[0] = std::move(L);
            planar_out[1] = std::move(R);
        } else if (decorr_type == 7u) {
            int const B = static_cast<int>(forest_edges.size());
            int const blen = (n_samples + B - 1) / B;
            const auto &Mv = planar_out[0];
            auto &Sv = planar_out[1];
            for (int b = 0; b < B; ++b) {
                const auto &eb = forest_edges[static_cast<size_t>(b)];
                if (eb.n_taps == 0u) continue;
                int const s0 = b * blen;
                int const s1 = std::min(n_samples, s0 + blen);
                int const hw = static_cast<int>(eb.n_taps) / 2;
                int const d = static_cast<int>(eb.delay);
                for (int i = s0; i < s1; ++i) {
                    int64_t sum = 4096LL;
                    for (int t = 0; t < static_cast<int>(eb.n_taps); ++t) {
                        int const idx = i - d + (t - hw);
                        if (idx >= 0 && idx < n_samples) {
                            sum += static_cast<int64_t>(eb.taps[static_cast<size_t>(t)]) * Mv[static_cast<size_t>(idx)];
                        }
                    }
                    int64_t const v = Sv[static_cast<size_t>(i)] + (sum >> 13);
                    if (std::abs(v) > kSampleSafetyLimit) throw std::runtime_error("TAK-X mode 7 FIR add overflow");
                    Sv[static_cast<size_t>(i)] = v;
                }
            }
            for (int i = 0; i < n_samples; ++i) {
                int64_t const M = Mv[static_cast<size_t>(i)];
                int64_t const S = Sv[static_cast<size_t>(i)];
                int64_t const R = M - (S >> 1);
                int64_t const L = R + S;
                if (std::abs(L) > kSampleSafetyLimit || std::abs(R) > kSampleSafetyLimit) {
                    throw std::runtime_error("TAK-X mode 7 M-S decorr overflow");
                }
                planar_out[0][static_cast<size_t>(i)] = L;
                planar_out[1][static_cast<size_t>(i)] = R;
            }
        }

        // Invert pre-decorrelation frame_diff (0, 1, or 2 prefix-sum passes).
        for (uint8_t p = 0; p < frame_diff; ++p) {
            for (int ch = 0; ch < channels; ++ch) {
                auto &dst = planar_out[static_cast<size_t>(ch)];
                for (int i = 1; i < n_samples; ++i) {
                    int64_t const v = dst[static_cast<size_t>(i - 1)] + dst[static_cast<size_t>(i)];
                    if (std::abs(v) > kSampleSafetyLimit) {
                        throw std::runtime_error("TAK-X frame_diff prefix sum overflow");
                    }
                    dst[static_cast<size_t>(i)] = v;
                }
            }
        }

        if (common_wb > 0) {
            for (int ch = 0; ch < channels; ++ch) {
                auto &dst = planar_out[static_cast<size_t>(ch)];
                for (int i = 0; i < n_samples; ++i) {
                    if (std::abs(dst[static_cast<size_t>(i)]) > (kSampleSafetyLimit >> common_wb)) {
                        throw std::runtime_error("TAK-X common wasted-bit shift overflow");
                    }
                    dst[static_cast<size_t>(i)] = static_cast<int64_t>(static_cast<uint64_t>(dst[static_cast<size_t>(i)]) << common_wb);
                }
            }
        }
    }

    // =========================================================================
    // Bit-Exact 32-Bit IEEE-754 Float Codec (Exponent-Conditioned Mantissa Tail)
    // =========================================================================
    std::vector<uint8_t> encode_float32_frame(const std::vector<std::vector<uint32_t>> &raw_bits,
                                              int n_samples, const TakxConfig &cfg,
                                              FrameStats *stats_out) {
        int const channels = static_cast<int>(raw_bits.size());
        if (channels <= 0 || channels > 32 || n_samples <= 0) {
            throw std::runtime_error("TAK-X invalid float32 frame dimensions");
        }

        bool all_zero = true;
        int max_normal_exp = -1;
        int max_any_exp = -1;
        for (int ch = 0; ch < channels; ++ch) {
            for (int i = 0; i < n_samples; ++i) {
                uint32_t const u = raw_bits[static_cast<size_t>(ch)][static_cast<size_t>(i)];
                if (u != 0u) all_zero = false;
                int const exp = static_cast<int>((u >> 23) & 0xFFu);
                if (exp >= 1 && exp <= 254) {
                    if (exp > max_any_exp) max_any_exp = exp;
                    if (exp <= 140 && exp > max_normal_exp) max_normal_exp = exp;
                }
            }
        }
        if (all_zero) {
            if (stats_out != nullptr) *stats_out = {};
            return {0x00u};
        }

        int const ref_exp = (max_normal_exp >= 0) ? max_normal_exp : ((max_any_exp >= 0) ? max_any_exp : 127);
        int const peak_shift = std::clamp(23 - (ref_exp - 127), -24, 30);

        std::vector<int> cand_shifts;
        auto add_shift = [&](int s) {
            s = std::clamp(s, -24, 30);
            if (std::find(cand_shifts.begin(), cand_shifts.end(), s) == cand_shifts.end()) {
                cand_shifts.push_back(s);
            }
        };
        add_shift(15);
        add_shift(23);
        add_shift(peak_shift);
        if (cfg.preset >= 2) {
            add_shift(peak_shift - 1);
            add_shift(peak_shift + 1);
        }

        struct Float32Layer {
            uint8_t mant_tz = 24u; // 24u = exact zero error!
            std::vector<uint8_t> tail_bits;
            std::vector<int64_t> hi_res;
        };

        auto quantize_with_shift = [&](int exp_shift,
                                       std::vector<std::vector<int64_t>> &q_out,
                                       std::vector<Float32Layer> &layers_out,
                                       double &err_bits_est,
                                       bool &all_err_zero) {
            double const scale = std::ldexp(1.0, exp_shift);
            double const inv_scale = std::ldexp(1.0, -exp_shift);
            int const implied_ref_exp = 127 + (23 - exp_shift);

            q_out.assign(static_cast<size_t>(channels), std::vector<int64_t>(static_cast<size_t>(n_samples), 0));
            layers_out.assign(static_cast<size_t>(channels), {});
            err_bits_est = 0.0;
            all_err_zero = true;

            std::vector<int32_t> diffs(static_cast<size_t>(n_samples));
            std::vector<uint32_t> recons(static_cast<size_t>(n_samples));

            for (int ch = 0; ch < channels; ++ch) {
                uint32_t or_diff = 0u;
                for (int i = 0; i < n_samples; ++i) {
                    uint32_t const orig = raw_bits[static_cast<size_t>(ch)][static_cast<size_t>(i)];
                    float const f = std::bit_cast<float>(orig);
                    int64_t q = 0;
                    if (std::isfinite(f)) {
                        double const sc = static_cast<double>(f) * scale;
                        if (std::isfinite(sc) && std::abs(sc) <= 1073741824.0) {
                            q = static_cast<int64_t>(std::trunc(sc));
                        }
                    }
                    float const f_recon = static_cast<float>(static_cast<double>(q) * inv_scale);
                    uint32_t const rbits = std::bit_cast<uint32_t>(f_recon);
                    int32_t const d32 = static_cast<int32_t>(orig - rbits);
                    q_out[static_cast<size_t>(ch)][static_cast<size_t>(i)] = q;
                    recons[static_cast<size_t>(i)] = rbits;
                    diffs[static_cast<size_t>(i)] = d32;
                    or_diff |= static_cast<uint32_t>(d32);
                }

                auto &lay = layers_out[static_cast<size_t>(ch)];
                if (or_diff == 0u) {
                    lay.mant_tz = 24u;
                    err_bits_est += 8.0;
                    continue;
                }
                all_err_zero = false;
                lay.mant_tz = static_cast<uint8_t>(std::min<int>(23, std::countr_zero(or_diff)));
                lay.hi_res.resize(static_cast<size_t>(n_samples));

                rans::FastBitWriter tbw;
                tbw.reserve_bytes(static_cast<size_t>(n_samples));
                for (int i = 0; i < n_samples; ++i) {
                    int64_t const q = q_out[static_cast<size_t>(ch)][static_cast<size_t>(i)];
                    int ki = 0;
                    if (q != 0) {
                        int const ei = static_cast<int>((recons[static_cast<size_t>(i)] >> 23) & 0xFFu);
                        ki = std::clamp(implied_ref_exp - ei - static_cast<int>(lay.mant_tz), 0, 23);
                    }
                    int32_t const d_sh = diffs[static_cast<size_t>(i)] >> lay.mant_tz;
                    if (ki > 0) {
                        uint32_t const lo = static_cast<uint32_t>(d_sh) & ((1u << ki) - 1u);
                        tbw.write_bits(lo, ki);
                    }
                    lay.hi_res[static_cast<size_t>(i)] = static_cast<int64_t>(d_sh >> ki);
                }
                tbw.flush();
                lay.tail_bits = tbw.data();
                err_bits_est += static_cast<double>(lay.tail_bits.size()) * 8.0 +
                                rans::estimate_residual_bits(lay.hi_res.data(), n_samples);
            }
        };

        int best_shift = peak_shift;
        double best_est = std::numeric_limits<double>::infinity();
        std::vector<std::vector<int64_t>> best_q;
        std::vector<Float32Layer> best_layers;

        for (int s : cand_shifts) {
            std::vector<std::vector<int64_t>> q_tmp;
            std::vector<Float32Layer> lay_tmp;
            double err_est = 0.0;
            bool exact_zero = false;
            quantize_with_shift(s, q_tmp, lay_tmp, err_est, exact_zero);
            double est = err_est;
            for (int ch = 0; ch < channels; ++ch) {
                est += quick_channel_cost(q_tmp[static_cast<size_t>(ch)].data(), n_samples);
            }
            if (est < best_est) {
                best_est = est;
                best_shift = s;
                best_q = std::move(q_tmp);
                best_layers = std::move(lay_tmp);
            }
            if (exact_zero && (s == 15 || s == 23)) break;
        }

        std::vector<uint8_t> int_payload = encode_int_frame(best_q, n_samples, cfg, stats_out);

        std::vector<uint8_t> out;
        out.reserve(16u + int_payload.size() + static_cast<size_t>(channels * n_samples));
        out.push_back(0x02u); // mode 2: exponent-conditioned mantissa tail + rANS quotient
        out.push_back(static_cast<uint8_t>(static_cast<int8_t>(best_shift)));
        rans::push_u32_le(out, static_cast<uint32_t>(int_payload.size()));
        out.insert(out.end(), int_payload.begin(), int_payload.end());

        for (int ch = 0; ch < channels; ++ch) {
            const auto &lay = best_layers[static_cast<size_t>(ch)];
            out.push_back(lay.mant_tz);
            if (lay.mant_tz >= 24u) continue;
            rans::push_u32_le(out, static_cast<uint32_t>(lay.tail_bits.size()));
            out.insert(out.end(), lay.tail_bits.begin(), lay.tail_bits.end());
            auto hi_bytes = rans::encode_residuals(lay.hi_res.data(), n_samples, cfg.preset);
            rans::push_u32_le(out, static_cast<uint32_t>(hi_bytes.size()));
            out.insert(out.end(), hi_bytes.begin(), hi_bytes.end());
        }
        return out;
    }

    void decode_float32_frame(std::span<const uint8_t> payload, int channels, int n_samples,
                              std::vector<std::vector<uint32_t>> &raw_bits_out) {
        if (channels <= 0 || channels > 32 || n_samples <= 0) {
            throw std::runtime_error("TAK-X invalid float32 decode dimensions");
        }
        if (payload.empty()) throw std::runtime_error("TAK-X empty float32 frame");

        raw_bits_out.assign(static_cast<size_t>(channels), std::vector<uint32_t>(static_cast<size_t>(n_samples), 0u));

        uint8_t const mode = payload[0];
        if (mode == 0x00u) return;
        if (mode != 0x02u) throw std::runtime_error("TAK-X unknown float32 frame mode");

        if (payload.size() < 6u) throw std::runtime_error("TAK-X truncated float32 header");
        int const exp_shift = static_cast<int>(static_cast<int8_t>(payload[1]));
        if (exp_shift < -64 || exp_shift > 64) throw std::runtime_error("TAK-X invalid float32 exponent shift");
        uint32_t const int_len = rans::read_u32_le(payload.data() + 2u);
        size_t off = 6u;
        if (off + int_len > payload.size()) throw std::runtime_error("TAK-X truncated float32 integer layer");

        std::vector<std::vector<int64_t>> q_planar;
        decode_int_frame(payload.subspan(off, int_len), channels, n_samples, q_planar);
        off += int_len;

        double const inv_scale = std::ldexp(1.0, -exp_shift);
        int const implied_ref_exp = 127 + (23 - exp_shift);
        std::vector<int64_t> hi_buf(static_cast<size_t>(n_samples));

        for (int ch = 0; ch < channels; ++ch) {
            if (off >= payload.size()) throw std::runtime_error("TAK-X truncated float32 mant_tz");
            uint8_t const mant_tz = payload[off++];
            auto &dst = raw_bits_out[static_cast<size_t>(ch)];
            const auto &qv = q_planar[static_cast<size_t>(ch)];

            if (mant_tz == 24u) {
                for (int i = 0; i < n_samples; ++i) {
                    float const f_recon = static_cast<float>(static_cast<double>(qv[static_cast<size_t>(i)]) * inv_scale);
                    dst[static_cast<size_t>(i)] = std::bit_cast<uint32_t>(f_recon);
                }
                continue;
            }
            if (mant_tz > 24u) throw std::runtime_error("TAK-X invalid float32 mant_tz");

            if (off + 4u > payload.size()) throw std::runtime_error("TAK-X truncated float32 tail len");
            uint32_t const tail_len = rans::read_u32_le(payload.data() + off);
            off += 4u;
            if (off + tail_len > payload.size()) throw std::runtime_error("TAK-X truncated float32 tail body");
            rans::FastBitReader tbr(payload.subspan(off, tail_len));
            off += tail_len;

            if (off + 4u > payload.size()) throw std::runtime_error("TAK-X truncated float32 hi len");
            uint32_t const hi_len = rans::read_u32_le(payload.data() + off);
            off += 4u;
            if (off + hi_len > payload.size()) throw std::runtime_error("TAK-X truncated float32 hi body");
            rans::decode_residuals(payload.subspan(off, hi_len), hi_buf.data(), n_samples);
            off += hi_len;

            for (int i = 0; i < n_samples; ++i) {
                int64_t const q = qv[static_cast<size_t>(i)];
                float const f_recon = static_cast<float>(static_cast<double>(q) * inv_scale);
                uint32_t const rbits = std::bit_cast<uint32_t>(f_recon);
                int ki = 0;
                if (q != 0) {
                    int const ei = static_cast<int>((rbits >> 23) & 0xFFu);
                    ki = std::clamp(implied_ref_exp - ei - static_cast<int>(mant_tz), 0, 23);
                }
                uint32_t const lo = (ki > 0) ? static_cast<uint32_t>(tbr.read_bits(ki)) : 0u;
                uint32_t const d_sh = (static_cast<uint32_t>(static_cast<int32_t>(hi_buf[static_cast<size_t>(i)])) << ki) | lo;
                dst[static_cast<size_t>(i)] = rbits + (d_sh << mant_tz);
            }
        }
    }

    // =========================================================================
    // Bit-Exact 64-Bit IEEE-754 Double Codec (Exponent-Conditioned Mantissa Tail)
    // =========================================================================
    std::vector<uint8_t> encode_float64_frame(const std::vector<std::vector<uint64_t>> &raw_bits,
                                              int n_samples, const TakxConfig &cfg,
                                              FrameStats *stats_out) {
        int const channels = static_cast<int>(raw_bits.size());
        if (channels <= 0 || channels > 32 || n_samples <= 0) {
            throw std::runtime_error("TAK-X invalid float64 frame dimensions");
        }

        bool all_zero = true;
        int max_normal_exp = -1;
        int max_any_exp = -1;
        for (int ch = 0; ch < channels; ++ch) {
            for (int i = 0; i < n_samples; ++i) {
                uint64_t const u = raw_bits[static_cast<size_t>(ch)][static_cast<size_t>(i)];
                if (u != 0ULL) all_zero = false;
                int const exp = static_cast<int>((u >> 52) & 0x7FFULL);
                if (exp >= 1 && exp <= 2046) {
                    if (exp > max_any_exp) max_any_exp = exp;
                    if (exp <= 1040 && exp > max_normal_exp) max_normal_exp = exp;
                }
            }
        }
        if (all_zero) {
            if (stats_out != nullptr) *stats_out = {};
            return {0x00u};
        }

        int const ref_exp = (max_normal_exp >= 0) ? max_normal_exp : ((max_any_exp >= 0) ? max_any_exp : 1023);
        int const exp_shift = std::clamp(27 - (ref_exp - 1023), -64, 64);
        double const scale = std::ldexp(1.0, exp_shift);
        double const inv_scale = std::ldexp(1.0, -exp_shift);
        int const implied_ref_exp = 1023 + (27 - exp_shift);

        std::vector<std::vector<int64_t>> q_planar(static_cast<size_t>(channels),
                                                   std::vector<int64_t>(static_cast<size_t>(n_samples), 0));
        struct Float64Layer {
            uint8_t mant_tz = 53u; // 53u = exact zero error!
            std::vector<uint8_t> tail_bits;
            std::vector<int64_t> hi_res;
        };
        std::vector<Float64Layer> layers(static_cast<size_t>(channels));

        std::vector<int64_t> diffs(static_cast<size_t>(n_samples));
        std::vector<uint64_t> recons(static_cast<size_t>(n_samples));

        for (int ch = 0; ch < channels; ++ch) {
            uint64_t or_diff = 0ULL;
            for (int i = 0; i < n_samples; ++i) {
                uint64_t const orig = raw_bits[static_cast<size_t>(ch)][static_cast<size_t>(i)];
                double const d = std::bit_cast<double>(orig);
                int64_t q = 0;
                if (std::isfinite(d)) {
                    double const sc = d * scale;
                    if (std::isfinite(sc) && std::abs(sc) <= 1073741824.0) {
                        q = static_cast<int64_t>(std::trunc(sc));
                    }
                }
                double const d_recon = static_cast<double>(q) * inv_scale;
                uint64_t const rbits = std::bit_cast<uint64_t>(d_recon);
                int64_t const d64 = static_cast<int64_t>(orig - rbits);
                q_planar[static_cast<size_t>(ch)][static_cast<size_t>(i)] = q;
                recons[static_cast<size_t>(i)] = rbits;
                diffs[static_cast<size_t>(i)] = d64;
                or_diff |= static_cast<uint64_t>(d64);
            }

            auto &lay = layers[static_cast<size_t>(ch)];
            if (or_diff == 0ULL) {
                lay.mant_tz = 53u;
                continue;
            }
            lay.mant_tz = static_cast<uint8_t>(std::min<int>(52, std::countr_zero(or_diff)));
            lay.hi_res.resize(static_cast<size_t>(n_samples));

            rans::FastBitWriter tbw;
            tbw.reserve_bytes(static_cast<size_t>(n_samples * 4));
            for (int i = 0; i < n_samples; ++i) {
                int64_t const q = q_planar[static_cast<size_t>(ch)][static_cast<size_t>(i)];
                int ki = 0;
                if (q != 0) {
                    int const ei = static_cast<int>((recons[static_cast<size_t>(i)] >> 52) & 0x7FFULL);
                    ki = std::clamp(25 + (implied_ref_exp - ei) - static_cast<int>(lay.mant_tz), 0, 52);
                }
                int64_t const d_sh = diffs[static_cast<size_t>(i)] >> lay.mant_tz;
                if (ki > 0) {
                    uint64_t const lo = static_cast<uint64_t>(d_sh) & ((1ULL << ki) - 1ULL);
                    tbw.write_bits(lo, ki);
                }
                lay.hi_res[static_cast<size_t>(i)] = d_sh >> ki;
            }
            tbw.flush();
            lay.tail_bits = tbw.data();
        }

        std::vector<uint8_t> int_payload = encode_int_frame(q_planar, n_samples, cfg, stats_out);

        std::vector<uint8_t> out;
        out.reserve(16u + int_payload.size() + static_cast<size_t>(channels * n_samples * 4));
        out.push_back(0x01u);
        out.push_back(static_cast<uint8_t>(static_cast<int8_t>(exp_shift)));
        rans::push_u32_le(out, static_cast<uint32_t>(int_payload.size()));
        out.insert(out.end(), int_payload.begin(), int_payload.end());

        for (int ch = 0; ch < channels; ++ch) {
            const auto &lay = layers[static_cast<size_t>(ch)];
            out.push_back(lay.mant_tz);
            if (lay.mant_tz >= 53u) continue;
            rans::push_u32_le(out, static_cast<uint32_t>(lay.tail_bits.size()));
            out.insert(out.end(), lay.tail_bits.begin(), lay.tail_bits.end());
            auto hi_bytes = rans::encode_residuals(lay.hi_res.data(), n_samples, cfg.preset);
            rans::push_u32_le(out, static_cast<uint32_t>(hi_bytes.size()));
            out.insert(out.end(), hi_bytes.begin(), hi_bytes.end());
        }
        return out;
    }

    void decode_float64_frame(std::span<const uint8_t> payload, int channels, int n_samples,
                              std::vector<std::vector<uint64_t>> &raw_bits_out) {
        if (channels <= 0 || channels > 32 || n_samples <= 0) {
            throw std::runtime_error("TAK-X invalid float64 decode dimensions");
        }
        if (payload.empty()) throw std::runtime_error("TAK-X empty float64 frame");

        raw_bits_out.assign(static_cast<size_t>(channels), std::vector<uint64_t>(static_cast<size_t>(n_samples), 0ULL));

        uint8_t const mode = payload[0];
        if (mode == 0x00u) return;
        if (mode != 0x01u) throw std::runtime_error("TAK-X unknown float64 frame mode");

        if (payload.size() < 6u) throw std::runtime_error("TAK-X truncated float64 header");
        int const exp_shift = static_cast<int>(static_cast<int8_t>(payload[1]));
        if (exp_shift < -80 || exp_shift > 80) throw std::runtime_error("TAK-X invalid float64 exponent shift");
        uint32_t const int_len = rans::read_u32_le(payload.data() + 2u);
        size_t off = 6u;
        if (off + int_len > payload.size()) throw std::runtime_error("TAK-X truncated float64 integer layer");

        std::vector<std::vector<int64_t>> q_planar;
        decode_int_frame(payload.subspan(off, int_len), channels, n_samples, q_planar);
        off += int_len;

        double const inv_scale = std::ldexp(1.0, -exp_shift);
        int const implied_ref_exp = 1023 + (27 - exp_shift);
        std::vector<int64_t> hi_buf(static_cast<size_t>(n_samples));

        for (int ch = 0; ch < channels; ++ch) {
            if (off >= payload.size()) throw std::runtime_error("TAK-X truncated float64 mant_tz");
            uint8_t const mant_tz = payload[off++];
            auto &dst = raw_bits_out[static_cast<size_t>(ch)];
            const auto &qv = q_planar[static_cast<size_t>(ch)];

            if (mant_tz == 53u) {
                for (int i = 0; i < n_samples; ++i) {
                    double const d_recon = static_cast<double>(qv[static_cast<size_t>(i)]) * inv_scale;
                    dst[static_cast<size_t>(i)] = std::bit_cast<uint64_t>(d_recon);
                }
                continue;
            }
            if (mant_tz > 53u) throw std::runtime_error("TAK-X invalid float64 mant_tz");

            if (off + 4u > payload.size()) throw std::runtime_error("TAK-X truncated float64 tail len");
            uint32_t const tail_len = rans::read_u32_le(payload.data() + off);
            off += 4u;
            if (off + tail_len > payload.size()) throw std::runtime_error("TAK-X truncated float64 tail body");
            rans::FastBitReader tbr(payload.subspan(off, tail_len));
            off += tail_len;

            if (off + 4u > payload.size()) throw std::runtime_error("TAK-X truncated float64 hi len");
            uint32_t const hi_len = rans::read_u32_le(payload.data() + off);
            off += 4u;
            if (off + hi_len > payload.size()) throw std::runtime_error("TAK-X truncated float64 hi body");
            rans::decode_residuals(payload.subspan(off, hi_len), hi_buf.data(), n_samples);
            off += hi_len;

            for (int i = 0; i < n_samples; ++i) {
                int64_t const q = qv[static_cast<size_t>(i)];
                double const d_recon = static_cast<double>(q) * inv_scale;
                uint64_t const rbits = std::bit_cast<uint64_t>(d_recon);
                int ki = 0;
                if (q != 0) {
                    int const ei = static_cast<int>((rbits >> 52) & 0x7FFULL);
                    ki = std::clamp(25 + (implied_ref_exp - ei) - static_cast<int>(mant_tz), 0, 52);
                }
                uint64_t const lo = (ki > 0) ? tbr.read_bits(ki) : 0ULL;
                uint64_t const d_sh = (static_cast<uint64_t>(hi_buf[static_cast<size_t>(i)]) << ki) | lo;
                dst[static_cast<size_t>(i)] = rbits + (d_sh << mant_tz);
            }
        }
    }

} // namespace takx::detail
